/**
 * bench_abs_delta_jpeg.c - JPEG 重压缩 (jpeg-re) 恢复时延 + 恢复像素绝对差量分布
 *
 * 语义: recompress naive (DCT 域重新量化) 的输出目录本身就是最终 jpg
 *       (成功重压缩的图 + 压缩端回退、原样保留的 jpg), 恢复 = 把这些 jpg
 *       解码出像素。本 bench 逐张输出 jpg 用 libjpeg 解码为 raw YCbCr
 *       像素: 同一次解码内完成 (1) 恢复时延采样, (2) 与原图同口径解码
 *       像素的逐像素 |Δ| 统计 —— 与 abs_delta/compass.sh、abs_delta/jls.sh
 *       的单遍 bench 模式一致 (时延 -r/-C, 分布 -s/-c/-g 一次产出)。
 *
 * 口径:
 *   - 恢复时延: 样本 = "读文件 + libjpeg 解码到全部像素" 的耗时
 *     (CLOCK_MONOTONIC 包裹, 与 bench_restore_jpeg 同款), 每图 -n 次全部
 *     进入统计; 原图解码 / |Δ| 比较在计时之后, 不计入时延; 不重编码/不落盘。
 *   - |Δ|: 恢复 jpg 与原图 jpg 都按 "raw_data_out + JCS_YCbCr +
 *     do_fancy_upsampling=FALSE" 解码 (与压缩端像素管道 / iqa ground
 *     truth 同源), 色度不上采样; 逐 Y 平面与全平面 (Y+Cb+Cr) 比较。
 *   - 输出目录内全部 jpg 都是恢复目标, 全部纳入分布与时延: 压缩端回退
 *     保留的原图与原始文件逐字节一致, |Δ| 恒 0, 按全零差量计入 (张数
 *     fallback_count; 逐图 csv 的 is_fallback 列可用于排除后重算)。
 *   - 原图相对路径: rel ("sub/x.jpg") → <orig>/sub/x + 后缀回退
 *     (.jpg/.jpeg 大小写各尝试, 与 bench_abs_delta / iqa.sh 一致)。
 *   - 4 分量 (CMYK/YCCK)、Cb/Cr 采样不一致等本项目解码器不支持的
 *     变体与维度不匹配的条目: 记 compare_fail / decode_fail 跳过,
 *     不计为流水线失败 (与 bench_restore_jpeg 口径一致)。
 *
 * 统计 (全部指标按所有样本计算, 不做离群点检测与剔除):
 *   [时延] 每图解码样本 (ms) 箱线图 (bench_common 同款线性插值分位数)。
 *   [像素级] 全部成功比较图聚合, |Δ| ∈ [0,255] 整数, 256-bin 精确直方图,
 *            分位数由直方图直接求得 (0 基秩查直方图 + 线性插值, 与
 *            numpy.percentile/R type-7 一致, 无需存储逐像素样本):
 *              Y 平面   = 主口径;
 *              全平面   = Y+Cb+Cr (色度同样经重压缩变化, 作对照口径)
 *            每口径含: min/P1/P10/Q1/中位/Q3/P90/P99/P99.9/max/均值/IQR/
 *            零差占比/非零差占比/非零差均值。
 *   [按图级] 每图 mean|Δ|_y / max|Δ|_y / P99|Δ|_y 为样本, 跨图箱线图
 *            统计。
 *
 * 输出:
 *   -r summary: 恢复时延箱线图统计 (key=value, 与 bench_restore_jpeg 同格式)
 *   -C csv:     时延逐样本明细 "jpg,rep,ms"
 *   -s summary: |Δ| 分布统计 (计数 / Y / 全平面 / 按图三组)
 *   -c csv:     逐图明细 "rel,depth,pixels,mean_abs_y,max_abs_y,p99_abs_y,
 *               nonzero_ratio_y,mean_abs_all,max_abs_all,is_fallback"
 *               (depth 恒 0: JPEG 重压缩逐图独立, 无引用链)
 *   -g csv:     直方图 "abs_diff,count_y,count_all" (0..255 全行, 供画
 *               分布图; 两口径聚合全部成功比较图)
 *
 * 用法:
 *   bin/bench_abs_delta_jpeg -d <jpg目录|单个.jpg> -i <原图数据集目录> \
 *       [-r <时延summary>] [-C <时延csv>] [-s <|Δ|summary>] \
 *       [-c <逐图csv>] [-g <直方图csv>] [-n <每图重复次数>] [-w <预热遍数>]
 *
 *   -w 预热: 把输出目录与原图目录全部文件读入 page cache (默认 0 不预热)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>

#include <jpeglib.h>

#include "bench_common.h"

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];   /* -i 原图数据集根目录 */

