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
 *   -r summary: 恢复时延箱线图统计, 统一口径 = "从该文件得到像素所需
 *               时间": cmp 为钩子入口时刻 - 单图恢复起始时刻, 即 "得到
 *               重编码前内存还原像素" 为止 (不含原图解码 / |Δ| 统计 /
 *               iqa, 无重编码与落盘); 仅作 base 的未压缩图 (保留原
 *               JPEG) 从原 JPEG 解码出像素并实测 (不再计 0ms)。
 *               三段: 含 base / 不含 base (nonbase_) / 仅 base (base_)
 *   -Q iqa:     逐方法 iqa 输出 (文件格式与 iqa.sh 汇总一致: 头部说明 +
 *               均值/质量分段 + 两节箱线图数据), 在重编码前还原像素
 *               Y 平面与原图解码 Y 平面上直接计算 (iqa 工具同款实现:
 *               JPEG 灰度解码输出即 Y 平面样本), 免去重编码/落盘/再
 *               解码 —— 重压缩的二次像素损失不再进入 iqa 口径
 *
 * 用法:
 *   bin/bench_abs_delta_pxdedup -d <cmp数据集根目录|单个.cmp> \
 *       -i <原图数据集目录> [-s <summary>] [-c <逐图csv>] \
 *       [-g <直方图csv>] [-w <预热遍数>] \
 *       [-r <时延summary>] [-b <base图数>] \
 *       [-q <iqa方法>[,<iqa方法>]] [-Q <iqa输出路径模板>] [-t <总图片数>]
 *
 *   数据集根目录: 压缩端 pxdedup -c 的输出目录 (fp_index_*.dat, .cmp 与
 *   回退保留的原图 jpg 均在其下; 源文件按相对该根的路径解析, 与
 *   pxdedup -r 目录模式一致)。
 *
 *   -w 预热: 把 cmp 目录与原图目录全部文件读入 page cache (统计吞吐
 *            口径含原图解码, 两边都预热才剔得净冷盘噪声; 默认 0 不预热)
 *   -r/-b:   -r 输出恢复时延统计 (路径); -b 仅作 base 的未压缩图张数
 *            (压缩报告 "保留原 JPEG 数", 仅作实际清单的一致性校验;
 *            保留原图从输出目录的 jpg 逐张解码出像素并计时)
 *   -q/-Q/-t: -q iqa 方法 (仅 psnr|ssim; alex/vgg/squeeze 需落盘恢复图
 *            + torch, 与像素级直评流程不兼容); -Q 输出路径模板 (%s =
 *            方法名代入, 如 ".../iqa_results/%s/q5.txt"); -t 数据集总
 *            图片数 (iqa 含 base 口径: base = 总图片数 - 恢复图片数,
 *            按无损计入, 同 iqa.sh -b 语义)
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
#include <math.h>

/* iqa 工具的像素级 PSNR/SSIM (iqa/iqa_psnr.c, iqa/iqa_ssim.c, 链入本
 * bench, 见 Makefile): 与 bin/iqa 同一实现。iqa 对恢复 jpg/原图 jpg 做
 * 灰度 (JCS_GRAYSCALE) 解码后逐像素计算 —— JPEG 灰度解码输出即 Y 平面
 * 样本, 故直接传入还原像素 / 原图解码像素的 Y 平面, 口径一致 */
extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int w, int h);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int w, int h);

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];   /* -i 原图数据集根目录 */
static char g_cmp_dir[BENCH_PATH_MAX];    /* cmp 数据集根目录 (iqa 输出说明用) */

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
 *  恢复时延 (-r) 与内联 iqa (-q/-Q/-b/-t)
 *
 *  时延: 钩子入口时刻 - 单图恢复起始时刻 (g_img_t0) = "得到重编码前
 *        内存还原像素" 为止 (cmp 读取 + 指纹查询 + kept 整帧解码 +
 *        non-kept 源区域解码回填); 采样是钩子第一件事, 钩子自身开销
 *        (原图解码 / |Δ| 统计 / iqa) 不计入。
 *  base: 仅作 base 的未压缩图 (压缩端保留原 JPEG) 统一按 "恢复 = 解码
 *        出像素" 实测: 从压缩输出目录中的保留原图 JPEG 解码出像素并计时
 *        (不再按 0ms 计), 计入 [含 base] 与 [仅 base] 归因段。
 * ============================================================ */
