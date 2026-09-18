/**
 * bench_abs_delta_pxdedup.c - PXDedup 恢复像素绝对差量分布统计
 *
 * 语义: 逐 .cmp 调用 restore_run_single 单图恢复入口 (与
 *       bench_restore_pxdedup 同款冷恢复: 指纹索引整个 bench 生命周期
 *       常驻, 每图独立解析其引用的源 cmp/jpg, 且只解出被请求的源区域,
 *       调用间无跨图去重)。与 bench_restore_pxdedup 的两点不同:
 *
 *   1. 跳过重编码与落盘 (g_restore_write_top = 0): 统计口径是 "重编码
 *      之前的内存还原像素" (kept_jpeg 整帧解码 + non-kept 源块区域解码
 *      回填), 重压缩会造成像素二次损失, 编码/写盘对统计纯属开销 ——
 *      恢复在统计完成时即结束, 不产出任何恢复 jpg。
 *   2. restore_stats_hook 在每张图恢复成功后、重编码前收到还原像素,
 *      与原图数据集图像 (jpeg_decode_file_to_pixels 的 raw YCbCr 解码,
 *      与压缩端像素管道同源) 逐像素比较 |Δ|。
 *
 * 统计 (全部指标按所有样本计算, 不做离群点检测与剔除):
 *   [像素级] 全部成功比较图聚合, |Δ| ∈ [0,255] 整数, 256-bin 精确直方图,
 *            分位数由直方图直接求得 (0 基秩查直方图 + 线性插值, 与
 *            numpy.percentile/R type-7 一致, 无需存储逐像素样本):
 *              Y 平面   = 差量作用主平面;
 *              全平面   = Y+Cb+Cr (灰度图与 Y 相同, 作对照口径)。
 *            每口径含: min/P1/P10/Q1/中位/Q3/P90/P99/P99.9/max/均值/IQR/
 *            零差占比/非零差占比/非零差均值。
 *   [按图级] 每图 mean|Δ|_y / max|Δ|_y / P99|Δ|_y 为样本, 跨图箱线图
 *            统计 (bench_common 同款线性插值分位数)。
 *   口径: 仅生成 cmp 的被压缩图; cmp 不省空间而回退保留原图的图 (base,
 *   压缩端保留原 JPEG) 无差量语义, 不进入分布 (张数见压缩报告
 *   exp_stats 的 "保留原 JPEG 数")。
 *
 * 输出:
 *   -s summary: key=value 箱线图统计 (计数 / Y / 全平面 / 按图三组)
 *   -c csv:     逐图明细 "rel,depth,pixels,mean_y,max_y,p99_y,
 *               nonzero_ratio_y,mean_all,max_all" (depth = PXDedup 口径的
 *               链深度: 该 cmp 经指纹引用的其他文件数 (按 source_file
 *               去重, 含回退为原图的 jpg 源), 未知为 -1)
 *   -g csv:     直方图 "abs_diff,count_y,count_all" (0..255 全行, 供画
 *               分布图; 两口径聚合全部成功比较图)
 *
 * 用法:
 *   bin/bench_abs_delta_pxdedup -d <cmp数据集根目录|单个.cmp> \
 *       -i <原图数据集目录> [-s <summary>] [-c <逐图csv>] \
 *       [-g <直方图csv>] [-w <预热遍数>]
 *
 *   数据集根目录: 压缩端 pxdedup -c 的输出目录 (fp_index_*.dat, .cmp 与
 *   回退保留的原图 jpg 均在其下; 源文件按相对该根的路径解析, 与
 *   pxdedup -r 目录模式一致)。
 *
 *   -w 预热: 把 cmp 目录与原图目录全部文件读入 page cache (统计吞吐
 *            口径含原图解码, 两边都预热才剔得净冷盘噪声; 默认 0 不预热)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>
#include "pxdedup.h"
#include "restore.h"
#include "../include/omp_threads.h"
#include "bench_common.h"

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];   /* -i 原图数据集根目录 */

/* ---- 计数 ---- */
static size_t g_cmp_total    = 0;  /* 收集到的 cmp 数 */
static size_t g_restore_ok   = 0;  /* restore_run_single 成功 */
static size_t g_restore_fail = 0;  /* restore_run_single 失败 */
static size_t g_compare_ok   = 0;  /* 完成逐像素比较 */
static size_t g_compare_fail = 0;  /* 原图缺失/解码失败/维度不匹配 */
static size_t g_no_pixels    = 0;  /* 恢复成功但钩子未收到像素 (异常) */

