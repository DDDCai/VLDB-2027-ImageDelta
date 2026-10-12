/**
 * bench_restore_recompress.c - recompress 系列方法单图恢复时延 + IQA 基准测试
 *
 * 支持方法: jxl_restore / cheng_restore / mlic_restore / dlpr_restore / jpegls_restore (-m 选择)。
 *
 * 两种模式:
 *
 * 1) 传统模式 (不给 -g): 逐文件复刻 recompress 流水线 read → recompress →
 *    write 的单图路径, 计时包含压缩文件读取、方法恢复 (cheng/mlic/dlpr 经
 *    Python 子进程, 子进程在 bench 生命周期内常驻)、JPEG 编码与恢复 jpg
 *    落盘。方法 init (模型加载/子进程启动) 在计时前完成, 不进入样本。
 *    输出恢复 jpg 到 -o 目录 (回退透传的原 JPEG/PNG 一并复制, 不计时延)。
 *
 * 2) restore+IQA 合并模式 (给 -g <指标[,指标]>): 仅支持 dlpr_restore/
 *    mlic_restore (gpu_test 分支只面向这两个 GPU 方法)。恢复走方法端
 *    "免编码 raw 模式": 解出 RGB 像素后不再 JPEG 编码、不落盘, 而是立刻
 *    与原图 (-i 根目录, PNG/JPEG 按魔数识别) 逐图计算 IQA:
 *      - 时延样本 = 读 cmp 文件 + 解码 (无编码/写盘);
 *      - psnr/ssim 在灰度口径上计算 (两侧同一 libjpeg jdcolor
 *        rgb_gray_convert 定点 RGB→Y 转换), 函数直接链入 iqa/iqa_psnr.c
 *        与 iqa/iqa_ssim.c (与 iqa 二进制逐位一致);
 *      - alex/vgg/squeeze 经持久 Python 子进程 (iqa_lpips_helper.py,
 *        RGB 字节走管道, 图像不落盘), 解释器取环境变量 IQA_PYTHON
 *        (默认编译期 IQA_PYTHON_BIN);
 *      - 反压缩回退透传图 (= 原图) 不产生时延样本, 按无损满分计入 IQA
 *        (csv 带 passthrough 标记; summary 区分 "全部" 与 "仅真正压缩图"
 *        两种均值口径, 箱线图按 "仅真正压缩图" 口径, psnr 封顶 100 dB)。
 *
 * 计时: CLOCK_MONOTONIC, WALL 时延 (ms)。
 *
 * 统计: 同 bench_restore (箱线图分位 + 总耗时/吞吐, 全部样本计算,
 *       不剔除离群点)。recompress 为逐图独立重压缩, 不产生引用链,
 *       不做链深度统计 (csv 无 depth 列, summary 无 chain_depth_* 键)。
 *
 * 用法:
 *   传统模式:
 *     bin/bench_restore_recompress -m <jxl_restore|cheng_restore|mlic_restore|dlpr_restore> \
 *         -d <数据集目录|单个文件> -o <输出目录> \
 *         [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] \
 *         [-w <预热遍数>] [-q <质量等级>]
 *
 *   restore+IQA 合并模式:
 *     bin/bench_restore_recompress -m <dlpr_restore|mlic_restore> \
 *         -d <压缩产物目录> -i <原图数据集根目录> -g <psnr|ssim|alex|vgg|squeeze>[,...] \
 *         [-s <时延summary>] [-c <时延csv>] \
 *         [-I <IQA summary路径前缀>] [-C <IQA 逐图csv路径前缀>] \
 *         [-n <每图重复次数>] [-w <预热遍数>] [-q <质量等级>]
 *     IQA 输出按指标分文件: <前缀>_<指标>.txt / <前缀>_<指标>.csv
 *     (合并模式不落盘任何恢复图片, 不接受 -o)
 *
 *   扩展名按方法过滤: jxl_restore→.jxl, cheng_restore→.cheng,
 *   mlic_restore→.mlic, dlpr_restore→.dlpr, jpegls_restore→.jls。
 *
 *   -q 质量:    恢复加载的模型质量等级, 应与压缩时一致 (默认 6);
 *              0 = 自动检测, 但模型加载会落入首个样本, 污染统计, 不推荐
 *   -c csv:     逐样本时延明细 "cmp,rep,ms"
 *   -s summary: 时延箱线图统计汇总 (key=value)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1; IQA 只算一次)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <math.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "recompress.h"
#include "../include/omp_threads.h"
#include "bench_common.h"

/* iqa/ 的 PSNR/SSIM 实现 (直接链入, 与 iqa 二进制逐位一致) */
extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int width, int height);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int width, int height);

/* 方法名 → 压缩文件扩展名 */
static const char *method_ext_of(const char *method)
{
    if (strcmp(method, "jxl_restore")    == 0) return ".jxl";
    if (strcmp(method, "cheng_restore")  == 0) return ".cheng";
    if (strcmp(method, "mlic_restore")   == 0) return ".mlic";
    if (strcmp(method, "dlpr_restore")   == 0) return ".dlpr";
    if (strcmp(method, "jpegls_restore") == 0) return ".jls";
    return NULL;
}

/* ============================================================
 *  传统模式: 单图恢复 (读压缩文件 → 方法恢复 → 恢复 jpg 落盘,
 *  全部在计时区间内)
 * ============================================================ */