static double g_img_t0 = 0.0;              /* main 每图恢复前设置 (采样基准) */
static int    g_lat_on = 0;                /* -r 给出时启用时延采样 */
static double *g_lat   = NULL;             /* cmp 时延样本 (ms) */
static size_t g_lat_ns = 0;
static double *g_lat_base = NULL;          /* 保留原图 JPEG 解码样本 */
static size_t g_lat_base_ns = 0;
static int    g_base_fail = 0;             /* 保留原图解码失败数 */
static long   g_base_imgs    = 0;          /* -b 仅作 base 的未压缩图张数 (校验用) */
static const char *g_lat_sum_path = NULL;  /* -r 时延 summary 路径 */

/* 链深度直方图 (时延 summary 的 chain_depth_* 段, 与 bench_restore_pxdedup
 * 同款: [0]=未知 (cmp 解析失败), [d+1]=引用 d 个文件) */
#define PXD_REF_MAX_SLOTS 513
static size_t g_depth_hist[PXD_REF_MAX_SLOTS];

/* ---- 内联 iqa ---- */
#define IQA_NMETHODS 2                            /* [0]=psnr [1]=ssim */
static int    g_iqa_on[IQA_NMETHODS]      = {0, 0};
static double *g_iqa_scores[IQA_NMETHODS] = {NULL, NULL};  /* 每图分值 */
static size_t g_iqa_ns[IQA_NMETHODS]      = {0, 0};
static long   g_total_imgs = 0;              /* -t 数据集总图片数 */
static char   g_iqa_tpl[BENCH_PATH_MAX * 2] = "";  /* -Q 输出路径模板 */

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
 *  仅作 base 的未压缩图发现 (压缩端保留原 JPEG 于输出目录)
 *
 *  统一 "恢复 = 解码出像素": 这些图没有 cmp, 恢复动作 = 从保留的原
 *  JPEG 解码出像素。pxdedup -c 的输出目录只含 .cmp、保留原图 jpg 与
 *  指纹索引, 因此目录下全部 jpg 即 base; 逐张实测读文件 + JPEG 解码。
 * ============================================================ */
typedef struct {
    char *abs;
    char *rel;
} pxd_base_t;

static pxd_base_t *g_bases     = NULL;
static size_t      g_nbases    = 0;
static size_t      g_bases_cap = 0;

static int base_ent_push(const char *abs, const char *rel)
{
    if (g_nbases == g_bases_cap) {
        size_t ncap = g_bases_cap ? g_bases_cap * 2 : 1024;
        pxd_base_t *ne = realloc(g_bases, ncap * sizeof(*ne));
        if (!ne) return -1;
        g_bases = ne;
        g_bases_cap = ncap;
    }
    char *a = strdup(abs);
    char *r = strdup(rel);
    if (!a || !r) { free(a); free(r); return -1; }
    g_bases[g_nbases].abs = a;
    g_bases[g_nbases].rel = r;
    g_nbases++;
    return 0;
}

static void bases_free(void)
{
    for (size_t i = 0; i < g_nbases; i++) {
        free(g_bases[i].abs);
        free(g_bases[i].rel);
    }
    free(g_bases);
    g_bases = NULL;
    g_nbases = 0;
    g_bases_cap = 0;
}

static int base_ent_cmp_rel(const void *a, const void *b)
{
    return strcmp(((const pxd_base_t *)a)->rel,
                  ((const pxd_base_t *)b)->rel);
}

static void scan_base_tree(const char *dir, const char *rel_prefix)
{
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "[bench] opendir 失败: %s\n", dir);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char full[BENCH_PATH_MAX * 2];
        char rel[BENCH_PATH_MAX];
        int nf = snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        int nr = snprintf(rel, sizeof(rel), "%s%s%s", rel_prefix,
                          rel_prefix[0] ? "/" : "", e->d_name);
        if (nf < 0 || (size_t)nf >= sizeof(full) ||
            nr < 0 || (size_t)nr >= sizeof(rel)) {
            fprintf(stderr, "[bench] 路径过长, 跳过: %s/%s\n", dir, e->d_name);
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            scan_base_tree(full, rel);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            continue;
        if (!bench_is_ext(e->d_name, ".jpg") &&
            !bench_is_ext(e->d_name, ".jpeg"))
            continue;
        if (base_ent_push(full, rel) != 0)
            fprintf(stderr, "[bench] 保留原图条目分配失败: %s\n", full);
    }
    closedir(d);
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

    /* 时延采样 (钩子第一件事): 此刻 = 得到重编码前内存还原像素的时刻,
     * 减去 main 在 restore_run_single 前记录的起始时刻即为单图恢复时延;
     * 之后的原图解码 / |Δ| 统计 / iqa 均不计入 */
    if (g_lat_on) {
        if (g_lat_ns < g_cmp_total)
            g_lat[g_lat_ns] = bench_now_ms() - g_img_t0;
        g_lat_ns++;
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

    /* ---- 内联 iqa (-q): 重编码前还原像素 Y 平面 vs 原图解码 Y 平面 ----
     * iqa 工具对恢复 jpg / 原图 jpg 做灰度解码后逐像素计算, 灰度解码
     * 输出即 Y 平面样本; 此处在还原像素上直接计算 (实现与工具同码),
     * 免去重编码/落盘/再解码 —— 重压缩的二次像素损失不进入 iqa 口径。
     * 原图缺失/解码失败/维度不匹配已在前方返回, 不产生 iqa 样本 */
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m] || g_iqa_ns[m] >= g_cmp_total) continue;
        g_iqa_scores[m][g_iqa_ns[m]] =
            (m == 0) ? iqa_psnr(orig->data, img->data, orig->width, orig->height)
                     : iqa_ssim(orig->data, img->data, orig->width, orig->height);
        g_iqa_ns[m]++;
    }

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