/* ---- 聚合直方图 (值域 [0,255], 像素级精确统计的依据) ---- */
static uint64_t g_hist_y[256];    /* Y 平面 */
static uint64_t g_hist_all[256];  /* Y+Cb+Cr 全平面 */
static uint64_t g_img_hist_y[256];/* 每图 Y 直方图 (钩子内重置, 求 P99 用) */

static uint64_t g_n_y = 0, g_n_all = 0;        /* 累计像素数 */
static uint64_t g_sum_y = 0, g_sum_all = 0;    /* 累计 |Δ| 和 */
static uint64_t g_zero_y = 0, g_zero_all = 0;  /* 累计零差像素数 */

/* ---- 按图样本 (跨图箱线图) ---- */
static double *g_s_mean_y    = NULL;
static double *g_s_max_y     = NULL;
static double *g_s_p99_y     = NULL;
static double *g_s_mean_all  = NULL;
static double *g_s_max_all   = NULL;
static size_t  g_ns          = 0;

/* 钩子发生时正在恢复的 cmp 链深度与 rel (主循环设置, 钩子只读)。
 * rel 须用收集条目 bench_ents 的 (保留子目录结构): 单图恢复入口回传的
 * rel_path 即给入参数, 但统一从主循环取, 避免未来改动后失配 */
static int g_cur_depth = 0;
static const char *g_cur_rel = NULL;

/* 逐图明细 CSV (main 打开, 钩子内逐图追加) */
static FILE *g_csvf = NULL;

/* ============================================================
 *  原图路径解析
 *  rel ("sub/x.cmp") → <orig>/sub/x + 后缀回退 (.jpg/.jpeg 大小写
 *  各尝试, 与主项目 bench_abs_delta 一致; 压缩输出保留数据集
 *  相对子目录结构, rel 一一对应)
 * ============================================================ */
static int resolve_orig_path(const char *rel, char *out, size_t cap)
{
    char stem[BENCH_PATH_MAX];
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    size_t slen = (dot && bench_is_ext(rel, ".cmp"))
                  ? (size_t)(dot - rel) : rlen;
    if (slen == 0 || slen >= sizeof(stem)) return -1;
    memcpy(stem, rel, slen);
    stem[slen] = '\0';

    static const char *exts[] = { ".jpg", ".jpeg", ".JPG", ".JPEG" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        int n = snprintf(out, cap, "%s/%s%s", g_orig_dir, stem, exts[i]);
        if (n < 0 || (size_t)n >= cap) return -1;
        struct stat st;
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 0;
    }
    return -1;
}

/* ============================================================
 *  直方图精确分位数 (值域 [0,255] 整数)
 *  0 基秩 r 的值 = 累计计数首次 > r 的最小 v;
 *  分位 q: pos = (n-1)*q, i = floor(pos), 线性插值 v[i]→v[i+1],
 *  与 numpy.percentile/R type-7 一致 (离散值域下的精确等价)。
 * ============================================================ */
static int hist_value_at_rank(const uint64_t *hist, uint64_t rank)
{
    uint64_t cum = 0;
    for (int v = 0; v < 256; v++) {
        cum += hist[v];
        if (cum > rank) return v;
    }
    return 255;
}

static double hist_pct_lin(const uint64_t *hist, uint64_t n, double q)
{
    if (n == 0) return 0.0;
    if (n == 1) return (double)hist_value_at_rank(hist, 0);
    double pos = (double)(n - 1) * q;
    uint64_t i = (uint64_t)pos;
    if (i + 1 >= n) return (double)hist_value_at_rank(hist, n - 1);
    double frac = pos - (double)i;
    double vi  = (double)hist_value_at_rank(hist, i);
    double vi1 = (double)hist_value_at_rank(hist, i + 1);
    return vi + frac * (vi1 - vi);
}

/* ---- 像素级统计 (由直方图 + 累计量直接导出) ---- */
typedef struct {
    uint64_t pixels;        /* 样本像素总数 */
    double   mean;
    double   vmin, vmax;
    double   p1, p10, q1, median, q3, p90, p99, p999;
    double   iqr;
    double   zero_ratio, nonzero_ratio, nonzero_mean;
} abs_pix_stats_t;

