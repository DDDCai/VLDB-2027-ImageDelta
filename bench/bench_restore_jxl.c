/**
 * bench_restore_jxl.c - jxl 相关实验 (jxl.sh / jxl_base.sh) 专用恢复 bench
 *
 * 与 bench_restore_recompress / bench_abs_delta 的 jxl 路径相比, 本 bench
 * 的恢复口径按 jxl 的独特之处单独定义:
 *
 *   1. 统一时延口径: 每张图都实测 "从该文件得到像素所需时间":
 *      - .jxl: JXL 解码出整张图的像素 (RGB8 交织, 全分辨率), 时延止于
 *        JxlDecoder 返回 full image / 整幅像素写入缓冲; 不做 JPEG 重建
 *        (jxl_decode_to_jpeg), 不做 JPEG 重编码, 不落盘;
 *      - .jxl 回退文件 (内容为原 JPEG 字节): JPEG 解码出像素, 同样实测;
 *      - 未进入输出、保留在原数据集的 base JPG: 从原 JPEG 文件解码出
 *        像素, 同样实测 (不再按 0ms 计);
 *      - .cmp: 逐 cmp 单文件冷恢复 (restore_run, 链上中间 base 内存
 *        直传), 顶层跳过重编码与落盘, 时延止于得到还原像素。
 *   2. .jxl 的 iqa 不计算像素 (DCT 域无损重压缩, 恢复像素即原图), 但仍按
 *      无损完美值计入 iqa 统计; |Δ| 分布统计只覆盖 .cmp。
 *   3. .cmp 的 |Δ| 统计在重编码前的内存还原像素上完成。
 *
 * 适用场景:
 *   - realworld/jxl.sh、abs_delta/jxl.sh (纯 .jxl 数据集): 恢复时延 +
 *     iqa 统计 (全部 .jxl 计为无损完美值, 不做像素计算); -i 可省略。
 *   - abs_delta/jxl_base.sh (--jxl-base, .cmp + .jxl 混合): .cmp 恢复 +
 *     |Δ| 分布 + iqa, .jxl 解码到像素并单独归因时延, 同时按无损完美值
 *     计入 iqa 统计; 未进入输出、保留原图的 base JPG 也解码计时。
 *
 * 恢复时延 summary (-r) 口径:
 *   [含 base]    全体 = 全部实测 (cmp + jxl + 保留原图 JPEG);
 *   [不含 base]  仅 cmp + jxl 实测 (nonbase_ 前缀);
 *   [仅 base]    仅保留原图 JPEG 解码到像素 (base_ 前缀, 归因段);
 *   [仅 jxl]     仅 .jxl 解码到像素 (jxl_ 前缀, 归因段)。
 *
 * 注: 保留原图优先取 <压缩输出>/base_images.txt (write 阶段落盘的权威
 *     路径清单); 无清单时按 -b 张数在 -i 原图目录中做输出差集定位。
 *     这些文件逐张 JPEG 解码出像素并计时, 因此需要 -i 计算 rel/比对。
 *
 * 注意两种 "回退" 不是一回事:
 *   - .jxl 回退文件 (内容为原 JPEG 字节) 在输出目录中, 属于实测样本:
 *     JPEG 解码出像素并计时, 计入 [仅 jxl];
 *   - -b/fallback_images 指压缩端未写入输出、保留在原数据集的 base 图,
 *     同样解码出像素并计时, 计入 [含 base] 与 [仅 base]。
 *
 * 输出:
 *   -r summary: 恢复时延箱线图统计 (统一 "到像素" 口径, 见上);
 *   -C csv:     逐样本明细 "cmp,depth,rep,ms" (与 bench_abs_delta 一致,
 *               含 .jxl 行; rep 恒为 1);
 *   -s summary: .cmp 的 |Δ| 分布统计 (无 cmp / 无原图目录时不输出);
 *   -c csv:     逐图明细 "rel,depth,pixels,mean_y,max_y,p99_y,
 *               nonzero_ratio_y,mean_all,max_all" (仅 .cmp);
 *   -g csv:     |Δ| 直方图 "abs_diff,count_y,count_all" (仅 .cmp);
 *   -Q iqa:     逐方法 iqa 输出 (cmp 计算还原像素; .jxl 不计算, 按无损
 *               完美值计入统计)。
 *
 * 用法:
 *   bin/bench_restore_jxl -d <cmp/.jxl 数据集目录|单个文件> [-i <原图目录>] \
 *       [-b <未进入输出、保留原图的 base 张数>] [-r <时延summary>] [-C <时延逐样本csv>] \
 *       [-s <summary>] [-c <逐图csv>] [-g <直方图csv>] [-w <预热遍数>] \
 *       [-q <iqa方法>[,<iqa方法>]] [-Q <iqa输出路径模板>] [-t <总图片数>]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/jxl_codec.h"
#include "omp_threads.h"
#include "bench_common.h"
#include <math.h>

/* iqa 工具的像素级 PSNR/SSIM (iqa/iqa_psnr.c, iqa/iqa_ssim.c, 链入本
 * bench, 见 Makefile): 与 bin/iqa 同一实现, 仅对 .cmp 还原像素计算 */
extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int w, int h);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int w, int h);

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];        /* -i 原图数据集根目录 */
static char g_input_dir[BENCH_PATH_MAX];       /* -d 数据集目录 (iqa 输出说明用) */
static int  g_have_orig = 0;                   /* -i 是否提供 (纯 jxl 可省略) */

/* ---- 计数 ---- */
static size_t g_cmp_total     = 0;  /* 收集到的 .cmp 数 */
static size_t g_jxl_total     = 0;  /* 收集到的 .jxl 数 */
static size_t g_restore_ok    = 0;  /* 恢复/解码成功 (cmp + jxl) */
static size_t g_restore_fail  = 0;  /* 恢复/解码失败 (cmp + jxl) */
static size_t g_cmp_ok        = 0;  /* cmp 恢复成功 */
static size_t g_cmp_fail      = 0;  /* cmp 恢复失败 */
static size_t g_jxl_ok        = 0;  /* jxl 解码成功 (含回退 JPEG) */
static size_t g_jxl_fail      = 0;  /* jxl 解码失败 */
static size_t g_jxl_fallback  = 0;  /* .jxl 文件内实为原始 JPEG 字节 (回退) */
static size_t g_compare_ok    = 0;  /* cmp 完成逐像素比较 */
static size_t g_compare_fail  = 0;  /* 原图缺失/解码失败/维度不匹配 */
static size_t g_compare_dct   = 0;  /* 产物既无像素也无 DCT (异常), 跳过 */

/* ---- 聚合直方图 (值域 [0,255], 仅 .cmp 像素) ---- */
static uint64_t g_hist_y[256];
static uint64_t g_hist_all[256];
static uint64_t g_img_hist_y[256];