/* ---- 计数 ---- */
static size_t g_img_total    = 0;  /* 收集到的输出 jpg 数 */
static size_t g_decode_ok    = 0;  /* 输出 jpg 解码成功 (至少一次) */
static size_t g_decode_fail  = 0;  /* 输出 jpg 读取/解码失败 (整图跳过) */
static size_t g_compare_ok   = 0;  /* 完成逐像素比较 */
static size_t g_compare_fail = 0;  /* 原图缺失/解码失败/维度不匹配 */
static size_t g_fallback     = 0;  /* 逐字节一致 (压缩端回退保留原图) */
static int    g_lat_fail     = 0;  /* 时延采样失败的解码次数 */

/* ---- 聚合直方图 (值域 [0,255], 像素级精确统计的依据) ---- */
static uint64_t g_hist_y[256];     /* Y 平面 */
static uint64_t g_hist_all[256];   /* Y+Cb+Cr 全平面 */
static uint64_t g_img_hist_y[256]; /* 每图 Y 直方图 (逐图重置, 求 P99 用) */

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

static FILE *g_csvf    = NULL;   /* |Δ| 逐图明细 */
static FILE *g_latcsvf = NULL;   /* 时延逐样本明细 "jpg,rep,ms" */

/* ============================================================
 *  解码后的图像 (packed 平面, 非 padded)
 *  灰度: ncomp=1, cb/cr=NULL, 全平面 = Y
 * ============================================================ */
typedef struct {
    int      ncomp;
    int      w, h;
    int      cw, ch;
    uint8_t *y;
    uint8_t *cb;
    uint8_t *cr;
} dec_img_t;

static void dec_img_free(dec_img_t *im)
{
    if (!im) return;
    free(im->y);
    free(im->cb);
    free(im->cr);
    memset(im, 0, sizeof(*im));
}

/* 读整个文件到内存; 成功返回缓冲区 (调用方 free), 失败返回 NULL */
static uint8_t *read_all(const char *path, size_t *out_len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long fsize = ftell(fp);
    if (fsize <= 0) { fclose(fp); return NULL; }
    rewind(fp);

    uint8_t *data = malloc((size_t)fsize);
    if (!data) { fclose(fp); return NULL; }
    size_t nread = fread(data, 1, (size_t)fsize, fp);
    fclose(fp);
    if (nread != (size_t)fsize) { free(data); return NULL; }

    *out_len = (size_t)fsize;
    return data;
}

/* ============================================================
 *  JPEG → raw YCbCr 像素 (raw_data_out, 色度不上采样)
 *
 *  与 src/common/image_utils.c: jpeg_decode_to_pixels 同口径
 *  (iqa / 压缩端像素管道的 ground truth 解码), 仅把三平面收成
 *  packed 缓冲区供逐像素比较。返回 0 成功, -1 失败/不支持。
 * ============================================================ */
