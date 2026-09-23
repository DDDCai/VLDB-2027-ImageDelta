/**
 * bench_abs_delta_jpegls.c - JPEG-LS 恢复像素绝对差量分布统计
 *
 * 语义: 逐 .jls 冷解码 (三平面 JPEG-LS 解码, 与 method_jpegls_restore
 *       同款解析), 在 "原 JPEG head 重编码之前" 的解码还原像素上与原图
 *       比较 |Δ| —— 重编码 (用原 JPEG head 重压缩) 会造成像素二次损失,
 *       统计绝不能在重编码后的图上做。
 *
 *   -o 恢复输出目录 (可选): 指定后在 |Δ| 统计之外将恢复 jpg 落盘,
 *       与统计共用同一次解码 (实验脚本在需要 iqa 时传入, 免去再跑一遍
 *       恢复 bench)。JPLS 产物用头部保存的原 JPEG head (量化表 + 采样
 *       因子) 与 jpeg_q 重编码, 与 method_jpegls_restore 端到端产物一致
 *       (重编码的像素二次损失只影响落盘 jpg, |Δ| 统计始终取重编码之前
 *       的解码像素); 回退文件内容即原 JPEG 字节, 原样透传为 .jpg。
 *   -r 恢复时延 summary (可选, 须配 -o): 逐图计时样本 = (读取 + 解析 +
 *       三平面解码) 与 (重编码 + 落盘) 两段之和 —— 与 bench_restore_
 *       recompress 口径一致 (其计时含压缩文件读取), 原图解码与 |Δ|
 *       比较不在计时内, 保证时延与纯恢复 bench 可比; summary 格式与
 *       bench_restore_recompress 相同 (bench_box_save)。
 *
 * 口径:
 *   - JPLS 文件 (magic 匹配): Y/Cb/Cr 三平面分别 JPEG-LS 解码, 与原图
 *     raw YCbCr 解码像素 (jpeg_decode_to_pixels, 与压缩端像素管道同源)
 *     逐像素比较 |Δ|; 恢复像素误差由 JPEG-LS 标准保证 |Δ| <= NEAR
 *     (编码输入像素域), 本 bench 实测其在 [0,NEAR] 上的分布形状。
 *   - 回退文件 (压缩端未减小/灰度/解码失败, 内容为原 JPEG 字节, magic
 *     不匹配): 恢复与原图逐位一致 (同一解码器同一输入), 按全零差量纳入
 *     分布, 保证覆盖全部 .jls 产物, 不因回退产生选择偏差 (回退张数单独
 *     计数 fallback_count)。
 *   - 原图相对路径: rel ("sub/x.jls") → <orig>/sub/x + 后缀回退
 *     (.jpg/.jpeg 大小写各尝试, 与其他 bench_abs_delta 一致)。
 *
 * 统计 (全部指标按所有样本计算, 不做离群点检测与剔除):
 *   [像素级] 全部成功比较图聚合, |Δ| ∈ [0,255] 整数, 256-bin 精确直方图,
 *            分位数由直方图直接求得 (0 基秩查直方图 + 线性插值, 与
 *            numpy.percentile/R type-7 一致, 无需存储逐像素样本):
 *              Y 平面   = 主口径;
 *              全平面   = Y+Cb+Cr (色度同样经 JPEG-LS 近无损编码, 与
 *                         compass pixel 模式的色度恒零差不同, 作对照口径)。
 *            每口径含: min/P1/P10/Q1/中位/Q3/P90/P99/P99.9/max/均值/IQR/
 *            零差占比/非零差占比/非零差均值。
 *   [按图级] 每图 mean|Δ|_y / max|Δ|_y / P99|Δ|_y 为样本, 跨图箱线图
 *            统计 (bench_common 同款线性插值分位数)。
 *
 * 输出:
 *   -s summary: key=value 统计 (计数 / near / 回退数 / Y / 全平面 / 按图)
 *   -c csv:     逐图明细 "rel,depth,pixels,mean_y,max_y,p99_y,
 *               nonzero_ratio_y,mean_all,max_all" (depth 恒 0 ——
 *               JPEG-LS 逐图独立重压缩, 无引用链)
 *   -g csv:     直方图 "abs_diff,count_y,count_all" (0..255 全行, 供画
 *               分布图; 两口径聚合全部成功比较图)
 *
 * 用法:
 *   bin/bench_abs_delta_jpegls -d <jls数据集目录|单个.jls> \
 *       -i <原图数据集目录> [-o <恢复jpg输出目录> [-r <时延summary>]] \
 *       [-s <summary>] [-c <逐图csv>] [-g <直方图csv>] [-w <预热遍数>]
 *
 *   -w 预热: 把 jls 目录与原图目录全部文件读入 page cache (统计吞吐
 *            口径含原图解码, 两边都预热才剔得净冷盘噪声; 默认 0 不预热)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>
#include <charls/charls.h>
#include "recompress.h"
#include "../include/omp_threads.h"
#include "bench_common.h"

#define JPEGLS_MAGIC       0x534C504A  /* "JPLS" LE (与 method_jpegls*.c 一致) */
#define JPEGLS_HEADER_SIZE 29

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];        /* -i 原图数据集根目录 */
static char g_restore_dir[BENCH_PATH_MAX * 2]; /* -o 恢复 jpg 输出目录 (空 = 不落盘) */