static uint64_t g_n_y = 0, g_n_all = 0;
static uint64_t g_sum_y = 0, g_sum_all = 0;
static uint64_t g_zero_y = 0, g_zero_all = 0;

/* ---- 按图样本 (跨图箱线图, 仅 .cmp) ---- */
static double *g_s_mean_y    = NULL;
static double *g_s_max_y     = NULL;
static double *g_s_p99_y     = NULL;
static double *g_s_mean_all  = NULL;
static double *g_s_max_all   = NULL;
static size_t  g_ns          = 0;

/* ---- 恢复时延样本 (口径见文件头) ----
 * 统一口径: 每张图都实测 "从该文件得到像素" 的时间。
 *   g_restore_ms    = 全部实测 (cmp + jxl + 未进入输出、保留原图的 JPEG)
 *   g_ms_nonbase    = cmp + jxl (不含保留原图)
 *   g_ms_base       = 保留原图 JPEG 解码 (base_ 归因段)
 *   g_ms_jxl        = .jxl 解码 (jxl_ 归因段) */
#define LAT_KIND_CMP   0
#define LAT_KIND_JXL   1
#define LAT_KIND_BASE  2

static double *g_restore_ms  = NULL;
static double *g_ms_nonbase  = NULL;
static double *g_ms_base     = NULL;
static double *g_ms_jxl      = NULL;
static size_t  g_ns_r        = 0;
static size_t  g_ns_nonbase  = 0;
static size_t  g_ns_base     = 0;
static size_t  g_ns_jxl      = 0;
static size_t  g_lat_cap     = 0;      /* 样本数组容量 = 输出条目 + 保留原图 */
static double  g_img_t0      = 0.0;    /* main 每 cmp 恢复前设置 (钩子采样基准) */
static long    g_base_imgs   = 0;      /* -b 未进入输出、保留原图的 base 张数
                                        *    (-i 下按输出差集定位, 逐张 JPEG 解码
                                        *     出像素并计时; 与 .jxl 回退 JPEG 无关) */
static FILE   *g_lcsvf       = NULL;   /* -C 时延逐样本 csv */

static void add_restore_sample(double ms, int kind)
{
    if (!g_restore_ms || g_ns_r >= g_lat_cap)
        return;
    g_restore_ms[g_ns_r++] = ms;

    if (kind != LAT_KIND_BASE) {
        if (g_ms_nonbase && g_ns_nonbase < g_lat_cap)
            g_ms_nonbase[g_ns_nonbase++] = ms;
    }
    if (kind == LAT_KIND_JXL) {
        if (g_ms_jxl && g_ns_jxl < g_lat_cap)
            g_ms_jxl[g_ns_jxl++] = ms;
    } else if (kind == LAT_KIND_BASE) {
        if (g_ms_base && g_ns_base < g_lat_cap)
            g_ms_base[g_ns_base++] = ms;
    }
}

/* ---- 内联 iqa (-q/-Q/-t): .cmp 计算还原像素, .jxl 按无损完美值计入 ---- */
#define IQA_NMETHODS 2
static int    g_iqa_on[IQA_NMETHODS]      = {0, 0};
static double *g_iqa_scores[IQA_NMETHODS] = {NULL, NULL};
static size_t g_iqa_ns[IQA_NMETHODS]      = {0, 0};
static long   g_total_imgs = 0;              /* -t 数据集总图片数 */
static char   g_iqa_tpl[BENCH_PATH_MAX * 2] = "";

/* 方法表: 阈值/分段/完美值与 iqa 工具及 iqa.sh 完全一致 */
typedef struct {
    const char *name;
    double      distort_thr;
    const char *distort_disp;
    double      mid_thr, good_thr;
    double      perfect;
    const char *perfect_disp;
    const char *unit;
} iqa_meta_t;
static const iqa_meta_t IQA_META[IQA_NMETHODS] = {
    { "psnr", 20.0, "20 dB", 30.0, 40.0, 100.0, "100 dB", " dB" },
    { "ssim",  0.8, "0.8",   0.9,  0.95,  1.0,  "1",      ""    },
};

/* 钩子发生时正在恢复的顶层 cmp 链层与 rel (主循环设置, 钩子只读) */
static int g_cur_depth = 0;
static const char *g_cur_rel = NULL;

/* 逐图明细 CSV (仅 .cmp) */
static FILE *g_csvf = NULL;

/* ============================================================
 *  差量链层数回溯 (与 bench_restore.c 同款)
 * ============================================================ */
#define AD_CHAIN_MAX_DEPTH 64

static int ad_cmp_read_base_path(const char *path, char *base, size_t cap)
{
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    unsigned char hdr[14];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr, CMP_MAGIC, CMP_MAGIC_LEN) != 0) {
        fclose(f);
        return -1;
    }
    uint32_t blen = (uint32_t)hdr[10] | ((uint32_t)hdr[11] << 8) |
                    ((uint32_t)hdr[12] << 16) | ((uint32_t)hdr[13] << 24);
    if (blen == 0 || blen >= cap) { fclose(f); return -1; }
    if (fread(base, 1, blen, f) != blen) { fclose(f); return -1; }
    fclose(f);
    base[blen] = '\0';
    return 0;
}

static int ad_chain_depth_walk(const char *path, int guard)
{
    if (guard > AD_CHAIN_MAX_DEPTH) return -1;
    char base[BENCH_PATH_MAX * 2];
    if (ad_cmp_read_base_path(path, base, sizeof(base)) != 0) return -1;
    if (!bench_is_ext(base, ".cmp")) return 2;
    int d = ad_chain_depth_walk(base, guard + 1);
    return d < 0 ? -1 : d + 1;
}

/* ============================================================
 *  原图路径解析 (rel "sub/x.cmp" → <orig>/sub/x + 后缀回退)
 * ============================================================ */
static int resolve_orig_path(const char *rel, char *out, size_t cap)
{
    char stem[BENCH_PATH_MAX];
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    size_t slen = (dot && (strcasecmp(dot, ".cmp") == 0 ||
                           strcasecmp(dot, ".jls") == 0))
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
 *  直方图精确分位数 (值域 [0,255] 整数, numpy type-7 等价)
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
    uint64_t nz = n - zero_cnt;
    s->nonzero_mean = nz ? (double)sum / (double)nz : 0.0;
    return 0;
}

/* ============================================================
 *  统计钩子: 仅 .cmp 顶层恢复成功后回调 (restore.c)
 *  时延采样: 钩子入口 = "得到重编码前还原像素" 的时刻, 减去主循环在
 *  restore_run 前记录的起始时刻即单图时延; 钩子自身开销 (原图解码 /
 *  |Δ| 统计 / iqa) 均在采样之后, 不计入时延
 * ============================================================ */