static int decode_jpeg_mem(const uint8_t *data, size_t len, dec_img_t *im)
{
    memset(im, 0, sizeof(*im));

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)len);

    int ret = -1;
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK)
        goto out_destroy;

    /* 仅支持 1=灰度 / 3=YCbCr; 2 分量无对应 raw 平面语义,
     * 4 分量 (CMYK/YCCK) 在 raw_data_out 下会按 num_components
     * 索引行指针数组, 只提供 3 路会越界 → 一律拒绝 */
    if (cinfo.num_components != 1 && cinfo.num_components != 3)
        goto out_destroy;

    /* Cb/Cr 采样必须一致 (缓冲与输出平面均按 comp_info[1] 几何分配) */
    if (cinfo.num_components == 3 &&
        (cinfo.comp_info[1].h_samp_factor != cinfo.comp_info[2].h_samp_factor ||
         cinfo.comp_info[1].v_samp_factor != cinfo.comp_info[2].v_samp_factor))
        goto out_destroy;

    const int ncomp = cinfo.num_components;
    cinfo.out_color_space     = (ncomp >= 3) ? JCS_YCbCr : JCS_GRAYSCALE;
    cinfo.raw_data_out        = TRUE;
    cinfo.do_fancy_upsampling = FALSE;

    if (!jpeg_start_decompress(&cinfo))
        goto out_destroy;

    const int w  = (int)cinfo.output_width;
    const int h  = (int)cinfo.output_height;
    const int cw = (ncomp >= 3) ? (int)cinfo.comp_info[1].downsampled_width  : 0;
    const int ch = (ncomp >= 3) ? (int)cinfo.comp_info[1].downsampled_height : 0;
    if (w <= 0 || h <= 0 || (ncomp >= 3 && (cw <= 0 || ch <= 0)))
        goto out_destroy;

    im->y = malloc((size_t)w * (size_t)h);
    if (ncomp >= 3) {
        im->cb = malloc((size_t)cw * (size_t)ch);
        im->cr = malloc((size_t)cw * (size_t)ch);
    }
    if (!im->y || (ncomp >= 3 && (!im->cb || !im->cr)))
        goto out_destroy;

    {
        const int lines  = cinfo.max_v_samp_factor * DCTSIZE;
        const int y_stride = cinfo.comp_info[0].width_in_blocks * DCTSIZE;
        const int c_stride = (ncomp >= 3)
                             ? cinfo.comp_info[1].width_in_blocks * DCTSIZE : 0;
        const int c_valid  = (ncomp >= 3)
                             ? cinfo.comp_info[1].v_samp_factor * DCTSIZE : 0;

        uint8_t  *y_buf  = malloc((size_t)y_stride * (size_t)lines);
        uint8_t  *cb_buf = (ncomp >= 3)
                           ? malloc((size_t)c_stride * (size_t)lines) : NULL;
        uint8_t  *cr_buf = (ncomp >= 3)
                           ? malloc((size_t)c_stride * (size_t)lines) : NULL;
        JSAMPROW *y_rows = malloc(sizeof(JSAMPROW) * (size_t)lines);
        JSAMPROW *cb_rows = (ncomp >= 3)
                            ? malloc(sizeof(JSAMPROW) * (size_t)lines) : NULL;
        JSAMPROW *cr_rows = (ncomp >= 3)
                            ? malloc(sizeof(JSAMPROW) * (size_t)lines) : NULL;

        int ok = y_buf && y_rows &&
                 (ncomp < 3 || (cb_buf && cr_buf && cb_rows && cr_rows));
        if (ok) {
            JSAMPARRAY planes[3] = { y_rows, cb_rows, cr_rows };
            int y_row = 0, c_row = 0;

            while (cinfo.output_scanline < cinfo.output_height) {
                for (int i = 0; i < lines; i++) {
                    y_rows[i] = y_buf + (size_t)i * (size_t)y_stride;
                    if (ncomp >= 3) {
                        cb_rows[i] = cb_buf + (size_t)i * (size_t)c_stride;
                        cr_rows[i] = cr_buf + (size_t)i * (size_t)c_stride;
                    }
                }
                if (jpeg_read_raw_data(&cinfo, planes, lines) == 0) { ok = 0; break; }

                int y_lines = lines;
                if (y_row + y_lines > h) y_lines = h - y_row;
                for (int i = 0; i < y_lines; i++)
                    memcpy(im->y + (size_t)(y_row + i) * (size_t)w,
                           y_rows[i], (size_t)w);

                if (ncomp >= 3) {
                    int c_lines = c_valid;
                    if (c_row + c_lines > ch) c_lines = ch - c_row;
                    for (int i = 0; i < c_lines; i++) {
                        memcpy(im->cb + (size_t)(c_row + i) * (size_t)cw,
                               cb_rows[i], (size_t)cw);
                        memcpy(im->cr + (size_t)(c_row + i) * (size_t)cw,
                               cr_rows[i], (size_t)cw);
                    }
                    c_row += c_valid;
                }
                y_row += lines;
            }
        }

        free(y_buf);
        free(cb_buf);
        free(cr_buf);
        free(y_rows);
        free(cb_rows);
        free(cr_rows);
        if (!ok) goto out_destroy;
    }

    im->ncomp = ncomp;
    im->w = w;  im->h = h;
    im->cw = cw; im->ch = ch;
    jpeg_finish_decompress(&cinfo);
    ret = 0;

out_destroy:
    jpeg_destroy_decompress(&cinfo);
    if (ret != 0) dec_img_free(im);
    return ret;
}

