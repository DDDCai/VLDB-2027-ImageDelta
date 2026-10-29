/**
 * bench_restore.c - 单图恢复时延基准测试
 *
 * 语义: 在单进程内对数据集逐个 .cmp 调用 restore_run 的单文件入口
 *       (与 CLI "-r <file.cmp>" 同款), 即 "只恢复该图" 的冷恢复:
 *       链上中间 base 走内存产物直传不落盘, rset 每 run 独立重建,
 *       调用间无跨图去重。相比逐图 fork 进程, 免去 exec/动态链接
 *       开销, 计时更纯净。
 *
 * 计时: CLOCK_MONOTONIC 包裹每次 restore_run, 统计 WALL 时延 (ms)。
 *
 * 统计: 输出绘制箱线图所需的全部数据 (分位数线性插值,
 *       与 numpy.percentile/R 默认一致; 全部指标按所有样本计算,
 *       不做离群点检测与剔除):
 *         最小值 / P1(1%) / P10(10%) / Q1(25%) / 中位数 / Q3(75%) /
 *         P90(90%) / P99(99%) / 最大值 / 平均值 / IQR
 *       去重类方法只压缩匹配上的图, 仅作 base 的未压缩图 (无差量、不
 *       产生 cmp) 同样是恢复目标; 与 recompress 类方法 (全部图都压缩)
 *       对比时若只统计 cmp 会高估时延。故按三种口径各出一段统计
 *       (summary 同文件三段, 段间以 # 注释行分隔):
 *         [含 base] 首段 (键名与旧版一致): 样本 = 被压缩 cmp 到像素的
 *                   时延 + 仅作 base 的未压缩图解码到像素的实测时延,
 *                   即完整数据集口径;
 *         [不含 base] 次段 (键名加 nonbase_ 前缀): 仅被压缩 cmp 的
 *                   单图恢复时延;
 *         [仅 base] 末段 (键名加 base_ 前缀): 仅保留原图 JPEG 解码到
 *                   像素的时延 (归因段)
 *       summary 另含总耗时 (wall_s)、成功恢复图片数与总吞吐
 *       (throughput_imgs_per_s = 全部实测图片数 / 总耗时; 该汇总与
 *       chain_depth_* 按 cmp 条目统计)
 *
 * 统一时延口径 "恢复 = 解码出像素" (与 abs_delta/jxl.sh、jxl_base.sh 一致):
 *   - cmp: 恢复止于得到像素。imdedup (METHOD=3) 与 compass 的 DCT_SUB
 *     产物 (dct 模式 / auto 的无损分支) 恢复产物都是 DCT: 不给 -o
 *     (不落盘) 时, 恢复端在 IDCT 解码出像素后即结束, 不重编码 JPEG、
 *     不落盘, 时延采样止于该像素产出时刻 (g_restore_pixel_ready_ms);
 *     给 -o 时保持常规恢复语义 (编码落盘 jpg 供 iqa, 时延含编码);
 *   - 仅作 base 的未压缩图 (不产生 cmp, 压缩端保留原图): 给出 -i 原图
 *     数据集目录后, 逐张从原 JPEG 解码出像素并实测时延 (不再按 0ms
 *     计), 计入 [含 base] 与 [仅 base] 归因段。base 清单位于
 *     <输入目录>/base_images.txt (write 阶段落盘); 无清单时按 -b 张数
 *     做输出差集定位。未给 -i 时无法定位/解码, 仍回退为 -b 张 0ms
 *     样本 ([含 base] 口径与旧版一致)。
 *
 * 链层分布: 统计各 cmp 所在差量链的层数 (口径同 §7.7: 未压缩原图 =
 *       第 1 层, 以第 n 层为 base 的 cmp = 第 n+1 层)。恢复端沿 cmp
 *       头部 base_path 递归 (指 cmp = 链上节点, 指 jpg = 链根), 据此
 *       静态回溯层数: 只读 cmp 头部, 不解析差量, 计时前完成不扰动
 *       时延测量。控制台打印直方图, summary 逐层写 chain_depth_<n>=
 *       <count> (未知单列 chain_depth_unknown), csv 增加逐样本 depth
 *       列 (未知/链断裂/成环为 -1)
 *
 * 用法:
 *   bin/bench_restore -d <cmp数据集目录|单个.cmp> [-o <输出目录>] \
 *       [-i <原图数据集目录>] [-c <csv路径>] [-s <summary路径>] \
 *       [-n <每图重复次数>] [-w <预热遍数>] [-b <base图数>] [-j|-l]
 *
 *   -o 输出:    恢复 jpg 输出目录 (供 iqa); 省略时不重编码/不落盘,
 *               恢复止于像素 (imdedup 等无损方法的默认实验口径)
 *   -c csv:     逐样本明细 "cmp,depth,rep,ms" (仅被压缩 cmp, 离群点判定可自行复现)
 *   -s summary: 箱线图统计汇总 (key=value, 含 base / 不含 base / 仅 base 三段)
 *   -i 原图:    原图数据集目录 (定位 base 清单并逐张解码出像素计时;
 *               省略时 base 仍按 -b 张 0ms 样本计入含 base 口径)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0 不预热)
 *   -b 图数:    仅作 base 的未压缩图张数 (无差量、不产生 cmp 文件);
 *               给 -i 时用于无 base_images.txt 的差集定位与一致性校验,
 *               未给 -i 时按 0ms 样本计入 [含 base] 口径 (每张按 -n 计);
 *               由压缩统计的 "总图片数: ... base: N" / "Base图片数: N" 得到
 *   -j jxl模式: --jxl-base 压缩产物 (cmp + jxl + 回退jpg) 的恢复时延。
 *               收集 .cmp 与 .jxl 两类条目: cmp 逐图冷恢复 (链根为 .jxl
 *               时 restore_run 内部先解码 base); .jxl 逐图解码还原 jpg
 *               (restore_jxl_entry, 与恢复主流程同一路径)。
 *               口径与默认模式同构的三段:
 *                 [含 base]    全体 = cmp + jxl + 保留原图, 全部实测;
 *                 [不含 base]  非base = cmp + jxl 全部实测 (键名 nonbase_
 *                              前缀);
 *                 [仅 base]    仅保留原图 JPEG 解码到像素 (base_ 前缀)。
 *               另加附加段 [仅 jxl] (键名 jxl_ 前缀): 仅 .jxl base 的
 *               解码恢复时延, 供 JXL 代价归因。
 *               -b/-i 含义同默认模式: 保留原图张数与定位目录 (给 -i 时
 *               逐张解码计时, 否则按 -b 张 0ms 样本)。
 *   -l jls模式: --base-codec jpegls 压缩产物 (cmp + jls + 回退jpg) 的
 *               恢复时延, 与 -j 完全同构 (收集 .jls、restore_jls_entry
 *               解码还原 jpg、归因段键名 jls_ 前缀; -j/-l 互斥)。
 *               .jls 为近无损 base, 解码还原 jpg 与原图有界误差。
 *   -o 指向 /dev/shm 可基本剔除输出写盘的方差
 * 输出保持与数据集一致的相对子目录结构 (<out>/<rel 路径>.jpg)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "omp_threads.h"

/* ---- 条目收集 (路径超长则跳过并告警) ---- */
typedef struct {
    char   abs[MAX_PATH_LEN * 2];
    char   rel[MAX_PATH_LEN];
    time_t m_sec;   /* mtime 秒: 处理顺序键 */
    long   m_nsec;  /* mtime 纳秒: 区分同一秒内落盘的链序节点 */
    int    depth;   /* 差量链层数 (0=未统计, -1=未知: 头解析失败/链断裂/成环) */
    int    is_jxl;  /* 1 = base 产物图 (-j 收 .jxl / -l 收 .jls, 解码还原 jpg) */
} cmp_ent_t;