static void jxl_bench_hook(const char *rel_path, const image_t *img,
                           const dct_coeff_t *dct)
{
    const char *rel = (g_cur_rel && g_cur_rel[0]) ? g_cur_rel : rel_path;

    /* 时延采样 (第一件事): 此刻 = 得到 cmp 还原像素的时刻 */
    if (g_restore_ms) {
        double ms = bench_now_ms() - g_img_t0;
        add_restore_sample(ms, LAT_KIND_CMP);
        if (g_lcsvf)
            fprintf(g_lcsvf, "%s,%d,%d,%.3f\n", rel, g_cur_depth, 1, ms);
    }

    /* 纯 jxl 数据集无原图目录: 只做时延, 不比较 */
    if (!g_have_orig)
        return;

    /* DCT_SUB 无损产物 (img == NULL, auto/dct 模式): 直接记全零差量 */
    int zero_record = 0;
    if (!img) {
        if (!dct) {
            g_compare_dct++;
            fprintf(stderr, "[bench] 恢复产物既无像素也无 DCT, 跳过: %s\n", rel);
            return;
        }
        zero_record = 1;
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

    if (!zero_record &&
        (orig->width != img->width || orig->height != img->height ||
         orig->chroma_width != img->chroma_width ||
         orig->chroma_height != img->chroma_height)) {
        g_compare_fail++;
        fprintf(stderr, "[bench] 像素维度不匹配 (恢复 %dx%d/%dx%d vs 原图 "
                        "%dx%d/%dx%d), 跳过比较: %s\n",
                img->width, img->height,
                img->chroma_width, img->chroma_height,
                orig->width, orig->height,
                orig->chroma_width, orig->chroma_height, rel);
        image_destroy(orig);
        return;
    }

    const size_t n_y   = (size_t)orig->width * (size_t)orig->height;
    const size_t n_c   = (size_t)orig->chroma_width * (size_t)orig->chroma_height;
    const size_t n_all = n_y + 2 * n_c;

    memset(g_img_hist_y, 0, sizeof(g_img_hist_y));

    uint64_t sum_y = 0, sum_all = 0, zero_y = 0, zero_all = 0;
    int max_y = 0, max_all = 0;

    if (zero_record) {
        g_hist_y[0]     += n_y;
        g_hist_all[0]   += n_all;
        g_img_hist_y[0] += n_y;
        zero_y   = n_y;
        zero_all = n_all;
    } else {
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
    }

    if (g_ns < bench_nents) {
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

    /* ---- 内联 iqa (-q): 仅 cmp; 重编码前还原像素 Y 平面 vs 原图解码
     * Y 平面。DCT_SUB 无损路径按无损常量精确计入 ---- */
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m] || g_iqa_ns[m] >= bench_nents) continue;
        if (zero_record) {
            g_iqa_scores[m][g_iqa_ns[m]] = IQA_META[m].perfect;
        } else {
            g_iqa_scores[m][g_iqa_ns[m]] =
                (m == 0) ? iqa_psnr(orig->data, img->data, orig->width, orig->height)
                         : iqa_ssim(orig->data, img->data, orig->width, orig->height);
        }
        g_iqa_ns[m]++;
    }

    image_destroy(orig);
}

/* ---- summary 键值写出 ---- */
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
    const method_desc_t *m = method_get_current();
    fprintf(f, "# bench_restore_jxl |Δ| 分布统计 (仅 .cmp)\n");
    fprintf(f, "# 口径: 重编码前内存还原像素 vs 原图解码像素, |Δ|∈[0,255] 整数\n");
    fprintf(f, "#       .jxl 为 DCT 域无损重压缩, 不参与 |Δ| 统计\n");
    fprintf(f, "#       DCT_SUB 无损路径 (auto/dct 模式) 直接记全零差量 (字节级无损)\n");
    fprintf(f, "#       Y 平面 = pixel 模式差量作用平面; 全平面 = Y+Cb+Cr\n");
    fprintf(f, "#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n");
    fprintf(f, "#       全部指标按所有样本计算, 不剔除离群点\n");
    fprintf(f, "method=%s (ID=%d)\n", m->name, m->method_id);
    fprintf(f, "delta_quant_div=%d\n", DELTA_QUANT_DIV);
    fprintf(f, "cmp_total=%zu\n", g_cmp_total);
    fprintf(f, "restored_ok=%zu\n", g_restore_ok);
    fprintf(f, "restore_fail=%zu\n", g_restore_fail);
    fprintf(f, "compare_ok=%zu\n", g_compare_ok);
    fprintf(f, "compare_fail=%zu\n", g_compare_fail);
    fprintf(f, "compare_skip_dct_path=%zu\n", g_compare_dct);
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
 *  内联 iqa 输出 (-q): 文件格式与 iqa.sh 汇总一致。
 *  .cmp 在还原像素上计算; .jxl 不计算像素, 直接以无损完美值计入打分样本
 *  (与 bench_abs_delta -j 的统计口径一致)。
 *  base 图数 = 总图片数 - 恢复图片数 = 未进入输出、保留在原数据集的
 *  base 图 (通常为 0; 恢复 = 直接用原文件, 无损)。
 * ============================================================ */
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
        if (n > 0)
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

    /* base 图数 (含 base 口径): 总图片数 - 恢复图片数 (cmp + jxl) */
    long base_n = 0;
    if (g_total_imgs > 0) {
        long b = g_total_imgs - (long)g_restore_ok;
        base_n = b > 0 ? b : 0;
    }

    if (ns == 0 && base_n == 0) {
        fprintf(stderr, "[bench] iqa (%s): 无打分样本且无 base 图 (未给 -t 或"
                        "总图片数为 0), 跳过输出: %s\n", md->name, path);
        return 0;
    }

    double *sorted = NULL;
    if (ns > 0) {
        sorted = malloc(ns * sizeof(double));
        if (!sorted) {
            fprintf(stderr, "[bench] iqa (%s): 内存分配失败\n", md->name);
            return -1;
        }
        for (size_t i = 0; i < ns; i++) {
            double s = g_iqa_scores[mi][i];
            sorted[i] = (mi == 0 && s > 100.0) ? 100.0 : s;
        }
        qsort(sorted, ns, sizeof(double), bench_dbl_cmp);
    }
    size_t k = 0;
    while (k < ns && sorted[k] < md->distort_thr) k++;
    const size_t nd = ns - k;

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
    fprintf(f, "  IQA 评估 (还原像素直评, 不落盘恢复图; .jxl 无损按完美值计入)\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  方法:        %s\n", md->name);
    fprintf(f, "  input 目录:  %s (cmp/.jxl 数据集; cmp 计算, jxl 按无损计入)\n",
            g_input_dir);
    fprintf(f, "  original 目录: %s\n",
            g_have_orig ? g_orig_dir : "(未提供; 纯 .jxl 无损无需比对)");
    fprintf(f, "  文件数量:    %zu\n", g_restore_ok);
    if (g_total_imgs > 0) {
        fprintf(f, "  base 图数:   %ld (未进入输出、保留在原数据集的 base 图,\n",
                base_n);
        fprintf(f, "               按无损计入含 base 口径; 来源: -t %ld (总图片数) - "
                   "%zu (恢复图片数) = %ld)\n",
                g_total_imgs, g_restore_ok, base_n);
    } else {
        fprintf(f, "  base 图数:   未指定总图片数 (-t), 按 base 0 张计 (两节箱线图数据相同)\n");
    }
    fprintf(f, "============================================================\n");
    fprintf(f, "\n\n");
    if (ns > 0) {
        fprintf(f, "  均值 (全部 %zu 文件): %.4f%s\n", ns, sum_all / (double)ns, md->unit);
        if (np_cnt > 0)
            fprintf(f, "  均值 (排除 %zu 张完全一致, %zu 文件): %.4f%s\n",
                    perfect_cnt, np_cnt, sum_np / (double)np_cnt, md->unit);
        else
            fprintf(f, "  排除完全一致后无差异样本\n");
    } else {
        fprintf(f, "  均值 (全部 0 文件): N/A (无打分样本)\n");
        fprintf(f, "  排除完全一致后无差异样本\n");
    }
    fprintf(f, "  质量分段:\n");
    fprintf(f, "    较差 (%s < %.2f)          : %zu 张\n", md->name, md->mid_thr, bad);
    fprintf(f, "    中等 (%.2f ≤ %s < %.2f) : %zu 张\n",
            md->mid_thr, md->name, md->good_thr, mid_cnt);
    fprintf(f, "    达标 (%s ≥ %.2f)         : %zu 张\n", md->name, md->good_thr, good_cnt);
    fprintf(f, "  完全一致 (等于 %.2f): %zu 张\n", md->perfect, perfect_cnt);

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

    fprintf(f, "\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  箱线图数据 (含 base 口径: 未进入输出的 base 图按无损计入)\n");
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