/* ============================================================
 *  原图路径解析
 *  rel ("sub/x.jpg") → <orig>/sub/x + 后缀回退 (.jpg/.jpeg 大小写
 *  各尝试, 与 bench_abs_delta resolve_orig_path / iqa.sh 一致;
 *  重压缩输出保留数据集相对子目录结构, rel 一一对应)
 * ============================================================ */
static int resolve_orig_path(const char *rel, char *out, size_t cap)
{
    char stem[BENCH_PATH_MAX];
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    size_t slen = dot ? (size_t)(dot - rel) : rlen;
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
    uint64_t pixels;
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
 *  记录一张图的 |Δ| 统计 (含全零路径: 逐字节一致的回退原图)
 *
 *  全零路径仍走同一套聚合 (直方图 + 按图样本), 保证分布覆盖全部
 *  输出产物, 不因回退产生选择偏差 (与 bench_abs_delta_jpegls 的
 *  回退口径一致)。
 * ============================================================ */
static void record_image_stats(const char *rel, size_t n_y, size_t n_c,
                               uint64_t sum_y, uint64_t sum_all,
                               uint64_t zero_y, uint64_t zero_all,
                               int max_y, int max_all, int is_fallback)
{
    const size_t n_all = n_y + 2 * n_c;
    double mean_y   = (double)sum_y / (double)n_y;
    double p99_y    = hist_pct_lin(g_img_hist_y, (uint64_t)n_y, 0.99);
    double mean_all = n_all ? (double)sum_all / (double)n_all : 0.0;

    if (g_ns < bench_nents) {
        g_s_mean_y[g_ns]   = mean_y;
        g_s_max_y[g_ns]    = (double)max_y;
        g_s_p99_y[g_ns]    = p99_y;
        g_s_mean_all[g_ns] = mean_all;
        g_s_max_all[g_ns]  = (double)max_all;
        if (g_csvf) {
            fprintf(g_csvf, "%s,%d,%zu,%.6f,%d,%.6f,%.8f,%.6f,%d,%d\n",
                    rel, 0, n_y, mean_y, max_y, p99_y,
                    n_y ? (double)(n_y - zero_y) / (double)n_y : 0.0,
                    mean_all, max_all, is_fallback);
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
 *  一张输出 jpg 的 |Δ| 比较 (时延采样之后, 不计时)
 *  out/out_data 为刚解码的恢复像素与文件字节 (用于逐字节一致的
 *  回退原图识别)。失败只计 compare_fail, 不判流水线失败。
 * ============================================================ */
static void compare_one(const char *rel, const dec_img_t *out,
                        const uint8_t *out_data, size_t out_len)
{
    char orig_path[BENCH_PATH_MAX * 2];
    if (resolve_orig_path(rel, orig_path, sizeof(orig_path)) != 0) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 原图缺失, 跳过比较: %s\n", rel);
        return;
    }

    size_t orig_len = 0;
    uint8_t *orig_data = read_all(orig_path, &orig_len);
    if (!orig_data) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 原图读取失败, 跳过比较: %s\n", orig_path);
        return;
    }

    /* 压缩端回退保留原图 = 与原始文件逐字节一致: |Δ| 恒 0,
     * 直接按全零差量纳入分布 (不必再解码原图) */
    if (out_len == orig_len && memcmp(out_data, orig_data, out_len) == 0) {
        g_fallback++;
        size_t n_y   = (size_t)out->w * (size_t)out->h;
        size_t n_c   = (size_t)out->cw * (size_t)out->ch;
        size_t n_all = n_y + 2 * n_c;

        memset(g_img_hist_y, 0, sizeof(g_img_hist_y));
        g_hist_y[0]     += n_y;
        g_hist_all[0]   += n_all;
        g_img_hist_y[0] += n_y;
        record_image_stats(rel, n_y, n_c, 0, 0, n_y, n_all, 0, 0, 1);

        free(orig_data);
        return;
    }

    dec_img_t orig;
    if (decode_jpeg_mem(orig_data, orig_len, &orig) != 0) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 原图解码失败, 跳过比较: %s\n", orig_path);
        free(orig_data);
        return;
    }
    free(orig_data);

    /* 维度校验: 重压缩保持原采样/尺寸, 不一致 = 错配 */
    if (out->w != orig.w || out->h != orig.h ||
        out->cw != orig.cw || out->ch != orig.ch ||
        out->ncomp != orig.ncomp) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 像素维度不匹配 (恢复 %dx%d/%dx%d vs 原图 "
                        "%dx%d/%dx%d), 跳过比较: %s\n",
                out->w, out->h, out->cw, out->ch,
                orig.w, orig.h, orig.cw, orig.ch, rel);
        dec_img_free(&orig);
        return;
    }

    const size_t n_y = (size_t)out->w * (size_t)out->h;
    const size_t n_c = (size_t)out->cw * (size_t)out->ch;

    memset(g_img_hist_y, 0, sizeof(g_img_hist_y));

    uint64_t sum_y = 0, sum_all = 0, zero_y = 0, zero_all = 0;
    int max_y = 0, max_all = 0;

    /* Y 平面: 全口径 (Y / 全平面 / 每图) 一次遍历同时累计 */
    for (size_t i = 0; i < n_y; i++) {
        unsigned d = out->y[i] > orig.y[i] ? (unsigned)(out->y[i] - orig.y[i])
                                           : (unsigned)(orig.y[i] - out->y[i]);
        g_hist_y[d]++;
        g_hist_all[d]++;
        g_img_hist_y[d]++;
        sum_y += d;
        sum_all += d;
        if (d == 0) { zero_y++; zero_all++; }
        if ((int)d > max_y) max_y = (int)d;
    }

    /* 色度平面 (Cb+Cr 分别遍历, 与 image_utils 的 packed 布局一致) */
    if (n_c > 0 && out->cb && out->cr && orig.cb && orig.cr) {
        for (int plane = 0; plane < 2; plane++) {
            const uint8_t *rc = (plane == 0) ? out->cb : out->cr;
            const uint8_t *oc = (plane == 0) ? orig.cb : orig.cr;
            for (size_t i = 0; i < n_c; i++) {
                unsigned d = rc[i] > oc[i] ? (unsigned)(rc[i] - oc[i])
                                           : (unsigned)(oc[i] - rc[i]);
                g_hist_all[d]++;
                sum_all += d;
                if (d == 0) zero_all++;
                if ((int)d > max_all) max_all = (int)d;
            }
        }
    }

    record_image_stats(rel, n_y, n_c, sum_y, sum_all, zero_y, zero_all,
                       max_y, max_all, 0);

    dec_img_free(&orig);
}