/* ============================================================
 *  恢复时延 summary (-r): 统一口径 "从该文件得到像素所需时间"
 *    [含 base]   全体 = cmp 到像素 + 保留原图 JPEG 解码到像素 (全部实测);
 *    [不含 base] 仅 cmp (nonbase_ 前缀);
 *    [仅 base]   仅保留原图 JPEG 解码 (base_ 前缀, 归因段)。
 * ============================================================ */
static void depth_hist_add(int depth)
{
    if (depth < 0) { g_depth_hist[0]++; return; }
    size_t slot = (size_t)depth + 1;
    if (slot >= PXD_REF_MAX_SLOTS) slot = PXD_REF_MAX_SLOTS - 1;
    g_depth_hist[slot]++;
}

static void depth_hist_save(FILE *f)
{
    fprintf(f, "chain_depth_unknown=%zu\n", g_depth_hist[0]);
    for (int d = 0; d < PXD_REF_MAX_SLOTS - 1; d++)
        if (g_depth_hist[d + 1])
            fprintf(f, "chain_depth_%d=%zu\n", d, g_depth_hist[d + 1]);
}

static int save_latency_summary(const char *path, double wall_s, int fail)
{
    if (g_lat_ns == 0 && g_lat_base_ns == 0) {
        fprintf(stderr, "[bench] 时延统计失败 (无成功恢复样本)\n");
        return -1;
    }

    /* [含 base] = cmp + 保留原图, 拼接到临时数组 */
    const size_t n_all = g_lat_ns + g_lat_base_ns;
    double *all = malloc(n_all * sizeof(double));
    if (!all) {
        fprintf(stderr, "[bench] 时延统计失败 (内存分配)\n");
        return -1;
    }
    if (g_lat_ns > 0)
        memcpy(all, g_lat, g_lat_ns * sizeof(double));
    if (g_lat_base_ns > 0)
        memcpy(all + g_lat_ns, g_lat_base, g_lat_base_ns * sizeof(double));

    bench_box_t box_with, box_without, box_base;
    int have_with    = bench_box_compute(all, n_all, &box_with) == 0;
    int have_without = g_lat_ns > 0 &&
                       bench_box_compute(g_lat, g_lat_ns, &box_without) == 0;
    int have_base    = g_lat_base_ns > 0 &&
                       bench_box_compute(g_lat_base, g_lat_base_ns, &box_base) == 0;
    if (!have_with) {
        fprintf(stderr, "[bench] 时延统计失败\n");
        free(all);
        return -1;
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] 时延 summary 打开失败: %s\n", path);
        bench_box_free(&box_with);
        if (have_without) bench_box_free(&box_without);
        if (have_base)    bench_box_free(&box_base);
        free(all);
        return -1;
    }
    fprintf(f, "# bench_abs_delta_pxdedup 恢复时延箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\";\n");
    fprintf(f, "#   cmp: 止于得到重编码前内存还原像素 (无重编码与落盘);\n");
    fprintf(f, "#   保留原图 (仅作 base 的未压缩图): 从原 JPEG 解码出像素并实测\n");
    fprintf(f, "#   (不再按 0ms); wall_s/总耗时含统计与 iqa 开销\n");
    fprintf(f, "# [含 base] 全体 = cmp + 保留原图, 全部实测;\n");
    fprintf(f, "#   chain_depth/total_*/throughput 为全部实测样本汇总\n");
    bench_box_save_block(f, &box_with, "", fail + g_base_fail, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", n_all);
    fprintf(f, "fallback_images=%zu\n", g_lat_base_ns);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)n_all / wall_s : 0.0);
    fprintf(f, "# [不含 base] 仅被压缩 cmp 的单图恢复时延 "
               "(键名加 nonbase_ 前缀)\n");
    if (have_without)
        bench_box_save_block(f, &box_without, "nonbase_", fail, wall_s);
    fprintf(f, "# [仅 base] 仅保留原图的 JPEG 解码到像素 "
               "(键名加 base_ 前缀; 归因段)\n");
    if (have_base)
        bench_box_save_block(f, &box_base, "base_", g_base_fail, wall_s);
    fclose(f);

    bench_box_print_tag("含 base", &box_with, 0, fail + g_base_fail, wall_s);
    if (have_without)
        bench_box_print_tag("不含 base", &box_without, 0, fail, wall_s);
    if (have_base)
        bench_box_print_tag("仅 base (保留原图 JPEG 解码到像素)", &box_base,
                            0, g_base_fail, wall_s);
    bench_box_free(&box_with);
    if (have_without) bench_box_free(&box_without);
    if (have_base)    bench_box_free(&box_base);
    free(all);
    return 0;
}

