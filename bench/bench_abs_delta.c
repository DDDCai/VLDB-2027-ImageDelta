/**
 * bench_abs_delta.c - 恢复像素绝对差量分布统计 (compass pixel 模式实验)
 *
 * 语义: 逐 .cmp 调用 restore_run 单文件入口 (与 bench_restore 同款冷恢复:
 *       链上中间 base 走内存产物直传不落盘, rset 每 run 独立重建, 调用间
 *       无跨图去重)。与 bench_restore 的两点不同:
 *
 *   1. 跳过重编码与落盘 (g_restore_write_top = 0): 统计口径是 "重编码
 *      之前的内存还原像素" (解压差量 → base像素+diff → 还原像素), 重压缩
 *      会造成像素二次损失, 编码/写盘对统计纯属开销 —— 恢复在统计完成时
 *      即结束, 不产出任何恢复 jpg。iqa 亦在得到还原像素的当下直接计算
 *      (iqa 工具同款实现, 还原像素 Y 平面 vs 原图解码 Y 平面), 免去
 *      重编码/落盘/再解码 —— 重压缩的二次像素损失不进入 iqa 口径。
 *   2. restore_stats_hook 在每张顶层图恢复成功后收到还原产物, 与原图像
 *      (数据集原始 jpg 经 jpeg_decode_file_to_pixels 的 raw YCbCr 解码,
 *      与压缩端像素管道/iqa ground truth 同源) 逐像素比较 |Δ|。
 *      SQ/旋转路径产物即还原像素; DCT_SUB 无损产物 (auto/dct 模式) 只
 *      重建 DCT 系数, 由 g_restore_decode_top_pixels 在恢复端继续 IDCT
 *      出三平面像素后才回调 —— 时延含 IDCT (真正止于得到像素), |Δ| 与
 *      iqa 都在真实像素上实测 (不再按全零差量/无损常量假设);
 *      仅当 DCT→像素解码失败时才退回 "按字节级无损记全零" 的兜底。
 *
 * 统计 (全部指标按所有样本计算, 不做离群点检测与剔除):
 *   [像素级] 全部成功比较图聚合, |Δ| ∈ [0,255] 整数, 256-bin 精确直方图,
 *            分位数由直方图直接求得 (0 基秩查直方图 + 线性插值, 与
 *            numpy.percentile/R type-7 一致, 无需存储逐像素样本):
 *              Y 平面   = pixel 模式差量作用平面 (主口径);
 *              全平面   = Y+Cb+Cr (色度在 pixel 模式下来自 kept 原始
 *                         DCT, 与原图逐位一致, 作对照口径)。
 *            每口径含: min/P1/P10/Q1/中位/Q3/P90/P99/P99.9/max/均值/IQR/
 *            零差占比/非零差占比/非零差均值。
 *   [按图级] 每图 mean|Δ|_y / max|Δ|_y / P99|Δ|_y 为样本, 跨图箱线图
 *            统计 (bench_common 同款线性插值分位数)。
 *   口径: 仅被压缩 cmp 的恢复像素; 仅作 base 的未压缩图无差量 (差量恒 0),
 *   不进入分布 (cmp 数量由压缩统计的 "总图片数 ... base: N" 侧写)。
 *
 * 恢复时延 (-r): 统一口径 = "从该文件得到像素所需时间"。
 *   - cmp: 逐图样本 = 像素产出时刻 - 单次 restore_run 起始时刻, 即
 *     "得到重编码前还原像素" 为止 (cmp 读取/解析、base 链内存重建、
 *     差量回填; DCT_SUB 产物另加 IDCT 到像素, 见 g_restore_decode_top_
 *     pixels; 不含原图解码 / |Δ| 统计 / iqa, 无重编码与落盘);
 *   - .jls 有损 base: 三平面 CharLS 解码耗时 (止于像素);
 *   - .jxl 无损 base: JXL 解码出整张图像素的耗时;
 *   - 未进入输出、保留在原数据集的 base 图: 从原 JPEG 解码出像素并实测
 *     (不再按 0ms 计), 单独归入 [仅 base] 段;
 *   - [含 base] = cmp + base 产物 + 保留原图, 全部实测;
 *     [不含 base] = cmp + base 产物。
 *
 * 输出:
 *   -s summary: key=value 箱线图统计 (计数 / Y / 全平面 / 按图三组)
 *   -c csv:     逐图明细 "rel,depth,pixels,mean_y,max_y,p99_y,
 *               nonzero_ratio_y,mean_all,max_all" (depth = 差量链层数,
 *               口径同 bench_restore §7.7, 未知为 -1)
 *   -g csv:     直方图 "abs_diff,count_y,count_all" (0..255 全行, 供画
 *               分布图; 两口径聚合全部成功比较图)
 *   -r summary: 恢复时延箱线图统计 (bench_box_save 同格式, 与 bench_restore
 *               / bench_restore_recompress 可直接比较; 时延口径见上)
 *   -Q iqa:     逐方法 iqa 输出 (文件格式与 iqa.sh 汇总一致: 头部说明 +
 *               均值/质量分段 + 两节箱线图数据), 在重编码前还原像素上
 *               直接计算, 不落盘恢复图; DCT_SUB 无损路径按无损常量计入
 *
 * 用法:
 *   bin/bench_abs_delta -d <cmp数据集目录|单个.cmp> -i <原图数据集目录> \
 *       [-l|-j] [-b <回退保留原图张数>] [-r <时延summary>] \
 *       [-C <时延逐样本csv>] [-s <summary>] [-c <逐图csv>] \
 *       [-g <直方图csv>] [-w <预热遍数>] \
 *       [-q <iqa方法>[,<iqa方法>]] [-Q <iqa输出路径|含%s模板>] [-t <总图片数>]
 *
 *   -l/.jls:    收集 .jls 有损 base (--base-codec jpegls 模式): 三平面
 *               CharLS 冷解码 vs 原图, |Δ| 与 cmp 同池计入非base 分布,
 *               iqa 正常打分, 时延实测归入 [仅 jls] 段
 *   -j/.jxl:    收集 .jxl 无损 base (--jxl-base 模式): JXL 解码出整图
 *               像素, 与原图逐位一致, 不参与 |Δ| 统计, iqa 按无损常量
 *               精确计入, 时延实测归入 [仅 jxl] 段
 *   -r 时延统计: 恢复时延 (ms) 箱线图统计, 每张图止于得到像素;
 *               [含 base] = cmp + base 产物 + 保留原图 (全部实测),
 *               [不含 base] = nonbase_ 前缀, [仅 base] = base_ 前缀;
 *               保留原图优先取 <压缩输出>/base_images.txt, 无清单时按
 *               -b 张数在 -i 原图目录做差集, 逐张 JPEG 解码出像素并计时;
 *               -C 输出逐样本明细 csv ("cmp,depth,rep,ms")
 *   -q/-Q/-t:   -q iqa 方法 (仅 psnr|ssim; alex/vgg/squeeze 需落盘恢复图
 *               + torch, 与像素级直评流程不兼容); -Q 输出路径, 含 %s 时按
 *               模板以方法名代入 (如 ".../iqa_results/q10/%s/summary.txt"),
 *               单方法时也允许直接给具体文件路径;
 *               -t 数据集总图片数 (iqa 含 base 口径: base = 总图片数 -
 *               恢复图片数, 按无损计入, 同 iqa.sh -b 语义)
 *   -w 预热: 把 cmp 目录与原图目录全部文件读入 page cache (统计吞吐
 *            口径含原图解码, 两边都预热才剔得净冷盘噪声; 默认 0 不预热)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/jpegls_codec.h"
#include "common/jxl_codec.h"
#include "omp_threads.h"
#include "bench_common.h"
#include <math.h>

/* iqa 工具的像素级 PSNR/SSIM (iqa/iqa_psnr.c, iqa/iqa_ssim.c, 链入本
 * bench, 见 Makefile): 与 bin/iqa 同一实现。iqa 对恢复 jpg/原图 jpg 做
 * 灰度 (JCS_GRAYSCALE) 解码后逐像素计算 —— JPEG 灰度解码输出即 Y 平面
 * 样本, 故直接传入还原像素 / 原图解码像素的 Y 平面, 口径一致 */
extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int w, int h);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int w, int h);

/* ---- 全局配置 (main 解析) ---- */
static char g_orig_dir[BENCH_PATH_MAX];        /* -i 原图数据集根目录 */
static char g_cmp_dir[BENCH_PATH_MAX];         /* cmp 数据集目录 (iqa 输出说明用) */
static int  g_jls_mode = 0;                    /* -l: 收集并统计 .jls 有损 base */
static int  g_jxl_mode = 0;                    /* -j: 收集 .jxl 无损 base (解码实测时延, iqa 满分) */

/* ---- 计数 ---- */
static size_t g_cmp_total     = 0;  /* 收集到的 cmp 数 */
static size_t g_jls_total     = 0;  /* 收集到的 .jls 有损 base 数 (-l) */
static size_t g_restore_ok    = 0;  /* restore_run 成功 */
static size_t g_restore_fail  = 0;  /* restore_run 失败 */
static size_t g_compare_ok    = 0;  /* 完成逐像素比较 */
static size_t g_compare_fail  = 0;  /* 原图缺失/解码失败/维度不匹配 */
static size_t g_compare_dct   = 0;  /* 产物既无像素也无 DCT (异常), 跳过 */
static size_t g_jxl_ok        = 0;  /* .jxl 无损 base 解码成功 (-j) */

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

/* ---- 恢复时延样本 (-r 登记, 统一口径: "从该文件得到像素所需时间") ----
 * 实测样本分三类:
 *   LAT_KIND_CMP  cmp 逐图冷恢复 (钩子入口采样, 止于得到还原像素);
 *   LAT_KIND_ART  base 产物图 (.jls/.jxl 冷解码), 另入归因数组供
 *                 [仅 jls/jxl] 段;
 *   LAT_KIND_BASE 未进入输出、保留在原数据集的 base 图: 从原 JPEG 解码
 *                 出像素并实测 (不再按 0ms 计), 另入归因数组供 [仅 base]。
 * [含 base] = 三类全部实测; [不含 base] = cmp + art。 */
#define LAT_KIND_CMP   0
#define LAT_KIND_ART   1
#define LAT_KIND_BASE  2

static double *g_restore_ms  = NULL;   /* 全部实测样本 */
static double *g_ms_art      = NULL;   /* 仅 base 产物图样本 (-l: .jls / -j: .jxl) */
static double *g_ms_base     = NULL;   /* 仅保留原图 JPEG 解码样本 */
static size_t  g_ns_r        = 0;      /* 全部实测样本数 */
static size_t  g_ns_art      = 0;      /* base 产物图样本数 */
static size_t  g_ns_base     = 0;      /* 保留原图样本数 */
static size_t  g_lat_cap     = 0;      /* 样本数组容量 = 输出条目 + 保留原图 */
static double  g_restore_sum = 0.0;    /* 全部实测样本总和 (ms, 供 throughput) */
static double  g_img_t0      = 0.0;    /* main 每图恢复前设置 (钩子采样基准) */
static long    g_base_imgs   = 0;      /* -b 保留原图张数 (定位差集/一致性校验) */
static size_t  g_base_ok     = 0;      /* 保留原图解码成功数 */
static size_t  g_base_fail   = 0;      /* 保留原图解码失败数 */
static FILE   *g_lcsvf       = NULL;   /* -C 时延逐样本 csv (main 打开, 逐样本追加) */
static int     g_fail_art    = 0;      /* base 产物图解码失败数 (归因段 fail) */