/* ============================================================
 *  单张输出 jpg: 时延采样 (读文件 + 解码到像素, -n 次) → |Δ| 比较
 *  计时只包住恢复解码; 原图解码与比较在采样之后, 不计入时延。
 * ============================================================ */
static int process_one(const char *rel, const char *abs_path, int reps,
                       double *samples, size_t *ns)
{
    dec_img_t out;
    memset(&out, 0, sizeof(out));

    uint8_t *last_data = NULL;
    size_t   last_len  = 0;
    int ok = 1;

    for (int r = 1; r <= reps; r++) {
        size_t len = 0;
        double a = bench_now_ms();
        uint8_t *data = read_all(abs_path, &len);
        int rc = data ? decode_jpeg_mem(data, len, &out) : -1;
        double b = bench_now_ms();

        if (rc != 0) {
            g_lat_fail++;
            free(data);
            dec_img_free(&out);
            ok = 0;
            break;
        }
        samples[(*ns)++] = b - a;
        if (g_latcsvf)
            fprintf(g_latcsvf, "%s,%d,%.3f\n", rel, r, b - a);

        free(last_data);
        last_data = data;
        last_len  = len;
        if (r < reps) dec_img_free(&out);   /* 末次解码结果留给 |Δ| 比较 */
    }

    if (!ok) {
        free(last_data);
        g_decode_fail++;
        fprintf(stderr, "[bench] 读取/解码失败, 跳过: %s\n", abs_path);
        return -1;
    }

    g_decode_ok++;
    compare_one(rel, &out, last_data, last_len);

    dec_img_free(&out);
    free(last_data);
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

static void print_pix_line(const char *tag, const abs_pix_stats_t *s)
{
    printf("[bench] |Δ| 分布 (%s, %llu 像素): 均值=%.4f 中位=%.4f "
           "P90=%.4f P99=%.4f P99.9=%.4f 最大=%.0f 零差=%.2f%%\n",
           tag, (unsigned long long)s->pixels, s->mean, s->median,
           s->p90, s->p99, s->p999, s->vmax, s->zero_ratio * 100.0);
}

/* 恢复时延 summary (key 名与 bench_restore_jpeg 一致, 可直接并列比较) */
static int save_latency_summary(const char *path, const bench_box_t *box,
                                int fail, size_t ns, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] 时延 summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_abs_delta_jpeg 恢复时延统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# 口径: 每张图实测 \"从 jpg 文件解码出像素所需时间\";\n");
    fprintf(f, "#   jpeg-re 输出目录内的全部 jpg (含重压缩回退保留的原图)\n");
    fprintf(f, "#   都是恢复目标, 全部实测; 原图解码与 |Δ| 统计在计时之后,\n");
    fprintf(f, "#   不计入时延; 无重编码/落盘;\n");
    fprintf(f, "#   wall_s/吞吐含全部样本与失败重试开销\n");
    bench_box_save_block(f, box, "", fail, wall_s);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ns);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ns / wall_s : 0.0);
    fclose(f);
    return 0;
}