static int restore_one(const bench_ent_t *e, const recompress_method_t *method,
                       const char *out)
{
    pipe_item_t *item = pipe_item_create();
    if (!item) return -1;
    if (strlen(e->abs) >= sizeof(item->filepath) ||
        strlen(e->rel) >= sizeof(item->rel_path)) {
        fprintf(stderr, "[bench] 路径超出 item 上限, 跳过: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    FILE *fp = fopen(e->abs, "rb");
    if (!fp) {
        fprintf(stderr, "[bench] 无法打开: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    item->raw_data = g_malloc((size_t)fsize);
    if (!item->raw_data) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    if (fread(item->raw_data, 1, (size_t)fsize, fp) != (size_t)fsize) {
        fprintf(stderr, "[bench] 读取不完整: %s\n", e->abs);
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    fclose(fp);
    item->raw_size  = (size_t)fsize;
    item->orig_size = (size_t)fsize;
    snprintf(item->filepath, sizeof(item->filepath), "%.*s",
             (int)sizeof(item->filepath) - 1, e->abs);
    snprintf(item->rel_path, sizeof(item->rel_path), "%.*s",
             (int)sizeof(item->rel_path) - 1, e->rel);

    int ret = method->process(item);
    if (ret != 0 || !item->cmp_data || item->cmp_len == 0) {
        fprintf(stderr, "[bench] 恢复失败: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    /* 输出路径: 方法已设 output_path (<rel>.jpg, 保留子目录结构);
     * 未设则按 rel 补全 (防御) */
    if (item->output_path[0] == '\0')
        set_output_path_ext(item, ".jpg");

    char out_path[BENCH_PATH_MAX * 2];
    snprintf(out_path, sizeof(out_path), "%s/%s", out, item->output_path);
    char dir[BENCH_PATH_MAX * 2];
    snprintf(dir, sizeof(dir), "%s", out_path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        ensure_dir_exists(dir);
    }

    FILE *ofp = fopen(out_path, "wb");
    if (!ofp) {
        fprintf(stderr, "[bench] 无法创建输出文件: %s\n", out_path);
        pipe_item_destroy(item);
        return -1;
    }
    size_t written = fwrite(item->cmp_data, 1, item->cmp_len, ofp);
    fclose(ofp);
    if (written != item->cmp_len) {
        fprintf(stderr, "[bench] 写入不完整: %s (%zu/%zu)\n",
                out_path, written, item->cmp_len);
        pipe_item_destroy(item);
        return -1;
    }

    pipe_item_destroy(item);
    return 0;
}

/* ============================================================
 *  合并模式: 单图恢复 (读压缩文件 + 方法解码; 免 JPEG 编码, 不落盘)
 *  返回: 0 = 成功 (经 get_raw_rgb 输出还原像素);
 *        1 = 透传 (方法产出 cmp_data 而非像素, 防御路径);
 *       -1 = 失败
 * ============================================================ */
typedef int (*get_raw_rgb_fn_t)(const uint8_t **rgb, int *w, int *h);

static int restore_one_raw(const bench_ent_t *e, const recompress_method_t *method,
                           get_raw_rgb_fn_t get_rgb,
                           const uint8_t **rgb, int *w, int *h)
{
    pipe_item_t *item = pipe_item_create();
    if (!item) return -1;
    if (strlen(e->abs) >= sizeof(item->filepath) ||
        strlen(e->rel) >= sizeof(item->rel_path)) {
        fprintf(stderr, "[bench] 路径超出 item 上限, 跳过: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    FILE *fp = fopen(e->abs, "rb");
    if (!fp) {
        fprintf(stderr, "[bench] 无法打开: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    item->raw_data = g_malloc((size_t)fsize);
    if (!item->raw_data) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    if (fread(item->raw_data, 1, (size_t)fsize, fp) != (size_t)fsize) {
        fprintf(stderr, "[bench] 读取不完整: %s\n", e->abs);
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    fclose(fp);
    item->raw_size  = (size_t)fsize;
    item->orig_size = (size_t)fsize;
    snprintf(item->filepath, sizeof(item->filepath), "%.*s",
             (int)sizeof(item->filepath) - 1, e->abs);
    snprintf(item->rel_path, sizeof(item->rel_path), "%.*s",
             (int)sizeof(item->rel_path) - 1, e->rel);

    int ret = method->process(item);
    if (ret != 0) {
        fprintf(stderr, "[bench] 恢复失败: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    /* 防御: 合并模式不应产出编码字节 (透传图走 pt 通道, 不进本函数) */
    if (item->cmp_data && item->cmp_len > 0) {
        fprintf(stderr, "[bench] 意外的透传产物: %s\n", e->abs);
        pipe_item_destroy(item);
        return 1;
    }
    if (get_rgb(rgb, w, h) != 0 || !*rgb || *w <= 0 || *h <= 0) {
        fprintf(stderr, "[bench] 未取得还原像素: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    pipe_item_destroy(item);
    return 0;
}

/* ============================================================
 *  回退透传: compress 端反压缩回退保留的原 JPEG/PNG (与压缩产物
 *  混布), 传统模式直接复制到输出目录; 合并模式按无损满分计入 IQA。
 *  二者均不进入时延样本。
 * ============================================================ */
typedef struct {
    char abs[BENCH_PATH_MAX];
    char rel[BENCH_PATH_MAX];
} pt_ent_t;

static pt_ent_t *pt_ents = NULL;
static size_t    pt_n = 0, pt_cap = 0;

static int pt_push(const char *abs, const char *rel)
{
    if (pt_n == pt_cap) {
        size_t ncap = pt_cap ? pt_cap * 2 : 4096;
        pt_ent_t *ne = realloc(pt_ents, ncap * sizeof(pt_ent_t));
        if (!ne) return -1;
        pt_ents = ne;
        pt_cap = ncap;
    }
    if (snprintf(pt_ents[pt_n].abs, sizeof(pt_ents[pt_n].abs), "%s", abs) >=
            (int)sizeof(pt_ents[pt_n].abs) ||
        snprintf(pt_ents[pt_n].rel, sizeof(pt_ents[pt_n].rel), "%s", rel) >=
            (int)sizeof(pt_ents[pt_n].rel)) {
        fprintf(stderr, "[bench] 路径过长, 跳过透传: %s\n", abs);
        return 0;
    }
    pt_n++;
    return 0;
}

static void pt_collect(const char *dir, const char *rel_prefix)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char full[BENCH_PATH_MAX], rel[BENCH_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        snprintf(rel, sizeof(rel), "%s%s%s",
                 rel_prefix, rel_prefix[0] ? "/" : "", e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            pt_collect(full, rel);
            continue;
        }
        if (S_ISREG(st.st_mode) &&
            (bench_is_ext(e->d_name, ".jpg") || bench_is_ext(e->d_name, ".png")))
            pt_push(full, rel);
    }
    closedir(d);
}

/* 防御: 同名 (去扩展名) 压缩产物已收集时跳过透传 (正常情况下二者互斥) */
static int pt_has_method_sibling(const char *img_rel, const char *method_ext)
{
    static char m_rel[BENCH_PATH_MAX];
    snprintf(m_rel, sizeof(m_rel), "%s", img_rel);
    char *dot = strrchr(m_rel, '.');
    if (!dot) return 0;
    snprintf(dot, sizeof(m_rel) - (size_t)(dot - m_rel), "%s", method_ext);
    for (size_t i = 0; i < bench_nents; i++)
        if (strcmp(bench_ents[i].rel, m_rel) == 0) return 1;
    return 0;
}

static int pt_copy_one(const pt_ent_t *e, const char *out)
{
    char out_path[BENCH_PATH_MAX * 2];
    snprintf(out_path, sizeof(out_path), "%s/%s", out, e->rel);
    char dir[BENCH_PATH_MAX * 2];
    snprintf(dir, sizeof(dir), "%s", out_path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        ensure_dir_exists(dir);
    }
    FILE *src = fopen(e->abs, "rb");
    if (!src) {
        fprintf(stderr, "[bench] 透传打开失败: %s\n", e->abs);
        return -1;
    }
    FILE *dst = fopen(out_path, "wb");
    if (!dst) {
        fclose(src);
        fprintf(stderr, "[bench] 透传创建失败: %s\n", out_path);
        return -1;
    }
    char buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), src)) > 0)
        fwrite(buf, 1, n, dst);
    fclose(src);
    fclose(dst);
    return 0;
}

/* ============================================================
 *  IQA (合并模式)
 * ============================================================ */

/* 指标表: distort 阈值与 iqa.sh 一致 (psnr<20 dB / ssim<0.8 / lpips>0.3);
 * perfect = 无损满分 (透传图按此计入) */
enum { IQK_PSNR = 0, IQK_SSIM, IQK_LPIPS };
typedef struct {
    const char *name;
    int         kind;          /* IQK_* */
    const char *net;           /* LPIPS 网络名 (kind==IQK_LPIPS) */
    const char *unit;
    double      distort_thr;
    int         distort_gt;    /* 1 = >thr 记失真 (lpips), 0 = <thr 记失真 */
    double      perfect;
} iqa_metric_t;

static const iqa_metric_t IQA_METRICS[] = {
    { "psnr",    IQK_PSNR,  NULL,      " dB", 20.0, 0, 100.0 },
    { "ssim",    IQK_SSIM,  NULL,      "",     0.8, 0,   1.0 },
    { "alex",    IQK_LPIPS, "alex",    "",     0.3, 1,   0.0 },
    { "vgg",     IQK_LPIPS, "vgg",     "",     0.3, 1,   0.0 },
    { "squeeze", IQK_LPIPS, "squeeze", "",     0.3, 1,   0.0 },
};
static const int IQA_NMETRICS = (int)(sizeof(IQA_METRICS) / sizeof(IQA_METRICS[0]));

/* 逐图得分序列 (rel 指向 bench_ents/pt_ents, 生命周期覆盖全程) */
typedef struct {
    double      *vals;   /* 全部得分 (含透传满分) */
    int         *pth;    /* 透传标记 */
    const char **rels;
    size_t  n, cap;
} iqa_series_t;

static void iqa_series_push(iqa_series_t *s, double v, int pth, const char *rel)
{
    if (s->n == s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 4096;
        double *nv = realloc(s->vals, ncap * sizeof(double));
        int *np = realloc(s->pth, ncap * sizeof(int));
        const char **nr = realloc(s->rels, ncap * sizeof(char *));
        if (!nv || !np || !nr) return;   /* 部分扩容成功无害 (cap 未动) */
        s->vals = nv;
        s->pth  = np;
        s->rels = nr;
        s->cap  = ncap;
    }
    s->vals[s->n] = v;
    s->pth[s->n]  = pth;
    s->rels[s->n] = rel;
    s->n++;
}

/* ---- RGB → 灰度 (libjpeg jdcolor.c rgb_gray_convert 同款定点:
 *      Y = (FIX(0.299)R + FIX(0.587)G + FIX(0.114)B + 1<<15) >> 16) ---- */
static inline uint8_t bench_rgb_to_y(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint8_t)(((19595 * (int)r + 38470 * (int)g + 7471 * (int)b)
                      + 32768) >> 16);
}

static uint8_t *rgb_to_gray(const uint8_t *rgb, int w, int h)
{
    size_t n = (size_t)w * h;
    uint8_t *g = malloc(n);
    if (!g) return NULL;
    for (size_t i = 0; i < n; i++)
        g[i] = bench_rgb_to_y(rgb[i * 3], rgb[i * 3 + 1], rgb[i * 3 + 2]);
    return g;
}

/* ---- 原图读取与解码 (按魔数识别 PNG/JPEG, 不看扩展名) ---- */
static int bench_read_file(const char *path, uint8_t **buf, size_t *len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) { fclose(fp); return -1; }
    uint8_t *d = malloc((size_t)sz);
    if (!d) { fclose(fp); return -1; }
    if (fread(d, 1, (size_t)sz, fp) != (size_t)sz) {
        free(d); fclose(fp); return -1;
    }
    fclose(fp);
    *buf = d;
    *len = (size_t)sz;
    return 0;
}

static int bench_decode_image_rgb(const uint8_t *d, size_t n,
                                  uint8_t **rgb, int *w, int *h)
{
    if (is_png_bytes(d, n))
        return png_decode_to_rgb(d, n, rgb, w, h);
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF)
        return jpeg_decode_to_rgb(d, n, rgb, w, h);
    return -1;
}

/* 原图路径解析: <orig_root>/<rel 去扩展名> + 后缀回退 (png 优先,
 * 兼容 jpg/jpeg 大小写变体) */
static int bench_resolve_orig(const char *orig_root, const char *rel,
                              char *out, size_t out_size)
{
    static const char *exts[] = { ".png", ".PNG", ".jpg", ".jpeg",
                                  ".JPG", ".JPEG" };
    char stem[BENCH_PATH_MAX];
    snprintf(stem, sizeof(stem), "%s", rel);
    char *dot = strrchr(stem, '.');
    if (dot) *dot = '\0';
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        snprintf(out, out_size, "%s/%s%s", orig_root, stem, exts[i]);
        struct stat st;
        if (stat(out, &st) == 0 && S_ISREG(st.st_mode)) return 0;
    }
    return -1;
}

/* ---- LPIPS 持久子进程 (iqa_lpips_helper.py, 管道协议) ---- */
#ifndef IQA_LPIPS_SCRIPT
#define IQA_LPIPS_SCRIPT "iqa_lpips_helper.py"
#endif
#ifndef IQA_PYTHON_BIN
#define IQA_PYTHON_BIN "/usr/local/bin/python3"
#endif

#define LPIPS_READY_BYTE    0xFF
#define LPIPS_OK_BYTE       0x01
#define LPIPS_OP_SCORE      0x01
#define LPIPS_IO_TIMEOUT_MS 600000

typedef struct {
    pid_t  pid;
    FILE  *wr;
    FILE  *rd;
    char   net[16];
} lpips_proc_t;

static lpips_proc_t g_lpips = { 0, NULL, NULL, { 0 } };

static int lpips_io_timeout_ms(void)
{
    const char *s = getenv("LPIPS_IO_TIMEOUT_MS");
    if (s && *s) {
        long v = atol(s);
        if (v > 0) return (int)(v > 3600000 ? 3600000 : v);
    }
    return LPIPS_IO_TIMEOUT_MS;
}

static int lpips_read_exact(FILE *fp, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    int fd = fileno(fp);
    int timeout = lpips_io_timeout_ms();
    size_t got = 0;
    while (got < n) {
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = POLLIN; pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout);
        if (pr == 0) return -1;
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        ssize_t r = read(fd, p + got, n - got);
        if (r == 0) return -1;
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)r;
    }
    return 0;
}

static int lpips_write_exact(FILE *fp, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    int fd = fileno(fp);
    int timeout = lpips_io_timeout_ms();
    size_t put = 0;
    while (put < n) {
        struct pollfd pfd;
        pfd.fd = fd; pfd.events = POLLOUT; pfd.revents = 0;
        int pr = poll(&pfd, 1, timeout);
        if (pr == 0) return -1;
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        ssize_t w = write(fd, p + put, n - put);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (w == 0) return -1;
        put += (size_t)w;
    }
    return 0;
}

static void lpips_stop(void)
{
    if (g_lpips.wr) { fclose(g_lpips.wr); g_lpips.wr = NULL; }
    if (g_lpips.rd) { fclose(g_lpips.rd); g_lpips.rd = NULL; }
    if (g_lpips.pid > 0) {
        kill(g_lpips.pid, SIGKILL);
        waitpid(g_lpips.pid, NULL, 0);
        g_lpips.pid = 0;
    }
    g_lpips.net[0] = '\0';
}

/* 懒启动: 首次用到 LPIPS 指标时拉起 (模型加载不进时延样本) */
static int lpips_start(const char *net)
{
    if (g_lpips.pid > 0 && strcmp(g_lpips.net, net) == 0) return 0;
    if (g_lpips.pid > 0) lpips_stop();

    const char *py = getenv("IQA_PYTHON");
    if (!py || !*py) py = IQA_PYTHON_BIN;

    signal(SIGPIPE, SIG_IGN);

    int pipe_to_child[2], pipe_from_child[2];
    if (pipe(pipe_to_child) < 0 || pipe(pipe_from_child) < 0) {
        fprintf(stderr, "[bench] lpips pipe() 失败\n");
        return -1;
    }
    int flags;
    flags = fcntl(pipe_to_child[0], F_GETFD);
    if (flags >= 0) fcntl(pipe_to_child[0], F_SETFD, flags | FD_CLOEXEC);
    flags = fcntl(pipe_to_child[1], F_GETFD);
    if (flags >= 0) fcntl(pipe_to_child[1], F_SETFD, flags | FD_CLOEXEC);
    flags = fcntl(pipe_from_child[0], F_GETFD);
    if (flags >= 0) fcntl(pipe_from_child[0], F_SETFD, flags | FD_CLOEXEC);
    flags = fcntl(pipe_from_child[1], F_GETFD);
    if (flags >= 0) fcntl(pipe_from_child[1], F_SETFD, flags | FD_CLOEXEC);

    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "[bench] lpips fork() 失败\n");
        close(pipe_to_child[0]);   close(pipe_to_child[1]);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pipe_to_child[0], STDIN_FILENO);
        close(pipe_to_child[0]); close(pipe_to_child[1]);
        dup2(pipe_from_child[1], STDOUT_FILENO);
        close(pipe_from_child[0]); close(pipe_from_child[1]);
        execl(py, py, IQA_LPIPS_SCRIPT, net, (char *)NULL);
        _exit(127);
    }

    close(pipe_to_child[0]);
    close(pipe_from_child[1]);

    g_lpips.pid = pid;
    g_lpips.wr  = fdopen(pipe_to_child[1], "w");
    g_lpips.rd  = fdopen(pipe_from_child[0], "r");
    if (!g_lpips.wr || !g_lpips.rd) {
        fprintf(stderr, "[bench] lpips fdopen() 失败\n");
        lpips_stop();
        return -1;
    }
    setvbuf(g_lpips.wr, NULL, _IONBF, 0);
    setvbuf(g_lpips.rd, NULL, _IONBF, 0);

    uint8_t ready;
    if (lpips_read_exact(g_lpips.rd, &ready, 1) != 0 ||
        ready != LPIPS_READY_BYTE) {
        fprintf(stderr, "[bench] LPIPS 子进程启动失败 (检查 %s 是否带 "
                        "torch/torchvision/lpips; 脚本: %s)\n",
                py, IQA_LPIPS_SCRIPT);
        lpips_stop();
        return -1;
    }
    snprintf(g_lpips.net, sizeof(g_lpips.net), "%s", net);
    printf("[bench] LPIPS 子进程就绪 (net=%s, python=%s)\n", net, py);
    return 0;
}

/* 单图 LPIPS 打分 (RGB 直传管道, 不落盘) */
static int lpips_score(const uint8_t *rest, const uint8_t *orig,
                       int w, int h, double *out)
{
    uint32_t wl = (uint32_t)w, hl = (uint32_t)h;
    size_t n = (size_t)w * h * 3;
    uint8_t op = LPIPS_OP_SCORE;
    if (lpips_write_exact(g_lpips.wr, &op, 1) != 0 ||
        lpips_write_exact(g_lpips.wr, &wl, 4) != 0 ||
        lpips_write_exact(g_lpips.wr, &hl, 4) != 0 ||
        lpips_write_exact(g_lpips.wr, rest, n) != 0 ||
        lpips_write_exact(g_lpips.wr, orig, n) != 0) {
        fprintf(stderr, "[bench] lpips 写请求失败 (子进程失效)\n");
        return -1;
    }
    uint8_t status;
    float score;
    if (lpips_read_exact(g_lpips.rd, &status, 1) != 0 ||
        lpips_read_exact(g_lpips.rd, &score, 4) != 0) {
        fprintf(stderr, "[bench] lpips 读响应失败 (子进程失效)\n");
        return -1;
    }
    if (status != LPIPS_OK_BYTE) return -1;
    *out = (double)score;
    return 0;
}

/* 单图单指标打分: rest/orig 均为 RGB (w*h*3) */
static int iqa_score_one(const iqa_metric_t *m,
                         const uint8_t *rest, const uint8_t *orig,
                         int w, int h, double *out)
{
    if (m->kind == IQK_PSNR || m->kind == IQK_SSIM) {
        uint8_t *ga = rgb_to_gray(rest, w, h);
        uint8_t *gb = rgb_to_gray(orig, w, h);
        if (!ga || !gb) { free(ga); free(gb); return -1; }
        *out = (m->kind == IQK_PSNR)
               ? iqa_psnr(ga, gb, w, h)
               : iqa_ssim(ga, gb, w, h);
        free(ga);
        free(gb);
        return 0;
    }
    /* LPIPS: 懒启动子进程 */
    if (lpips_start(m->net) != 0) return -1;
    return lpips_score(rest, orig, w, h, out);
}

/* 指标名查找; 未知返回 NULL */
static const iqa_metric_t *iqa_metric_by_name(const char *name)
{
    for (int i = 0; i < IQA_NMETRICS; i++)
        if (strcasecmp(name, IQA_METRICS[i].name) == 0) return &IQA_METRICS[i];
    return NULL;
}

/* IQA summary (per 指标): key=value 统计 + 逐图分值行 */
static int iqa_save_summary(const char *path, const iqa_metric_t *m,
                            const iqa_series_t *s, const char *method_name,
                            int quality)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] IQA summary 打开失败: %s\n", path);
        return -1;
    }

    /* 统计: 全部样本 (含透传满分) / 仅真正压缩 (不含透传) 两套均值;
     * 箱线图按 "仅真正压缩" 口径 (psnr > 100 dB 封顶, 与 iqa.sh 一致) */
    size_t n_all = s->n, n_pth = 0, n_cmp = 0, n_bad = 0;
    double sum_all = 0.0, sum_cmp = 0.0;
    for (size_t i = 0; i < s->n; i++) {
        sum_all += s->vals[i];
        if (s->pth[i]) { n_pth++; continue; }
        double v = s->vals[i];
        if (strcmp(m->name, "psnr") == 0 && v > 100.0) v = 100.0;
        n_cmp++;
        sum_cmp += v;
        if ((m->distort_gt && v > m->distort_thr) ||
            (!m->distort_gt && v < m->distort_thr))
            n_bad++;
    }

    fprintf(f, "# bench_restore_recompress 内置 IQA 统计 "
               "(restore+IQA 合并, 恢复像素未重编码未落盘)\n");
    fprintf(f, "method=%s\n", method_name);
    fprintf(f, "quality=%d\n", quality);
    fprintf(f, "iqa=%s\n", m->name);
    fprintf(f, "count=%zu\n", n_all);
    fprintf(f, "passthrough=%zu\n", n_pth);
    fprintf(f, "compressed=%zu\n", n_cmp);
    fprintf(f, "distortion=%zu\n", n_bad);
    fprintf(f, "distortion_threshold=%s%.4g%s\n",
            m->distort_gt ? ">" : "<", m->distort_thr, m->unit);
    fprintf(f, "mean_all=%.6f%s\n",
            n_all > 0 ? sum_all / (double)n_all : 0.0, m->unit);
    fprintf(f, "mean_compressed=%.6f%s\n",
            n_cmp > 0 ? sum_cmp / (double)n_cmp : 0.0, m->unit);

    /* 箱线图 (仅真正压缩图): 线性插值分位, 同 bench_common/iqa.sh */
    if (n_cmp > 0) {
        double *cap_all = malloc(n_cmp * sizeof(double));
        if (cap_all) {
            size_t k = 0;
            for (size_t i = 0; i < s->n && k < n_cmp; i++) {
                if (s->pth[i]) continue;
                double v = s->vals[i];
                if (strcmp(m->name, "psnr") == 0 && v > 100.0) v = 100.0;
                cap_all[k++] = v;
            }
            qsort(cap_all, n_cmp, sizeof(double), bench_dbl_cmp);
            bench_box_t box;
            if (bench_box_compute(cap_all, n_cmp, &box) == 0) {
                fprintf(f, "box_min=%.6f\n",   box.vmin);
                fprintf(f, "box_p1=%.6f\n",    box.p1);
                fprintf(f, "box_p10=%.6f\n",   box.p10);
                fprintf(f, "box_q1=%.6f\n",    box.q1);
                fprintf(f, "box_median=%.6f\n", box.median);
                fprintf(f, "box_q3=%.6f\n",    box.q3);
                fprintf(f, "box_p90=%.6f\n",   box.p90);
                fprintf(f, "box_p99=%.6f\n",   box.p99);
                fprintf(f, "box_max=%.6f\n",   box.vmax);
                bench_box_free(&box);
            }
            free(cap_all);
        }
    }

    fprintf(f, "# 逐图分值 ([passthrough] = 反压缩回退透传原图, 无损满分)\n");
    for (size_t i = 0; i < s->n; i++)
        fprintf(f, "  %s  %s = %.4f%s%s\n", s->rels[i], m->name,
                s->vals[i], m->unit, s->pth[i] ? " [passthrough]" : "");

    fclose(f);
    return 0;
}