static cmp_ent_t *g_ents  = NULL;
static size_t     g_nents = 0, g_cap = 0;
static int        g_jxl_mode = 0;   /* -j: 收集并实测 .jxl base 恢复时延 */
static int        g_jls_mode = 0;   /* -l: 收集并实测 .jls base 恢复时延 */
static long       g_base_imgs = 0;  /* -b 仅作 base 的未压缩图张数 (定位差集/校验) */

static int is_cmp_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".cmp") == 0;
}

static int is_jpg_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && (strcasecmp(ext, ".jpg") == 0 ||
                   strcasecmp(ext, ".jpeg") == 0);
}

static int is_jxl_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".jxl") == 0;
}

static int is_jls_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".jls") == 0;
}

static int ents_push(const char *abs, const char *rel, const struct stat *st,
                     int is_jxl)
{
    if (g_nents == g_cap) {
        size_t ncap = g_cap ? g_cap * 2 : 4096;
        cmp_ent_t *ne = realloc(g_ents, ncap * sizeof(cmp_ent_t));
        if (!ne) return -1;
        g_ents = ne;
        g_cap = ncap;
    }
    cmp_ent_t *e = &g_ents[g_nents];
    if (snprintf(e->abs, sizeof(e->abs), "%s", abs) >= (int)sizeof(e->abs) ||
        snprintf(e->rel, sizeof(e->rel), "%s", rel) >= (int)sizeof(e->rel)) {
        fprintf(stderr, "[bench] 路径过长, 跳过: %s\n", abs);
        return 0;
    }
    e->m_sec  = st->st_mtim.tv_sec;
    e->m_nsec = st->st_mtim.tv_nsec;
    e->depth  = 0;
    e->is_jxl = is_jxl;
    g_nents++;
    return 0;
}

/* 排序键: mtime 新→旧, 与 restore 目录模式语义一致 (压缩端 write FIFO
 * 保证 base 先于引用者落盘, 新→旧 ≈ 链层深→浅); 同刻按 rel 字典序保持确定 */
static int ents_time_desc(const void *a, const void *b)
{
    const cmp_ent_t *ea = a, *eb = b;
    if (ea->m_sec != eb->m_sec) return ea->m_sec > eb->m_sec ? -1 : 1;
    if (ea->m_nsec != eb->m_nsec) return ea->m_nsec > eb->m_nsec ? -1 : 1;
    return strcmp(ea->rel, eb->rel);
}

/* 递归收集全树 .cmp 与 (-j 模式) .jxl (rel 为相对数据集根的路径) */
static void collect_cmps(const char *dir, const char *rel_prefix)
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
        char full[MAX_PATH_LEN * 2], rel[MAX_PATH_LEN * 2];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        snprintf(rel, sizeof(rel), "%s%s%s",
                 rel_prefix, rel_prefix[0] ? "/" : "", e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            collect_cmps(full, rel);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            continue;
        if (is_cmp_file(e->d_name))
            ents_push(full, rel, &st, 0);
        else if (g_jxl_mode && is_jxl_file(e->d_name))
            ents_push(full, rel, &st, 1);
        else if (g_jls_mode && is_jls_file(e->d_name))
            ents_push(full, rel, &st, 1);
    }
    closedir(d);
}

/* ---- 预热: 读全部普通文件进 page cache, 消除冷盘噪声 ---- */
static void warm_read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    static char buf[1 << 18];
    while (fread(buf, 1, sizeof(buf), f) > 0) {}
    fclose(f);
}

static void warm_tree(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char full[MAX_PATH_LEN * 2];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            warm_tree(full);
        } else if (S_ISREG(st.st_mode)) {
            warm_read_file(full);
        }
    }
    closedir(d);
}

/* 为单个 cmp 计算保持相对子目录结构的输出目录:
 * rel 含子目录 (如 "sub/x.cmp") 时返回 "<out>/sub" (自动创建);
 * 顶层文件返回 out 本身。单文件恢复按 basename 落盘,
 * 借此把输出布局对齐为与压缩输入一致的相对结构 */