static int save_summary(const char *path, double wall_s)
{
    abs_pix_stats_t sy, sall;
    int have_y   = abs_pix_stats_from_hist(g_hist_y, g_n_y, g_zero_y, g_sum_y,
                                           &sy) == 0;
    int have_all = abs_pix_stats_from_hist(g_hist_all, g_n_all, g_zero_all,
                                           g_sum_all, &sall) == 0;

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
        if (have_img) {
            bench_box_free(&b_mean);
            bench_box_free(&b_max);
            bench_box_free(&b_p99);
        }
        return -1;
    }
    fprintf(f, "# bench_abs_delta_jpeg 恢复像素绝对差量分布统计\n");
    fprintf(f, "# 口径: 恢复 jpg (recompress naive 输出) 解码像素 vs 原图 jpg\n");
    fprintf(f, "#       解码像素 (raw YCbCr, 色度不上采样); |Δ|∈[0,255] 整数\n");
    fprintf(f, "#       输出目录内全部 jpg 都是恢复目标, 全部纳入分布:\n");
    fprintf(f, "#       压缩端回退保留原图与原始文件逐字节一致, 按全零差量计入\n");
    fprintf(f, "#       (张数见 fallback_count, 逐图 csv 的 is_fallback 列可排除)\n");
    fprintf(f, "#       Y 平面 = 主口径; 全平面 = Y+Cb+Cr\n");
    fprintf(f, "#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n");
    fprintf(f, "#       全部指标按所有样本计算, 不剔除离群点\n");
    fprintf(f, "method=JPEG 重压缩 (recompress naive, DCT 域重新量化)\n");
    fprintf(f, "total_images=%zu\n", g_img_total);
    fprintf(f, "decoded_ok=%zu\n",   g_decode_ok);
    fprintf(f, "decode_fail=%zu\n",  g_decode_fail);
    fprintf(f, "fallback_count=%zu\n", g_fallback);
    fprintf(f, "compare_ok=%zu\n",   g_compare_ok);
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
    return 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "用法: %s -d <jpg目录|单个.jpg> -i <原图数据集目录>\n"
            "          [-r <时延summary>] [-C <时延csv>] [-s <|Δ|summary>]"
            " [-c <逐图csv>] [-g <直方图csv>]\n"
            "          [-n <每图重复次数>] [-w <预热遍数>]\n"
            "  逐张恢复 jpg (重压缩输出): 先采样 \"读文件 + 解码到像素\" 时延,\n"
            "  再与原图同名 jpg 的 raw YCbCr 解码像素比较, 统计 |Δ| 分布。\n"
            "  -r summary: 恢复时延箱线图统计 (key=value, 同 bench_restore_jpeg)\n"
            "  -C csv:     时延逐样本明细 (jpg,rep,ms)\n"
            "  -s summary: |Δ| 分布统计 (计数 / Y / 全平面 / 按图三组)\n"
            "  -c csv:     逐图明细 (rel,depth,pixels,mean/max/p99/非零率,"
            " is_fallback)\n"
            "  -g csv:     直方图 (abs_diff,count_y,count_all, 0..255 全行)\n"
            "  -n 重复:    每张图解码 n 次, 全部样本进入时延统计 (默认 1)\n"
            "  -w 预热:    把输出目录与原图目录全部文件读入 page cache"
            " (默认 0)\n",
            prog);
}