/* ============================================================
 *  恢复时延 summary (-r): 三段口径 (含 base / 不含 base / 仅 jxl),
 *  与 bench_abs_delta -j 的 summary 结构/键名完全一致
 *  时延口径: .jxl 止于解码出整张图像素; .cmp 止于得到重编码前还原像素
 * ============================================================ */
static void depth_hist_save(FILE *f)
{
    size_t hist[AD_CHAIN_MAX_DEPTH + 2];
    memset(hist, 0, sizeof(hist));
    size_t unk = 0;
    for (size_t i = 0; i < bench_nents; i++) {
        int d = bench_ents[i].depth;
        if (d < 0) { unk++; continue; }
        size_t slot = (size_t)d;
        if (slot > AD_CHAIN_MAX_DEPTH + 1) slot = AD_CHAIN_MAX_DEPTH + 1;
        hist[slot]++;
    }
    fprintf(f, "chain_depth_unknown=%zu\n", unk);
    for (int d = 0; d <= AD_CHAIN_MAX_DEPTH + 1; d++)
        if (hist[d])
            fprintf(f, "chain_depth_%d=%zu\n", d, hist[d]);
}

/* ============================================================
 *  未进入输出、保留在原数据集的 base 图发现 (-b)
 *
 *  这些图在压缩端没有写成 .cmp/.jxl, 恢复 = 从原 JPEG 文件解码出像素。
 *  统一时延口径同样是 "从该文件得到像素所需时间" (读文件 + JPEG 解码),
 *  不再按 0ms 计入。
 *
 *  定位方式: 优先读 <压缩输出>/base_images.txt (write 阶段权威落盘的
 *  保留原图绝对路径清单, 每行一个); 该清单只含真正保留原图的图, 不会
 *  把压缩端跳过的 CMYK/灰度等未处理文件误算进来。清单不存在时回退为
 *  -b>0 下扫描 -i 原图目录, 用输出条目的 stem 做差集。结果按 rel 排序。
 * ============================================================ */
typedef struct {
    char *abs;
    char *rel;
} base_ent_t;

static base_ent_t *g_bases     = NULL;
static size_t      g_nbases    = 0;
static size_t      g_bases_cap = 0;
static size_t      g_base_ok   = 0;
static size_t      g_base_fail = 0;

static int base_ent_push(const char *abs, const char *rel)
{
    if (g_nbases == g_bases_cap) {
        size_t ncap = g_bases_cap ? g_bases_cap * 2 : 1024;
        base_ent_t *ne = realloc(g_bases, ncap * sizeof(*ne));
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
    return strcmp(((const base_ent_t *)a)->rel,
                  ((const base_ent_t *)b)->rel);
}

typedef struct {
    const char *rel;
    size_t      len;   /* stem 长度 (去扩展名) */
} out_stem_t;

static int out_stem_cmp(const void *a, const void *b)
{
    const out_stem_t *x = a, *y = b;
    size_t n = x->len < y->len ? x->len : y->len;
    int c = memcmp(x->rel, y->rel, n);
    if (c) return c;
    return (x->len > y->len) - (x->len < y->len);
}

static int out_stem_find(const out_stem_t *arr, size_t n,
                         const char *rel, size_t len)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const out_stem_t *s = &arr[mid];
        size_t m = s->len < len ? s->len : len;
        int c = memcmp(s->rel, rel, m);
        if (c == 0) c = (s->len > len) - (s->len < len);
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= n) return 0;
    return (arr[lo].len == len && memcmp(arr[lo].rel, rel, len) == 0);
}

static void scan_base_tree(const char *dir, const char *rel_prefix,
                           const out_stem_t *stems, size_t nstems)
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
            scan_base_tree(full, rel, stems, nstems);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            continue;
        if (!bench_is_ext(e->d_name, ".jpg") &&
            !bench_is_ext(e->d_name, ".jpeg"))
            continue;

        const char *dot = strrchr(rel, '.');
        size_t stem_len = dot ? (size_t)(dot - rel) : strlen(rel);
        if (!out_stem_find(stems, nstems, rel, stem_len)) {
            if (base_ent_push(full, rel) != 0)
                fprintf(stderr, "[bench] 保留原图条目分配失败: %s\n", full);
        }
    }
    closedir(d);
}

/* 绝对路径 → rel (优先剥 -i 原图目录前缀; 否则取 basename) 并入列 */
static int push_base_from_abs(const char *abs)
{
    char rel[BENCH_PATH_MAX];
    size_t dl = strlen(g_orig_dir);
    if (dl > 0 && strncmp(abs, g_orig_dir, dl) == 0 && abs[dl] == '/') {
        if (snprintf(rel, sizeof(rel), "%s", abs + dl + 1) >= (int)sizeof(rel))
            return -1;
    } else {
        const char *bn = strrchr(abs, '/');
        if (snprintf(rel, sizeof(rel), "%s", bn ? bn + 1 : abs) >= (int)sizeof(rel))
            return -1;
    }
    if (rel[0] == '\0') return -1;
    return base_ent_push(abs, rel);
}