/* ============================================================
 *  内联 iqa 输出 (-q): 文件格式与 iqa.sh 汇总一致
 *  阈值/分段/完美值与 iqa 工具及 iqa.sh 完全一致:
 *    psnr: 失真 < 20 dB; 较差 < 30, 中等 [30,40), 达标 >= 40; 完美 100 (封顶)
 *    ssim: 失真 < 0.8;   较差 < 0.9, 中等 [0.9,0.95), 达标 >= 0.95; 完美 1
 *  两节箱线图: 口径一仅被压缩 (非base) 图; 口径二并入 base 图无损常量
 *  (base = 总图片数 - 恢复图片数, 同 iqa.sh -b 反推; 未给 -t 按 0 张计)
 * ============================================================ */
typedef struct {
    const char *name;
    double      distort_thr;       /* 失真阈值 (低于即失真, 不入箱线图) */
    const char *distort_disp;      /* 阈值显示文本 (与 iqa.sh 输出一致) */
    double      mid_thr, good_thr; /* 质量分段界 */
    double      perfect;           /* 完全一致分值 (= 含 base 口径无损常量) */
    const char *perfect_disp;      /* 完美值显示 (注: 行用) */
    const char *unit;
} iqa_meta_t;
static const iqa_meta_t IQA_META[IQA_NMETHODS] = {
    { "psnr", 20.0, "20 dB", 30.0, 40.0, 100.0, "100 dB", " dB" },
    { "ssim",  0.8, "0.8",   0.9,  0.95,  1.0, "1",      ""    },
};

/* 线性插值分位数 (升序数组; 与 numpy type-7 / iqa.sh awk 一致) */
static double iqa_arr_pct(const double *v, size_t n, double q)
{
    if (n == 0) return 0.0;
    if (n == 1) return v[0];
    double pos = (double)(n - 1) * q;
    size_t i = (size_t)pos;
    if (i + 1 >= n) return v[n - 1];
    double frac = pos - (double)i;
    return v[i] + frac * (v[i + 1] - v[i]);
}

/* 非失真统计一段 (v 升序; nb>0 时并入 nb 个无损常量 bv 后统计) */
static void iqa_stats_block(FILE *f, const double *v, size_t n,
                            long nb, double bv, const char *unit,
                            const char *label)
{
    size_t nt = n + (nb > 0 ? (size_t)nb : 0);
    fprintf(f, "%s\n", label);
    if (nt == 0) {
        fprintf(f, "  无非失真样本, 无法计算箱线图统计\n");
        return;
    }
    double *m = NULL;
    if (nb > 0) {
        m = malloc(nt * sizeof(double));
        if (!m) {
            fprintf(f, "    (内存分配失败, 略)\n");
            return;
        }
        memcpy(m, v, n * sizeof(double));
        for (long i = 0; i < nb; i++) m[n + (size_t)i] = bv;
        qsort(m, nt, sizeof(double), bench_dbl_cmp);
        v = m;
    }
    double sum = 0.0;
    for (size_t i = 0; i < nt; i++) sum += v[i];
    fprintf(f, "    最大值    : %.4f%s\n", v[nt - 1], unit);
    fprintf(f, "    最小值    : %.4f%s\n", v[0], unit);
    fprintf(f, "    1%%分位    : %.4f%s\n", iqa_arr_pct(v, nt, 0.01), unit);
    fprintf(f, "    10%%分位   : %.4f%s\n", iqa_arr_pct(v, nt, 0.10), unit);
    fprintf(f, "    25%%分位   : %.4f%s\n", iqa_arr_pct(v, nt, 0.25), unit);
    fprintf(f, "    中位值    : %.4f%s\n", iqa_arr_pct(v, nt, 0.50), unit);
    fprintf(f, "    75%%分位   : %.4f%s\n", iqa_arr_pct(v, nt, 0.75), unit);
    fprintf(f, "    90%%分位   : %.4f%s\n", iqa_arr_pct(v, nt, 0.90), unit);
    fprintf(f, "    99%%分位   : %.4f%s\n", iqa_arr_pct(v, nt, 0.99), unit);
    fprintf(f, "    平均值    : %.4f%s\n", sum / (double)nt, unit);
    free(m);
}