static int ensure_entry_out_dir(const char *out, const char *rel,
                                char *buf, size_t cap)
{
    const char *slash = strrchr(rel, '/');
    if (!slash) {
        snprintf(buf, cap, "%s", out);
        return 0;
    }
    int n = snprintf(buf, cap, "%s/%.*s", out, (int)(slash - rel), rel);
    if (n < 0 || (size_t)n >= cap) return -1;
    ensure_dir_exists(buf);
    return 0;
}

/* ============================================================
 *  链层分布统计
 *  层数口径 (§7.7): 未压缩原图 = 第 1 层, 以第 n 层为 base 的
 *  cmp = 第 n+1 层。恢复端 restore.c 沿 cmp 头部 base_path 递归
 *  (指 cmp = 链上节点, 指 jpg = 链根), 据此静态回溯各 cmp 层数:
 *  只读头部 (magic + 长度 + base_path), 不解析差量, 开销可忽略,
 *  且在计时前完成, 不扰动时延测量。
 * ============================================================ */
#define BENCH_CHAIN_MAX_DEPTH   64   /* 防引用环 (与 restore.c MAX_RESTORE_DEPTH 一致) */
#define BENCH_CHAIN_HIST_SLOTS  (BENCH_CHAIN_MAX_DEPTH + 2)  /* [0]=未知, [1..65]=层数 */

static size_t g_depth_hist[BENCH_CHAIN_HIST_SLOTS];

/* 读 cmp 头部 base_path (compress_format.c write_cmp_header 布局:
 * magic(4) | u16 version | u16 diff_method | u16 compress_method
 * | u32 base_path_len (LE) | base_path 字节)。成功 0, 失败 -1 */
static int cmp_read_base_path(const char *path, char *base, size_t cap)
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

/* 沿 base_path 链递归求层数; 失败/成环/超限返回 -1 */
static int chain_depth_walk(const char *path, int guard)
{
    if (guard > BENCH_CHAIN_MAX_DEPTH) return -1;
    char base[MAX_PATH_LEN * 2];
    if (cmp_read_base_path(path, base, sizeof(base)) != 0) return -1;
    if (!is_cmp_file(base)) return 2;   /* base 为 jpg (第 1 层) → 本 cmp 第 2 层 */
    int d = chain_depth_walk(base, guard + 1);
    return d < 0 ? -1 : d + 1;
}

static int chain_depth_of(const char *path)
{
    return chain_depth_walk(path, 0);
}

static void depth_hist_add(int depth)
{
    if (depth < 0) { g_depth_hist[0]++; return; }
    if (depth >= BENCH_CHAIN_HIST_SLOTS) depth = BENCH_CHAIN_HIST_SLOTS - 1;
    g_depth_hist[depth]++;
}

/* 控制台打印直方图 (仅非零层) */
static void depth_hist_print(void)
{
    if (g_jxl_mode)
        printf("[bench] 链层分布 (.jxl base/未压缩原图=第1层, 以第n层为base的cmp=第n+1层):\n");
    else
        printf("[bench] 链层分布 (未压缩原图=第1层, 以第n层为base的cmp=第n+1层):\n");
    for (int d = 1; d < BENCH_CHAIN_HIST_SLOTS; d++) {
        if (!g_depth_hist[d]) continue;
        printf("[bench]   第%d层: %zu (%.1f%%)\n", d, g_depth_hist[d],
               g_nents ? 100.0 * (double)g_depth_hist[d] / (double)g_nents : 0.0);
    }
    if (g_depth_hist[0])
        printf("[bench]   未知 (头解析失败/链断裂/成环): %zu (%.1f%%)\n",
               g_depth_hist[0],
               g_nents ? 100.0 * (double)g_depth_hist[0] / (double)g_nents : 0.0);
}

/* summary 追加链层分布 (key=value) */
static void depth_hist_save(FILE *f)
{
    fprintf(f, "chain_depth_unknown=%zu\n", g_depth_hist[0]);
    for (int d = 1; d < BENCH_CHAIN_HIST_SLOTS; d++)
        if (g_depth_hist[d])
            fprintf(f, "chain_depth_%d=%zu\n", d, g_depth_hist[d]);
}

/* ---- 计时 ---- */
static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* ============================================================
 *  统一时延口径 "恢复 = 解码出像素"
 *
 *  imdedup 的恢复产物为 DCT: 不落盘模式下置
 *  g_restore_decode_top_pixels=1, 恢复端立即 IDCT 为像素并结束, 把像素
 *  产出时刻写入 g_restore_pixel_ready_ms。钩子在此采样 —— 得到像素即
 *  恢复结束 (不重编码、不落盘)。给 -o 时保持常规恢复语义 (供 iqa)。
 * ============================================================ */
static double g_img_t0  = 0.0;   /* 单次恢复起始 (主循环设置) */
static double g_hook_ms = 0.0;   /* 钩子采样值 */
static int    g_hook_on = 0;     /* 本次恢复钩子是否触发 */

static void bench_pixel_hook(const char *rel_path, const image_t *img,
                             const dct_coeff_t *dct)
{
    (void)rel_path; (void)img; (void)dct;
    double t = (g_restore_pixel_ready_ms > 0.0) ? g_restore_pixel_ready_ms
                                                : now_ms();
    g_hook_ms = t - g_img_t0;
    g_hook_on = 1;
}

/* ============================================================
 *  仅作 base 的未压缩图发现 (恢复 = 从原 JPEG 解码出像素并计时)
 *
 *  优先读 <输入目录>/base_images.txt (write 阶段权威落盘的保留原图
 *  绝对路径清单, 每行一个); 无清单时按 -b 张数扫描 -i 原图目录, 用
 *  输出条目的 stem 做差集。结果按 rel 排序。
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

/* 输出条目 stem (去扩展名) 的有序视图, 供差集定位 */
typedef struct {
    const char *rel;
    size_t      len;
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

static const char *g_base_orig_dir = NULL;   /* 差集扫描的 -i 根 */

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
        char full[MAX_PATH_LEN * 2];
        char rel[MAX_PATH_LEN];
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
        if (!is_jpg_file(e->d_name))
            continue;

        const char *dot = strrchr(rel, '.');
        size_t stem_len = dot ? (size_t)(dot - rel) : strlen(rel);
        if (!out_stem_find(stems, nstems, rel, stem_len))
            (void)base_ent_push(full, rel);
    }
    closedir(d);
}