/* ---- 计数 ---- */
static size_t g_cmp_total    = 0;  /* 收集到的 jls 数 */
static size_t g_restore_ok   = 0;  /* 解码成功 */
static size_t g_restore_fail = 0;  /* 读取/解析/解码失败 */
static size_t g_compare_ok   = 0;  /* 完成逐像素比较 */
static size_t g_compare_fail = 0;  /* 原图缺失/解码失败/维度不匹配 */
static size_t g_fallback     = 0;  /* 回退文件 (按全零差量纳入) */
static size_t g_write_fail   = 0;  /* 恢复 jpg 落盘失败 (仅 -o 模式) */

/* ---- NEAR 值集合 (JPLS 头部 byte5, 8bit 合法域 [0,127]) ---- */
static int g_near_seen[128];

/* ---- 聚合直方图 (值域 [0,255], 像素级精确统计的依据) ---- */
static uint64_t g_hist_y[256];    /* Y 平面 */
static uint64_t g_hist_all[256];  /* Y+Cb+Cr 全平面 */
static uint64_t g_img_hist_y[256];/* 每图 Y 直方图 (逐图重置, 求 P99 用) */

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

/* 逐图明细 CSV (main 打开, 逐图追加) */
static FILE *g_csvf = NULL;

/* ---- 恢复时延样本 (-o 落盘模式登记, 仅 JPLS 被压缩图的实测值, 口径
 *      见文件头 -r 说明; 回退文件不实测, 按 0ms 样本计入 [含 base]) ---- */
static double *g_restore_ms  = NULL;   /* 逐图样本 (main 按 jls 总数分配) */
static size_t  g_ns_r        = 0;      /* 已登记样本数 */
static double  g_restore_sum = 0.0;    /* 样本总和 (ms, 供 throughput) */

static void add_restore_sample(double ms)
{
    if (!g_restore_ms || g_ns_r >= g_cmp_total)
        return;
    g_restore_ms[g_ns_r++] = ms;
    g_restore_sum += ms;
}

/* ============================================================
 *  文件整体读入 (失败返回 -1, 缓冲由调用方 free)
 * ============================================================ */
static int read_whole_file(const char *path, uint8_t **buf_out, size_t *len_out)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long fsize = ftell(fp);
    if (fsize <= 0) { fclose(fp); return -1; }
    rewind(fp);
    uint8_t *buf = malloc((size_t)fsize);
    if (!buf) { fclose(fp); return -1; }
    if (fread(buf, 1, (size_t)fsize, fp) != (size_t)fsize) {
        free(buf);
        fclose(fp);
        return -1;
    }
    fclose(fp);
    *buf_out = buf;
    *len_out = (size_t)fsize;
    return 0;
}

/* ============================================================
 *  文件整体写出 (含父目录创建)
 * ============================================================ */
static int write_whole_file(const char *path, const uint8_t *buf, size_t len)
{
    char dir[BENCH_PATH_MAX * 2];
    snprintf(dir, sizeof(dir), "%s", path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        if (ensure_dir_exists(dir) != 0)
            return -1;
    }
    FILE *fp = fopen(path, "wb");
    if (!fp) return -1;
    size_t written = fwrite(buf, 1, len, fp);
    fclose(fp);
    return written == len ? 0 : -1;
}

/* ============================================================
 *  恢复 jpg 输出路径: rel ("sub/x.jls") → <out>/sub/x.jpg
 *  (保留子目录结构, 与压缩端/原图 rel 一一对应)
 * ============================================================ */