/* 读取 <压缩输出>/base_images.txt (write 阶段权威落盘的保留原图绝对路径
 * 清单, 每行一个)。返回 1 = 已使用该清单 (即使为空), 0 = 文件不存在。 */
static int load_base_list_file(void)
{
    char path[BENCH_PATH_MAX * 2];
    if (snprintf(path, sizeof(path), "%s/base_images.txt", g_input_dir)
        >= (int)sizeof(path))
        return 0;

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
        return 0;

    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "[bench] base_images.txt 打开失败: %s\n", path);
        return 0;
    }

    char line[BENCH_PATH_MAX * 2];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        size_t L = strlen(p);
        while (L > 0 && (p[L - 1] == '\n' || p[L - 1] == '\r' ||
                         p[L - 1] == ' '  || p[L - 1] == '\t'))
            p[--L] = '\0';
        if (L == 0) continue;

        struct stat fst;
        if (stat(p, &fst) != 0 || !S_ISREG(fst.st_mode)) {
            fprintf(stderr, "[bench] 警告: base_images.txt 中的文件不可访问, "
                            "跳过: %s\n", p);
            continue;
        }
        if (push_base_from_abs(p) != 0)
            fprintf(stderr, "[bench] 保留原图条目分配失败: %s\n", p);
    }
    fclose(fp);
    return 1;
}

static int discover_bases(void)
{
    /* 优先使用 write 阶段落盘的权威清单 (只含真正的保留原图, 不会把
     * 压缩端跳过的 CMYK/灰度等未处理文件误算进来) */
    int used_list = load_base_list_file();

    if (!used_list && g_base_imgs > 0) {
        /* 旧输出/无清单: 回退为 "输出 stem 差集" 扫描 */
        out_stem_t *stems = NULL;
        if (bench_nents > 0) {
            stems = malloc(bench_nents * sizeof(*stems));
            if (!stems) return -1;
            for (size_t i = 0; i < bench_nents; i++) {
                const char *r = bench_ents[i].rel;
                const char *dot = strrchr(r, '.');
                stems[i].rel = r;
                stems[i].len = dot ? (size_t)(dot - r) : strlen(r);
            }
            qsort(stems, bench_nents, sizeof(*stems), out_stem_cmp);
        }
        scan_base_tree(g_orig_dir, "", stems, bench_nents);
        free(stems);
    }

    if (g_nbases > 1)
        qsort(g_bases, g_nbases, sizeof(*g_bases), base_ent_cmp_rel);
    return 0;
}

/* ============================================================
 *  恢复时延 summary (-r): 统一口径 "从该文件得到像素所需时间"
 *   [含 base]   全体 = cmp + jxl + 未进入输出、保留原图的 JPEG (全部实测)
 *   [不含 base] 仅 cmp + jxl (nonbase_)
 *   [仅 base]   仅保留原图 JPEG 解码 (base_ 归因段)
 *   [仅 jxl]    仅 .jxl 解码到像素 (jxl_ 归因段)
 * ============================================================ */
static int save_latency_summary(const char *path, double wall_s)
{
    const int fail_total = (int)(g_restore_fail + g_base_fail);

    bench_box_t b_all, b_with, b_base, b_jxl;
    int have_with = (g_ns_r > 0) &&
                    bench_box_compute(g_restore_ms, g_ns_r, &b_with) == 0;
    int have_all = (g_ns_nonbase > 0) &&
                   bench_box_compute(g_ms_nonbase, g_ns_nonbase, &b_all) == 0;
    int have_base = (g_ns_base > 0) &&
                    bench_box_compute(g_ms_base, g_ns_base, &b_base) == 0;
    int have_jxl = (g_ns_jxl > 0) &&
                   bench_box_compute(g_ms_jxl, g_ns_jxl, &b_jxl) == 0;

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] 时延 summary 打开失败: %s\n", path);
        if (have_all)  bench_box_free(&b_all);
        if (have_with) bench_box_free(&b_with);
        if (have_base) bench_box_free(&b_base);
        if (have_jxl)  bench_box_free(&b_jxl);
        return -1;
    }

    fprintf(f, "# bench_restore_jxl 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\"\n");
    fprintf(f, "# .jxl: 读文件 + JXL 解码出整张图的像素 (RGB8, 全分辨率),\n");
    fprintf(f, "#   不做 JPEG 重建/编码, 不落盘; .jxl 回退文件 (内容为原 JPEG\n");
    fprintf(f, "#   字节) 按 JPEG 解码出像素计时, 同样计入 [仅 jxl]\n");
    fprintf(f, "# .cmp: 止于得到重编码前还原像素 (无重编码与落盘)\n");
    fprintf(f, "# 未进入输出、保留在原数据集的 base 图: 从原 JPEG 文件解码出像素\n");
    fprintf(f, "#   计时, 计入 [含 base] 与 [仅 base], 不按 0ms 处理\n");
    fprintf(f, "# [含 base] 全体 = cmp + jxl + 保留原图, 全部实测;\n");
    fprintf(f, "#   chain_depth/total_*/throughput 为全部实测样本汇总\n");
    if (have_with)
        bench_box_save_block(f, &b_with, "", fail_total, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", g_ns_r);
    fprintf(f, "cmp_images=%zu\n", g_ns_r - g_ns_jxl - g_ns_base);
    fprintf(f, "jxl_images=%zu\n", g_ns_jxl);
    fprintf(f, "# fallback_images = 未进入输出、保留原图的 base 张数"
               " (已按 JPEG 解码出像素计时, 非 .jxl 回退文件)\n");
    fprintf(f, "fallback_images=%zu\n", g_ns_base);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)g_ns_r / wall_s : 0.0);
    fprintf(f, "# [不含 base] 仅输出产物 (cmp + jxl) 的单图恢复时延"
               " (键名加 nonbase_ 前缀)\n");
    if (have_all)
        bench_box_save_block(f, &b_all, "nonbase_", (int)g_restore_fail, wall_s);
    fprintf(f, "# [仅 base] 仅未进入输出、保留原图的 JPEG 解码到像素"
               " (键名加 base_ 前缀; 归因段)\n");
    if (have_base)
        bench_box_save_block(f, &b_base, "base_", (int)g_base_fail, wall_s);
    fprintf(f, "# [仅 jxl] 仅 .jxl 解码到像素 (键名加 jxl_ 前缀; 归因段)\n");
    if (have_jxl)
        bench_box_save_block(f, &b_jxl, "jxl_", (int)g_jxl_fail, wall_s);
    fclose(f);

    if (have_with)
        bench_box_print_tag("含 base", &b_with, 0, fail_total, wall_s);
    if (have_all)
        bench_box_print_tag("不含 base", &b_all, 0, (int)g_restore_fail, wall_s);
    if (have_base)
        bench_box_print_tag("仅 base", &b_base, 0, (int)g_base_fail, wall_s);
    if (have_jxl)
        bench_box_print_tag("仅 jxl", &b_jxl, 0, (int)g_jxl_fail, wall_s);

    if (have_all)  bench_box_free(&b_all);
    if (have_with) bench_box_free(&b_with);
    if (have_base) bench_box_free(&b_base);
    if (have_jxl)  bench_box_free(&b_jxl);
    return 0;
}

