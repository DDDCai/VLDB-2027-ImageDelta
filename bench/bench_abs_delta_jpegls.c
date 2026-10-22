/**
 * bench_abs_delta_jpegls.c - JPEG-LS 恢复像素绝对差量分布统计
 *
 * 语义: 逐 .jls 冷解码 (三平面 JPEG-LS 解码, 与 method_jpegls_restore
 *       同款解析), 在 "原 JPEG head 重编码之前" 的解码还原像素上与原图
 *       比较 |Δ| —— 重编码 (用原 JPEG head 重压缩) 会造成像素二次损失,
 *       统计绝不能在重编码后的图上做。iqa 亦在得到解码还原像素的当下
 *       直接计算 (iqa 工具同款实现, 还原像素 Y 平面 vs 原图解码 Y 平面),
 *       免去重编码/落盘/再解码 —— 重编码的二次像素损失不进入 iqa 口径。
 *
 *   -r 恢复时延 summary (可选): 逐图计时样本 = 读取 + 解析 + 三平面解码,
 *       即 "得到重编码前解码还原像素" 为止 —— 不含原图解码 / |Δ| 统计 /
 *       iqa, 无重编码与落盘 (旧口径为解码与重编码落盘两段之和); summary
 *       格式不变 (与 bench_restore_pxdedup 相同: 含 base / 不含 base 两段)。
 *   -q/-Q/-t 内联 iqa (可选): 每解码一个 .jls 得到还原像素, 立刻计算该图
 *       各方法分值; 回退文件 (内容为原 JPEG 字节, 恢复 = 直接使用原文件)
 *       与原图逐位一致, 不进入 iqa 打分样本, 在含 base 口径按无损计入
 *       (base = 总图片数 - JPLS 恢复图片数, 同旧流程 iqa.sh -b 反推)。
 *
 * 口径:
 *   - JPLS 文件 (magic 匹配): Y/Cb/Cr 三平面分别 JPEG-LS 解码, 与原图
 *     raw YCbCr 解码像素 (jpeg_decode_to_pixels, 与压缩端像素管道同源)
 *     逐像素比较 |Δ|; 恢复像素误差由 JPEG-LS 标准保证 |Δ| <= NEAR
 *     (编码输入像素域), 本 bench 实测其在 [0,NEAR] 上的分布形状。
 *   - 回退文件 (压缩端未减小/灰度/解码失败, 内容为原 JPEG 字节, magic
 *     不匹配): 恢复 = JPEG 解码出像素 (统一口径 "恢复 = 解码出像素"),
 *     实测其解码时延并计入 [含 base] 与 [仅 fallback] 段 (不再按 0ms
 *     计); 像素与原图逐位一致, |Δ| 仍按全零差量纳入分布, 保证覆盖全部
 *     .jls 产物, 不因回退产生选择偏差 (回退张数单独计数 fallback_count)。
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
 *               JPEG-LS 逐图独立重压缩, 无引用链) + 附加列
 *               "restore_ms,is_fallback[,score_<方法>...]" (时延/回退
 *               标记/逐图 iqa 分值, 供 jls.sh -j 并行分片经
 *               merge_bench.py 精确合并; 回退行 restore_ms 为实测
 *               JPEG 解码到像素的耗时, score 列留空)
 *   -g csv:     直方图 "abs_diff,count_y,count_all" (0..255 全行, 供画
 *               分布图; 两口径聚合全部成功比较图)
 *   -Q iqa:     逐方法 iqa 输出 (文件格式与 iqa.sh 汇总一致: 头部说明 +
 *               均值/质量分段 + 两节箱线图数据), 在重编码前解码还原像素
 *               上直接计算, 不落盘恢复 jpg
 *
 * 用法:
 *   bin/bench_abs_delta_jpegls -d <jls数据集目录|单个.jls> \
 *       -i <原图数据集目录> [-r <时延summary>] [-s <summary>] \
 *       [-c <逐图csv>] [-g <直方图csv>] [-w <预热遍数>] \
 *       [-q <iqa方法>[,<iqa方法>]] [-Q <iqa输出路径模板>] [-t <总图片数>]
 *
 *   -r 时延统计: 每张图实测 "从该文件得到像素所需时间":
 *               JPLS = 三平面解码到像素; 回退文件 = JPEG 解码到像素。
 *               三段: [含 base] / [不含 base] (nonbase_) / [仅 fallback]
 *               (fallback_)
 *   -q/-Q/-t:   -q iqa 方法 (仅 psnr|ssim; alex/vgg/squeeze 需落盘恢复图
 *               + torch, 与像素级直评流程不兼容); -Q 输出路径模板 (%s =
 *               方法名代入, 如 ".../iqa_results/near9/%s/summary.txt");
 *               -t 数据集总图片数 (iqa 含 base 口径: base = 总图片数 -
 *               JPLS 恢复图片数, 按无损计入, 同 iqa.sh -b 语义)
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
#include <math.h>

/* iqa 工具的像素级 PSNR/SSIM (iqa/iqa_psnr.c, iqa/iqa_ssim.c, 链入本
 * bench, 见 Makefile): 与 bin/iqa 同一实现。iqa 对恢复 jpg/原图 jpg 做
 * 灰度 (JCS_GRAYSCALE) 解码后逐像素计算 —— JPEG 灰度解码输出即 Y 平面
 * 样本, 故直接传入还原像素 / 原图解码像素的 Y 平面, 口径一致 */
extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int w, int h);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int w, int h);

#define JPEGLS_MAGIC       0x534C504A  /* "JPLS" LE (与 method_jpegls*.c 一致) */
#define JPEGLS_HEADER_SIZE 29

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];        /* -i 原图数据集根目录 */
static char g_cmp_dir[BENCH_PATH_MAX];         /* jls 数据集目录 (iqa 输出说明用) */

/* ---- 计数 ---- */
static size_t g_cmp_total    = 0;  /* 收集到的 jls 数 */
static size_t g_restore_ok   = 0;  /* 解码成功 */
static size_t g_restore_fail = 0;  /* 读取/解析/解码失败 */
static size_t g_compare_ok   = 0;  /* 完成逐像素比较 */
static size_t g_compare_fail = 0;  /* 原图缺失/解码失败/维度不匹配 */
static size_t g_fallback     = 0;  /* 回退文件 (按全零差量纳入) */
static size_t g_jpls_ok      = 0;  /* JPLS 被压缩图解码成功 (iqa 恢复图片数) */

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

/* ---- 恢复时延样本 (-r 登记, 统一口径: "从该文件得到像素所需时间") ----
 * JPLS 被压缩图: 读文件 + 解析 + 三平面解码出像素;
 * 回退文件 (内容为原 JPEG 字节): 读文件 + JPEG 解码出像素, 同样实测
 * (不再按 0ms 计), 另入归因数组供 [仅 fallback] 段。
 * [含 base] = 两类全部实测; [不含 base] = 仅 JPLS 被压缩图。 */
static double *g_restore_ms   = NULL;  /* JPLS 逐图样本 (main 按 jls 总数分配) */
static size_t  g_ns_r         = 0;     /* JPLS 已登记样本数 */
static double *g_fallback_ms  = NULL;  /* 回退文件样本 (JPEG 解码到像素) */
static size_t  g_ns_fb        = 0;     /* 回退已登记样本数 */
static double  g_restore_sum  = 0.0;   /* 全部实测样本总和 (ms, 供 throughput) */

static void add_restore_sample(double ms)
{
    if (!g_restore_ms || g_ns_r >= g_cmp_total)
        return;
    g_restore_ms[g_ns_r++] = ms;
    g_restore_sum += ms;
}

static void add_fallback_sample(double ms)
{
    if (!g_fallback_ms || g_ns_fb >= g_cmp_total)
        return;
    g_fallback_ms[g_ns_fb++] = ms;
    g_restore_sum += ms;
}

/* ---- 内联 iqa (-q/-Q/-t): 解码还原像素上直接计算 (见文件头说明;
 *      回退文件不进入打分样本, 在含 base 口径按无损计入) ---- */