static void add_restore_sample(double ms, int kind)
{
    if (!g_restore_ms || g_ns_r >= g_lat_cap)
        return;
    g_restore_ms[g_ns_r++] = ms;
    g_restore_sum += ms;
    if (kind == LAT_KIND_ART) {
        if (g_ms_art && g_ns_art < g_lat_cap)
            g_ms_art[g_ns_art++] = ms;
    } else if (kind == LAT_KIND_BASE) {
        if (g_ms_base && g_ns_base < g_lat_cap)
            g_ms_base[g_ns_base++] = ms;
    }
}

/* ---- 内联 iqa (-q/-Q/-t): 钩子内在重编码前还原像素上直接计算 ---- */
#define IQA_NMETHODS 2                            /* [0]=psnr [1]=ssim */
static int    g_iqa_on[IQA_NMETHODS]      = {0, 0};
static double *g_iqa_scores[IQA_NMETHODS] = {NULL, NULL};  /* 每图分值 */
static size_t g_iqa_ns[IQA_NMETHODS]      = {0, 0};
static long   g_total_imgs = 0;              /* -t 数据集总图片数 */
static char   g_iqa_tpl[BENCH_PATH_MAX * 2] = "";  /* -Q 输出路径模板 */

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

/* 钩子发生时正在恢复的顶层 cmp 链层与 rel (主循环设置, 钩子只读)。
 * rel 须用收集条目 bench_ents 的 (保留子目录结构): restore_run 单文件
 * 入口回传的 rel_path 只有 basename, 丢失子目录后原图回溯必然失败 */
static int g_cur_depth = 0;
static const char *g_cur_rel = NULL;
static int g_cur_kind  = LAT_KIND_CMP;  /* 当前条目类型 (归因段选择) */

/* 逐图明细 CSV (main 打开, 钩子内逐图追加) */
static FILE *g_csvf = NULL;

/* ============================================================
 *  差量链层数回溯 (与 bench_restore.c 同款)
 *  层数口径 (§7.7): 未压缩原图 = 第 1 层, 以第 n 层为 base 的
 *  cmp = 第 n+1 层。只读 cmp 头部 base_path 递归, 不解析差量。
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
    if (!bench_is_ext(base, ".cmp")) return 2;   /* base 为 jpg → 本 cmp 第 2 层 */
    int d = ad_chain_depth_walk(base, guard + 1);
    return d < 0 ? -1 : d + 1;
}

/* ============================================================
 *  原图路径解析
 *  rel ("sub/x.cmp") → <orig>/sub/x + 后缀回退 (.jpg/.jpeg 大小写
 *  各尝试, 与 iqa.sh resolve_orig 语义一致; 压缩输出保留数据集
 *  相对子目录结构, rel 一一对应)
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
 *  未进入输出、保留在原数据集的 base 图发现 (-b)
 *
 *  这些图在压缩端没有写成 .cmp/.jls/.jxl, 恢复 = 从原 JPEG 文件解码
 *  出像素。统一时延口径同样是 "从该文件得到像素所需时间" (读文件 +
 *  JPEG 解码), 不再按 0ms 计入。
 *
 *  定位方式: 优先读 <压缩输出>/base_images.txt (write 阶段权威落盘的
 *  保留原图绝对路径清单, 每行一个); 无清单时按 -b>0 扫描 -i 原图目录,
 *  用输出条目的 stem 做差集。结果按 rel 排序。
 * ============================================================ */
typedef struct {
    char *abs;
    char *rel;
} base_ent_t;

static base_ent_t *g_bases     = NULL;
static size_t      g_nbases    = 0;
static size_t      g_bases_cap = 0;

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