static int restore_out_path(const char *rel, char *out, size_t cap)
{
    const char *dot = strrchr(rel, '.');
    size_t blen = (dot && bench_is_ext(rel, ".jls"))
                  ? (size_t)(dot - rel) : strlen(rel);
    if (blen == 0) return -1;
    int n = snprintf(out, cap, "%s/%.*s.jpg", g_restore_dir, (int)blen, rel);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

/* ============================================================
 *  单平面 JPEG-LS 解码, 校验尺寸/位深/分量数
 *  (与 method_jpegls_restore.c 同款 CharLS 纯 C API 调用)
 * ============================================================ */
static int jpegls_decode_plane(const uint8_t *stream, size_t len,
                               int expect_w, int expect_h,
                               uint8_t **out)
{
    charls_jpegls_decoder *dec = charls_jpegls_decoder_create();
    if (!dec)
        return -1;

    charls_jpegls_errc err = charls_jpegls_decoder_set_source_buffer(dec, stream, len);
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_read_header(dec);

    charls_frame_info fi = {0};
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_get_frame_info(dec, &fi);

    size_t dst_size = 0;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_get_destination_size(dec, 0, &dst_size);

    uint8_t *buf = NULL;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS) {
        buf = malloc(dst_size);
        if (!buf)
            err = CHARLS_JPEGLS_ERRC_NOT_ENOUGH_MEMORY;
    }

    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_decode_to_buffer(dec, buf, dst_size, 0);

    charls_jpegls_decoder_destroy(dec);

    if (err != CHARLS_JPEGLS_ERRC_SUCCESS) {
        free(buf);
        return -1;
    }

    if ((int)fi.width != expect_w || (int)fi.height != expect_h ||
        fi.bits_per_sample != 8 || fi.component_count != 1) {
        fprintf(stderr, "[bench] 平面帧信息不匹配 (%ux%u, %d comp, %d bps)\n",
                fi.width, fi.height, fi.component_count, fi.bits_per_sample);
        free(buf);
        return -1;
    }

    *out = buf;
    return 0;
}

/* ============================================================
 *  原图路径解析
 *  rel ("sub/x.jls") → <orig>/sub/x + 后缀回退 (.jpg/.jpeg 大小写
 *  各尝试, 与其他 bench_abs_delta 一致; 压缩输出保留数据集相对
 *  子目录结构, rel 一一对应)
 * ============================================================ */