static int save_iqa_file(const char *path, int mi, double wall_s)
{
    const iqa_meta_t *md = &IQA_META[mi];
    const size_t ns = g_iqa_ns[mi];
    if (ns == 0) {
        fprintf(stderr, "[bench] iqa (%s): 无成功比较样本, 不输出 %s\n",
                md->name, path);
        return -1;
    }

    /* base 图数 (含 base 口径): 总图片数 - 恢复图片数 (同 iqa.sh -b 反推) */
    long base_n = 0;
    if (g_total_imgs > 0) {
        long b = g_total_imgs - (long)g_restore_ok;
        base_n = b > 0 ? b : 0;
    }

    /* 升序副本 (psnr > 100 dB 封顶为 100, 与 iqa.sh 一致); 失真样本恒为
     * 前缀段 (封顶只影响 >100 的值, 不落入失真区间), 失真值明细直接取之 */
    double *sorted = malloc(ns * sizeof(double));
    if (!sorted) {
        fprintf(stderr, "[bench] iqa (%s): 内存分配失败\n", md->name);
        return -1;
    }
    for (size_t i = 0; i < ns; i++) {
        double s = g_iqa_scores[mi][i];
        sorted[i] = (mi == 0 && s > 100.0) ? 100.0 : s;
    }
    qsort(sorted, ns, sizeof(double), bench_dbl_cmp);
    size_t k = 0;                       /* 失真样本数 (sorted 前缀段) */
    while (k < ns && sorted[k] < md->distort_thr) k++;
    const size_t nd = ns - k;           /* 非失真样本数 (口径一) */

    /* 汇总计数 (原值口径, 与 iqa 工具一致): 均值/质量分段/完全一致 */
    double sum_all = 0.0, sum_np = 0.0;
    size_t np_cnt = 0, bad = 0, mid_cnt = 0, good_cnt = 0, perfect_cnt = 0;
    for (size_t i = 0; i < ns; i++) {
        double s = g_iqa_scores[mi][i];
        sum_all += s;
        if (s < md->mid_thr)            bad++;
        else if (s < md->good_thr)      mid_cnt++;
        else                            good_cnt++;
        if (s >= md->perfect - 1e-9 && s <= md->perfect + 1e-9) perfect_cnt++;
        else { sum_np += s; np_cnt++; }
    }

    /* 输出父目录不存在则创建 (调用方通常已建, 此处兜底) */
    {
        char dir[BENCH_PATH_MAX * 2];
        snprintf(dir, sizeof(dir), "%s", path);
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] iqa (%s) 输出打开失败: %s\n", md->name, path);
        free(sorted);
        return -1;
    }

    fprintf(f, "\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  IQA 评估 (重编码前还原像素直评, 不落盘恢复图)\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  方法:        %s\n", md->name);
    fprintf(f, "  input 目录:  %s (cmp 数据集; 恢复像素直接评估)\n", g_cmp_dir);
    fprintf(f, "  original 目录: %s\n", g_orig_dir);
    fprintf(f, "  文件数量:    %zu\n", g_restore_ok);
    if (g_total_imgs > 0) {
        fprintf(f, "  base 图数:   %ld (仅作 base 的未压缩图, 按无损计入含 base 口径;\n",
                base_n);
        fprintf(f, "               来源: -t %ld (总图片数) - %zu (恢复图片数) = %ld)\n",
                g_total_imgs, g_restore_ok, base_n);
    } else {
        fprintf(f, "  base 图数:   未指定总图片数 (-t), 按 base 0 张计 (两节箱线图数据相同)\n");
    }
    fprintf(f, "============================================================\n");
    fprintf(f, "\n\n");
    fprintf(f, "  均值 (全部 %zu 文件): %.4f%s\n", ns, sum_all / (double)ns, md->unit);
    if (np_cnt > 0)
        fprintf(f, "  均值 (排除 %zu 张完全一致, %zu 文件): %.4f%s\n",
                perfect_cnt, np_cnt, sum_np / (double)np_cnt, md->unit);
    else
        fprintf(f, "  排除完全一致后无差异样本\n");
    fprintf(f, "  质量分段:\n");
    fprintf(f, "    较差 (%s < %.2f)          : %zu 张\n", md->name, md->mid_thr, bad);
    fprintf(f, "    中等 (%.2f ≤ %s < %.2f) : %zu 张\n",
            md->mid_thr, md->name, md->good_thr, mid_cnt);
    fprintf(f, "    达标 (%s ≥ %.2f)         : %zu 张\n", md->name, md->good_thr, good_cnt);
    fprintf(f, "  完全一致 (等于 %.2f): %zu 张\n", md->perfect, perfect_cnt);

    /* ---- 口径一: 仅被压缩 (非base) 图 ---- */
    fprintf(f, "\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  箱线图数据 (失真区域按固定阈值划分, 非离群点算法)\n");
    fprintf(f, "============================================================\n");
    if (mi == 0)
        fprintf(f, "  注: psnr > 100 dB 的样本按 100 dB 计入统计\n");
    fprintf(f, "  失真值 (%s < %s) : %zu 张\n", md->name, md->distort_disp, k);
    if (k > 0) {
        fprintf(f, "  失真值明细 (共 %zu 张, 升序, 供作图标记):\n", k);
        for (size_t i = 0; i < k; i++)
            fprintf(f, "    %.4f\n", sorted[i]);
    } else {
        fprintf(f, "  失真值明细: 无\n");
    }
    if (nd > 0) {
        fprintf(f, "  非失真样本: %zu 张\n", nd);
        iqa_stats_block(f, sorted + k, nd, 0, 0.0, md->unit, "  非失真统计:");
    } else {
        fprintf(f, "  无非失真样本, 无法计算箱线图统计\n");
    }

    /* ---- 口径二: 另计 base 图 (base 完全无损, 按无损常量计入) ---- */
    fprintf(f, "\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  箱线图数据 (含 base 口径: base 图按无损计入)\n");
    fprintf(f, "============================================================\n");
    if (base_n > 0) {
        if (mi == 0)
            fprintf(f, "  注: psnr > 100 dB 的样本按 100 dB 计入统计 (base 图无损, 不受影响)\n");
        fprintf(f, "  注: base 图 %ld 张按无损计入: %s = %s\n",
                base_n, md->name, md->perfect_disp);
    } else {
        fprintf(f, "  注: base 图 0 张, 本节统计与上一节相同\n");
    }
    if (g_total_imgs > 0)
        fprintf(f, "  base 图数来源: -t %ld (总图片数) - %zu (恢复图片数) = %ld\n",
                g_total_imgs, g_restore_ok, base_n);
    else
        fprintf(f, "  base 图数来源: 未指定总图片数 (-t), 按 base 0 张计\n");
    fprintf(f, "  失真值 (%s < %s) : %zu 张 (与上一节相同, base 无损不计失真)\n",
            md->name, md->distort_disp, k);
    if (nd + (size_t)base_n > 0) {
        fprintf(f, "  非失真样本: %zu 张 (非base %zu 张 + base %ld 张)\n",
                nd + (size_t)base_n, nd, base_n);
        iqa_stats_block(f, sorted + k, nd, base_n, md->perfect, md->unit,
                        "  含 base 统计:");
    } else {
        fprintf(f, "  无非失真样本, 无法计算箱线图统计\n");
    }

    /* ---- 总运行时间 (iqa.sh 尾段格式) ---- */
    fprintf(f, "\n");
    if (wall_s < 60.0)
        fprintf(f, "  总运行时间  : %.2f 秒\n", wall_s);
    else
        fprintf(f, "  总运行时间  : %d 分 %.1f 秒\n",
                (int)(wall_s / 60.0), fmod(wall_s, 60.0));
    fprintf(f, "\n");

    free(sorted);
    fclose(f);
    return 0;
}