/* IQA 逐图 csv (per 指标): rel,passthrough,value */
static int iqa_save_csv(const char *path, const iqa_metric_t *m,
                        const iqa_series_t *s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] IQA csv 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "rel,passthrough,%s\n", m->name);
    for (size_t i = 0; i < s->n; i++)
        fprintf(f, "%s,%d,%.6f\n", s->rels[i], s->pth[i], s->vals[i]);
    fclose(f);
    return 0;
}

/* ============================================================
 *  主逻辑
 * ============================================================ */
int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    const char *method_name = NULL;
    const char *orig_root = NULL, *metrics_raw = NULL;
    const char *iqa_sum_prefix = NULL, *iqa_csv_prefix = NULL;
    int reps = 1, warm = 0, quality = 6;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) method_name = argv[++i];
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) {
            quality = atoi(argv[++i]);
            if (quality < 0) quality = 0;
        }
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig_root = argv[++i];
        else if (strcmp(argv[i], "-g") == 0 && i + 1 < argc) metrics_raw = argv[++i];
        else if (strcmp(argv[i], "-I") == 0 && i + 1 < argc) iqa_sum_prefix = argv[++i];
        else if (strcmp(argv[i], "-C") == 0 && i + 1 < argc) iqa_csv_prefix = argv[++i];
        else {
            fprintf(stderr, "用法: %s -m <jxl_restore|cheng_restore|mlic_restore|dlpr_restore|jpegls_restore>\n"
                            "  传统模式:  -d <数据集目录|单个文件> -o <输出目录> [-c csv] [-s summary]"
                            " [-n 每图重复] [-w 预热遍数] [-q 质量等级]\n"
                            "  合并模式:  -d <压缩产物目录> -i <原图根> -g <psnr|ssim|alex|vgg|squeeze>[,...]"
                            " [-I <IQA summary前缀>] [-C <IQA csv前缀>]"
                            " [-s 时延summary] [-c 时延csv] [-n 每图重复] [-w 预热遍数] [-q 质量等级]\n"
                            "  (合并模式仅支持 dlpr_restore/mlic_restore, 不落盘恢复图片)\n",
                    argv[0]);
            return 1;
        }
    }
    if (!method_name || !input || reps < 1) {
        fprintf(stderr, "用法: %s -m <jxl_restore|cheng_restore|mlic_restore|dlpr_restore|jpegls_restore>\n"
                        "  传统模式:  -d <数据集目录|单个文件> -o <输出目录> [-c csv] [-s summary]"
                        " [-n 每图重复] [-w 预热遍数] [-q 质量等级]\n"
                        "  合并模式:  -d <压缩产物目录> -i <原图根> -g <指标列表> [-I 前缀] [-C 前缀]"
                        " [-s 时延summary] [-c 时延csv] [-n 每图重复] [-w 预热遍数] [-q 质量等级]\n",
                argv[0]);
        return 1;
    }

    /* ---- 合并模式解析: -g 触发 ---- */
    int merged = (metrics_raw != NULL);
    const iqa_metric_t *metrics[16];
    int n_metrics = 0;
    if (merged) {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s", metrics_raw);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            if (n_metrics >= 16) {
                fprintf(stderr, "[bench] IQA 指标过多 (最多 16)\n");
                return 1;
            }
            const iqa_metric_t *m = iqa_metric_by_name(tok);
            if (!m) {
                fprintf(stderr, "[bench] 未知 IQA 指标: %s"
                                " (支持: psnr|ssim|alex|vgg|squeeze)\n", tok);
                return 1;
            }
            int dup = 0;
            for (int k = 0; k < n_metrics; k++)
                if (metrics[k] == m) dup = 1;
            if (!dup) metrics[n_metrics++] = m;
        }
        if (n_metrics == 0) {
            fprintf(stderr, "[bench] IQA 指标列表为空\n");
            return 1;
        }
        if (strcmp(method_name, "dlpr_restore") != 0 &&
            strcmp(method_name, "mlic_restore") != 0) {
            fprintf(stderr, "[bench] 合并模式 (-g) 仅支持 dlpr_restore/mlic_restore"
                            " (gpu_test 分支只面向这两个方法): %s\n", method_name);
            return 1;
        }
        if (!orig_root) {
            fprintf(stderr, "[bench] 合并模式 (-g) 需要原图根目录 (-i)\n");
            return 1;
        }
        if (out) {
            fprintf(stderr, "[bench] 合并模式 (-g) 不落盘恢复图片, 不接受 -o\n");
            return 1;
        }
        struct stat ost;
        if (stat(orig_root, &ost) != 0 || !S_ISDIR(ost.st_mode)) {
            fprintf(stderr, "[bench] 原图根目录不可访问: %s\n", orig_root);
            return 1;
        }
    } else if (!out) {
        fprintf(stderr, "[bench] 传统模式需要输出目录 (-o)\n");
        return 1;
    }

    const char *ext = method_ext_of(method_name);
    if (!ext) {
        fprintf(stderr, "[bench] 不支持的恢复方法: %s"
                        " (仅 jxl_restore/cheng_restore/mlic_restore/dlpr_restore/jpegls_restore)\n",
                method_name);
        return 1;
    }

    /* 方法查找 (与方法注册表一致) */
    const recompress_method_t *methods = get_method_registry(NULL);
    int mcount;
    get_method_registry(&mcount);
    const recompress_method_t *method = NULL;
    for (int i = 0; i < mcount; i++) {
        if (strcmp(methods[i].name, method_name) == 0) {
            method = &methods[i];
            break;
        }
    }
    if (!method || !method->process) {
        fprintf(stderr, "[bench] 方法未注册: %s\n", method_name);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ext) != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ext);
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    /* 回退透传收集 (仅目录输入): 反压缩回退保留的原 JPEG/PNG 与压缩产物混布 */
    size_t pt_total = 0;
    if (S_ISDIR(st.st_mode)) {
        pt_collect(input, "");
        for (size_t i = 0; i < pt_n; ) {
            if (pt_has_method_sibling(pt_ents[i].rel, ext)) {
                pt_ents[i] = pt_ents[pt_n - 1];
                pt_n--;
            } else {
                i++;
            }
        }
        pt_total = pt_n;
    }
    if (bench_nents == 0 && pt_total == 0) {
        fprintf(stderr, "[bench] 未找到 %s 文件: %s\n", ext, input);
        free(bench_ents);
        return 1;
    }
    bench_sort_ents();

    printf("[bench] 方法: %s (recompress, 扩展名 %s, 质量 %d)%s\n",
           method->name, ext, quality, merged ? " [restore+IQA 合并模式]" : "");
    if (merged) {
        printf("[bench] 数据集: %s (%zu 个文件), 每图 %d 次, 预热 %d 遍, 原图: %s\n",
               input, bench_nents, reps, warm, orig_root);
        printf("[bench] IQA 指标:");
        for (int k = 0; k < n_metrics; k++)
            printf(" %s", metrics[k]->name);
        printf(" (时延 = 读文件+解码, 不含 JPEG 编码/落盘)\n");
        printf("[bench] 透传: %zu 个回退原图 (不计时延, IQA 按无损满分计入)\n",
               pt_total);
    } else {
        printf("[bench] 数据集: %s (%zu 个文件), 每图 %d 次, 预热 %d 遍, 输出: %s\n",
               input, bench_nents, reps, warm, out);
    }

    /* 方法初始化 (mlic/dlpr 启动 Python 子进程并加载模型) 在计时前完成 */
    if (method->init && method->init(quality) != 0) {
        fprintf(stderr, "[bench] 方法初始化失败: %s\n", method->name);
        free(bench_ents);
        return 1;
    }

    /* 合并模式: 方法端免编码 raw 模式 (解出 RGB 不再 JPEG 编码) */
    get_raw_rgb_fn_t get_rgb = NULL;
    if (merged) {
        if (strcmp(method_name, "dlpr_restore") == 0) {
            method_dlpr_restore_set_raw_mode(1);
            get_rgb = method_dlpr_restore_get_raw_rgb;
        } else {
            method_mlic_restore_set_raw_mode(1);
            get_rgb = method_mlic_restore_get_raw_rgb;
        }
    }

    if (warm > 0) {
        for (int w = 0; w < warm; w++)
            bench_warm_tree(input);
        printf("[bench] 预热完成\n");
    }

    if (!merged)
        ensure_dir_exists(out);

    FILE *csvf = NULL;
    if (csv) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] CSV 打开失败: %s\n", csv);
            if (method->fini) method->fini();
            lpips_stop();
            free(bench_ents);
            return 1;
        }
        fprintf(csvf, "cmp,rep,ms\n");
    }

    size_t ns = 0;
    int fail = 0;
    double wall_s = 0.0;
    double *samples = NULL;

    /* IQA 得分序列 (每指标一组) */
    iqa_series_t series[16];
    memset(series, 0, sizeof(series));

    if (bench_nents > 0) {
        samples = malloc(bench_nents * (size_t)reps * sizeof(double));
        if (!samples) {
            fprintf(stderr, "[bench] 样本缓冲分配失败\n");
            if (csvf) fclose(csvf);
            if (method->fini) method->fini();
            lpips_stop();
            free(bench_ents);
            return 1;
        }
        double t0 = bench_now_ms();
        for (size_t i = 0; i < bench_nents; i++) {
            for (int r = 1; r <= reps; r++) {
                double a = bench_now_ms();
                int ret;
                const uint8_t *rgb = NULL;
                int rw = 0, rh = 0;
                if (merged)
                    ret = restore_one_raw(&bench_ents[i], method, get_rgb,
                                          &rgb, &rw, &rh);
                else
                    ret = restore_one(&bench_ents[i], method, out);
                double b = bench_now_ms();
                if (ret != 0) {
                    fail++;
                    continue;
                }
                samples[ns++] = b - a;
                if (csvf)
                    fprintf(csvf, "%s,%d,%.3f\n", bench_ents[i].rel, r, b - a);

                /* IQA: 每图只算一次 (rep 1); rgb 在下次 process 前有效 */
                if (merged && r == 1) {
                    char orig_path[BENCH_PATH_MAX * 2];
                    uint8_t *orig_raw = NULL, *orig_rgb = NULL;
                    size_t orig_len = 0;
                    int ow = 0, oh = 0;
                    if (bench_resolve_orig(orig_root, bench_ents[i].rel,
                                           orig_path, sizeof(orig_path)) != 0) {
                        fprintf(stderr, "[bench] IQA 原图缺失, 跳过: %s\n",
                                bench_ents[i].rel);
                        continue;
                    }
                    if (bench_read_file(orig_path, &orig_raw, &orig_len) != 0 ||
                        bench_decode_image_rgb(orig_raw, orig_len,
                                               &orig_rgb, &ow, &oh) != 0) {
                        fprintf(stderr, "[bench] IQA 原图解码失败, 跳过: %s\n",
                                orig_path);
                        free(orig_raw);
                        continue;
                    }
                    free(orig_raw);
                    if (ow != rw || oh != rh) {
                        fprintf(stderr, "[bench] IQA 尺寸不匹配, 跳过: %s"
                                        " (原图 %dx%d vs 还原 %dx%d)\n",
                                bench_ents[i].rel, ow, oh, rw, rh);
                        free(orig_rgb);
                        continue;
                    }
                    for (int k = 0; k < n_metrics; k++) {
                        double v;
                        if (iqa_score_one(metrics[k], rgb, orig_rgb,
                                          rw, rh, &v) != 0) {
                            fprintf(stderr, "[bench] IQA %s 打分失败, 跳过: %s\n",
                                    metrics[k]->name, bench_ents[i].rel);
                            continue;
                        }
                        iqa_series_push(&series[k], v, 0, bench_ents[i].rel);
                    }
                    free(orig_rgb);
                }
            }
        }
        wall_s = (bench_now_ms() - t0) / 1e3;
        printf("\n");
    }

    if (method->fini) method->fini();
    lpips_stop();

    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    /* ---- 透传处理 ----
     * 传统模式: 复制到输出目录 (不计时延); 合并模式: 按无损满分计入 IQA */
    if (pt_total > 0) {
        if (merged) {
            for (size_t i = 0; i < pt_n; i++)
                for (int k = 0; k < n_metrics; k++)
                    iqa_series_push(&series[k], metrics[k]->perfect, 1,
                                    pt_ents[i].rel);
            printf("[bench] 回退透传: %zu 个原 JPEG/PNG 按无损满分计入 IQA"
                   " (不计时延样本)\n", pt_total);
        } else {
            int pt_fail = 0;
            for (size_t i = 0; i < pt_n; i++)
                if (pt_copy_one(&pt_ents[i], out) != 0)
                    pt_fail++;
            printf("[bench] 回退透传: %zu 个原 JPEG/PNG 已复制到输出"
                   " (不计时延样本)\n", pt_total - (size_t)pt_fail);
            if (pt_fail > 0)
                printf("[bench] 警告: %d 个透传失败\n", pt_fail);
        }
    }

    /* ---- IQA 输出 (合并模式) ---- */
    if (merged) {
        for (int k = 0; k < n_metrics; k++) {
            const iqa_metric_t *m = metrics[k];
            double sum_all = 0.0, sum_cmp = 0.0;
            size_t n_pth = 0, n_cmp = 0;
            for (size_t i = 0; i < series[k].n; i++) {
                sum_all += series[k].vals[i];
                if (series[k].pth[i]) { n_pth++; continue; }
                sum_cmp += series[k].vals[i];
                n_cmp++;
            }
            printf("[bench] IQA %-8s 均值(全部)=%.4f%s  均值(仅真正压缩图)=%.4f%s"
                   "  (样本 %zu, 透传 %zu, 失真阈值 %s%.4g%s)\n",
                   m->name,
                   series[k].n > 0 ? sum_all / (double)series[k].n : 0.0, m->unit,
                   n_cmp > 0 ? sum_cmp / (double)n_cmp : 0.0, m->unit,
                   series[k].n, n_pth,
                   m->distort_gt ? ">" : "<", m->distort_thr, m->unit);
            if (iqa_sum_prefix) {
                char path[BENCH_PATH_MAX * 2];
                snprintf(path, sizeof(path), "%s_%s.txt", iqa_sum_prefix, m->name);
                if (iqa_save_summary(path, m, &series[k], method_name,
                                     quality) == 0)
                    printf("[bench] IQA summary: %s\n", path);
            }
            if (iqa_csv_prefix) {
                char path[BENCH_PATH_MAX * 2];
                snprintf(path, sizeof(path), "%s_%s.csv", iqa_csv_prefix, m->name);
                if (iqa_save_csv(path, m, &series[k]) == 0)
                    printf("[bench] IQA csv: %s\n", path);
            }
            free(series[k].vals);
            free(series[k].pth);
            free(series[k].rels);
        }
    }

    /* ---- 时延统计 (两种模式同口径, 样本构成不同) ---- */
    if (bench_nents > 0) {
        bench_box_t box;
        if (bench_box_compute(samples, ns, &box) != 0) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            free(samples);
            free(bench_ents);
            free(pt_ents);
            return 1;
        }
        if (sum && bench_box_save(sum, &box, fail, ns, wall_s) == 0)
            printf("[bench] 箱线图统计: %s\n", sum);
        if (merged) {
            printf("[bench] 单图恢复时延 (读文件+解码, ms, %zu 样本, 失败 %d,"
                   " 总耗时 %.1fs):\n", box.count, fail, wall_s);
            printf("[bench]   均值=%.3f  最小=%.3f  Q1=%.3f  中位=%.3f  Q3=%.3f"
                   "  最大=%.3f\n",
                   box.mean, box.vmin, box.q1, box.median, box.q3, box.vmax);
            printf("[bench]   IQR=%.3f (全部指标按所有样本计算, 不剔除离群点)\n",
                   box.iqr);
        } else {
            bench_box_print(&box, fail, wall_s);
        }
        bench_box_free(&box);
    } else if (sum) {
        /* 全部回退透传: 无时延样本, summary 仅记录透传信息 */
        FILE *f = fopen(sum, "w");
        if (f) {
            fprintf(f, "# bench_restore 箱线图统计 (无 %s 样本: 全部反压缩回退透传)\n", ext);
            fprintf(f, "count=0\nfail=0\npassthrough=%zu\n", pt_total);
            fclose(f);
            printf("[bench] 箱线图统计 (无时延样本): %s\n", sum);
        }
    }

    free(pt_ents);
    free(samples);
    free(bench_ents);
    return fail > 0 ? 1 : 0;
}