/* 读取 <压缩输出>/base_images.txt; 返回 1 = 已使用该清单, 0 = 不存在 */
static int load_base_list_file(void)
{
    char path[BENCH_PATH_MAX * 2];
    if (snprintf(path, sizeof(path), "%s/base_images.txt", g_cmp_dir)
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
    int used_list = load_base_list_file();

    if (!used_list && g_base_imgs > 0) {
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
 *  统计钩子: 恢复端每张顶层图成功后回调 (restore.c)
 *  img = 重编码前内存还原像素 (SQ/旋转路径三平面), 与原图解码像素
 *  逐像素比较 |Δ|; DCT_SUB 无损路径 (auto/dct 模式) 产物为 DCT 系数
 *  (img = NULL), 按字节级无损语义直接记全零差量纳入分布 —— 像素级
 *  无损 ⟺ |Δ| ≡ 0, 记零即其精确统计, 不做 IDCT 重验。
 *  时延采样: 钩子入口即 "得到还原产物" 的时刻, 减去主循环在
 *  restore_run 前记录的起始时刻即单图时延 —— 钩子自身开销 (原图
 *  解码 / |Δ| 统计 / iqa) 均在采样之后, 不计入时延
 * ============================================================ */
static void abs_delta_hook(const char *rel_path, const image_t *img,
                           const dct_coeff_t *dct)
{
    /* rel 取收集条目 (保留子目录, 主循环逐 cmp 同步设置): 单文件恢复
     * 入口回传的 rel_path 仅为 basename, 按它回溯嵌套子目录下的原图
     * 必然缺失 */
    const char *rel = (g_cur_rel && g_cur_rel[0]) ? g_cur_rel : rel_path;

    /* DCT_SUB 无损产物 (auto/dct 模式): 恢复端开了像素口径, img 已是
     * IDCT 后的真实还原像素 (与 |Δ|/iqa 同源); 只有 DCT→像素解码失败时
     * 才退回 "按字节级无损记全零差量" 的兜底 (见 img == NULL 分支) */
    int zero_record = 0;
    if (!img) {
        if (!dct) {
            g_compare_dct++;
            fprintf(stderr, "[bench] 恢复产物既无像素也无 DCT, 跳过: %s\n", rel);
            return;
        }
        zero_record = 1;
    }

    /* 时延采样 (第一件事): 此刻 = 得到还原像素的时刻。
     * .jls/.jxl base 产物图由主循环直调本钩子 (g_cur_kind = ART),
     * 归入 [仅 jls/jxl] 归因段 */
    if (g_restore_ms) {
        /* 像素产出时刻: DCT 产物在本钩子之前刚由恢复端 IDCT (见
         * g_restore_pixel_ready_ms), 像素路径/.jls/.jxl 无该记录,
         * 以钩子入口时刻计 */
        double t_end = (g_restore_pixel_ready_ms > 0.0)
                       ? g_restore_pixel_ready_ms : bench_now_ms();
        double ms = t_end - g_img_t0;
        add_restore_sample(ms, g_cur_kind);
        if (g_lcsvf)
            fprintf(g_lcsvf, "%s,%d,%d,%.3f\n", rel, g_cur_depth, 1, ms);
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

    /* 维度校验: 同一张图的解码/还原必然一致, 不一致 = cmp 与原图错配
     * (记零路径无还原像素可校验, 尺寸以原图解码为准) */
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
        /* 全零差量: 直方图与累计量按 |Δ|=0 填充 */
        g_hist_y[0]     += n_y;
        g_hist_all[0]   += n_all;
        g_img_hist_y[0] += n_y;
        zero_y   = n_y;
        zero_all = n_all;
    } else {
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

        /* 色度平面 (Cb+Cr 连续存储; pixel 模式色度来自 kept 原始 DCT,
         * 与原图逐位一致 → 恒零差, 照实统计作对照) */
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

    /* 按图样本 (数组按 bench_nents 预分配, 钩子每图至多一次, 不会越界;
     * 越界守卫仅防未来改动引入的重复回调)。
     * 注意: -l 模式下 .cmp 与 .jls 同池回调, 守卫必须用 bench_nents
     * 而非 g_cmp_total —— 后者会把 .jls 条目截断在逐图 CSV/箱线图外
     * (全局像素统计不受影响, 但按图样本口径会缺失) */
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

    /* ---- 内联 iqa (-q): 重编码前还原像素 Y 平面 vs 原图解码 Y 平面 ----
     * iqa 工具对恢复 jpg / 原图 jpg 做灰度解码后逐像素计算, 灰度解码
     * 输出即 Y 平面样本; 此处在还原像素上直接计算 (实现与工具同码),
     * 免去重编码/落盘/再解码 —— 重压缩的二次像素损失不进入 iqa 口径。
     * DCT_SUB 路径的像素同样由恢复端 IDCT 产出后被评估 (实测, 非常量);
     * zero_record 兜底 (DCT→像素失败) 才按无损常量计入 */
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
    const method_desc_t *m = method_get_current();
    fprintf(f, "# bench_abs_delta 恢复像素绝对差量分布统计\n");
    fprintf(f, "# 口径: 重编码前内存还原像素 vs 原图解码像素, |Δ|∈[0,255] 整数\n");
    fprintf(f, "#       仅被压缩图 (非base 口径): cmp 恢复图%s\n",
            g_jls_mode ? " + .jls 有损 base (三平面冷解码, 同池实测)" : "");
    fprintf(f, "#       DCT_SUB 无损路径 (auto/dct 模式) 直接记全零差量 (字节级无损)\n");
    fprintf(f, "#       Y 平面 = pixel 模式差量作用平面; 全平面 = Y+Cb+Cr (色度\n");
    fprintf(f, "#       来自 kept 原始 DCT, 与原图逐位一致, 作对照)\n");
    fprintf(f, "#       像素级分位数由 256-bin 直方图精确求得 (numpy type-7 等价);\n");
    fprintf(f, "#       全部指标按所有样本计算, 不剔除离群点\n");
    fprintf(f, "method=%s (ID=%d)\n", m->name, m->method_id);
    fprintf(f, "delta_quant_div=%d\n", DELTA_QUANT_DIV);
    fprintf(f, "cmp_total=%zu\n", g_cmp_total);
    if (g_jls_mode)
        fprintf(f, "jls_total=%zu\n", g_jls_total);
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
 *  内联 iqa 输出 (-q): 文件格式与 iqa.sh 汇总一致 (头部说明 +
 *  均值/质量分段 + 两节箱线图数据), 计算已在钩子内逐图完成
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

/* ============================================================
 *  恢复时延 summary (-r): 统一口径 "从该文件得到像素所需时间"
 *    默认模式: [含 base] (cmp + 保留原图, 全部实测) +
 *              [不含 base] (nonbase_ 前缀, 仅 cmp) +
 *              [仅 base] (base_ 前缀, 仅保留原图 JPEG 解码);
 *    -j/-l 模式: 另加 [仅 jls|jxl] (jls_|jxl_ 前缀归因段) 与
 *              cmp_images/<art>_images/fallback_images 键。
 *  时延口径: cmp 止于得到还原像素 (无重编码与落盘, 不含原图解码
 *  / |Δ| 统计 / iqa); 保留原图止于 JPEG 解码出像素; wall_s/总耗时含
 *  统计与 iqa 开销
 * ============================================================ */
static void ad_depth_hist_save(FILE *f)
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

static int save_latency_summary(const char *path, double wall_s)
{
    const int fail_total = (int)(g_restore_fail + g_base_fail);
    /* 样本排布: g_restore_ms = [cmp + art ...][base ...], 前者连续段即
     * [不含 base] 口径 */
    const size_t ns_nb = g_ns_r - g_ns_base;

    bench_box_t b_all, b_with, b_art, b_base;
    int have_with = (g_ns_r > 0) &&
                    bench_box_compute(g_restore_ms, g_ns_r, &b_with) == 0;
    int have_all = (ns_nb > 0) &&
                   bench_box_compute(g_restore_ms, ns_nb, &b_all) == 0;
    int have_art = (g_jls_mode || g_jxl_mode) && g_ns_art > 0 && g_ms_art &&
                   bench_box_compute(g_ms_art, g_ns_art, &b_art) == 0;
    int have_base = g_ns_base > 0 && g_ms_base &&
                    bench_box_compute(g_ms_base, g_ns_base, &b_base) == 0;

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] 时延 summary 打开失败: %s\n", path);
        if (have_all)  bench_box_free(&b_all);
        if (have_with) bench_box_free(&b_with);
        if (have_art)  bench_box_free(&b_art);
        if (have_base) bench_box_free(&b_base);
        return -1;
    }

    if (g_jls_mode || g_jxl_mode) {
        const char *art   = g_jls_mode ? "jls" : "jxl";
        const char *apre  = g_jls_mode ? "jls_" : "jxl_";
        const char *akey  = g_jls_mode ? "jls_images" : "jxl_images";
        const char *model = g_jls_mode ? "--base-codec jpegls 模式"
                                       : "--jxl-base 模式";
        fprintf(f, "# bench_restore 箱线图统计 (%s, 单位: ms,"
                   " 全部按所有样本计算)\n", model);
        fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\";\n");
        fprintf(f, "#   cmp: 恢复止于得到还原像素 (无重编码与落盘);\n");
        fprintf(f, "#   .%s: 冷解码出还原像素 (含链上 base 解码);\n", art);
        fprintf(f, "#   保留原图: 从原 JPEG 解码出像素并计时 (不再按 0ms);\n");
        fprintf(f, "#   wall_s/总耗时含原图解码/统计/iqa 开销\n");
        fprintf(f, "# [含 base] 全体 = cmp + %s + 保留原图, 全部实测;\n"
                   "  chain_depth/total_*/throughput 为全部实测样本汇总\n", art);
        if (have_with)
            bench_box_save_block(f, &b_with, "", fail_total, wall_s);
        ad_depth_hist_save(f);
        fprintf(f, "total_time_s=%.2f\n", wall_s);
        fprintf(f, "total_images=%zu\n", g_ns_r);
        fprintf(f, "cmp_images=%zu\n", g_ns_r - g_ns_art - g_ns_base);
        fprintf(f, "%s=%zu\n", akey, g_ns_art);
        fprintf(f, "fallback_images=%zu\n", g_ns_base);
        fprintf(f, "throughput_imgs_per_s=%.3f\n",
                wall_s > 0.0 ? (double)g_ns_r / wall_s : 0.0);
        fprintf(f, "# [不含 base] 非base 图 (cmp + %s) 全部实测的单图恢复时延"
                   " (键名加 nonbase_ 前缀; 链根为 .%s 的样本含链上 base 解码)\n",
                art, art);
        if (have_all)
            bench_box_save_block(f, &b_all, "nonbase_",
                                 (int)g_restore_fail, wall_s);
        fprintf(f, "# [仅 base] 仅保留原图的 JPEG 解码到像素 "
                   "(键名加 base_ 前缀; 归因段)\n");
        if (have_base)
            bench_box_save_block(f, &b_base, "base_", (int)g_base_fail, wall_s);
        fprintf(f, "# [仅 %s] 仅 .%s base 图的解码恢复时延 (读文件+解码,"
                   " 键名加 %s 前缀; 归因段)\n", art, art, apre);
        if (have_art)
            bench_box_save_block(f, &b_art, apre, g_fail_art, wall_s);
    } else {
        fprintf(f, "# bench_restore 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
        fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\";\n");
        fprintf(f, "#   cmp: 止于得到重编码前还原像素 (无重编码与落盘);\n");
        fprintf(f, "#   保留原图: 从原 JPEG 解码出像素并计时 (不再按 0ms);\n");
        fprintf(f, "#   wall_s/总耗时含原图解码/统计/iqa 开销\n");
        fprintf(f, "# [含 base] 全体 = cmp + 保留原图, 全部实测\n");
        if (have_with)
            bench_box_save_block(f, &b_with, "", fail_total, wall_s);
        ad_depth_hist_save(f);
        fprintf(f, "total_time_s=%.2f\n", wall_s);
        fprintf(f, "total_images=%zu\n", g_ns_r);
        fprintf(f, "fallback_images=%zu\n", g_ns_base);
        fprintf(f, "throughput_imgs_per_s=%.3f\n",
                wall_s > 0.0 ? (double)g_ns_r / wall_s : 0.0);
        fprintf(f, "# [不含 base] 仅被压缩 cmp 的单图恢复时延 "
                   "(键名加 nonbase_ 前缀)\n");
        if (have_all)
            bench_box_save_block(f, &b_all, "nonbase_",
                                 (int)g_restore_fail, wall_s);
        fprintf(f, "# [仅 base] 仅保留原图的 JPEG 解码到像素 "
                   "(键名加 base_ 前缀; 归因段)\n");
        if (have_base)
            bench_box_save_block(f, &b_base, "base_", (int)g_base_fail, wall_s);
    }
    fclose(f);

    if (have_with)
        bench_box_print_tag("含 base", &b_with, 0, fail_total, wall_s);
    if (have_base) {
        bench_box_print_tag("仅 base (保留原图 JPEG 解码到像素)", &b_base,
                            0, (int)g_base_fail, wall_s);
    }
    if (have_art) {
        bench_box_print_tag(g_jls_mode ? "仅 jls" : "仅 jxl", &b_art,
                            0, g_fail_art, wall_s);
    }
    if (have_all)  bench_box_free(&b_all);
    if (have_with) bench_box_free(&b_with);
    if (have_base) bench_box_free(&b_base);
    if (have_art)  bench_box_free(&b_art);
    return 0;
}

static void usage(void)
{
    printf("用法: bin/bench_abs_delta -d <cmp目录|单个.cmp> -i <原图数据集目录>\n"
           "          [-l|-j] [-b <保留原图张数>] [-r <时延summary>]\n"
           "          [-C <时延逐样本csv>] [-s <summary>] [-c <逐图csv>]\n"
           "          [-g <直方图csv>] [-w <预热遍数>]\n"
           "          [-q <iqa方法>[,...]] [-Q <iqa输出路径|含%%s模板>] [-t <总图片数>]\n"
           "  恢复逐 cmp 执行, 在重编码前内存还原像素上统计与原图的 |Δ| 分布\n"
           "  (像素级直方图 + 按图箱线图); 跳过重编码与落盘。\n"
           "  -r 统一时延口径 \"从该文件得到像素所需时间\": 含 base / 不含 base /\n"
           "  仅 base 三段 (保留原图从原 JPEG 解码出像素并实测, 不再计 0ms);\n"
           "  -j/-l 另加 [仅 jxl/jls] 归因段; -C 输出时延逐样本明细;\n"
           "  -q 在还原像素 Y 平面上直接计算 iqa (仅 psnr|ssim)\n"
           "  -l 收集 .jls 有损 base (--base-codec jpegls 模式): 三平面 CharLS\n"
           "  冷解码出像素 vs 原图, |Δ| 与 cmp 同池计入非base 口径分布\n"
           "  -j 收集 .jxl 无损 base (--jxl-base 模式): JXL 解码出整图像素,\n"
           "  与原图逐位一致, 不参与 |Δ| 统计, iqa 按无损常量计入, 时延归因段\n");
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
        else if (strcmp(argv[i], "-l") == 0) g_jls_mode = 1;
        else if (strcmp(argv[i], "-j") == 0) g_jxl_mode = 1;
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
    if (!input || !orig || warm < 0 || g_total_imgs < 0 || g_base_imgs < 0 ||
        (g_jls_mode && g_jxl_mode)) usage();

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
    /* -Q: 单方法时可直接给具体文件路径; 多方法必须含 %s 模板,
     * 否则两个方法会写同一文件互相覆盖 */
    const int n_iqa = g_iqa_on[0] + g_iqa_on[1];
    if (n_iqa > 0) {
        if (!iqa_tpl) {
            fprintf(stderr, "[bench] 指定 -q 时必须给 -Q <iqa 输出路径>\n");
            return 1;
        }
        if (n_iqa > 1 && !strstr(iqa_tpl, "%s")) {
            fprintf(stderr, "[bench] 指定多个 -q 方法时 -Q 须为含 %%s 的路径模板 "
                            "(以方法名代入, 每方法一份输出)\n");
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
        fprintf(stderr, "[bench] cmp 目录路径过长: %s\n", input);
        return 1;
    }

    /* ---- 收集 cmp (bench_common: mtime 新→旧, rel 保留子目录结构);
     * -l 模式同时收集 .jls 有损 base (--base-codec jpegls), 与 cmp
     * 同池进入非base |Δ| 统计; -j 模式收集 .jxl 无损 base (不参与
     * |Δ| 统计, 时延实测 + iqa 满分) ---- */
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ".cmp") != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ".cmp");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (g_jls_mode && S_ISDIR(st.st_mode))
        bench_collect(input, "", ".jls");
    if (g_jxl_mode && S_ISDIR(st.st_mode))
        bench_collect(input, "", ".jxl");
    bench_sort_ents();
    for (size_t i = 0; i < bench_nents; i++)
        g_jls_total += bench_is_ext(bench_ents[i].rel, ".jls") ? 1 : 0;
    g_cmp_total = bench_nents - g_jls_total;
    if (bench_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .cmp%s: %s\n",
                g_jls_mode ? "/.jls" : "", input);
        return 1;
    }

    /* ---- 未进入输出、保留在原数据集的 base 图发现 ----
     * 优先 <压缩输出>/base_images.txt (write 阶段权威清单); 无清单时按
     * -b 张数扫描 -i 原图目录做差集。逐张解码出像素并计时 (统一口径)。 */
    if (discover_bases() != 0) {
        fprintf(stderr, "[bench] 保留原图清单读取/扫描失败\n");
        return 1;
    }
    if (g_base_imgs > 0 && (long)g_nbases != g_base_imgs) {
        fprintf(stderr, "[bench] 警告: -b %ld 与实际保留原图 %zu 张不一致, "
                        "按实际清单统计\n", g_base_imgs, g_nbases);
    }

    /* ---- 链层回溯 (静态读头部, 与统计无关, 失败记 -1);
     * .jls/.jxl base 无差量父代, 恒第 1 层 ---- */
    for (size_t i = 0; i < bench_nents; i++) {
        if (bench_is_ext(bench_ents[i].rel, ".jls") ||
            bench_is_ext(bench_ents[i].rel, ".jxl"))
            bench_ents[i].depth = 1;
        else
            bench_ents[i].depth = ad_chain_depth_walk(bench_ents[i].abs, 0);
    }

    const method_desc_t *m = method_get_current();
    printf("[bench] 方法: %s (ID=%d), DELTA_QUANT_DIV=%d\n",
           m->name, m->method_id, DELTA_QUANT_DIV);
    printf("[bench] cmp 数据集: %s (%zu 个), 原图数据集: %s\n",
           input, g_cmp_total, g_orig_dir);
    if (g_jls_mode)
        printf("[bench] .jls 有损 base: %zu 个 (三平面冷解码 vs 原图, 同池统计)\n",
               g_jls_total);
    if (g_jxl_mode)
        printf("[bench] .jxl 无损 base: 解码还原字节与原图逐位一致"
               " (不参与 |Δ| 统计, iqa 满分, 时延实测)\n");
    printf("[bench] 口径: 重编码前内存还原像素 vs 原图 |Δ|; DCT_SUB 产物\n"
           "[bench]       (auto/dct 模式) 先 IDCT 出像素再统计 (时延含 IDCT)\n");
    printf("[bench] 跳过重编码与落盘 (不产出恢复 jpg)\n");
    if (restore_sum)
        printf("[bench] 恢复时延: 每张图实测 \"从该文件得到像素所需时间\"; "
               "保留原图 %zu 张已从原 JPEG 解码出像素并计时\n", g_nbases);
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
        printf("[bench] 链层分布: 未知 %zu, 其余按 depth 列见逐图 csv\n", unk);
    }

    if (warm > 0) {
        for (int w = 0; w < warm; w++) {
            bench_warm_tree(input);
            bench_warm_tree(g_orig_dir);
        }
        printf("[bench] 预热完成 (%d 遍, cmp + 原图)\n", warm);
    }

    /* ---- 按图样本缓冲 (每条目至多一个样本; .jls 与 .cmp 同池) ---- */
    g_s_mean_y   = malloc(bench_nents * sizeof(double));
    g_s_max_y    = malloc(bench_nents * sizeof(double));
    g_s_p99_y    = malloc(bench_nents * sizeof(double));
    g_s_mean_all = malloc(bench_nents * sizeof(double));
    g_s_max_all  = malloc(bench_nents * sizeof(double));
    if (!g_s_mean_y || !g_s_max_y || !g_s_p99_y || !g_s_mean_all || !g_s_max_all) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        return 1;
    }
    if (restore_sum) {
        g_lat_cap    = bench_nents + g_nbases;
        g_restore_ms = malloc(g_lat_cap * sizeof(double));
        g_ms_art     = malloc(g_lat_cap * sizeof(double));
        g_ms_base    = malloc(g_lat_cap * sizeof(double));
        if (!g_restore_ms || !g_ms_art || !g_ms_base) {
            fprintf(stderr, "[bench] 时延样本缓冲分配失败\n");
            return 1;
        }
        if (lat_csv) {
            g_lcsvf = fopen(lat_csv, "w");
            if (!g_lcsvf) {
                fprintf(stderr, "[bench] 时延逐样本 CSV 打开失败: %s\n", lat_csv);
                return 1;
            }
            fprintf(g_lcsvf, "cmp,depth,rep,ms\n");
        }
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

    /* ---- 注册钩子 + 关闭顶层落盘, 逐 cmp 冷恢复 ----
     * 恢复只产出重编码前内存还原产物 (|Δ| 统计 / 时延采样 / 内联 iqa
     * 均在钩子内完成), 编码/写盘纯属开销, 恒跳过。
     * 同时开像素口径: DCT 产物 (DCT_SUB / imdedup) 也必须 IDCT 到像素,
     * 时延才真正止于 "得到像素", |Δ|/iqa 也在真实像素上算 */
    restore_stats_hook = abs_delta_hook;
    g_restore_write_top = 0;
    g_restore_decode_top_pixels = 1;

    double t0 = bench_now_ms();
    for (size_t i = 0; i < bench_nents; i++) {
        g_cur_depth = bench_ents[i].depth;
        g_cur_rel   = bench_ents[i].rel;
        /* base 产物图 (.jls/.jxl) 标记: 时延样本归入 [仅 jls/jxl] 归因段 */
        g_cur_kind  = (bench_is_ext(bench_ents[i].rel, ".jls") ||
                       bench_is_ext(bench_ents[i].rel, ".jxl"))
                      ? LAT_KIND_ART : LAT_KIND_CMP;
        /* 时延采样基准: 像素产出时刻 - 本时刻 = "得到还原像素"为止。
         * 像素产出时刻优先取恢复端记录的 g_restore_pixel_ready_ms
         * (DCT_SUB/imdedup 的 IDCT 完成点, 逐 entry 清零防串用), 未记录
         * (像素路径 / .jls/.jxl) 时退回钩子入口时刻 */
        g_img_t0 = bench_now_ms();
        g_restore_pixel_ready_ms = 0.0;

        /* ---- .jls 有损 base (--base-codec jpegls): 不经差量恢复,
         * 直接三平面 CharLS 冷解码 (重编码前像素) vs 原图, 与 cmp
         * 同池计入非base 口径 |Δ| 统计; depth 恒第 1 层 ---- */
        if (bench_is_ext(bench_ents[i].rel, ".jls")) {
            size_t jls_len = 0;
            uint8_t *jls = jxl_read_file(bench_ents[i].abs, &jls_len);
            if (!jls) {
                g_restore_fail++; g_fail_art++;
                fprintf(stderr, "[bench] .jls 读取失败, 跳过: %s\n",
                        bench_ents[i].abs);
                continue;
            }
            uint8_t *planes = NULL, *head = NULL;
            int w = 0, h = 0, cw = 0, ch = 0;
            size_t head_len = 0;
            int rc = jpegls_decode_tri(jls, jls_len, &planes, &w, &h, &cw, &ch,
                                       &head, &head_len);
            g_free(jls);
            if (rc != 0) {
                g_restore_fail++; g_fail_art++;
                fprintf(stderr, "[bench] .jls 解码失败, 跳过: %s\n",
                        bench_ents[i].abs);
                continue;
            }

            /* 解码平面 → image_t 视图 (钩子按 image 语义比较; data 布局
             * Y+Cb+Cr 连续, 与 image_create 分配一致)。时延由钩子在入口
             * 采样 (g_img_t0 起 = 读文件 + 解码 + 视图组装), 归入
             * [仅 jls] 归因段 */
            image_t *img = image_create(w, h, cw, ch);
            if (!img) {
                free(planes);
                g_free(head);
                g_restore_fail++; g_fail_art++;
                fprintf(stderr, "[bench] .jls 像素视图分配失败: %s\n",
                        bench_ents[i].abs);
                continue;
            }
            memcpy(img->data, planes, (size_t)w * h + 2 * (size_t)cw * ch);
            free(planes);
            g_free(head);

            abs_delta_hook(bench_ents[i].rel, img, NULL);
            image_destroy(img);
            g_restore_ok++;
            continue;
        }

        /* ---- .jxl 无损 base (-j): 统一口径 = 解码出整张图的像素
         * (RGB8, 全分辨率), 时延止于全部像素产出; 不做 JPEG 重建/编码,
         * 不落盘。DCT 域无损 ⟹ 恢复像素与原图逐位一致, 不参与 |Δ| 统计
         * (|Δ| ≡ 0), iqa 按无损常量精确计入; 归入 [仅 jxl] 归因段;
         * depth 恒第 1 层。压缩端回退的 .jxl (文件内为原 JPEG 字节)
         * 同样解码出像素并计时。 ---- */
        if (g_jxl_mode && bench_is_ext(bench_ents[i].rel, ".jxl")) {
            double a0 = bench_now_ms();
            size_t jxl_len = 0;
            uint8_t *jxl = jxl_read_file(bench_ents[i].abs, &jxl_len);
            if (!jxl) {
                g_restore_fail++; g_fail_art++;
                fprintf(stderr, "[bench] .jxl 读取失败, 跳过: %s\n",
                        bench_ents[i].abs);
                continue;
            }
            int rc;
            if (jxl_len >= 2 && jxl[0] == 0xFF && jxl[1] == 0xD8) {
                image_t *fb = NULL;
                rc = (jpeg_decode_to_pixels(jxl, jxl_len, &fb) == 0 && fb) ? 0 : -1;
                if (fb) image_destroy(fb);
            } else {
                uint8_t *pixels = NULL;
                int w = 0, h = 0, ch = 0;
                rc = jxl_decode_to_pixels(jxl, jxl_len, &pixels, &w, &h, &ch);
                g_free(pixels);
            }
            g_free(jxl);
            if (rc != 0) {
                g_restore_fail++; g_fail_art++;
                fprintf(stderr, "[bench] .jxl 解码失败, 跳过: %s\n",
                        bench_ents[i].abs);
                continue;
            }
            double dec_ms = bench_now_ms() - a0;

            g_restore_ok++;
            g_jxl_ok++;
            for (int m = 0; m < IQA_NMETHODS; m++) {
                if (!g_iqa_on[m] || g_iqa_ns[m] >= bench_nents) continue;
                g_iqa_scores[m][g_iqa_ns[m]++] = IQA_META[m].perfect;
            }
            if (g_restore_ms) {
                add_restore_sample(dec_ms, LAT_KIND_ART);
                if (g_lcsvf)
                    fprintf(g_lcsvf, "%s,%d,%d,%.3f\n",
                            bench_ents[i].rel, bench_ents[i].depth, 1, dec_ms);
            }
            continue;
        }

        /* 单文件入口: output_dir 仅为接口占位 (无落盘, 恒不使用) */
        int ret = restore_run(bench_ents[i].abs, ".");
        if (ret != 0) {
            g_restore_fail++;
            fprintf(stderr, "[bench] 恢复失败: %s\n", bench_ents[i].abs);
        } else {
            g_restore_ok++;
        }
    }

    /* ---- 未进入输出、保留在原图的 base: 从原 JPEG 解码出像素并计时 ----
     * 统一口径与 cmp 相同: "从该文件得到像素所需时间"。
     * 仅在 -r/-C 需要时延样本时执行, 避免纯 |Δ| 实验白做解码。
     * 少数原图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样
     * 不一致等), 计入 g_base_fail 并从统计中排除, 不判为流水线失败
     * (见文末 rc 计算); 只有一张保留原图都解不出来时才判失败。 */
    if (g_restore_ms && g_nbases > 0) {
        g_cur_kind = LAT_KIND_BASE;
        for (size_t i = 0; i < g_nbases; i++) {
            g_img_t0 = bench_now_ms();
            image_t *img = NULL;
            int dec_rc = jpeg_decode_file_to_pixels(g_bases[i].abs, &img);
            int ok = (dec_rc == 0 && img != NULL);
            double ms = bench_now_ms() - g_img_t0;
            if (img) image_destroy(img);
            if (!ok) {
                g_base_fail++;
                fprintf(stderr, "[bench] 保留原图 JPEG 解码失败, 跳过: %s\n",
                        g_bases[i].abs);
                continue;
            }
            g_base_ok++;
            g_cur_depth = 1;
            add_restore_sample(ms, LAT_KIND_BASE);
            if (g_lcsvf)
                fprintf(g_lcsvf, "%s,%d,%d,%.3f\n", g_bases[i].rel, 1, 1, ms);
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

    printf("[bench] 恢复: ok %zu / fail %zu (含 .jls/.jxl base 产物); "
           "保留原图 JPEG 解码: ok %zu / fail %zu; 比较: ok %zu / fail %zu / "
           "非像素路径 %zu; 总耗时 %.1fs\n",
           g_restore_ok, g_restore_fail, g_base_ok, g_base_fail,
           g_compare_ok, g_compare_fail, g_compare_dct, wall_s);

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

    /* ---- 恢复时延 (-r): 样本 = 钩子入口/解码完成采样 (得到还原产物为止,
     * 不含原图解码 / |Δ| 统计 / iqa, 无重编码与落盘); -j/-l 三段口径 ---- */
    if (g_restore_ms) {
        if (g_lcsvf) {
            fclose(g_lcsvf);
            g_lcsvf = NULL;
            printf("[bench] 时延逐样本明细: %s\n", lat_csv);
        }
        if (restore_sum) {
            if (save_latency_summary(restore_sum, wall_s) == 0)
                printf("[bench] 恢复时延统计 (得到像素为止): %s\n", restore_sum);
            else
                rc = 1;
        }
    }

    /* ---- 内联 iqa 输出 (-q): 逐方法一份, 路径模板 %s = 方法名
     * (单方法时 -Q 也允许直接给具体路径, 此时按字面量落盘) ---- */
    for (int m = 0; m < IQA_NMETHODS; m++) {
        if (!g_iqa_on[m]) continue;
        char path[BENCH_PATH_MAX * 2];
        if (strstr(g_iqa_tpl, "%s"))
            snprintf(path, sizeof(path), g_iqa_tpl, IQA_META[m].name);
        else
            snprintf(path, sizeof(path), "%s", g_iqa_tpl);
        if (save_iqa_file(path, m, wall_s) == 0)
            printf("[bench] iqa (%s): %zu 图, 输出 %s\n",
                   IQA_META[m].name, g_iqa_ns[m], path);
        else
            rc = 1;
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
    free(g_restore_ms); free(g_ms_art); free(g_ms_base);
    bases_free();
    for (int m = 0; m < IQA_NMETHODS; m++) free(g_iqa_scores[m]);
    /* 恢复/解码失败或统计失败时以非 0 退出 (实验脚本 set -e 感知) */
    return (rc != 0 || g_restore_fail > 0) ? 1 : 0;
}