static int resolve_orig_path(const char *rel, char *out, size_t cap)
{
    char stem[BENCH_PATH_MAX];
    const char *dot = strrchr(rel, '.');
    size_t slen = (dot && bench_is_ext(rel, ".jls"))
                  ? (size_t)(dot - rel) : strlen(rel);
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
 *  逐像素比较 + 累计 (维度已由调用方校验一致)
 *  planes: 解码还原三平面 (布局 = Y(n_y)+Cb(n_c)+Cr(n_c), 与原图
 *          解码 image_t->data 完全一致); NULL = 全零差量路径
 *          (回退文件, 恢复与原图逐位一致)。
 * ============================================================ */
static void compare_and_accumulate(const char *rel, const image_t *orig,
                                   const uint8_t *planes)
{
    const size_t n_y   = (size_t)orig->width * (size_t)orig->height;
    const size_t n_c   = (size_t)orig->chroma_width * (size_t)orig->chroma_height;
    const size_t n_all = n_y + 2 * n_c;

    memset(g_img_hist_y, 0, sizeof(g_img_hist_y));

    uint64_t sum_y = 0, sum_all = 0, zero_y = 0, zero_all = 0;
    int max_y = 0, max_all = 0;

    if (!planes) {
        /* 全零差量: 直方图与累计量按 |Δ|=0 填充 */
        g_hist_y[0]     += n_y;
        g_hist_all[0]   += n_all;
        g_img_hist_y[0] += n_y;
        zero_y   = n_y;
        zero_all = n_all;
    } else {
        /* Y 平面: 全口径 (Y / 全平面 / 每图) 一次遍历同时累计 */
        const uint8_t *ry = planes;
        for (size_t i = 0; i < n_y; i++) {
            unsigned d = ry[i] > orig->data[i] ? (unsigned)(ry[i] - orig->data[i])
                                               : (unsigned)(orig->data[i] - ry[i]);
            g_hist_y[d]++;
            g_hist_all[d]++;
            g_img_hist_y[d]++;
            sum_y += d;
            sum_all += d;
            if (d == 0) { zero_y++; zero_all++; }
            if ((int)d > max_y) max_y = (int)d;
        }

        /* 色度平面 (Cb+Cr 连续存储; 色度同样经 JPEG-LS 近无损编码,
         * 照实统计作对照口径) */
        if (n_c > 0) {
            const uint8_t *rc = planes + n_y;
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
    }

    /* 按图样本 (数组按 jls 总数预分配, 每图至多一次, 不会越界) */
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
            /* depth 恒 0: JPEG-LS 逐图独立重压缩, 无引用链 */
            fprintf(g_csvf, "%s,%d,%zu,%.6f,%d,%.6f,%.8f,%.6f,%d\n",
                    rel, 0, n_y, mean_y, max_y, p99_y,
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
}

/* ============================================================
 *  单个 .jls 处理: 读取 → 分派 (回退 / JPLS) → 与原图比较
 *  (-o 模式下重编码落盘并登记恢复时延样本: 样本 = (读取+解析+解码)
 *  与 (重编码+落盘) 两段之和, 原图解码与 |Δ| 比较不计时, 口径与
 *  bench_restore_recompress 一致)
 *  返回 0 成功 (完成比较或全零记录), -1 失败 (解码/解析错误)
 * ============================================================ */
static int process_one(const bench_ent_t *e)
{
    const char *rel = e->rel;

    double t0 = g_restore_dir[0] ? bench_now_ms() : 0.0;   /* 计时段 1 起 */

    uint8_t *data = NULL;
    size_t   size = 0;
    if (read_whole_file(e->abs, &data, &size) != 0) {
        fprintf(stderr, "[bench] 无法读取: %s\n", e->abs);
        return -1;
    }
    if (size < JPEGLS_HEADER_SIZE) {
        fprintf(stderr, "[bench] 文件过小, 非 .jls 产物: %s\n", e->abs);
        free(data);
        return -1;
    }

    uint32_t magic;
    memcpy(&magic, data, 4);

    if (magic != JPEGLS_MAGIC) {
        /* ---- 回退文件: 内容为原 JPEG 字节 (压缩端未减小/灰度/解码失败),
         *     恢复与原图逐位一致 → 按全零差量纳入分布。恢复即原文件本身,
         *     不落盘透传 (纯拷贝无意义, 徒增实验时间; restore 目录只含
         *     被压缩图, 供 iqa 以 总图片数-恢复图片数 区分 base); 恢复
         *     时延不计实测, 按 0ms 样本计入 [含 base] 口径 (同
         *     bench_restore_pxdedup 的 base: 保留原 JPEG, 时延实为 0) ---- */
        g_fallback++;

        /* 原图解码 (计时外) + 全零差量记录 */
        char orig_path[BENCH_PATH_MAX * 2];
        image_t *orig = NULL;
        if (resolve_orig_path(rel, orig_path, sizeof(orig_path)) != 0) {
            g_compare_fail++;
            fprintf(stderr, "[bench] 原图缺失, 跳过比较: %s\n", rel);
        } else {
            uint8_t *orig_raw = NULL;
            size_t   orig_len = 0;
            if (read_whole_file(orig_path, &orig_raw, &orig_len) != 0 ||
                jpeg_decode_to_pixels(orig_raw, orig_len, &orig) != 0 || !orig) {
                g_compare_fail++;
                fprintf(stderr, "[bench] 原图解码失败, 跳过比较: %s\n", orig_path);
            } else {
                compare_and_accumulate(rel, orig, NULL);
            }
            free(orig_raw);
        }

        if (orig) image_destroy(orig);
        free(data);
        return 0;
    }

    /* ---- JPLS 文件: 解析头部 → 三平面分别解码 ---- */
    uint8_t  jpeg_q  = data[4];
    uint8_t  near    = data[5];
    uint8_t  ncomp   = data[6];
    uint16_t w, h, cw, ch, head_len;
    uint32_t len_y, len_cb, len_cr;
    memcpy(&w,  data +  7, 2);
    memcpy(&h,  data +  9, 2);
    memcpy(&cw, data + 11, 2);
    memcpy(&ch, data + 13, 2);
    memcpy(&len_y,  data + 15, 4);
    memcpy(&len_cb, data + 19, 4);
    memcpy(&len_cr, data + 23, 4);
    memcpy(&head_len, data + 27, 2);

    if (w == 0 || h == 0 || ncomp != 3 ||
        (size_t)JPEGLS_HEADER_SIZE + head_len + (size_t)len_y + len_cb + len_cr > size) {
        fprintf(stderr, "[bench] .jls 头部无效: %s\n", e->abs);
        free(data);
        return -1;
    }
    g_near_seen[near <= 127 ? near : 127] = 1;

    const uint8_t *enc_y  = data + JPEGLS_HEADER_SIZE + head_len;
    const uint8_t *enc_cb = enc_y + len_y;
    const uint8_t *enc_cr = enc_cb + len_cb;

    uint8_t *y_plane = NULL, *cb_plane = NULL, *cr_plane = NULL;
    int fail = jpegls_decode_plane(enc_y, len_y, w, h, &y_plane) != 0 ||
               jpegls_decode_plane(enc_cb, len_cb, cw, ch, &cb_plane) != 0 ||
               jpegls_decode_plane(enc_cr, len_cr, cw, ch, &cr_plane) != 0;
    if (fail) {
        fprintf(stderr, "[bench] 平面解码失败: %s\n", e->abs);
        free(y_plane); free(cb_plane); free(cr_plane);
        free(data);
        return -1;
    }

    /* ---- 拼装连续三平面 (与 image_t->data 布局一致), 计时段 1 止 ---- */
    size_t n_y = (size_t)w * h;
    size_t n_c = (size_t)cw * ch;
    uint8_t *planes = malloc(n_y + 2 * n_c);
    if (!planes) {
        fprintf(stderr, "[bench] 平面缓冲分配失败: %s\n", e->abs);
        free(y_plane); free(cb_plane); free(cr_plane);
        free(data);
        return -1;
    }
    memcpy(planes, y_plane, n_y);
    memcpy(planes + n_y, cb_plane, n_c);
    memcpy(planes + n_y + n_c, cr_plane, n_c);
    free(y_plane); free(cb_plane); free(cr_plane);
    double t_dec = g_restore_dir[0] ? bench_now_ms() : 0.0;   /* 段 1 止 */

    /* ---- 原图解码 (计时外) + 维度校验 + |Δ| 比较 ---- */
    char orig_path[BENCH_PATH_MAX * 2];
    image_t *orig = NULL;
    int orig_ok = 0;
    if (resolve_orig_path(rel, orig_path, sizeof(orig_path)) != 0) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 原图缺失, 跳过比较: %s\n", rel);
    } else {
        uint8_t *orig_raw = NULL;
        size_t   orig_len = 0;
        if (read_whole_file(orig_path, &orig_raw, &orig_len) != 0 ||
            jpeg_decode_to_pixels(orig_raw, orig_len, &orig) != 0 || !orig) {
            g_compare_fail++;
            fprintf(stderr, "[bench] 原图解码失败, 跳过比较: %s\n", orig_path);
        } else if (orig->width != (int)w || orig->height != (int)h ||
                   orig->chroma_width != (int)cw ||
                   orig->chroma_height != (int)ch) {
            /* 维度校验: 同一张图的解码/还原必然一致, 不一致 = 产物与
             * 原图错配 → 跳过比较, 也不产出恢复 jpg (口径同 compare_fail) */
            g_compare_fail++;
            fprintf(stderr, "[bench] 像素维度不匹配 (还原 %ux%u/%ux%u vs 原图 "
                            "%dx%d/%dx%d), 跳过比较与落盘: %s\n",
                    w, h, cw, ch,
                    orig->width, orig->height,
                    orig->chroma_width, orig->chroma_height, rel);
            image_destroy(orig);
            free(orig_raw);
            free(planes);
            free(data);
            return 0;
        } else {
            orig_ok = 1;
        }
        free(orig_raw);
    }
    if (orig_ok)
        compare_and_accumulate(rel, orig, planes);
    if (orig) image_destroy(orig);

    /* -o 落盘 (计时段 2): 用头部保存的原 JPEG head (量化表 + 采样因子)
     * 与 jpeg_q 重编码, 与 method_jpegls_restore 端到端产物一致 (重编码
     * 的像素二次损失只影响落盘 jpg 供 iqa, |Δ| 统计始终取重编码之前的
     * 解码像素) */
    double t_wr = g_restore_dir[0] ? bench_now_ms() : 0.0;    /* 段 2 起 */
    if (g_restore_dir[0]) {
        char out_path[BENCH_PATH_MAX * 2];
        uint8_t *jpg_out = NULL;
        size_t   jpg_len = 0;
        if (restore_out_path(rel, out_path, sizeof(out_path)) != 0 ||
            jpeg_encode_pixels_with_quality(planes, planes + n_y, planes + n_y + n_c,
                                            w, h, cw, ch,
                                            data + JPEGLS_HEADER_SIZE, head_len,
                                            (int)jpeg_q, 0,
                                            &jpg_out, &jpg_len) != 0 ||
            !jpg_out || jpg_len == 0 ||
            write_whole_file(out_path, jpg_out, jpg_len) != 0) {
            g_write_fail++;
            fprintf(stderr, "[bench] 恢复 jpg 落盘失败: %s\n", rel);
        }
        free(jpg_out);   /* jpeg_mem_dest 分配的缓冲 (libjpeg malloc 语义) */
    }
    if (g_restore_dir[0])
        add_restore_sample((t_dec - t0) + (bench_now_ms() - t_wr));

    free(planes);
    free(data);
    return 0;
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

/* 产物中出现的 NEAR 值 (升序逗号分隔; 正常实验单值) */
static void near_values_str(char *out, size_t cap)
{
    size_t off = 0;
    for (int v = 0; v < 128; v++) {
        if (!g_near_seen[v]) continue;
        int n = snprintf(out + off, cap - off, "%s%d", off ? "," : "", v);
        if (n < 0 || (size_t)n >= cap - off) break;
        off += (size_t)n;
    }
    if (off == 0)
        snprintf(out, cap, "-");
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
    char near_str[512];
    near_values_str(near_str, sizeof(near_str));
    fprintf(f, "# bench_abs_delta_jpegls 恢复像素绝对差量分布统计\n");
    fprintf(f, "# 口径: JPEG-LS 三平面解码还原像素 (原 JPEG head 重编码之前)\n");
    fprintf(f, "#       vs 原图 raw YCbCr 解码像素, |Δ|∈[0,255] 整数\n");
    fprintf(f, "#       覆盖全部 .jls 产物: 回退文件 (保留原 JPEG 字节) 恢复与\n");
    fprintf(f, "#       原图逐位一致, 按全零差量纳入分布 (张数见 fallback_count)\n");
    fprintf(f, "#       JPLS 产物恢复像素误差由 JPEG-LS 标准保证 |Δ| <= NEAR,\n");
    fprintf(f, "#       本统计实测其在 [0,NEAR] 上的分布形状\n");
    fprintf(f, "#       Y 平面 = 主口径; 全平面 = Y+Cb+Cr (色度同样经 JPEG-LS\n");
    fprintf(f, "#       近无损编码, 与 compass pixel 模式色度恒零差不同)\n");
    fprintf(f, "#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n");
    fprintf(f, "#       全部指标按所有样本计算, 不剔除离群点\n");
    fprintf(f, "method=JPEG-LS (三平面独立编码, CharLS)\n");
    fprintf(f, "near=%s\n", near_str);
    fprintf(f, "cmp_total=%zu\n", g_cmp_total);
    fprintf(f, "restored_ok=%zu\n", g_restore_ok);
    fprintf(f, "restore_fail=%zu\n", g_restore_fail);
    fprintf(f, "fallback_count=%zu\n", g_fallback);
    fprintf(f, "compare_ok=%zu\n", g_compare_ok);
    fprintf(f, "compare_fail=%zu\n", g_compare_fail);
    if (g_restore_dir[0]) {
        fprintf(f, "# 恢复 jpg 落盘 (同一次解码重编码, 供 iqa, 仅被压缩图;\n");
        fprintf(f, "# |Δ| 统计取重编码之前解码像素, 不受落盘影响; 回退文件\n");
        fprintf(f, "# 不落盘 —— 内容即原 JPEG 字节, 恢复 = 直接使用原文件)\n");
        fprintf(f, "restore_dir=%s\n", g_restore_dir);
        fprintf(f, "write_fail=%zu\n", g_write_fail);
    }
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

/* 恢复时延 summary: 含 base / 不含 base 两段 key=value (格式与
 * bench_restore_pxdedup 一致)。首段 [含 base] 键名与旧版单口径一致,
 * 尾段 [不含 base] 键名加 nonbase_ 前缀; total_* 与 throughput 为实测
 * 汇总 (仅 JPLS 被压缩图), 两段相同, 只写一次。
 * 键名中的 total_* 系列与 throughput_* 为实测汇总 (不含回退 0ms) */
static int restore_summary_save(const char *path,
                                const bench_box_t *b_with,     /* 可 NULL */
                                const bench_box_t *b_without,  /* 可 NULL */
                                int fail, size_t ok_imgs, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_abs_delta_jpegls 恢复时延统计 (单位: ms, 全部按所有样本计算)\n");
    if (b_with) {
        fprintf(f, "# [含 base] 时延分位含回退文件 (保留原 JPEG 字节, 恢复 = 直接\n");
        fprintf(f, "# 使用原文件, 各计 0ms 样本, 张数见 fallback_count)\n");
        bench_box_save_block(f, b_with, "", fail, wall_s);
        fprintf(f, "fallback_count=%zu\n", g_fallback);
    }
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ok_imgs / wall_s : 0.0);
    if (b_without) {
        fprintf(f, "# [不含 base] 仅 JPLS 被压缩图的单图恢复时延 (键名加 nonbase_ 前缀)\n");
        bench_box_save_block(f, b_without, "nonbase_", fail, wall_s);
    }
    fclose(f);
    return 0;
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
    printf("用法: bin/bench_abs_delta_jpegls -d <jls目录|单个.jls> -i <原图数据集目录>\n"
           "          [-o <恢复jpg输出目录> [-r <时延summary>]] [-s <summary>]\n"
           "          [-c <逐图csv>] [-g <直方图csv>] [-w <预热遍数>]\n"
           "  逐 .jls 三平面 JPEG-LS 解码, 在重编码之前解码还原像素上统计与\n"
           "  原图的 |Δ| 分布 (像素级直方图 + 按图箱线图); 回退文件按全零差量\n"
           "  纳入分布; -o 指定时用同一次解码额外落盘恢复 jpg (重编码产物,\n"
           "  与端到端恢复一致, 供 iqa; 仅被压缩图, 回退文件不落盘) 并按\n"
           "  bench_restore_recompress 口径计时, -r 输出含 base / 不含 base\n"
           "  两段恢复时延 summary (格式同 bench_restore_pxdedup)\n");
    exit(0);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *orig = NULL;
    const char *restore_out = NULL, *restore_sum = NULL;
    const char *sum = NULL, *csv = NULL, *hist = NULL;
    int warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) restore_out = argv[++i];
        else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) restore_sum = argv[++i];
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
    if (restore_out &&
        (snprintf(g_restore_dir, sizeof(g_restore_dir), "%s", restore_out) >=
             (int)sizeof(g_restore_dir) ||
         ensure_dir_exists(g_restore_dir) != 0)) {
        fprintf(stderr, "[bench] 恢复输出目录不可用: %s\n", restore_out);
        return 1;
    }
    if (restore_sum && !g_restore_dir[0]) {
        fprintf(stderr, "[bench] -r 需要 -o (恢复时延在落盘模式下计时)\n");
        return 1;
    }

    /* ---- 收集 jls (bench_common: mtime 新→旧, rel 保留子目录结构) ---- */
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ".jls") != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ".jls");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    bench_sort_ents();
    g_cmp_total = bench_nents;
    if (g_cmp_total == 0) {
        fprintf(stderr, "[bench] 未找到 .jls: %s\n", input);
        return 1;
    }

    printf("[bench] 方法: JPEG-LS (Y/Cb/Cr 三平面独立编码, CharLS)\n");
    printf("[bench] jls 数据集: %s (%zu 个), 原图数据集: %s\n",
           input, g_cmp_total, g_orig_dir);
    printf("[bench] 口径: 三平面解码还原像素 (重编码之前) vs 原图 |Δ|;\n"
           "[bench]       回退文件 (保留原 JPEG 字节) 按全零差量纳入分布\n");
    if (g_restore_dir[0])
        printf("[bench] 恢复 jpg 落盘: %s (同一次解码重编码, 供 iqa, 仅被压缩图;\n"
               "[bench]       回退文件不落盘, |Δ| 统计不受落盘影响)\n", g_restore_dir);

    if (warm > 0) {
        for (int w = 0; w < warm; w++) {
            bench_warm_tree(input);
            bench_warm_tree(g_orig_dir);
        }
        printf("[bench] 预热完成 (%d 遍, jls + 原图)\n", warm);
    }

    /* ---- 按图样本缓冲 (每 jls 至多一个样本) ---- */
    g_s_mean_y   = malloc(g_cmp_total * sizeof(double));
    g_s_max_y    = malloc(g_cmp_total * sizeof(double));
    g_s_p99_y    = malloc(g_cmp_total * sizeof(double));
    g_s_mean_all = malloc(g_cmp_total * sizeof(double));
    g_s_max_all  = malloc(g_cmp_total * sizeof(double));
    if (!g_s_mean_y || !g_s_max_y || !g_s_p99_y || !g_s_mean_all || !g_s_max_all) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        return 1;
    }
    if (g_restore_dir[0]) {
        g_restore_ms = malloc(g_cmp_total * sizeof(double));
        if (!g_restore_ms) {
            fprintf(stderr, "[bench] 时延样本缓冲分配失败\n");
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
    g_csvf = csvf;   /* 逐图写出用 (全局, 见文件头部声明) */

    double t0 = bench_now_ms();
    for (size_t i = 0; i < bench_nents; i++) {
        if (process_one(&bench_ents[i]) != 0) {
            g_restore_fail++;
        } else {
            g_restore_ok++;
        }
    }
    double wall_s = (bench_now_ms() - t0) / 1e3;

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

    char near_str[512];
    near_values_str(near_str, sizeof(near_str));
    printf("[bench] 解码: ok %zu / fail %zu (回退 %zu); 比较: ok %zu / fail %zu; "
           "落盘失败 %zu; 总耗时 %.1fs\n",
           g_restore_ok, g_restore_fail, g_fallback,
           g_compare_ok, g_compare_fail, g_write_fail, wall_s);

    /* ---- 汇总输出 ---- */
    abs_pix_stats_t sy, sall;
    int rc = 0;
    if (abs_pix_stats_from_hist(g_hist_y, g_n_y, g_zero_y, g_sum_y, &sy) == 0) {
        printf("[bench] NEAR (产物头部): %s\n", near_str);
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

    /* ---- 恢复时延 (-o 落盘模式): 含 base / 不含 base 两段口径 (格式与
     * bench_restore_pxdedup 一致) —— [含 base] 样本 = JPLS 实测 + 回退
     * 文件 0ms (保留原 JPEG 字节, 恢复 = 直接使用原文件, 时延实为 0);
     * [不含 base] 仅 JPLS 实测。total_* 与 throughput 为实测汇总 (仅被
     * 压缩图) ---- */
    if (g_restore_ms) {
        int fail = (int)(g_restore_fail + g_write_fail);
        bench_box_t box_with, box_without;
        int have_without = (g_ns_r > 0) &&
                           bench_box_compute(g_restore_ms, g_ns_r, &box_without) == 0;
        int have_with = 0;
        double *with = NULL;
        if (g_ns_r + g_fallback > 0)
            with = malloc((g_ns_r + g_fallback) * sizeof(double));
        if (with) {
            if (g_ns_r > 0)
                memcpy(with, g_restore_ms, g_ns_r * sizeof(double));
            for (size_t i = 0; i < g_fallback; i++)
                with[g_ns_r + i] = 0.0;
            have_with = bench_box_compute(with, g_ns_r + g_fallback, &box_with) == 0;
        }
        if (have_with)
            bench_box_print_tag("含 base", &box_with, g_fallback, fail,
                                g_restore_sum / 1e3);
        if (have_without)
            bench_box_print_tag("不含 base", &box_without, 0, fail,
                                g_restore_sum / 1e3);
        if (restore_sum && (have_with || have_without)) {
            if (restore_summary_save(restore_sum,
                                     have_with ? &box_with : NULL,
                                     have_without ? &box_without : NULL,
                                     fail, g_ns_r,
                                     g_restore_sum / 1e3) == 0)
                printf("[bench] 恢复时延统计: %s (含 base / 不含 base 两段)\n",
                       restore_sum);
            else
                rc = 1;
        }
        if (have_with)    bench_box_free(&box_with);
        if (have_without) bench_box_free(&box_without);
        free(with);
    }

    if (sum) {
        if (save_summary(sum, wall_s) == 0)
            printf("[bench] 统计汇总: %s\n", sum);
        else
            rc = 1;
    }

    free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
    free(g_s_mean_all); free(g_s_max_all);
    /* 解码失败 / 落盘失败 / 无有效统计样本时以非 0 退出 (实验脚本 set -e 感知) */
    return (rc != 0 || g_restore_fail > 0 || g_write_fail > 0) ? 1 : 0;
}