static int abs_pix_stats_from_hist(const uint64_t *hist, uint64_t n,
                                   uint64_t zero_cnt, uint64_t sum,
                                   abs_pix_stats_t *s)
{
    memset(s, 0, sizeof(*s));
    if (n == 0) return -1;
    s->pixels = n;
    s->mean = (double)sum / (double)n;
    s->vmin   = (double)hist_value_at_rank(hist, 0);
    s->vmax   = (double)hist_value_at_rank(hist, n - 1);
    s->p1     = hist_pct_lin(hist, n, 0.01);
    s->p10    = hist_pct_lin(hist, n, 0.10);
    s->q1     = hist_pct_lin(hist, n, 0.25);
    s->median = hist_pct_lin(hist, n, 0.50);
    s->q3     = hist_pct_lin(hist, n, 0.75);
    s->p90    = hist_pct_lin(hist, n, 0.90);
    s->p99    = hist_pct_lin(hist, n, 0.99);
    s->p999   = hist_pct_lin(hist, n, 0.999);
    s->iqr    = s->q3 - s->q1;
    s->zero_ratio    = (double)zero_cnt / (double)n;
    s->nonzero_ratio = 1.0 - s->zero_ratio;
    /* 非零差均值: 零差像素对 |Δ| 和无贡献, sum/(n-zero) 即非零部分均值 */
    uint64_t nz = n - zero_cnt;
    s->nonzero_mean = nz ? (double)sum / (double)nz : 0.0;
    return 0;
}

/* ============================================================
 *  统计钩子: 恢复端每张图成功后、重编码前回调 (pxdedup/restore.c)
 *  img = 重编码前内存还原像素 (kept_jpeg 解码 + non-kept 源块回填),
 *  与原图解码像素逐像素比较 |Δ|。
 * ============================================================ */