#define IQA_NMETHODS 2                            /* [0]=psnr [1]=ssim */
static int    g_iqa_on[IQA_NMETHODS]      = {0, 0};
static double *g_iqa_scores[IQA_NMETHODS] = {NULL, NULL};  /* 每图分值 */
static size_t g_iqa_ns[IQA_NMETHODS]      = {0, 0};
static long   g_total_imgs = 0;              /* -t 数据集总图片数 */
static char   g_iqa_tpl[BENCH_PATH_MAX * 2] = "";  /* -Q 输出路径模板 */

/* ---- 逐图 CSV 附加列 (-j 并行分片合并用, 见文件头 -c 说明):
 *      process_one 记当前图恢复时延, iqa_score_record 记当前图分值,
 *      compare_and_accumulate 写行时一并落盘 (merge_bench.py 据此
 *      重算时延/iqa 分位, 与单实例逐位一致) ---- */
static double g_cur_restore_ms = 0.0;          /* 当前图恢复时延 (ms) */
static double g_cur_score[IQA_NMETHODS]  = {0.0, 0.0};  /* 当前图 iqa 分值 */
static int    g_cur_scored[IQA_NMETHODS] = {0, 0};     /* 当前图是否打分 */

/* 方法表: 阈值/分段/完美值与 iqa 工具及 iqa.sh 完全一致
 *   psnr: 失真 < 20 dB; 较差 < 30, 中等 [30,40), 达标 >= 40; 完美 100 (封顶)
 *   ssim: 失真 < 0.8;   较差 < 0.9, 中等 [0.9,0.95), 达标 >= 0.95; 完美 1 */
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
    { "ssim",  0.8, "0.8",   0.9,  0.95,  1.0,  "1",      ""    },
};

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
 *  iqa 计分: 解码还原像素 Y 平面 vs 原图解码 Y 平面 (planes 布局 =
 *  Y(n_y)+Cb+Cr 连续, 首段即 Y 平面, 与 image_t->data 一致)。
 *  planes == NULL (回退文件) 不进入打分样本 —— 内容为原 JPEG 字节,
 *  恢复 = 直接使用原文件, 语义即 base, 在含 base 口径按无损计入
 * ============================================================ */
static void iqa_score_record(const image_t *orig, const uint8_t *planes)
{
    /* 每图先清"已打分"标记 (回退文件全 0, csv score 列留空) */
    for (int m = 0; m < IQA_NMETHODS; m++)
        g_cur_scored[m] = 0;
    if (planes == NULL)
        return;
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m] || g_iqa_ns[m] >= g_cmp_total) continue;
        g_cur_score[m] =
            (m == 0) ? iqa_psnr(orig->data, planes, orig->width, orig->height)
                     : iqa_ssim(orig->data, planes, orig->width, orig->height);
        g_cur_scored[m] = 1;
        g_iqa_scores[m][g_iqa_ns[m]] = g_cur_score[m];
        g_iqa_ns[m]++;
    }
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

    /* ---- 内联 iqa (-q): 解码还原像素 Y 平面 vs 原图解码 Y 平面;
     * 回退文件 (planes == NULL) 不打分, 语义即 base (见 iqa_score_record)。
     * 先于 csv 行写出: score 列需要本图分值 ---- */
    iqa_score_record(orig, planes);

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
            /* depth 恒 0: JPEG-LS 逐图独立重压缩, 无引用链。
             * 尾部附加列 (restore_ms/is_fallback/score_*) 供 -j 并行分片
             * 经 merge_bench.py 精确合并 (时延/iqa 分位从逐图样本重算);
             * 回退文件 restore_ms = JPEG 解码到像素的实测耗时,
             * score 列留空, 语义即 base */
            fprintf(g_csvf, "%s,%d,%zu,%.6f,%d,%.6f,%.8f,%.6f,%d,%.3f,%d",
                    rel, 0, n_y, mean_y, max_y, p99_y,
                    n_y ? (double)(n_y - zero_y) / (double)n_y : 0.0,
                    mean_all, max_all, g_cur_restore_ms, planes ? 0 : 1);
            for (int m = 0; m < IQA_NMETHODS; m++) {
                if (!g_iqa_on[m]) continue;
                /* %.6f: 高精度存储, 分片合并 (merge_bench.py) 重算分位
                 * 与单实例内存全精度统计的显示差降到 1e-4 位以下 */
                if (g_cur_scored[m]) fprintf(g_csvf, ",%.6f", g_cur_score[m]);
                else                 fprintf(g_csvf, ",");
            }
            fputc('\n', g_csvf);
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
 *  恢复时延样本 (-r) 统一口径 "从该文件得到像素所需时间":
 *    JPLS  = 读取 + 解析 + 三平面解码出像素;
 *    回退  = 读取 + JPEG 解码出像素 (实测, 不再按 0ms)。
 *  原图解码 / |Δ| 比较 / iqa 不计时, 无重编码与落盘。
 *  返回 0 成功 (完成比较或全零记录), -1 失败 (解码/解析错误)
 * ============================================================ */