/* 绝对路径 → rel (优先剥 -i 原图目录前缀; 否则取 basename) 并入列 */
static int push_base_from_abs(const char *abs)
{
    char rel[MAX_PATH_LEN];
    size_t dl = g_base_orig_dir ? strlen(g_base_orig_dir) : 0;
    if (dl > 0 && strncmp(abs, g_base_orig_dir, dl) == 0 && abs[dl] == '/') {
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

/* 读取 <输入目录>/base_images.txt; 返回 1 = 已使用该清单, 0 = 不存在 */
static int load_base_list_file(const char *input_root)
{
    char path[MAX_PATH_LEN * 2];
    if (snprintf(path, sizeof(path), "%s/base_images.txt", input_root)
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

    char line[MAX_PATH_LEN * 2];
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

/* 发现仅作 base 的未压缩图: $1 输入目录 (含 base_images.txt) $2 原图目录
 * 返回 0 成功 (g_nbases 为发现数) */
static int discover_bases(const char *input_root, const char *orig_dir)
{
    g_base_orig_dir = orig_dir;
    int used_list = load_base_list_file(input_root);

    if (!used_list && g_base_imgs > 0) {
        out_stem_t *stems = NULL;
        if (g_nents > 0) {
            stems = malloc(g_nents * sizeof(*stems));
            if (!stems) return -1;
            for (size_t i = 0; i < g_nents; i++) {
                const char *r = g_ents[i].rel;
                const char *dot = strrchr(r, '.');
                stems[i].rel = r;
                stems[i].len = dot ? (size_t)(dot - r) : strlen(r);
            }
            qsort(stems, g_nents, sizeof(*stems), out_stem_cmp);
        }
        scan_base_tree(orig_dir, "", stems, g_nents);
        free(stems);
    }

    if (g_nbases > 1)
        qsort(g_bases, g_nbases, sizeof(*g_bases), base_ent_cmp_rel);
    return 0;
}

/* ============================================================
 *  箱线图统计
 *  Q1/median/Q3 用线性插值分位数 (与 numpy.percentile /
 *  R quantile type-7 一致); 全部指标按所有样本计算,
 *  不做离群点检测与剔除。
 * ============================================================ */
typedef struct {
    size_t  count;                       /* 样本数 */
    double  mean;                        /* 平均值 */
    double  vmin, vmax;                  /* 全体样本最小/最大 */
    double  p1;                          /* 1% 分位 */
    double  p10;                         /* 10% 分位 */
    double  q1, median, q3;              /* 25%/50%/75% 分位 */
    double  p90;                         /* 90% 分位 */
    double  p99;                         /* 99% 分位 */
    double  iqr;                         /* Q3 - Q1 */
    double *sorted;                      /* 内部排序副本 (打印后统一释放) */
} box_stats_t;

/* 线性插值分位数, v 升序, q ∈ [0,1] */
static double pct_lin(const double *v, size_t n, double q)
{
    if (n == 1) return v[0];
    double pos = (double)(n - 1) * q;
    size_t i = (size_t)pos;
    if (i + 1 >= n) return v[n - 1];
    double frac = pos - (double)i;
    return v[i] + frac * (v[i + 1] - v[i]);
}

static int dbl_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void box_free(box_stats_t *b)
{
    free(b->sorted);
    memset(b, 0, sizeof(*b));
}

static int box_compute(const double *v, size_t n, box_stats_t *b)
{
    memset(b, 0, sizeof(*b));
    if (n == 0) return -1;

    b->sorted = malloc(n * sizeof(double));
    if (!b->sorted) {
        box_free(b);
        return -1;
    }
    memcpy(b->sorted, v, n * sizeof(double));
    qsort(b->sorted, n, sizeof(double), dbl_cmp);

    const double *s = b->sorted;
    b->count = n;

    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += s[i];
    b->mean = sum / (double)n;
    b->vmin = s[0];
    b->vmax = s[n - 1];

    b->p1     = pct_lin(s, n, 0.01);
    b->p10    = pct_lin(s, n, 0.10);
    b->q1     = pct_lin(s, n, 0.25);
    b->median = pct_lin(s, n, 0.50);
    b->q3     = pct_lin(s, n, 0.75);
    b->p90    = pct_lin(s, n, 0.90);
    b->p99    = pct_lin(s, n, 0.99);
    b->iqr    = b->q3 - b->q1;
    return 0;
}

/* 控制台打印 (tag = 口径名; zero_cnt = 该口径中计 0ms 的 base 样本数) */
static void box_print(const char *tag, const box_stats_t *b, size_t zero_cnt,
                      int fail, double wall_s)
{
    if (zero_cnt > 0)
        printf("\n[bench] 单图恢复时延 (%s, ms, %zu 样本 = cmp %zu + base %zu,"
               " 失败 %d, 总耗时 %.1fs):\n",
               tag, b->count, b->count - zero_cnt, zero_cnt, fail, wall_s);
    else
        printf("\n[bench] 单图恢复时延 (%s, ms, %zu 样本, 失败 %d, 总耗时 %.1fs):\n",
               tag, b->count, fail, wall_s);
    printf("[bench]   均值=%.3f  最小=%.3f  Q1=%.3f  中位=%.3f  Q3=%.3f  最大=%.3f\n",
           b->mean, b->vmin, b->q1, b->median, b->q3, b->vmax);
    printf("[bench]   IQR=%.3f (全部指标按所有样本计算, 不剔除离群点)\n",
           b->iqr);
}

/* summary 单段时延统计 (key=value, 键名顺序与旧版一致)。
 * prefix: 不含 base 段用 "nonbase_" 与含 base 段同名键并存互不覆盖 */
static void box_save_block(FILE *f, const box_stats_t *b, const char *prefix,
                           int fail, double wall_s)
{
    fprintf(f, "%scount=%zu\n", prefix, b->count);
    fprintf(f, "%sfail=%d\n", prefix, fail);
    fprintf(f, "%swall_s=%.2f\n", prefix, wall_s);
    fprintf(f, "%smean=%.6f\n", prefix, b->mean);
    fprintf(f, "%smin=%.6f\n", prefix, b->vmin);
    fprintf(f, "%sp1=%.6f\n", prefix, b->p1);
    fprintf(f, "%sp10=%.6f\n", prefix, b->p10);
    fprintf(f, "%sq1=%.6f\n", prefix, b->q1);
    fprintf(f, "%smedian=%.6f\n", prefix, b->median);
    fprintf(f, "%sq3=%.6f\n", prefix, b->q3);
    fprintf(f, "%sp90=%.6f\n", prefix, b->p90);
    fprintf(f, "%sp99=%.6f\n", prefix, b->p99);
    fprintf(f, "%smax=%.6f\n", prefix, b->vmax);
    fprintf(f, "%siqr=%.6f\n", prefix, b->iqr);
}

/* summary 文件: 三段 key=value。首段 [含 base] 键名与旧版完全一致
 * (count/fail/wall_s/mean 至 iqr, chain_depth_*, total_* 系列), 时延
 * 样本 = cmp 到像素 + 仅作 base 的原图 JPEG 解码到像素 (均实测);
 * 次段 [不含 base] (nonbase_ 前缀) 仅 cmp; 尾段 [仅 base] (base_ 前缀,
 * 仅在有实测 base 样本时输出) 为 base 解码归因。
 * chain_depth 与 total_* 汇总为实测口径 (cmp + base), 只写一次 */
static int box_save(const char *path, const box_stats_t *b_with,
                    const box_stats_t *b_without, const box_stats_t *b_base,
                    int fail, size_t ok_imgs, size_t ok_base,
                    int fail_base, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\";\n");
    fprintf(f, "#   cmp: 恢复止于得到像素 (imdedup 不落盘模式为 DCT 后\n");
    fprintf(f, "#        立即 IDCT 即结束, 不重编码/不落盘);\n");
    fprintf(f, "#   仅作 base 的未压缩图: 从原 JPEG 解码出像素并计时\n");
    fprintf(f, "# [含 base] 全体 = cmp + 保留原图, 全部实测;\n");
    fprintf(f, "#   chain_depth/total_*/throughput 为全部实测样本汇总\n");
    box_save_block(f, b_with, "", fail + fail_base, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs + ok_base);
    fprintf(f, "cmp_images=%zu\n", ok_imgs);
    fprintf(f, "# 保留原图 (未产生 cmp, 已按 JPEG 解码出像素计时)\n");
    fprintf(f, "fallback_images=%zu\n", ok_base);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)(ok_imgs + ok_base) / wall_s : 0.0);
    fprintf(f, "# [不含 base] 仅被压缩 cmp 的单图恢复时延 "
               "(键名加 nonbase_ 前缀)\n");
    box_save_block(f, b_without, "nonbase_", fail, wall_s);
    fprintf(f, "# [仅 base] 仅保留原图的 JPEG 解码到像素 "
               "(键名加 base_ 前缀; 归因段)\n");
    if (b_base)
        box_save_block(f, b_base, "base_", fail_base, wall_s);
    fclose(f);
    return 0;
}

/* summary 文件 (-j jxl / -l jls 模式): 与默认模式同构的三段 + 附加归因段。
 * 首段 [含 base] (键名与默认模式一致) = 全体: cmp + base 产物 + 保留原图
 * 全部实测; 次段 [不含 base] (nonbase_ 前缀) = 非base: cmp + base 产物;
 * 第三段 [仅 base] (base_ 前缀) = 保留原图 JPEG 解码归因;
 * 尾段 [仅 jxl/jls] (jxl_/jls_ 前缀) = base 产物解码归因。 */
static int box_save_jxl(const char *path, const box_stats_t *b_with,
                        const box_stats_t *b_nonbase, const box_stats_t *b_attr,
                        const box_stats_t *b_base,
                        int fail_cmp, int fail_attr,
                        size_t ok_cmp, size_t ok_attr,
                        size_t ok_base, int fail_base,
                        double wall_s, int jls_mode)
{
    const char *art   = jls_mode ? "jls" : "jxl";
    const char *apre  = jls_mode ? "jls_" : "jxl_";
    const char *akey  = jls_mode ? "jls_images" : "jxl_images";
    const char *model = jls_mode ? "--base-codec jpegls 模式" : "--jxl-base 模式";

    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore 箱线图统计 (%s, 单位: ms,"
               " 全部按所有样本计算)\n", model);
    fprintf(f, "# [含 base] 全体 = cmp + %s + 保留原图, 全部实测"
               " (统一止于得到像素); chain_depth/total_*/throughput 为全部"
               " 实测样本汇总\n", art);
    box_save_block(f, b_with, "", fail_cmp + fail_attr + fail_base, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_cmp + ok_attr + ok_base);
    fprintf(f, "cmp_images=%zu\n", ok_cmp);
    fprintf(f, "%s=%zu\n", akey, ok_attr);
    fprintf(f, "fallback_images=%zu\n", ok_base);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)(ok_cmp + ok_attr + ok_base) / wall_s : 0.0);
    fprintf(f, "# [不含 base] 非base 图 (cmp + %s) 全部实测的单图恢复时延 "
               "(键名加 nonbase_ 前缀; 链根为 .%s 的样本含链上 base 解码)\n",
            art, art);
    box_save_block(f, b_nonbase, "nonbase_", fail_cmp + fail_attr, wall_s);
    fprintf(f, "# [仅 base] 仅保留原图的 JPEG 解码到像素 "
               "(键名加 base_ 前缀; 归因段)\n");
    if (b_base)
        box_save_block(f, b_base, "base_", fail_base, wall_s);
    fprintf(f, "# [仅 %s] 仅 .%s base 图的解码恢复时延 (读文件+解码"
               "+落盘, 键名加 %s 前缀; 归因段)\n", art, art, apre);
    box_save_block(f, b_attr, apre, fail_attr, wall_s);
    fclose(f);
    return 0;
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    const char *orig = NULL;
    int reps = 1, warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) orig = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) g_base_imgs = atol(argv[++i]);
        else if (strcmp(argv[i], "-j") == 0) g_jxl_mode = 1;
        else if (strcmp(argv[i], "-l") == 0) g_jls_mode = 1;
        else {
            fprintf(stderr, "用法: %s -d <cmp目录|单个.cmp> [-o <输出目录>]"
                            " [-i 原图目录] [-c csv] [-s summary]"
                            " [-n 每图重复] [-w 预热遍数] [-b base图数] [-j|-l]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || reps < 1 || g_base_imgs < 0 ||
        (g_jxl_mode && g_jls_mode) ||
        (!out && (g_jxl_mode || g_jls_mode))) {
        fprintf(stderr, "用法: %s -d <cmp目录|单个.cmp> [-o <输出目录>]"
                        " [-i 原图目录] [-c csv] [-s summary]"
                        " [-n 每图重复] [-w 预热遍数] [-b base图数] [-j|-l 互斥,"
                        " 且 -j/-l 需要 -o]\n",
                argv[0]);
        return 1;
    }
    /* 不给 -o: 不落盘 (恢复止于像素; 适用于 imdedup 等无损方法) */
    if (!out)
        g_restore_write_top = 0;

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        if (!is_cmp_file(input)) {
            fprintf(stderr, "[bench] 单文件输入必须是 .cmp: %s\n", input);
            return 1;
        }
        const char *base = strrchr(input, '/');
        ents_push(input, base ? base + 1 : input, &st, 0);
    } else if (S_ISDIR(st.st_mode)) {
        collect_cmps(input, "");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (g_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .cmp%s: %s\n",
                g_jxl_mode ? "/.jxl" : "", input);
        free(g_ents);
        return 1;
    }
    /* 处理顺序: mtime 新→旧 (与 restore 目录模式一致) */
    qsort(g_ents, g_nents, sizeof(cmp_ent_t), ents_time_desc);

    /* 输入根: base_images.txt 所在目录 (目录模式 = 输入本身,
     * 单文件模式 = 文件所在目录) */
    char input_root[MAX_PATH_LEN];
    if (S_ISREG(st.st_mode)) {
        snprintf(input_root, sizeof(input_root), "%s", input);
        char *slash = strrchr(input_root, '/');
        if (slash) *slash = '\0';
        else       snprintf(input_root, sizeof(input_root), ".");
    } else {
        snprintf(input_root, sizeof(input_root), "%s", input);
    }

    /* ---- 仅作 base 的未压缩图: 优先 base_images.txt, 无清单按 -b 差集 ----
     * 给 -i 时逐张从原 JPEG 解码出像素并计时 (统一 "恢复 = 解码出像素");
     * 未给 -i 时无法定位/解码, 沿用 -b 张 0ms 样本 (兼容旧调用) */
    int have_orig = 0;
    if (orig) {
        struct stat st_orig;
        if (stat(orig, &st_orig) != 0 || !S_ISDIR(st_orig.st_mode)) {
            fprintf(stderr, "[bench] 原图目录不可访问: %s\n", orig);
            free(g_ents);
            return 1;
        }
        have_orig = 1;
        if (discover_bases(input_root, orig) != 0) {
            fprintf(stderr, "[bench] base 原图清单读取/扫描失败\n");
            free(g_ents);
            return 1;
        }
        if (g_base_imgs > 0 && (long)g_nbases != g_base_imgs) {
            fprintf(stderr, "[bench] 警告: -b %ld 与实际保留原图 %zu 张不一致, "
                            "按实际清单统计\n", g_base_imgs, g_nbases);
        }
    } else if (g_base_imgs > 0) {
        fprintf(stderr, "[bench] 提示: 未给 -i 原图目录, 无法定位并解码 %ld 张"
                        " 仅作 base 的未压缩图, 仍按 0ms 样本计入含 base 口径\n",
                g_base_imgs);
    }

    /* 分类计数 */
    size_t n_cmp = 0, n_jxl = 0;
    for (size_t i = 0; i < g_nents; i++) {
        if (g_ents[i].is_jxl) n_jxl++;
        else n_cmp++;
    }

    const char *art = g_jls_mode ? "jls" : "jxl";
    const method_desc_t *m = method_get_current();
    printf("[bench] 方法: %s (ID=%d)\n", m->name, m->method_id);
    printf("[bench] 数据集: %s (%zu 项 = cmp %zu + %s %zu), 每图 %d 次,"
           " 预热 %d 遍, 输出: %s\n",
           input, g_nents, n_cmp, art, n_jxl, reps, warm,
           g_restore_write_top ? out : "(不落盘, 恢复止于像素)");
    printf("[bench] 统一口径: 每张图实测 \"从该文件得到像素所需时间\";"
           " imdedup 为 DCT 恢复后立即 IDCT (不重编码/不落盘)\n");
    if (g_jxl_mode || g_jls_mode)
        printf("[bench] %s 模式: cmp + %s 全实测 (非base 口径),"
               " 附 [仅 %s] 归因段\n", g_jls_mode ? "jls" : "jxl", art, art);
    if (have_orig) {
        printf("[bench] 仅作 base 的未压缩图: %zu 张 "
               "(从原 JPEG 解码出像素并计时, 来源: %s/base_images.txt 或 -b 差集)\n",
               g_nbases, input_root);
    } else if (g_base_imgs > 0) {
        printf("[bench] 含 base 口径: 另计 %ld 张%s, 各 0ms "
               "(未给 -i, 无法解码计时; 共 %zu 样本)\n", g_base_imgs,
               g_jxl_mode ? "回退保留原图 (JXL 编码失败回退)"
                          : (g_jls_mode ? "回退保留原图 (JPEG-LS 放弃压缩)"
                                        : "仅作 base 的未压缩图"),
               (size_t)g_base_imgs * (size_t)reps);
    }

    /* 链层统计: 计时前逐 cmp 静态回溯 base_path 链求层数并累计直方图;
     * .jxl base 无差量父代, 恒为第 1 层 */
    for (size_t i = 0; i < g_nents; i++) {
        if (g_ents[i].is_jxl) {
            g_ents[i].depth = 1;
        } else {
            g_ents[i].depth = chain_depth_of(g_ents[i].abs);
        }
        depth_hist_add(g_ents[i].depth);
    }
    depth_hist_print();

    if (warm > 0) {
        for (int w = 0; w < warm; w++)
            warm_tree(input);
        printf("[bench] 预热完成\n");
    }

    if (g_restore_write_top)
        ensure_dir_exists(out);
    FILE *csvf = NULL;
    if (csv) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] CSV 打开失败: %s\n", csv);
            free(g_ents);
            return 1;
        }
        fprintf(csvf, "cmp,depth,rep,ms\n");
    }

    /* 样本缓冲 (单数组分段: [cmp 样本][jxl/jls 样本][base 样本]):
     * - 非base 段 (cmp+jxl) 紧邻排布, 恰好构成 [不含 base] 口径;
     * - base 段: 给 -i 时为实测解码样本, 否则为 -b 张 0ms 占位样本;
     * - cmp 失败留下的空隙在循环后整体前移压实 */
    const size_t cap_cmp  = n_cmp * (size_t)reps;
    const size_t cap_jxl  = n_jxl * (size_t)reps;
    const size_t cap_base = have_orig ? g_nbases
                                      : (size_t)g_base_imgs * (size_t)reps;
    double *samples = malloc((cap_cmp + cap_jxl + cap_base) * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        free(g_ents);
        return 1;
    }
    double *jxl_samples  = samples + cap_cmp;              /* jxl/jls 段起始 */
    size_t ns = 0, ns_jxl = 0;
    int fail = 0, fail_jxl = 0;
    double t0 = now_ms();

    /* 统一 "恢复 = 解码出像素": 钩子在像素产出时刻采样 (DCT→IDCT 在恢复端
     * 编码之前完成, 见 g_restore_decode_top_pixels; 覆盖 imdedup 与 compass
     * 的 DCT_SUB 产物)。
     * 仅在跳过落盘 (未给 -o) 时启用: DCT 产物得到像素即结束, 不重编码;
     * 给 -o 的调用 (如 realworld/imdedup.sh、realworld/compass.sh 需要恢复
     * jpg 供 iqa) 保持常规恢复语义 —— DCT 直接编码落盘 (不白做 IDCT),
     * 时延含编码, 口径不受影响。 */
    restore_stats_hook = bench_pixel_hook;
    g_restore_decode_top_pixels = (g_restore_write_top == 0) ? 1 : 0;

    char entry_out[MAX_PATH_LEN * 2];
    for (size_t i = 0; i < g_nents; i++) {
        /* 不落盘模式 (未给 -o) 只到像素, 不需要输出路径 */
        entry_out[0] = '\0';
        if (g_restore_write_top &&
            ensure_entry_out_dir(out, g_ents[i].rel,
                                 entry_out, sizeof(entry_out)) != 0) {
            fprintf(stderr, "[bench] 输出路径过长, 跳过: %s\n", g_ents[i].abs);
            if (g_ents[i].is_jxl) fail_jxl++; else fail++;
            continue;
        }
        for (int r = 1; r <= reps; r++) {
            g_img_t0 = now_ms();
            g_hook_on = 0;
            g_restore_pixel_ready_ms = 0.0;
            double a = g_img_t0;
            int ret;
            if (g_ents[i].is_jxl) {
                /* base 产物图: 解码还原 jpg (读文件 + 解码 + 落盘),
                 * 与恢复主流程同一路径 (.jxl→restore_jxl_entry,
                 * .jls→restore_jls_entry; 本 bench 的 legacy 路径,
                 * 目标脚本 (imdedup) 不使用该模式) */
                const char *bn = strrchr(g_ents[i].rel, '/');
                ret = g_jls_mode
                      ? restore_jls_entry(g_ents[i].abs,
                                          bn ? bn + 1 : g_ents[i].rel,
                                          entry_out)
                      : restore_jxl_entry(g_ents[i].abs,
                                          bn ? bn + 1 : g_ents[i].rel,
                                          entry_out);
            } else {
                ret = restore_run(g_ents[i].abs, entry_out);
            }
            double b = now_ms();
            /* 时延: cmp 取钩子采样 (得到像素的时刻; imdedup 已扣除
             * 编码/落盘); 钩子未触发时退回恢复返回时刻 */
            double ms = (g_hook_on && !g_ents[i].is_jxl) ? g_hook_ms : (b - a);
            if (ret != 0) {
                if (g_ents[i].is_jxl) fail_jxl++; else fail++;
                fprintf(stderr, "\n[bench] 恢复失败: %s\n", g_ents[i].abs);
                continue;
            }
            if (g_ents[i].is_jxl) {
                jxl_samples[ns_jxl++] = ms;
            } else {
                samples[ns++] = ms;
            }
            if (csvf)
                fprintf(csvf, "%s,%d,%d,%.3f\n", g_ents[i].rel, g_ents[i].depth,
                        r, ms);
        }
    }

    /* 压实: cmp 失败留下的空隙前移, 使 [cmp+jxl] 连续段恰为非base 口径 */
    if (ns_jxl > 0 && ns < cap_cmp)
        memmove(samples + ns, jxl_samples, ns_jxl * sizeof(double));
    size_t ns_nb = ns + ns_jxl;   /* 非base 样本数 (cmp+jxl) */

    /* ---- base 样本: 给 -i 时逐张从原 JPEG 解码出像素并实测 ----
     * 统一口径与 cmp 相同: "从该文件得到像素所需时间" (读文件 + 解码),
     * 不再按 0ms 计; 未给 -i 时沿用 -b 张 0ms 占位 (兼容旧调用)。
     *
     * 少数原图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样
     * 不一致等), 压缩端对同一批图同样跳过 (不计入数据集), 故此处按
     * "跳过" 处理: 计入 fail_base 并从统计中排除, 但不判为流水线失败
     * (见文末 rc 计算); 只有给了 -i 却一张 base 都解不出来时才判失败。 */
    size_t ns_base = 0;
    int fail_base = 0;
    if (have_orig && g_nbases > 0) {
        for (size_t i = 0; i < g_nbases; i++) {
            double a0 = now_ms();
            image_t *img = NULL;
            int rc = jpeg_decode_file_to_pixels(g_bases[i].abs, &img);
            double ms = now_ms() - a0;
            int ok = (rc == 0 && img != NULL);
            if (img) image_destroy(img);
            if (!ok) {
                fail_base++;
                fprintf(stderr, "[bench] base 原图 JPEG 解码失败, 跳过: %s\n",
                        g_bases[i].abs);
                continue;
            }
            samples[ns_nb + ns_base++] = ms;
        }
    } else if (cap_base > 0) {
        for (size_t i = 0; i < cap_base; i++)
            samples[ns_nb + i] = 0.0;
        ns_base = cap_base;
    }

    double wall_s = (now_ms() - t0) / 1e3;
    printf("\n");
    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    box_stats_t box_with, box_without, box_base;
    int have_base = 0;
    memset(&box_base, 0, sizeof(box_base));
    if (have_orig && ns_base > 0)
        have_base = box_compute(samples + ns_nb, ns_base, &box_base) == 0;
    const box_stats_t *b_basep = have_base ? &box_base : NULL;

    int rc = 0;
    if (g_jxl_mode || g_jls_mode) {
        /* jxl/jls 模式: 三段 + 附加归因段
         *   [含 base]    全体 = cmp + base 产物 + 保留原图 (全部实测);
         *   [不含 base]  非base = cmp + base 产物;
         *   [仅 base]    仅保留原图 JPEG 解码 (归因);
         *   [仅 jxl/jls] 仅 base 产物解码恢复 (归因)。
         * 空池 (极端: 全部图都是 base 产物 / 全部都是 cmp) 以全零块占位 */
        box_stats_t box_jxl, box_zero;
        memset(&box_zero, 0, sizeof(box_zero));
        if ((ns_nb > 0 && box_compute(samples, ns_nb, &box_without) != 0) ||
            (ns_jxl > 0 && box_compute(samples + ns, ns_jxl, &box_jxl) != 0)) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            free(samples);
            free(g_ents);
            return 1;
        }
        if (ns_nb + ns_base == 0 ||
            box_compute(samples, ns_nb + ns_base, &box_with) != 0) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            box_free(&box_without);
            box_free(&box_jxl);
            free(samples);
            free(g_ents);
            return 1;
        }
        const box_stats_t *b_jxlp = ns_jxl > 0 ? &box_jxl : &box_zero;
        if (sum && box_save_jxl(sum, &box_with, &box_without, b_jxlp, b_basep,
                                fail, fail_jxl, ns, ns_jxl,
                                ns_base, fail_base, wall_s,
                                g_jls_mode) == 0)
            printf("[bench] 箱线图统计: %s (含 base / 不含 base / 仅 base /"
                   " 仅 %s 四段)\n", sum, art);
        box_print(g_jls_mode ? "含 base (全体: cmp+jls+保留原图)"
                             : "含 base (全体: cmp+jxl+保留原图)",
                  &box_with, 0, fail + fail_jxl + fail_base, wall_s);
        if (ns_nb > 0)
            box_print(g_jls_mode ? "不含 base (非base: cmp+jls)"
                                 : "不含 base (非base: cmp+jxl)",
                      &box_without, 0, fail + fail_jxl, wall_s);
        if (have_base)
            box_print("仅 base (保留原图 JPEG 解码到像素)",
                      &box_base, 0, fail_base, wall_s);
        if (ns_jxl > 0)
            box_print(g_jls_mode ? "仅 jls base (解码还原)"
                                 : "仅 jxl base (解码还原)",
                      &box_jxl, 0, fail_jxl, wall_s);
        box_free(&box_jxl);
        box_free(&box_zero);
        rc = (fail + fail_jxl) > 0 ? 1 : 0;
    } else {
        if (box_compute(samples, ns, &box_without) != 0) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            free(samples);
            free(g_ents);
            return 1;
        }
        if (box_compute(samples, ns_nb + ns_base, &box_with) != 0) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            box_free(&box_without);
            free(samples);
            free(g_ents);
            return 1;
        }
        if (sum && box_save(sum, &box_with, &box_without, b_basep,
                            fail, ns, ns_base, fail_base, wall_s) == 0)
            printf("[bench] 箱线图统计: %s (含 base / 不含 base / 仅 base 三段)\n",
                   sum);
        box_print("含 base", &box_with, 0, fail + fail_base, wall_s);
        box_print("不含 base", &box_without, 0, fail, wall_s);
        if (have_base)
            box_print("仅 base (保留原图 JPEG 解码到像素)",
                      &box_base, 0, fail_base, wall_s);
        rc = fail > 0 ? 1 : 0;
    }

    /* base 原图解码失败 = 数据侧不可解码 (4 分量 CMYK/YCCK、Cb/Cr 采样
     * 不一致等本项目解码器明确拒绝的变体), 压缩端同样跳过这些图, 属可
     * 预期的少数样本: 不计为流水线失败 (summary 的 fail 字段仍如实记录,
     * 以保证与样本数自洽); 仅当给了 -i 却一张 base 都解不出 (疑似目录或
     * 清单错误) 时才判为失败。 */
    if (fail_base > 0) {
        fprintf(stderr, "\n[bench] 注意: %d 张 base 原图无法解码, 已从统计中跳过"
                        " (与压缩端跳过口径一致, 不计为流水线失败)\n", fail_base);
        if (have_orig && ns_base == 0) {
            fprintf(stderr, "[bench] 错误: base 原图全部解码失败, 请检查 -i 目录: %s\n",
                    orig);
            rc = 1;
        }
    }

    box_free(&box_with);
    box_free(&box_without);
    if (have_base) box_free(&box_base);
    bases_free();
    free(samples);
    free(g_ents);
    return rc;
}