static void abs_delta_hook(const char *rel_path, const image_t *img)
{
    /* rel 取收集条目 (保留子目录, 主循环逐 cmp 同步设置) */
    const char *rel = (g_cur_rel && g_cur_rel[0]) ? g_cur_rel : rel_path;

    if (!img) {
        g_no_pixels++;
        fprintf(stderr, "[bench] 恢复未回传像素, 跳过: %s\n", rel);
        return;
    }

    char orig_path[BENCH_PATH_MAX * 2];
    if (resolve_orig_path(rel, orig_path, sizeof(orig_path)) != 0) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 原图缺失, 跳过比较: %s\n", rel);
        return;
    }

    image_t *orig = NULL;
    if (jpeg_decode_file_to_pixels(orig_path, &orig) != 0 || !orig) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 原图解码失败, 跳过比较: %s\n", orig_path);
        return;
    }

    /* 维度校验: 同一张图的解码/还原必然一致, 不一致 = cmp 与原图错配 */
    if (orig->width != img->width || orig->height != img->height ||
        orig->chroma_width != img->chroma_width ||
        orig->chroma_height != img->chroma_height ||
        orig->ncomp != img->ncomp) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 像素维度不匹配 (恢复 %dx%d/%dx%d/%dcomp vs 原图 "
                        "%dx%d/%dx%d/%dcomp), 跳过比较: %s\n",
                img->width, img->height,
                img->chroma_width, img->chroma_height, img->ncomp,
                orig->width, orig->height,
                orig->chroma_width, orig->chroma_height, orig->ncomp, rel);
        image_destroy(orig);
        return;
    }

    /* 三平面连续存储, 行距 = 平面宽 (jpeg_utils 解码/还原同布局) */
    const size_t n_y   = (size_t)orig->width * (size_t)orig->height;
    const size_t n_c   = (size_t)orig->chroma_width * (size_t)orig->chroma_height;
    const size_t n_all = n_y + 2 * n_c;

    memset(g_img_hist_y, 0, sizeof(g_img_hist_y));

    uint64_t sum_y = 0, sum_all = 0, zero_y = 0, zero_all = 0;
    int max_y = 0, max_all = 0;

    /* Y 平面: 全口径 (Y / 全平面 / 每图) 一次遍历同时累计 */
    const uint8_t *ry = img->data;
    const uint8_t *oy = orig->data;
    for (size_t i = 0; i < n_y; i++) {
        unsigned d = ry[i] > oy[i] ? (unsigned)(ry[i] - oy[i])
                                   : (unsigned)(oy[i] - ry[i]);
        g_hist_y[d]++;
        g_hist_all[d]++;
        g_img_hist_y[d]++;
        sum_y += d;
        sum_all += d;
        if (d == 0) { zero_y++; zero_all++; }
        if ((int)d > max_y) max_y = (int)d;
    }

    /* 色度平面 (Cb+Cr 连续存储; 灰度图 n_c = 0, 全平面口径退化为 Y) */
    if (n_c > 0) {
        const uint8_t *rc = img->data + n_y;
        const uint8_t *oc = orig->data + n_y;
        for (size_t i = 0; i < 2 * n_c; i++) {
            unsigned d = rc[i] > oc[i] ? (unsigned)(rc[i] - oc[i])
                                       : (unsigned)(oc[i] - rc[i]);
            g_hist_all[d]++;
            sum_all += d;
            if (d == 0) zero_all++;
            if ((int)d > max_all) max_all = (int)d;
        }
    }

    /* 按图样本 (数组按 cmp 总数预分配, 钩子每图至多一次, 不会越界;
     * 越界守卫仅防未来改动引入的重复回调) */
    if (g_ns < g_cmp_total) {
        double mean_y   = (double)sum_y / (double)n_y;
        double p99_y    = hist_pct_lin(g_img_hist_y, (uint64_t)n_y, 0.99);
        double mean_all = n_all ? (double)sum_all / (double)n_all : 0.0;
        g_s_mean_y[g_ns]   = mean_y;
        g_s_max_y[g_ns]    = (double)max_y;
        g_s_p99_y[g_ns]    = p99_y;
        g_s_mean_all[g_ns] = mean_all;
        g_s_max_all[g_ns]  = (double)max_all;
        if (g_csvf) {
            fprintf(g_csvf, "%s,%d,%zu,%.6f,%d,%.6f,%.8f,%.6f,%d\n",
                    rel, g_cur_depth, n_y, mean_y, max_y, p99_y,
                    n_y ? (double)(n_y - zero_y) / (double)n_y : 0.0,
                    mean_all, max_all);
        }
        g_ns++;
    }

    g_n_y      += n_y;
    g_n_all    += n_all;
    g_sum_y    += sum_y;
    g_sum_all  += sum_all;
    g_zero_y   += zero_y;
    g_zero_all += zero_all;
    g_compare_ok++;

    image_destroy(orig);
}

/* ---- summary 键值写出 ---- */

/* 像素级一段 (prefix: y_ / all_) */
static void save_pix_block(FILE *f, const char *prefix, const abs_pix_stats_t *s)
{
    fprintf(f, "%spixels=%llu\n",    prefix, (unsigned long long)s->pixels);
    fprintf(f, "%smean=%.6f\n",      prefix, s->mean);
    fprintf(f, "%smin=%.0f\n",       prefix, s->vmin);
    fprintf(f, "%sp1=%.4f\n",        prefix, s->p1);
    fprintf(f, "%sp10=%.4f\n",       prefix, s->p10);
    fprintf(f, "%sq1=%.4f\n",        prefix, s->q1);
    fprintf(f, "%smedian=%.4f\n",    prefix, s->median);
    fprintf(f, "%sq3=%.4f\n",        prefix, s->q3);
    fprintf(f, "%sp90=%.4f\n",       prefix, s->p90);
    fprintf(f, "%sp99=%.4f\n",       prefix, s->p99);
    fprintf(f, "%sp999=%.4f\n",      prefix, s->p999);
    fprintf(f, "%smax=%.0f\n",       prefix, s->vmax);
    fprintf(f, "%siqr=%.4f\n",       prefix, s->iqr);
    fprintf(f, "%szero_ratio=%.8f\n",     prefix, s->zero_ratio);
    fprintf(f, "%snonzero_ratio=%.8f\n",  prefix, s->nonzero_ratio);
    fprintf(f, "%snonzero_mean=%.6f\n",   prefix, s->nonzero_mean);
}