int main(int argc, char *argv[])
{
    const char *input = NULL, *lat_sum = NULL, *lat_csv = NULL;
    const char *sum = NULL, *csv = NULL, *hist = NULL;
    int reps = 1, warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            if (snprintf(g_orig_dir, sizeof(g_orig_dir), "%s", argv[++i])
                >= (int)sizeof(g_orig_dir)) {
                fprintf(stderr, "[bench] 原图目录路径过长\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) lat_sum = argv[++i];
        else if (strcmp(argv[i], "-C") == 0 && i + 1 < argc) lat_csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) hist = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else { usage(argv[0]); return 1; }
    }
    if (!input || g_orig_dir[0] == '\0' || reps < 1) {
        usage(argv[0]);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        const char *ext = bench_is_ext(input, ".jpeg") ? ".jpeg" : ".jpg";
        if (!bench_is_ext(input, ".jpg") && !bench_is_ext(input, ".jpeg")) {
            fprintf(stderr, "[bench] 单文件输入必须是 .jpg/.jpeg: %s\n", input);
            return 1;
        }
        if (bench_push_single_file(input, ext) != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ".jpg");
        bench_collect(input, "", ".jpeg");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (bench_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .jpg/.jpeg: %s\n", input);
        free(bench_ents);
        return 1;
    }
    bench_sort_ents();
    g_img_total = bench_nents;

    struct stat ost;
    if (stat(g_orig_dir, &ost) != 0 || !S_ISDIR(ost.st_mode)) {
        fprintf(stderr, "[bench] 原图目录不存在: %s\n", g_orig_dir);
        free(bench_ents);
        return 1;
    }

    /* ---- 时延样本 + 按图样本缓冲 ---- */
    double *samples = malloc(bench_nents * (size_t)reps * sizeof(double));
    g_s_mean_y   = malloc(bench_nents * sizeof(double));
    g_s_max_y    = malloc(bench_nents * sizeof(double));
    g_s_p99_y    = malloc(bench_nents * sizeof(double));
    g_s_mean_all = malloc(bench_nents * sizeof(double));
    g_s_max_all  = malloc(bench_nents * sizeof(double));
    if (!samples || !g_s_mean_y || !g_s_max_y || !g_s_p99_y ||
        !g_s_mean_all || !g_s_max_all) {
        fprintf(stderr, "[bench] 样本数组分配失败 (%zu 项 x %d)\n",
                bench_nents, reps);
        free(samples);
        free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
        free(g_s_mean_all); free(g_s_max_all);
        free(bench_ents);
        return 1;
    }

    if (warm > 0) {
        for (int w = 0; w < warm; w++) {
            if (S_ISDIR(st.st_mode))
                bench_warm_tree(input);
            else
                bench_warm_read_file(input);
            bench_warm_tree(g_orig_dir);
        }
        printf("[bench] 预热完成 (%d 遍, 输出 + 原图)\n", warm);
    }

    if (lat_csv) {
        g_latcsvf = fopen(lat_csv, "w");
        if (!g_latcsvf) {
            fprintf(stderr, "[bench] 时延 CSV 打开失败: %s\n", lat_csv);
            free(samples);
            free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
            free(g_s_mean_all); free(g_s_max_all);
            free(bench_ents);
            return 1;
        }
        fprintf(g_latcsvf, "jpg,rep,ms\n");
    }
    if (csv) {
        g_csvf = fopen(csv, "w");
        if (!g_csvf) {
            fprintf(stderr, "[bench] 逐图 CSV 打开失败: %s\n", csv);
            if (g_latcsvf) fclose(g_latcsvf);
            free(samples);
            free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
            free(g_s_mean_all); free(g_s_max_all);
            free(bench_ents);
            return 1;
        }
        fprintf(g_csvf, "rel,depth,pixels,mean_abs_y,max_abs_y,p99_abs_y,"
                        "nonzero_ratio_y,mean_abs_all,max_abs_all,is_fallback\n");
    }

    printf("[bench] 方法: JPEG 重压缩输出 (直接解码为像素, 无重编码)\n");
    printf("[bench] 数据集: %s (%zu 张 jpg), 每图 %d 次, 预热 %d 遍, 原图根: %s\n",
           input, bench_nents, reps, warm, g_orig_dir);
    printf("[bench] 口径: 恢复时延 = 读文件 + JPEG 解码到像素 (含回退保留原图);"
           " |Δ| = 恢复 vs 原图 raw YCbCr 像素\n");

    double t_start = bench_now_ms();
    size_t ns = 0;
    for (size_t i = 0; i < bench_nents; i++)
        process_one(bench_ents[i].rel, bench_ents[i].abs, reps, samples, &ns);
    double wall_s = (bench_now_ms() - t_start) / 1000.0;

    if (g_latcsvf) { fclose(g_latcsvf); g_latcsvf = NULL; }
    if (g_csvf)    { fclose(g_csvf);    g_csvf    = NULL; }

    printf("\n[bench] 总计: %zu 张, 解码成功 %zu / 失败 %zu,"
           " 逐像素比较成功 %zu / 跳过 %zu, 回退原图 %zu 张, 总耗时 %.2fs\n",
           g_img_total, g_decode_ok, g_decode_fail,
           g_compare_ok, g_compare_fail, g_fallback, wall_s);

    if (ns == 0) {
        fprintf(stderr, "[bench] 没有成功的恢复时延样本\n");
        free(samples);
        free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
        free(g_s_mean_all); free(g_s_max_all);
        free(bench_ents);
        return 1;
    }

    /* ---- 恢复时延统计 (与 bench_restore_jpeg 同口径/同格式) ---- */
    bench_box_t lat_box;
    if (bench_box_compute(samples, ns, &lat_box) != 0) {
        fprintf(stderr, "[bench] 时延箱线图计算失败\n");
        free(samples);
        free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
        free(g_s_mean_all); free(g_s_max_all);
        free(bench_ents);
        return 1;
    }
    bench_box_print_tag("JPEG 解码到像素", &lat_box, 0, g_lat_fail, wall_s);
    printf("\n[bench] 总耗时: %.2fs, 总样本: %zu, 吞吐: %.2f 张/s\n",
           wall_s, ns, wall_s > 0.0 ? (double)ns / wall_s : 0.0);
    /* 少数图本项目解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样不一致
     * 等): 解码失败只跳过计样本, 不判为流水线失败 */
    if (g_decode_fail > 0)
        printf("[bench] 注意: %zu 张 jpg 无法解码, 已从统计中跳过"
               " (压缩端原样保留的不支持变体, 不计为流水线失败)\n",
               g_decode_fail);

    if (lat_sum) {
        if (save_latency_summary(lat_sum, &lat_box, g_lat_fail, ns, wall_s) == 0)
            printf("[bench] 时延 summary: %s\n", lat_sum);
    }
    bench_box_free(&lat_box);

    /* 一张都没比较成功说明 -i 原图目录/相对路径对不上, 报错终止,
     * 避免流水线把空分布当作有效统计继续 */
    if (g_compare_ok == 0) {
        fprintf(stderr, "[bench] 没有成功比较的图片 (解码失败 %zu, 跳过 %zu),"
                        " 请检查 -i 原图目录: %s\n",
                g_decode_fail, g_compare_fail, g_orig_dir);
        free(samples);
        free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
        free(g_s_mean_all); free(g_s_max_all);
        free(bench_ents);
        return 1;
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

    abs_pix_stats_t sy, sall;
    if (abs_pix_stats_from_hist(g_hist_y, g_n_y, g_zero_y, g_sum_y, &sy) == 0)
        print_pix_line("Y 平面", &sy);
    if (abs_pix_stats_from_hist(g_hist_all, g_n_all, g_zero_all, g_sum_all,
                                &sall) == 0)
        print_pix_line("全平面", &sall);

    if (g_ns > 0) {
        bench_box_t b;
        if (bench_box_compute(g_s_mean_y, g_ns, &b) == 0) {
            printf("[bench] 按图箱线图 (mean|Δ|_y, %zu 图): 均值=%.4f "
                   "最小=%.4f 中位=%.4f 最大=%.4f\n",
                   b.count, b.mean, b.vmin, b.median, b.vmax);
            bench_box_free(&b);
        }
    }

    if (sum) {
        if (save_summary(sum, wall_s) == 0)
            printf("[bench] |Δ| summary: %s\n", sum);
    }
    if (csv) printf("[bench] 逐图明细: %s\n", csv);

    free(samples);
    free(g_s_mean_y);
    free(g_s_max_y);
    free(g_s_p99_y);
    free(g_s_mean_all);
    free(g_s_max_all);
    free(bench_ents);
    return 0;
}