static void usage(void)
{
    printf("用法: bin/bench_abs_delta_pxdedup -d <cmp数据集根目录|单个.cmp> "
           "-i <原图数据集目录>\n"
           "          [-s <summary>] [-c <逐图csv>] [-g <直方图csv>] [-w <预热遍数>]\n"
           "          [-r <时延summary>] [-b <base图数>]\n"
           "          [-q <iqa方法>[,...]] [-Q <iqa输出路径模板>] [-t <总图片数>]\n"
           "  逐 cmp 冷恢复 (指纹索引常驻, 跳过重编码与落盘), 在重编码前内存\n"
           "  还原像素上统计与原图的 |Δ| 分布 (像素级直方图 + 按图箱线图);\n"
           "  -r 输出恢复时延 (统一 \"从该文件得到像素所需时间\": 含 base /\n"
           "  不含 base / 仅 base 三段; 保留原图从 JPEG 解码出像素并实测),\n"
           "  -q 在还原像素 Y 平面与原图解码 Y 平面上直接计算 iqa\n"
           "  (仅 psnr|ssim, 不落盘恢复图)\n");
    exit(0);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *orig = NULL;
    const char *sum = NULL, *csv = NULL, *hist = NULL;
    const char *iqa_raw = NULL, *iqa_tpl = NULL;
    int warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) hist = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) g_lat_sum_path = argv[++i];
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) g_base_imgs = atol(argv[++i]);
        else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) g_total_imgs = atol(argv[++i]);
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) iqa_raw = argv[++i];
        else if (strcmp(argv[i], "-Q") == 0 && i + 1 < argc) iqa_tpl = argv[++i];
        else usage();
    }
    if (!input || !orig || warm < 0 || g_base_imgs < 0 || g_total_imgs < 0) usage();

    /* 解析 -q iqa 方法 (仅 psnr|ssim) */
    if (iqa_raw) {
        char buf[BENCH_PATH_MAX];
        snprintf(buf, sizeof(buf), "%s", iqa_raw);
        for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
            int known = 0;
            for (int m = 0; m < IQA_NMETHODS; m++) {
                if (strcasecmp(tok, IQA_META[m].name) == 0) {
                    g_iqa_on[m] = 1;
                    known = 1;
                    break;
                }
            }
            if (!known) {
                fprintf(stderr, "[bench] 不支持的 iqa 方法 '%s' (仅 psnr|ssim: "
                                "alex/vgg/squeeze 需落盘恢复图 + torch, 与像素级"
                                "直评流程不兼容)\n", tok);
                return 1;
            }
        }
    }
    if (g_iqa_on[0] || g_iqa_on[1]) {
        if (!iqa_tpl || !strstr(iqa_tpl, "%s")) {
            fprintf(stderr, "[bench] 指定 -q 时必须给 -Q <输出路径模板> "
                            "(含 %%s, 以方法名代入)\n");
            return 1;
        }
        snprintf(g_iqa_tpl, sizeof(g_iqa_tpl), "%s", iqa_tpl);
    }
    g_lat_on = (g_lat_sum_path != NULL);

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
    snprintf(g_cmp_dir, sizeof(g_cmp_dir), "%s", input_root);

    /* ---- 仅作 base 的未压缩图: 压缩输出目录中的保留原图 jpg ----
     * 统一 "恢复 = 解码出像素": 逐张实测读文件 + JPEG 解码像素。 */
    scan_base_tree(input_root, "");
    if (g_nbases > 1)
        qsort(g_bases, g_nbases, sizeof(*g_bases), base_ent_cmp_rel);
    if (g_base_imgs > 0 && (long)g_nbases != g_base_imgs) {
        fprintf(stderr, "[bench] 警告: -b %ld 与实际保留原图 %zu 张不一致, "
                        "按实际清单统计\n", g_base_imgs, g_nbases);
    }

    /* ---- 指纹索引: 整个 bench 生命周期常驻 (恢复与引用数统计共用) ---- */
    fp_index_init();
    if (fp_index_deserialize(input_root) != 0)
        fprintf(stderr, "[bench] 指纹索引加载失败 (%s/fp_index_*.dat): "
                        "引用数统计将为未知, 含 non-kept 块的图恢复会失败\n",
                input_root);

    /* ---- 链深度 (引用文件数) 回溯: 静态读 cmp + 索引, 与统计无关 ---- */
    for (size_t i = 0; i < bench_nents; i++) {
        bench_ents[i].depth = restore_count_refs(bench_ents[i].rel, input_root);
        depth_hist_add(bench_ents[i].depth);
    }

    printf("[bench] 方法: PXDedup (像素块指纹去重), 块指纹量化系数 "
           "PXDEDUP_QUANT_DIV=%d\n", PXDEDUP_QUANT_DIV);
    printf("[bench] cmp 数据集: %s (%zu 个), 原图数据集: %s\n",
           input, g_cmp_total, g_orig_dir);
    printf("[bench] 口径: 重编码前内存还原像素 (跳过重编码与落盘) vs 原图 |Δ|\n");
    if (g_lat_on)
        printf("[bench] 恢复时延: 每张图实测 \"从该文件得到像素所需时间\" "
               "(cmp 止于还原像素; 保留原图 %zu 张从 JPEG 解码出像素并计时)\n",
               g_nbases);
    if (g_iqa_on[0] || g_iqa_on[1])
        printf("[bench] 内联 iqa (%s%s%s): 重编码前还原像素 Y 平面 vs 原图解码 "
               "Y 平面, 不落盘恢复图\n",
               g_iqa_on[0] ? "psnr" : "",
               (g_iqa_on[0] && g_iqa_on[1]) ? "+" : "",
               g_iqa_on[1] ? "ssim" : "");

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

    /* ---- 时延样本缓冲 (cmp 与保留原图分开存放) 与 iqa 每图分值缓冲 ---- */
    if (g_lat_on) {
        g_lat = malloc((g_cmp_total > 0 ? g_cmp_total : 1) * sizeof(double));
        g_lat_base = malloc((g_nbases > 0 ? g_nbases : 1) * sizeof(double));
        if (!g_lat || !g_lat_base) {
            fprintf(stderr, "[bench] 时延样本缓冲分配失败\n");
            return 1;
        }
    }
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m]) continue;
        g_iqa_scores[m] = malloc(g_cmp_total * sizeof(double));
        if (!g_iqa_scores[m]) {
            fprintf(stderr, "[bench] iqa (%s) 分值缓冲分配失败\n",
                    IQA_META[m].name);
            return 1;
        }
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
        /* 时延采样基准: 钩子入口时刻 - 本时刻 = "得到像素"为止的时延 */
        g_img_t0    = bench_now_ms();
        /* 单图入口: output_dir 仅在编码落盘时使用, 本 bench 已关闭 */
        int ret = restore_run_single(bench_ents[i].rel, input_root, ".");
        if (ret != 0) {
            g_restore_fail++;
            fprintf(stderr, "[bench] 恢复失败: %s\n", bench_ents[i].abs);
        } else {
            g_restore_ok++;
        }
    }

    /* ---- 保留原图 (仅作 base) 恢复 = JPEG 解码出像素, 逐张实测 ----
     * 与 cmp 同一口径: "从该文件得到像素所需时间"。
     * 少数原图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样
     * 不一致等), 计入 g_base_fail 并从统计中排除, 不判为流水线失败
     * (见文末 rc 计算); 只有一张保留原图都解不出来时才判失败。 */
    if (g_lat_on && g_nbases > 0) {
        for (size_t i = 0; i < g_nbases; i++) {
            double a0 = bench_now_ms();
            image_t *img = NULL;
            int rc = jpeg_decode_file_to_pixels(g_bases[i].abs, &img);
            double ms = bench_now_ms() - a0;
            int ok = (rc == 0 && img != NULL);
            if (img) image_destroy(img);
            if (!ok) {
                g_base_fail++;
                fprintf(stderr, "[bench] 保留原图 JPEG 解码失败, 跳过: %s\n",
                        g_bases[i].abs);
                continue;
            }
            g_lat_base[g_lat_base_ns++] = ms;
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

    /* ---- 恢复时延 summary (-r): 样本 = 钩子入口采样 (得到像素为止) ---- */
    int rc = 0;
    if (g_lat_on) {
        if (save_latency_summary(g_lat_sum_path, wall_s,
                                 (int)g_restore_fail) == 0)
            printf("[bench] 恢复时延统计 (得到像素为止, 含 base / 不含 base /"
                   " 仅 base 三段): %s\n", g_lat_sum_path);
        else
            rc = 1;
    }

    /* ---- 内联 iqa 输出 (-q): 逐方法一份, 路径模板 %s = 方法名 ---- */
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m]) continue;
        char path[BENCH_PATH_MAX * 2];
        snprintf(path, sizeof(path), g_iqa_tpl, IQA_META[m].name);
        if (save_iqa_file(path, m, wall_s) == 0)
            printf("[bench] iqa (%s): %zu 图, 输出 %s\n",
                   IQA_META[m].name, g_iqa_ns[m], path);
        else
            rc = 1;
    }

    /* ---- 汇总输出 ---- */
    abs_pix_stats_t sy, sall;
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

    /* 保留原图解码失败 = 数据侧不可解码 (4 分量 CMYK/YCCK 等本项目解码器
     * 明确拒绝的变体), 与压缩端跳过口径一致: 不计为流水线失败 (summary
     * 的 fail 字段仍如实记录); 只有全部失败 (疑似 -i 目录错误) 才报错。 */
    if (g_base_fail > 0) {
        fprintf(stderr, "\n[bench] 注意: %d 张保留原图无法解码, 已从统计中跳过"
                        " (与压缩端跳过口径一致, 不计为流水线失败)\n", g_base_fail);
        if (g_lat_base_ns == 0) {
            fprintf(stderr, "[bench] 错误: 保留原图全部解码失败, 请检查 -i 目录: %s\n",
                    g_orig_dir);
            rc = 1;
        }
    }

    free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
    free(g_s_mean_all); free(g_s_max_all);
    free(g_lat); free(g_lat_base);
    bases_free();
    for (int m = 0; m < IQA_NMETHODS; m++) free(g_iqa_scores[m]);
    /* 恢复/解码失败或统计失败时以非 0 退出 (实验脚本 set -e 感知) */
    return (rc != 0 || g_restore_fail > 0) ? 1 : 0;
}