/* 按图箱线图一段 (仅统计键, 不含 fail/wall_s) */
static void save_img_block(FILE *f, const char *prefix, const bench_box_t *b)
{
    fprintf(f, "%scount=%zu\n",   prefix, b->count);
    fprintf(f, "%smean=%.6f\n",   prefix, b->mean);
    fprintf(f, "%smin=%.6f\n",    prefix, b->vmin);
    fprintf(f, "%sp1=%.6f\n",     prefix, b->p1);
    fprintf(f, "%sp10=%.6f\n",    prefix, b->p10);
    fprintf(f, "%sq1=%.6f\n",     prefix, b->q1);
    fprintf(f, "%smedian=%.6f\n", prefix, b->median);
    fprintf(f, "%sq3=%.6f\n",     prefix, b->q3);
    fprintf(f, "%sp90=%.6f\n",    prefix, b->p90);
    fprintf(f, "%sp99=%.6f\n",    prefix, b->p99);
    fprintf(f, "%smax=%.6f\n",    prefix, b->vmax);
    fprintf(f, "%siqr=%.6f\n",    prefix, b->iqr);
}

static int save_summary(const char *path, double wall_s)
{
    abs_pix_stats_t sy, sall;
    int have_y   = abs_pix_stats_from_hist(g_hist_y, g_n_y, g_zero_y, g_sum_y, &sy) == 0;
    int have_all = abs_pix_stats_from_hist(g_hist_all, g_n_all, g_zero_all, g_sum_all, &sall) == 0;

    bench_box_t b_mean, b_max, b_p99;
    int have_img = g_ns > 0;
    if (have_img) {
        bench_box_compute(g_s_mean_y, g_ns, &b_mean);
        bench_box_compute(g_s_max_y,  g_ns, &b_max);
        bench_box_compute(g_s_p99_y,  g_ns, &b_p99);
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_abs_delta_pxdedup 恢复像素绝对差量分布统计\n");
    fprintf(f, "# 口径: 重编码前内存还原像素 vs 原图数据集图像解码像素, |Δ|∈[0,255] 整数\n");
    fprintf(f, "#       仅生成 cmp 的被压缩图 (回退保留原 jpg 的 base 图无差量, 不统计)\n");
    fprintf(f, "#       Y 平面 = Y; 全平面 = Y+Cb+Cr (灰度图两口径相同)\n");
    fprintf(f, "#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n");
    fprintf(f, "#       全部指标按所有样本计算, 不剔除离群点\n");
    fprintf(f, "method=PXDedup\n");
    fprintf(f, "quant_div=%d\n", PXDEDUP_QUANT_DIV);
    fprintf(f, "cmp_total=%zu\n", g_cmp_total);
    fprintf(f, "restored_ok=%zu\n", g_restore_ok);
    fprintf(f, "restore_fail=%zu\n", g_restore_fail);
    fprintf(f, "compare_ok=%zu\n", g_compare_ok);
    fprintf(f, "compare_fail=%zu\n", g_compare_fail);
    fprintf(f, "wall_s=%.2f\n", wall_s);
    fprintf(f, "# [像素级 | Y 平面] (全部成功比较图聚合)\n");
    if (have_y)   save_pix_block(f, "y_", &sy);
    fprintf(f, "# [像素级 | 全平面 Y+Cb+Cr]\n");
    if (have_all) save_pix_block(f, "all_", &sall);
    fprintf(f, "# [按图箱线图 | 每图 mean|Δ|_y 为样本]\n");
    if (have_img) save_img_block(f, "img_mean_", &b_mean);
    fprintf(f, "# [按图箱线图 | 每图 max|Δ|_y 为样本]\n");
    if (have_img) save_img_block(f, "img_max_", &b_max);
    fprintf(f, "# [按图箱线图 | 每图 P99|Δ|_y 为样本]\n");
    if (have_img) save_img_block(f, "img_p99_", &b_p99);
    fclose(f);

    if (have_img) {
        bench_box_free(&b_mean);
        bench_box_free(&b_max);
        bench_box_free(&b_p99);
    }
    return (have_y && have_all) ? 0 : -1;
}

static void print_pix_line(const char *tag, const abs_pix_stats_t *s)
{
    printf("[bench] |Δ| (%s): 像素=%llu 均值=%.4f 最小=%.0f Q1=%.2f 中位=%.2f "
           "Q3=%.2f P99=%.2f 最大=%.0f 零差占比=%.4f\n",
           tag, (unsigned long long)s->pixels, s->mean, s->vmin, s->q1,
           s->median, s->q3, s->p99, s->vmax, s->zero_ratio);
}

static void usage(void)
{
    printf("用法: bin/bench_abs_delta_pxdedup -d <cmp数据集根目录|单个.cmp> "
           "-i <原图数据集目录>\n"
           "          [-s <summary>] [-c <逐图csv>] [-g <直方图csv>] [-w <预热遍数>]\n"
           "  逐 cmp 冷恢复 (指纹索引常驻, 跳过重编码与落盘), 在重编码前内存\n"
           "  还原像素上统计与原图的 |Δ| 分布 (像素级直方图 + 按图箱线图)\n");
    exit(0);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *orig = NULL;
    const char *sum = NULL, *csv = NULL, *hist = NULL;
    int warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) hist = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else usage();
    }
    if (!input || !orig || warm < 0) usage();

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    struct stat st_orig;   /* 独立 stat: 不得覆盖 st (下方按 st 分派单文件/目录) */
    if (snprintf(g_orig_dir, sizeof(g_orig_dir), "%s", orig) >= (int)sizeof(g_orig_dir) ||
        stat(g_orig_dir, &st_orig) != 0 || !S_ISDIR(st_orig.st_mode)) {
        fprintf(stderr, "[bench] 原图目录不可访问: %s\n", orig);
        return 1;
    }

    /* ---- 收集 cmp + 输入根 (bench_common: mtime 新→旧, rel 保留子目录) ----
     * 输入根 = 目录本身, 或单文件所在目录: fp_index_*.dat 与指纹引用的
     * 源文件均按相对该根的路径解析, 与 pxdedup -r 目录模式一致 */
    char input_root[BENCH_PATH_MAX];
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ".cmp") != 0) return 1;
        snprintf(input_root, sizeof(input_root), "%s", input);
        char *slash = strrchr(input_root, '/');
        if (slash) *slash = '\0';
        else       snprintf(input_root, sizeof(input_root), ".");
    } else if (S_ISDIR(st.st_mode)) {
        snprintf(input_root, sizeof(input_root), "%s", input);
        bench_collect(input, "", ".cmp");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    bench_sort_ents();
    g_cmp_total = bench_nents;
    if (g_cmp_total == 0) {
        fprintf(stderr, "[bench] 未找到 .cmp: %s\n", input);
        return 1;
    }

    /* ---- 指纹索引: 整个 bench 生命周期常驻 (恢复与引用数统计共用) ---- */
    fp_index_init();
    if (fp_index_deserialize(input_root) != 0)
        fprintf(stderr, "[bench] 指纹索引加载失败 (%s/fp_index_*.dat): "
                        "引用数统计将为未知, 含 non-kept 块的图恢复会失败\n",
                input_root);

    /* ---- 链深度 (引用文件数) 回溯: 静态读 cmp + 索引, 与统计无关 ---- */
    for (size_t i = 0; i < bench_nents; i++)
        bench_ents[i].depth = restore_count_refs(bench_ents[i].rel, input_root);

    printf("[bench] 方法: PXDedup (像素块指纹去重), 块指纹量化系数 "
           "PXDEDUP_QUANT_DIV=%d\n", PXDEDUP_QUANT_DIV);
    printf("[bench] cmp 数据集: %s (%zu 个), 原图数据集: %s\n",
           input, g_cmp_total, g_orig_dir);
    printf("[bench] 口径: 重编码前内存还原像素 (跳过重编码与落盘) vs 原图 |Δ|\n");

    {
        size_t unk = 0;
        for (size_t i = 0; i < bench_nents; i++)
            if (bench_ents[i].depth < 0) unk++;
        printf("[bench] 链深度 (引用文件数) 分布: 未知 %zu, 其余按 depth 列见逐图 csv\n",
               unk);
    }

    if (warm > 0) {
        for (int w = 0; w < warm; w++) {
            bench_warm_tree(input_root);
            bench_warm_tree(g_orig_dir);
        }
        printf("[bench] 预热完成 (%d 遍, cmp + 原图)\n", warm);
    }

    /* ---- 按图样本缓冲 (每 cmp 至多一个样本) ---- */
    g_s_mean_y   = malloc(g_cmp_total * sizeof(double));
    g_s_max_y    = malloc(g_cmp_total * sizeof(double));
    g_s_p99_y    = malloc(g_cmp_total * sizeof(double));
    g_s_mean_all = malloc(g_cmp_total * sizeof(double));
    g_s_max_all  = malloc(g_cmp_total * sizeof(double));
    if (!g_s_mean_y || !g_s_max_y || !g_s_p99_y || !g_s_mean_all || !g_s_max_all) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        return 1;
    }

    FILE *csvf = NULL;
    if (csv) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] 逐图 CSV 打开失败: %s\n", csv);
            return 1;
        }
        fprintf(csvf, "rel,depth,pixels,mean_abs_y,max_abs_y,p99_abs_y,"
                      "nonzero_ratio_y,mean_abs_all,max_abs_all\n");
    }
    g_csvf = csvf;   /* 钩子内写出用 (全局, 见文件头部声明) */

    /* ---- 注册钩子 + 关闭恢复落盘, 逐 cmp 冷恢复 ---- */
    restore_stats_hook = abs_delta_hook;
    g_restore_write_top = 0;

    double t0 = bench_now_ms();
    for (size_t i = 0; i < bench_nents; i++) {
        g_cur_depth = bench_ents[i].depth;
        g_cur_rel   = bench_ents[i].rel;
        /* 单图入口: output_dir 仅在编码落盘时使用, 本 bench 已关闭 */
        int ret = restore_run_single(bench_ents[i].rel, input_root, ".");
        if (ret != 0) {
            g_restore_fail++;
            fprintf(stderr, "[bench] 恢复失败: %s\n", bench_ents[i].abs);
        } else {
            g_restore_ok++;
        }
    }
    double wall_s = (bench_now_ms() - t0) / 1e3;

    fp_index_cleanup();

    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐图明细: %s\n", csv);
    }

    /* ---- 直方图 csv (0..255 全行) ---- */
    if (hist) {
        FILE *hf = fopen(hist, "w");
        if (!hf) {
            fprintf(stderr, "[bench] 直方图 CSV 打开失败: %s\n", hist);
        } else {
            fprintf(hf, "abs_diff,count_y,count_all\n");
            for (int v = 0; v < 256; v++)
                fprintf(hf, "%d,%llu,%llu\n", v,
                        (unsigned long long)g_hist_y[v],
                        (unsigned long long)g_hist_all[v]);
            fclose(hf);
            printf("[bench] 直方图: %s\n", hist);
        }
    }

    printf("[bench] 恢复: ok %zu / fail %zu; 比较: ok %zu / fail %zu / "
           "未回传像素 %zu; 总耗时 %.1fs\n",
           g_restore_ok, g_restore_fail, g_compare_ok, g_compare_fail,
           g_no_pixels, wall_s);

    /* ---- 汇总输出 ---- */
    abs_pix_stats_t sy, sall;
    int rc = 0;
    if (abs_pix_stats_from_hist(g_hist_y, g_n_y, g_zero_y, g_sum_y, &sy) == 0) {
        print_pix_line("Y 平面", &sy);
    } else {
        fprintf(stderr, "[bench] 无成功比较样本, 分布统计为空\n");
        rc = 1;
    }
    if (abs_pix_stats_from_hist(g_hist_all, g_n_all, g_zero_all, g_sum_all, &sall) == 0)
        print_pix_line("全平面", &sall);

    if (g_ns > 0) {
        bench_box_t b;
        bench_box_compute(g_s_mean_y, g_ns, &b);
        printf("[bench] 按图箱线图 (mean|Δ|_y, %zu 图): 均值=%.4f 最小=%.4f "
               "Q1=%.4f 中位=%.4f Q3=%.4f 最大=%.4f\n",
               b.count, b.mean, b.vmin, b.q1, b.median, b.q3, b.vmax);
        bench_box_free(&b);
    }

    if (sum) {
        if (save_summary(sum, wall_s) == 0)
            printf("[bench] 箱线图统计: %s\n", sum);
        else
            rc = 1;
    }

    free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
    free(g_s_mean_all); free(g_s_max_all);
    /* 恢复失败 / 无有效统计样本时以非 0 退出 (实验脚本 set -e 感知) */
    return (rc != 0 || g_restore_fail > 0) ? 1 : 0;
}