/* .jxl 文件内是否为回退保留的原始 JPEG 字节 (非真正 JXL 码流) */
static int is_jpeg_bytes(const uint8_t *data, size_t len)
{
    return len >= 2 && data[0] == 0xFF && data[1] == 0xD8;
}

static void usage(void)
{
    printf("用法: bin/bench_restore_jxl -d <cmp/.jxl 数据集目录|单个文件>\n"
           "          [-i <原图数据集目录>] [-b <未进入输出、保留原图的 base 张数>]\n"
           "          [-r <时延summary>] [-C <时延逐样本csv>]\n"
           "          [-s <summary>] [-c <逐图csv>] [-g <直方图csv>]\n"
           "          [-w <预热遍数>] [-q <iqa方法>[,...]]\n"
           "          [-Q <iqa输出路径模板>] [-t <总图片数>]\n"
           "  统一时延口径: 每张图实测 \"从该文件得到像素所需时间\"。\n"
           "  .jxl = JXL 解码出整张图像素 (RGB8), 不重建/重编码 JPEG, 不落盘;\n"
           "  .jxl 回退 (原 JPEG 字节) 与未进入输出、保留原图的 base JPG 同样\n"
           "  解码出像素并计时; -b>0 时必须给 -i 以定位保留原图。\n"
           "  .cmp = 逐 cmp 冷恢复, 时延止于得到还原像素, |Δ| 与 iqa 仅对 cmp\n"
           "  (-i 提供原图目录; 纯 .jxl 且无保留原图时可省略)。\n"
           "  -r 输出时延: 含 base / 不含 base / 仅 base / 仅 jxl (后两段归因)\n"
           "  -C 逐样本明细 (cmp,depth,rep,ms; 含 .jxl 与保留原图行)\n");
    exit(0);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *orig = NULL;
    const char *restore_sum = NULL, *lat_csv = NULL;
    const char *sum = NULL, *csv = NULL, *hist = NULL;
    const char *iqa_raw = NULL, *iqa_tpl = NULL;
    int warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig = argv[++i];
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) g_base_imgs = atol(argv[++i]);
        else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) restore_sum = argv[++i];
        else if (strcmp(argv[i], "-C") == 0 && i + 1 < argc) lat_csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) hist = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) iqa_raw = argv[++i];
        else if (strcmp(argv[i], "-Q") == 0 && i + 1 < argc) iqa_tpl = argv[++i];
        else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) g_total_imgs = atol(argv[++i]);
        else usage();
    }
    if (!input || warm < 0 || g_total_imgs < 0 || g_base_imgs < 0) usage();

    /* 解析 -q iqa 方法 (仅 psnr|ssim, 且仅用于 .cmp) */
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

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (snprintf(g_input_dir, sizeof(g_input_dir), "%s", input) >= (int)sizeof(g_input_dir)) {
        fprintf(stderr, "[bench] 数据集路径过长: %s\n", input);
        return 1;
    }

    /* -i 可选: 纯 .jxl 数据集不需要原图; 有 .cmp 时用于 |Δ| 与 iqa */
    if (orig) {
        struct stat st_orig;
        if (snprintf(g_orig_dir, sizeof(g_orig_dir), "%s", orig) >= (int)sizeof(g_orig_dir) ||
            stat(g_orig_dir, &st_orig) != 0 || !S_ISDIR(st_orig.st_mode)) {
            fprintf(stderr, "[bench] 原图目录不可访问: %s\n", orig);
            return 1;
        }
        g_have_orig = 1;
    }

    /* ---- 收集 .cmp 与 .jxl (rel 保留子目录结构) ---- */
    if (S_ISREG(st.st_mode)) {
        if (bench_is_ext(input, ".jxl")) {
            if (bench_push_single_file(input, ".jxl") != 0) return 1;
        } else if (bench_is_ext(input, ".cmp")) {
            if (bench_push_single_file(input, ".cmp") != 0) return 1;
        } else {
            fprintf(stderr, "[bench] 单文件输入必须是 .cmp/.jxl: %s\n", input);
            return 1;
        }
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ".cmp");
        bench_collect(input, "", ".jxl");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    bench_sort_ents();
    if (bench_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .cmp/.jxl: %s\n", input);
        return 1;
    }
    for (size_t i = 0; i < bench_nents; i++)
        g_jxl_total += bench_is_ext(bench_ents[i].rel, ".jxl") ? 1 : 0;
    g_cmp_total = bench_nents - g_jxl_total;

    /* ---- 保留原图 base 发现: 优先 base_images.txt, 需 -i 以解码计时 ---- */
    if (g_have_orig) {
        if (discover_bases() != 0) {
            fprintf(stderr, "[bench] 保留原图清单读取/扫描失败\n");
            return 1;
        }
        if ((long)g_nbases != g_base_imgs) {
            fprintf(stderr, "[bench] 警告: -b %ld 与实际保留原图 %zu 张不一致, "
                            "按实际清单统计\n", g_base_imgs, g_nbases);
        }
    } else if (g_base_imgs > 0) {
        fprintf(stderr, "[bench] 错误: -b %ld 指定了未进入输出、保留原图的 "
                        "base 图, 但未给 -i 原图目录, 无法解码统计其时延\n",
                g_base_imgs);
        return 1;
    }

    if (g_cmp_total > 0 && !g_have_orig) {
        fprintf(stderr, "[bench] 警告: 存在 %zu 个 .cmp 但未给 -i 原图目录, "
                        "仅统计恢复时延, 跳过 |Δ| 与 iqa\n", g_cmp_total);
        if (g_iqa_on[0] || g_iqa_on[1]) {
            fprintf(stderr, "[bench] 错误: -q 需要 -i 原图目录才能对 .cmp 打分\n");
            return 1;
        }
    }

    /* ---- 链层回溯 (静态读头部; .jxl 无差量父代, 恒第 1 层) ---- */
    for (size_t i = 0; i < bench_nents; i++) {
        if (bench_is_ext(bench_ents[i].rel, ".jxl"))
            bench_ents[i].depth = 1;
        else
            bench_ents[i].depth = ad_chain_depth_walk(bench_ents[i].abs, 0);
    }

    const method_desc_t *m = method_get_current();
    printf("[bench] 方法: %s (ID=%d), DELTA_QUANT_DIV=%d\n",
           m->name, m->method_id, DELTA_QUANT_DIV);
    printf("[bench] 数据集: %s (cmp %zu, jxl %zu), 原图: %s\n",
           input, g_cmp_total, g_jxl_total,
           g_have_orig ? g_orig_dir : "(未提供, 跳过 cmp 比较)");
    printf("[bench] .jxl 恢复: 解码出整张图像素 (RGB8), 不重建/重编码 JPEG, 不落盘;"
           " iqa 不计算, 按无损完美值计入统计\n");
    printf("[bench] .jxl 回退 (文件内为原 JPEG 字节): JPEG 解码出像素, 同样计时,"
           " 计入 [仅 jxl]\n");
    printf("[bench] .cmp 恢复: 止于重编码前还原像素, 不落盘; |Δ| 与 iqa 仅对 cmp\n");
    if (g_nbases > 0)
        printf("[bench] 保留原图 base: %zu 张 (未进入输出; 从原 JPEG 解码出像素并计时)\n",
               g_nbases);
    if (restore_sum)
        printf("[bench] 恢复时延: 含 base / 不含 base / 仅 base / 仅 jxl 四段\n");
    if (g_iqa_on[0] || g_iqa_on[1])
        printf("[bench] 内联 iqa (%s%s%s): cmp 计算还原像素 Y 平面 vs 原图解码 "
               "Y 平面, .jxl 按无损完美值计入, 不落盘恢复图\n",
               g_iqa_on[0] ? "psnr" : "",
               (g_iqa_on[0] && g_iqa_on[1]) ? "+" : "",
               g_iqa_on[1] ? "ssim" : "");

    if (warm > 0) {
        for (int w = 0; w < warm; w++) {
            bench_warm_tree(input);
            if (g_have_orig)
                bench_warm_tree(g_orig_dir);
        }
        printf("[bench] 预热完成 (%d 遍)\n", warm);
    }

    /* ---- 缓冲分配 (每条目至多一个样本) ---- */
    g_s_mean_y   = malloc(bench_nents * sizeof(double));
    g_s_max_y    = malloc(bench_nents * sizeof(double));
    g_s_p99_y    = malloc(bench_nents * sizeof(double));
    g_s_mean_all = malloc(bench_nents * sizeof(double));
    g_s_max_all  = malloc(bench_nents * sizeof(double));
    if (!g_s_mean_y || !g_s_max_y || !g_s_p99_y || !g_s_mean_all || !g_s_max_all) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        return 1;
    }
    if (restore_sum || lat_csv) {
        g_lat_cap    = bench_nents + g_nbases;
        g_restore_ms = malloc(g_lat_cap * sizeof(double));
        g_ms_nonbase = malloc(g_lat_cap * sizeof(double));
        g_ms_base    = malloc(g_lat_cap * sizeof(double));
        g_ms_jxl     = malloc(g_lat_cap * sizeof(double));
        if (!g_restore_ms || !g_ms_nonbase || !g_ms_base || !g_ms_jxl) {
            fprintf(stderr, "[bench] 时延样本缓冲分配失败\n");
            return 1;
        }
    }
    if (lat_csv) {
        g_lcsvf = fopen(lat_csv, "w");
        if (!g_lcsvf) {
            fprintf(stderr, "[bench] 时延逐样本 CSV 打开失败: %s\n", lat_csv);
            return 1;
        }
        fprintf(g_lcsvf, "cmp,depth,rep,ms\n");
    }
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m]) continue;
        g_iqa_scores[m] = malloc(bench_nents * sizeof(double));
        if (!g_iqa_scores[m]) {
            fprintf(stderr, "[bench] iqa (%s) 分值缓冲分配失败\n",
                    IQA_META[m].name);
            return 1;
        }
    }

    FILE *csvf = NULL;
    if (csv && g_cmp_total > 0) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] 逐图 CSV 打开失败: %s\n", csv);
            return 1;
        }
        fprintf(csvf, "rel,depth,pixels,mean_abs_y,max_abs_y,p99_abs_y,"
                      "nonzero_ratio_y,mean_abs_all,max_abs_all\n");
    }
    g_csvf = csvf;

    /* ---- 注册钩子 (仅 .cmp 恢复经过), 关闭顶层落盘 ---- */
    restore_stats_hook = jxl_bench_hook;
    g_restore_write_top = 0;

    double t0 = bench_now_ms();
    for (size_t i = 0; i < bench_nents; i++) {
        const char *rel = bench_ents[i].rel;

        /* ---- .jxl: 读文件 + 解码出整张图像素, 时延止于此 ---- */
        if (bench_is_ext(rel, ".jxl")) {
            double a0 = bench_now_ms();
            size_t jxl_len = 0;
            uint8_t *jxl = jxl_read_file(bench_ents[i].abs, &jxl_len);
            if (!jxl) {
                g_restore_fail++; g_jxl_fail++;
                fprintf(stderr, "[bench] .jxl 读取失败, 跳过: %s\n",
                        bench_ents[i].abs);
                continue;
            }

            int is_fb = is_jpeg_bytes(jxl, jxl_len);
            int ok = -1;
            image_t *fb_img = NULL;
            uint8_t *pixels = NULL;
            if (is_fb) {
                /* 压缩端回退: 文件内为原 JPEG 字节, 恢复 = JPEG 解码出像素 */
                if (jpeg_decode_to_pixels(jxl, jxl_len, &fb_img) == 0 && fb_img)
                    ok = 0;
            } else {
                int w = 0, h = 0, ch = 0;
                ok = jxl_decode_to_pixels(jxl, jxl_len, &pixels, &w, &h, &ch);
            }
            /* 时延止于整幅像素产出; 缓冲释放属收尾开销, 不计入 */
            double dec_ms = bench_now_ms() - a0;
            if (ok == 0 && is_fb)
                g_jxl_fallback++;
            if (fb_img) image_destroy(fb_img);
            g_free(pixels);
            g_free(jxl);

            if (ok != 0) {
                g_restore_fail++; g_jxl_fail++;
                fprintf(stderr, "[bench] .jxl 解码失败, 跳过: %s\n",
                        bench_ents[i].abs);
                continue;
            }
            g_restore_ok++;
            g_jxl_ok++;
            /* .jxl 不计算 iqa 像素, 但按无损完美值计入统计 (与
             * bench_abs_delta -j 口径一致; 回退 JPEG 同样逐位无损) */
            for (int m = 0; m < IQA_NMETHODS; m++) {
                if (!g_iqa_on[m] || g_iqa_ns[m] >= bench_nents) continue;
                g_iqa_scores[m][g_iqa_ns[m]++] = IQA_META[m].perfect;
            }
            if (g_restore_ms) {
                add_restore_sample(dec_ms, LAT_KIND_JXL);
                if (g_lcsvf)
                    fprintf(g_lcsvf, "%s,%d,%d,%.3f\n", rel,
                            bench_ents[i].depth, 1, dec_ms);
            }
            continue;
        }

        /* ---- .cmp: 单文件冷恢复 (顶层不落盘), 钩子内采样/|Δ|/iqa ---- */
        g_cur_depth = bench_ents[i].depth;
        g_cur_rel   = rel;
        g_img_t0    = bench_now_ms();
        int ret = restore_run(bench_ents[i].abs, ".");
        if (ret != 0) {
            g_restore_fail++; g_cmp_fail++;
            fprintf(stderr, "[bench] cmp 恢复失败: %s\n", bench_ents[i].abs);
        } else {
            g_restore_ok++; g_cmp_ok++;
        }
    }

    /* ---- 未进入输出、保留原图的 base: 从原 JPEG 解码出像素并计时 ----
     * 统一口径与 .jxl/.cmp 相同: "从该文件得到像素所需时间";
     * 仅在有 -r/-C 时执行, 避免纯 |Δ| 实验白做解码。
     * 少数原图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样
     * 不一致等), 计入 g_base_fail 并从统计中排除, 不判为流水线失败
     * (见文末 rc 计算); 只有一张保留原图都解不出来时才判失败。 */
    if (g_restore_ms && g_nbases > 0) {
        for (size_t i = 0; i < g_nbases; i++) {
            double a0 = bench_now_ms();
            image_t *img = NULL;
            int dec_rc = jpeg_decode_file_to_pixels(g_bases[i].abs, &img);
            int ok = (dec_rc == 0 && img != NULL);
            double ms = bench_now_ms() - a0;
            if (img) image_destroy(img);
            if (!ok) {
                g_base_fail++;
                fprintf(stderr, "[bench] 保留原图 JPEG 解码失败, 跳过: %s\n",
                        g_bases[i].abs);
                continue;
            }
            g_base_ok++;
            add_restore_sample(ms, LAT_KIND_BASE);
            if (g_lcsvf)
                fprintf(g_lcsvf, "%s,%d,%d,%.3f\n", g_bases[i].rel, 1, 1, ms);
        }
    }

    double wall_s = (bench_now_ms() - t0) / 1e3;

    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐图明细 (仅 cmp): %s\n", csv);
    }

    /* ---- 直方图 csv (仅 cmp) ---- */
    if (hist) {
        if (g_cmp_total == 0 || !g_have_orig) {
            printf("[bench] 无 cmp 比较样本, 跳过直方图输出: %s\n", hist);
        } else {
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
    }

    printf("[bench] 恢复: cmp ok %zu / fail %zu, jxl ok %zu / fail %zu "
           "(.jxl 回退 JPEG 字节 %zu 张, 均已解码计时), 保留原图 ok %zu / fail %zu"
           " (JPEG 解码计时); 比较: ok %zu / fail %zu / 非像素路径 %zu; "
           "总耗时 %.1fs\n",
           g_cmp_ok, g_cmp_fail, g_jxl_ok, g_jxl_fail, g_jxl_fallback,
           g_base_ok, g_base_fail,
           g_compare_ok, g_compare_fail, g_compare_dct, wall_s);

    /* ---- |Δ| 汇总 (仅 cmp) ---- */
    abs_pix_stats_t sy, sall;
    int rc = 0;
    int abs_ok = 0;
    if (g_cmp_total > 0 && g_have_orig) {
        if (abs_pix_stats_from_hist(g_hist_y, g_n_y, g_zero_y, g_sum_y, &sy) == 0) {
            print_pix_line("Y 平面", &sy);
            abs_ok = 1;
        } else {
            fprintf(stderr, "[bench] 无成功比较样本, 分布统计为空\n");
            rc = 1;
        }
        if (abs_pix_stats_from_hist(g_hist_all, g_n_all, g_zero_all, g_sum_all, &sall) == 0)
            print_pix_line("全平面", &sall);
    }

    if (abs_ok && g_ns > 0) {
        bench_box_t b;
        bench_box_compute(g_s_mean_y, g_ns, &b);
        printf("[bench] 按图箱线图 (mean|Δ|_y, %zu 图): 均值=%.4f 最小=%.4f "
               "Q1=%.4f 中位=%.4f Q3=%.4f 最大=%.4f\n",
               b.count, b.mean, b.vmin, b.q1, b.median, b.q3, b.vmax);
        bench_box_free(&b);
    }

    /* ---- 恢复时延 (-r) ---- */
    if (g_restore_ms) {
        if (g_lcsvf) {
            fclose(g_lcsvf);
            g_lcsvf = NULL;
            printf("[bench] 时延逐样本明细: %s\n", lat_csv);
        }
        if (restore_sum) {
            if (save_latency_summary(restore_sum, wall_s) == 0)
                printf("[bench] 恢复时延统计 (cmp/jxl/保留原图 均到像素): %s\n",
                       restore_sum);
            else
                rc = 1;
        }
    }

    /* ---- 内联 iqa 输出 (-q): cmp 计算 + jxl 按无损完美值计入 ---- */
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m]) continue;
        char path[BENCH_PATH_MAX * 2];
        snprintf(path, sizeof(path), g_iqa_tpl, IQA_META[m].name);
        if (save_iqa_file(path, m, wall_s) == 0)
            printf("[bench] iqa (%s): 打分 %zu 图 (cmp 计算 + jxl 无损计入), 输出 %s\n",
                   IQA_META[m].name, g_iqa_ns[m], path);
        else
            rc = 1;
    }

    if (sum) {
        if (g_cmp_total == 0 || !g_have_orig || g_compare_ok == 0) {
            printf("[bench] 无 cmp 比较样本, 跳过 |Δ| 汇总输出: %s\n", sum);
        } else if (save_summary(sum, wall_s) == 0) {
            printf("[bench] |Δ| 箱线图统计 (仅 cmp): %s\n", sum);
        } else {
            rc = 1;
        }
    }

    /* 保留原图解码失败 = 数据侧不可解码 (4 分量 CMYK/YCCK 等本项目解码器
     * 明确拒绝的变体), 与压缩端跳过口径一致: 不计为流水线失败 (summary
     * 的 fail 字段仍如实记录); 只有全部失败 (疑似 -i 目录错误) 才报错。 */
    if (g_base_fail > 0) {
        fprintf(stderr, "\n[bench] 注意: %zu 张保留原图无法解码, 已从统计中跳过"
                        " (与压缩端跳过口径一致, 不计为流水线失败)\n", g_base_fail);
        if (g_base_ok == 0) {
            fprintf(stderr, "[bench] 错误: 保留原图全部解码失败, 请检查 -i 目录: %s\n",
                    g_orig_dir);
            rc = 1;
        }
    }

    free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
    free(g_s_mean_all); free(g_s_max_all);
    free(g_restore_ms); free(g_ms_nonbase); free(g_ms_base); free(g_ms_jxl);
    bases_free();
    for (int m = 0; m < IQA_NMETHODS; m++) free(g_iqa_scores[m]);
    /* 恢复/解码失败或统计失败时以非 0 退出 (实验脚本 set -e 感知) */
    return (rc != 0 || g_restore_fail > 0) ? 1 : 0;
}