static int process_one(const bench_ent_t *e)
{
    const char *rel = e->rel;

    double t0 = bench_now_ms();   /* 计时段起 (csv restore_ms 列需要, 无条件计时) */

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
        /* ---- 回退文件: 内容为原 JPEG 字节 (压缩端未减小/灰度/解码失败)。
         *     统一恢复口径 = 解码出像素: 这里对回退 JPEG 字节做一次完整
         *     JPEG 解码 (止于像素产出), 时延实测并计入 [含 base] 与
         *     [仅 fallback] 段 (不再按 0ms 计)。像素与原图逐位一致,
         *     |Δ| 仍按全零记录 (不重复做原图比对, iqa 语义仍为 base)。 ---- */
        g_fallback++;
        image_t *fb = NULL;
        int fb_ok = (jpeg_decode_to_pixels(data, size, &fb) == 0 && fb != NULL);
        /* 时延止于像素产出 (读文件 + 魔数判定 + JPEG 解码) */
        g_cur_restore_ms = bench_now_ms() - t0;
        if (fb) image_destroy(fb);
        if (!fb_ok)
            fprintf(stderr, "[bench] 回退 .jls 的 JPEG 解码失败, 按已耗时计入: %s\n",
                    e->abs);
        if (g_restore_ms)
            add_fallback_sample(g_cur_restore_ms);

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
    g_jpls_ok++;   /* JPLS 被压缩图解码成功 (iqa 口径的恢复图片数) */

    /* ---- 时延采样: 此刻 = 得到重编码前解码还原像素的时刻 (原图解码
     * / |Δ| 比较 / iqa 均在此之后, 不计入时延) ---- */
    g_cur_restore_ms = bench_now_ms() - t0;
    if (g_restore_ms)
        add_restore_sample(g_cur_restore_ms);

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
             * 原图错配 → 跳过比较 (口径同 compare_fail) */
            g_compare_fail++;
            fprintf(stderr, "[bench] 像素维度不匹配 (还原 %ux%u/%ux%u vs 原图 "
                            "%dx%d/%dx%d), 跳过比较: %s\n",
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

    /* 跳过重编码与落盘: 统计口径止于重编码前解码还原像素, 编码/写盘
     * 纯属开销; jpeg_q 仅为格式字段, 不再使用 */
    (void)jpeg_q;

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

/* 恢复时延 summary: 含 base / 不含 base / 仅 fallback 三段 key=value。
 * 统一时延口径 = "从该文件得到像素所需时间":
 *   JPLS 被压缩图 = 读文件 + 解析 + 三平面解码出像素;
 *   回退文件 = 读文件 + JPEG 解码出像素 (实测, 不再 0ms);
 *   [含 base] 全体 = 两类全部实测; [不含 base] 仅 JPLS; [仅 fallback] 归因。
 * total_ 系列与 throughput 为全部实测样本汇总。 */
static int restore_summary_save(const char *path,
                                const bench_box_t *b_with,     /* 可 NULL */
                                const bench_box_t *b_without,  /* 可 NULL */
                                const bench_box_t *b_fallback, /* 可 NULL */
                                int fail, size_t ok_all,
                                size_t ok_fb, int fail_fb, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_abs_delta_jpegls 恢复时延统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\" (无重编码与落盘,\n");
    fprintf(f, "#   不含原图解码 / |Δ| 统计 / iqa); wall_s/总耗时含统计与 iqa 开销\n");
    if (b_with) {
        fprintf(f, "# [含 base] 全体 = JPLS 被压缩图 + 回退文件, 全部实测\n");
        bench_box_save_block(f, b_with, "", fail + fail_fb, wall_s);
        fprintf(f, "fallback_count=%zu\n", g_fallback);
    }
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_all);
    fprintf(f, "jpls_images=%zu\n", ok_all - ok_fb);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ok_all / wall_s : 0.0);
    if (b_without) {
        fprintf(f, "# [不含 base] 仅 JPLS 被压缩图的单图恢复时延 (键名加 nonbase_ 前缀)\n");
        bench_box_save_block(f, b_without, "nonbase_", fail, wall_s);
    }
    if (b_fallback) {
        fprintf(f, "# [仅 fallback] 仅回退文件 (内容为原 JPEG 字节) 的 JPEG 解码到像素\n");
        fprintf(f, "#   (键名加 fallback_ 前缀; 归因段)\n");
        bench_box_save_block(f, b_fallback, "fallback_", fail_fb, wall_s);
        fprintf(f, "fallback_images=%zu\n", ok_fb);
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

/* ============================================================
 *  内联 iqa 输出 (-q): 文件格式与 iqa.sh 汇总一致 (头部说明 +
 *  均值/质量分段 + 两节箱线图数据), 计算已在解码循环内逐图完成。
 *  口径: 打分样本 = JPLS 被压缩图 (回退文件不打分); 恢复图片数 =
 *  g_jpls_ok (同旧流程恢复目录只含被压缩图), base = 总图片数 -
 *  恢复图片数, 含 base 口径按无损计入 (同 iqa.sh -b 反推)
 * ============================================================ */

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

    /* base 图数 (含 base 口径): 总图片数 - JPLS 恢复图片数 (同 iqa.sh -b) */
    long base_n = 0;
    if (g_total_imgs > 0) {
        long b = g_total_imgs - (long)g_jpls_ok;
        base_n = b > 0 ? b : 0;
    }

    /* 零打分样本 (如 NEAR=0 全部回退, 无 JPLS 被压缩图) 不视为错误:
     * 含 base 口径仍有意义 (base 全部按无损计入), 照常写出 iqa 文件;
     * 仅当连 base 都没有 (未给 -t 或总数为 0) 时跳过输出 (非致命) */
    if (ns == 0 && base_n == 0) {
        fprintf(stderr, "[bench] iqa (%s): 无打分样本且无 base 图 (未给 -t 或"
                        "总图片数为 0), 跳过输出: %s\n", md->name, path);
        return 0;
    }

    /* 升序副本 (psnr > 100 dB 封顶为 100, 与 iqa.sh 一致); 失真样本恒为
     * 前缀段 (封顶只影响 >100 的值, 不落入失真区间), 失真值明细直接取之 */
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
    fprintf(f, "  IQA 评估 (重编码前解码还原像素直评, 不落盘恢复图)\n");
    fprintf(f, "============================================================\n");
    fprintf(f, "  方法:        %s\n", md->name);
    fprintf(f, "  input 目录:  %s (jls 数据集; 解码还原像素直接评估)\n", g_cmp_dir);
    fprintf(f, "  original 目录: %s\n", g_orig_dir);
    fprintf(f, "  文件数量:    %zu\n", g_jpls_ok);
    if (g_total_imgs > 0) {
        fprintf(f, "  base 图数:   %ld (仅作 base 的回退图 (保留原 JPEG 字节) 与未压缩图,\n",
                base_n);
        fprintf(f, "               按无损计入含 base 口径; 来源: -t %ld (总图片数) - "
                   "%zu (JPLS 恢复图片数) = %ld)\n",
                g_total_imgs, g_jpls_ok, base_n);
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
        fprintf(f, "  均值 (全部 0 文件): N/A (无打分样本: 全部 .jls 为回退文件"
                   " —— 未真正压缩, 无失真)\n");
        fprintf(f, "  排除完全一致后无差异样本\n");
    }
    fprintf(f, "  质量分段:\n");
    fprintf(f, "    较差 (%s < %.2f)          : %zu 张\n", md->name, md->mid_thr, bad);
    fprintf(f, "    中等 (%.2f ≤ %s < %.2f) : %zu 张\n",
            md->mid_thr, md->name, md->good_thr, mid_cnt);
    fprintf(f, "    达标 (%s ≥ %.2f)         : %zu 张\n", md->name, md->good_thr, good_cnt);
    fprintf(f, "  完全一致 (等于 %.2f): %zu 张\n", md->perfect, perfect_cnt);

    /* ---- 口径一: 仅被压缩 (JPLS) 图 ---- */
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
        fprintf(f, "  base 图数来源: -t %ld (总图片数) - %zu (JPLS 恢复图片数) = %ld\n",
                g_total_imgs, g_jpls_ok, base_n);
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
    printf("用法: bin/bench_abs_delta_jpegls -d <jls目录|单个.jls> -i <原图数据集目录>\n"
           "          [-r <时延summary>] [-s <summary>] [-c <逐图csv>]\n"
           "          [-g <直方图csv>] [-w <预热遍数>]\n"
           "          [-q <iqa方法>[,...]] [-Q <iqa输出路径模板>] [-t <总图片数>]\n"
           "  逐 .jls 三平面 JPEG-LS 解码, 在重编码之前解码还原像素上统计与\n"
           "  原图的 |Δ| 分布 (像素级直方图 + 按图箱线图); 回退文件按全零差量\n"
           "  纳入分布; 跳过重编码与落盘, -r 输出恢复时延 summary\n"
           "  (统一口径 \"从该文件得到像素所需时间\": 含 base / 不含 base /\n"
           "  仅 fallback 三段; 回退文件 JPEG 解码出像素并实测, 不再 0ms),\n"
           "  -q 在解码还原像素 Y 平面上直接计算 iqa (仅 psnr|ssim, 回退文件\n"
           "  不打分, 在含 base 口径按无损计入); -c 逐图 csv 行尾附加\n"
           "  restore_ms/is_fallback/score 列 (供 jls.sh -j 并行分片合并)\n");
    exit(0);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *orig = NULL;
    const char *restore_sum = NULL;
    const char *sum = NULL, *csv = NULL, *hist = NULL;
    const char *iqa_raw = NULL, *iqa_tpl = NULL;
    int warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig = argv[++i];
        else if (strcmp(argv[i], "-r") == 0 && i + 1 < argc) restore_sum = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) hist = argv[++i];
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) iqa_raw = argv[++i];
        else if (strcmp(argv[i], "-Q") == 0 && i + 1 < argc) iqa_tpl = argv[++i];
        else if (strcmp(argv[i], "-t") == 0 && i + 1 < argc) g_total_imgs = atol(argv[++i]);
        else usage();
    }
    if (!input || !orig || warm < 0 || g_total_imgs < 0) usage();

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
    if (snprintf(g_cmp_dir, sizeof(g_cmp_dir), "%s", input) >= (int)sizeof(g_cmp_dir)) {
        fprintf(stderr, "[bench] jls 目录路径过长: %s\n", input);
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
    printf("[bench] 跳过重编码与落盘 (不产出恢复 jpg)\n");
    if (restore_sum)
        printf("[bench] 恢复时延: 每张图实测 \"从该文件得到像素所需时间\" "
               "(不含原图解码/统计/iqa),\n"
               "[bench]       回退文件同样 JPEG 解码出像素并计时 "
               "(含 base / 不含 base / 仅 fallback 三段)\n");
    if (g_iqa_on[0] || g_iqa_on[1])
        printf("[bench] 内联 iqa (%s%s%s): 重编码前解码还原像素 Y 平面 vs 原图解码 "
               "Y 平面, 不落盘恢复图\n",
               g_iqa_on[0] ? "psnr" : "",
               (g_iqa_on[0] && g_iqa_on[1]) ? "+" : "",
               g_iqa_on[1] ? "ssim" : "");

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
    if (restore_sum) {
        g_restore_ms  = malloc(g_cmp_total * sizeof(double));
        g_fallback_ms = malloc(g_cmp_total * sizeof(double));
        if (!g_restore_ms || !g_fallback_ms) {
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
                      "nonzero_ratio_y,mean_abs_all,max_abs_all"
                      ",restore_ms,is_fallback");
        for (int m = 0; m < IQA_NMETHODS; m++)
            if (g_iqa_on[m])
                fprintf(csvf, ",score_%s", IQA_META[m].name);
        fprintf(csvf, "\n");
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
    printf("[bench] 解码: ok %zu / fail %zu (回退 %zu, JPLS %zu); 比较: ok %zu / "
           "fail %zu; 总耗时 %.1fs\n",
           g_restore_ok, g_restore_fail, g_fallback, g_jpls_ok,
           g_compare_ok, g_compare_fail, wall_s);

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

    /* ---- 恢复时延 (-r): 统一 "从该文件得到像素所需时间" ----
     * [含 base] = JPLS 解码 + 回退文件 JPEG 解码, 全部实测;
     * [不含 base] = 仅 JPLS 被压缩图; [仅 fallback] = 仅回退文件。 */
    if (g_restore_ms) {
        int fail = (int)g_restore_fail;
        bench_box_t box_with, box_without, box_fb;
        int have_without = (g_ns_r > 0) &&
                           bench_box_compute(g_restore_ms, g_ns_r, &box_without) == 0;
        int have_fb = (g_ns_fb > 0) &&
                      bench_box_compute(g_fallback_ms, g_ns_fb, &box_fb) == 0;
        int have_with = 0;
        double *with = NULL;
        if (g_ns_r + g_ns_fb > 0)
            with = malloc((g_ns_r + g_ns_fb) * sizeof(double));
        if (with) {
            if (g_ns_r > 0)
                memcpy(with, g_restore_ms, g_ns_r * sizeof(double));
            if (g_ns_fb > 0)
                memcpy(with + g_ns_r, g_fallback_ms, g_ns_fb * sizeof(double));
            have_with = bench_box_compute(with, g_ns_r + g_ns_fb, &box_with) == 0;
        }
        if (have_with)
            bench_box_print_tag("含 base (JPLS + 回退)", &box_with, 0, fail,
                                g_restore_sum / 1e3);
        if (have_without)
            bench_box_print_tag("不含 base (仅 JPLS)", &box_without, 0, fail,
                                g_restore_sum / 1e3);
        if (have_fb)
            bench_box_print_tag("仅 fallback (JPEG 解码到像素)", &box_fb, 0, 0,
                                g_restore_sum / 1e3);
        if (restore_sum && (have_with || have_without || have_fb)) {
            if (restore_summary_save(restore_sum,
                                     have_with ? &box_with : NULL,
                                     have_without ? &box_without : NULL,
                                     have_fb ? &box_fb : NULL,
                                     fail, g_ns_r + g_ns_fb,
                                     g_ns_fb, 0,
                                     g_restore_sum / 1e3) == 0)
                printf("[bench] 恢复时延统计 (得到像素为止): %s"
                       " (含 base / 不含 base / 仅 fallback 三段)\n", restore_sum);
            else
                rc = 1;
        }
        if (have_with)    bench_box_free(&box_with);
        if (have_without) bench_box_free(&box_without);
        if (have_fb)      bench_box_free(&box_fb);
        free(with);
    }

    /* ---- 内联 iqa 输出 (-q): 逐方法一份, 路径模板 %s = 方法名 ---- */
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m]) continue;
        char path[BENCH_PATH_MAX * 2];
        snprintf(path, sizeof(path), g_iqa_tpl, IQA_META[m].name);
        if (save_iqa_file(path, m, wall_s) == 0)
            printf("[bench] iqa (%s): %zu 图%s, 输出 %s\n",
                   IQA_META[m].name, g_iqa_ns[m],
                   g_iqa_ns[m] == 0 ? " (全部为回退文件, 仅含 base 口径)" : "",
                   path);
        else
            rc = 1;
    }

    if (sum) {
        if (save_summary(sum, wall_s) == 0)
            printf("[bench] 统计汇总: %s\n", sum);
        else
            rc = 1;
    }

    free(g_s_mean_y); free(g_s_max_y); free(g_s_p99_y);
    free(g_s_mean_all); free(g_s_max_all);
    free(g_restore_ms); free(g_fallback_ms);
    for (int m = 0; m < IQA_NMETHODS; m++) free(g_iqa_scores[m]);
    /* 解码失败 / 无有效统计样本时以非 0 退出 (实验脚本 set -e 感知) */
    return (rc != 0 || g_restore_fail > 0) ? 1 : 0;
}
