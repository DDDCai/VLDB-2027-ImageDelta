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
 *       产生 cmp) 恢复时延实为 0; 与 recompress 类方法 (全部图都压缩)
 *       对比时若只统计 cmp 会高估时延。故按两种口径各出一段统计
 *       (summary 同文件两段, 段间以 # 注释行分隔):
 *         [含 base] 首段 (键名与旧版一致): 样本 = 被压缩 cmp 的单图
 *                   恢复时延 + 仅作 base 的未压缩图 (-b 指定张数, 每张
 *                   按 -n 重复数计一个 0ms 样本), 即完整数据集口径;
 *         [不含 base] 尾段 (键名加 nonbase_ 前缀): 仅被压缩 cmp 的
 *                   单图恢复时延, 等价于旧版统计结果
 *       summary 另含总耗时 (wall_s)、成功恢复图片数与总吞吐
 *       (throughput_imgs_per_s = 成功恢复图片数 / 总耗时; 该汇总与
 *       chain_depth_* 均为实测口径, 只按被压缩 cmp 计, 不含 base 的
 *       0ms 样本, 两段相同)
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
 *   bin/bench_restore -d <cmp数据集目录|单个.cmp> -o <输出目录> \
 *       [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] [-w <预热遍数>] \
 *       [-b <base图数>] [-j]
 *
 *   -c csv:     逐样本明细 "cmp,depth,rep,ms" (仅被压缩 cmp, 离群点判定可自行复现)
 *   -s summary: 箱线图统计汇总 (key=value, 含/不含 base 两段)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0 不预热)
 *   -b 图数:    仅作 base 的未压缩图张数 (无差量、不产生 cmp 文件), 以
 *               0ms 样本计入 [含 base] 口径 (每张按 -n 重复数计, 默认 0);
 *               由压缩统计的 "总图片数: ... base: N" / "Base图片数: N" 得到
 *   -j jxl模式: --jxl-base 压缩产物 (cmp + jxl + 回退jpg) 的恢复时延。
 *               收集 .cmp 与 .jxl 两类条目: cmp 逐图冷恢复 (链根为 .jxl
 *               时 restore_run 内部先解码 base); .jxl 逐图解码还原 jpg
 *               (restore_jxl_entry, 与恢复主流程同一路径)。
 *               口径与默认模式同构的两段:
 *                 [含 base]    全体 = cmp + jxl 实测样本 + 回退保留原图
 *                              (-b 指定张数, 计 0ms; jxl 模式下即压缩端
 *                              JXL 编码失败回退原图保留的图, 通常为 0);
 *                 [不含 base]  非base = cmp + jxl 全部实测 (键名 nonbase_
 *                              前缀)。
 *               另加附加段 [仅 jxl] (键名 jxl_ 前缀): 仅 .jxl base 的
 *               解码恢复时延, 供 JXL 代价归因。
 *               -b 仍可用: jxl 模式下含义 = 回退保留原图张数 (compress
 *               日志的 Base图片数, 通常为 0)。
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

static int is_cmp_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".cmp") == 0;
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

/* summary 文件: 两段 key=value。首段 [含 base] 键名与旧版完全一致
 * (count/fail/wall_s/mean 至 iqr, chain_depth_*, total_* 系列), 仅时延分位
 * 改为含 base 0ms 样本的口径; 尾段 [不含 base] 为旧版时延口径 (键名加
 * nonbase_ 前缀), 与首段并存。chain_depth 与 total_* 汇总为实测口径
 * (仅被压缩 cmp), 两段相同, 只写一次 */
static int box_save(const char *path, const box_stats_t *b_with,
                    const box_stats_t *b_without,
                    int fail, size_t ok_imgs, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# [含 base] 时延分位含仅作 base 的未压缩图 (计 0ms); "
               "chain_depth/total_*/throughput 为实测汇总 (仅被压缩 cmp)\n");
    box_save_block(f, b_with, "", fail, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ok_imgs / wall_s : 0.0);
    fprintf(f, "# [不含 base] 仅被压缩 cmp 的单图恢复时延 "
               "(旧版口径, 键名加 nonbase_ 前缀)\n");
    box_save_block(f, b_without, "nonbase_", fail, wall_s);
    fclose(f);
    return 0;
}

/* summary 文件 (-j jxl / -l jls 模式): 与默认模式同构的两段 + 附加归因段。
 * 首段 [含 base] (键名与默认模式一致) = 全体: cmp + base 产物实测样本 +
 * 回退保留原图 (-b 张数, 0ms 样本); 次段 [不含 base] (nonbase_ 前缀)
 * = 非base: cmp + base 产物全部实测; 尾段 [仅 jxl/jls] (jxl_/jls_ 前缀)
 * = 仅 base 产物的解码恢复时延, 供代价归因。chain_depth 与 total_* 系列
 * 汇总 (含 throughput) 为实测口径 (cmp+base 产物), 只写一次。
 * jls_mode 选键名前缀与模式标签 (jxl_/jls_、jxl_images/jls_images) */
static int box_save_jxl(const char *path, const box_stats_t *b_with,
                        const box_stats_t *b_nonbase, const box_stats_t *b_attr,
                        int fail_cmp, int fail_attr,
                        size_t ok_cmp, size_t ok_attr,
                        size_t base_imgs, double wall_s, int jls_mode)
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
    fprintf(f, "# [含 base] 全体 = cmp + %s 实测样本 + 回退保留原图"
               " (计 0ms); chain_depth/total_*/throughput 为实测汇总"
               " (cmp+%s, 不含 0ms 样本)\n", art, art);
    box_save_block(f, b_with, "", fail_cmp + fail_attr, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_cmp + ok_attr);
    fprintf(f, "cmp_images=%zu\n", ok_cmp);
    fprintf(f, "%s=%zu\n", akey, ok_attr);
    fprintf(f, "fallback_images=%zu\n", base_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)(ok_cmp + ok_attr) / wall_s : 0.0);
    fprintf(f, "# [不含 base] 非base 图 (cmp + %s) 全部实测的单图恢复时延 "
               "(键名加 nonbase_ 前缀; 链根为 .%s 的样本含链上 base 解码)\n",
            art, art);
    box_save_block(f, b_nonbase, "nonbase_", fail_cmp + fail_attr, wall_s);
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
    int reps = 1, warm = 0, base_imgs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) base_imgs = atoi(argv[++i]);
        else if (strcmp(argv[i], "-j") == 0) g_jxl_mode = 1;
        else if (strcmp(argv[i], "-l") == 0) g_jls_mode = 1;
        else {
            fprintf(stderr, "用法: %s -d <cmp目录|单个.cmp> -o <输出目录>"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                            " [-b base图数] [-j|-l]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || !out || reps < 1 || base_imgs < 0 ||
        (g_jxl_mode && g_jls_mode)) {
        fprintf(stderr, "用法: %s -d <cmp目录|单个.cmp> -o <输出目录>"
                        " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                        " [-b base图数] [-j|-l 互斥]\n",
                argv[0]);
        return 1;
    }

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
           input, g_nents, n_cmp, art, n_jxl, reps, warm, out);
    if (g_jxl_mode || g_jls_mode)
        printf("[bench] %s 模式: cmp + %s 全实测 (非base 口径),"
               " 回退jpg 计 0ms (含 base 口径), 附 [仅 %s] 归因段\n",
               g_jls_mode ? "jls" : "jxl", art, art);
    if (base_imgs > 0)
        printf("[bench] 含 base 口径: 另计 %d 张%s, 各 0ms "
               "(共 %zu 样本)\n", base_imgs,
               g_jxl_mode ? "回退保留原图 (JXL 编码失败回退)"
                          : (g_jls_mode ? "回退保留原图 (JPEG-LS 放弃压缩)"
                                        : "仅作 base 的未压缩图"),
               (size_t)base_imgs * (size_t)reps);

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

    /* 样本缓冲 (单数组分段: [cmp 样本][jxl 样本][base 0ms 样本]):
     * - 默认模式: jxl 段为空, 与旧版布局一致 (base 0ms 仅计入含 base);
     * - jxl 模式: cmp + jxl 均实测, 紧邻排布使 [cmp+jxl] 连续段恰为
     *   非base 口径 (压缩产物图); base 0ms 段追加其后为含 base 口径;
     *   cmp 失败留下空隙时循环后整体前移压实 */
    const size_t base_samples = (size_t)base_imgs * (size_t)reps;
    const size_t cap_cmp = n_cmp * (size_t)reps;
    const size_t cap_jxl = n_jxl * (size_t)reps;
    double *samples = malloc((cap_cmp + cap_jxl + base_samples) * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        free(g_ents);
        return 1;
    }
    double *jxl_samples = samples + cap_cmp;   /* jxl 段起始 */
    size_t ns = 0, ns_jxl = 0;
    int fail = 0, fail_jxl = 0;
    double t0 = now_ms();

    char entry_out[MAX_PATH_LEN * 2];
    for (size_t i = 0; i < g_nents; i++) {
        /* 保持相对子目录结构: 恢复输出落到 <out>/<rel 父目录>/ 下 */
        if (ensure_entry_out_dir(out, g_ents[i].rel, entry_out, sizeof(entry_out)) != 0) {
            fprintf(stderr, "[bench] 输出路径过长, 跳过: %s\n", g_ents[i].abs);
            if (g_ents[i].is_jxl) fail_jxl++; else fail++;
            continue;
        }
        for (int r = 1; r <= reps; r++) {
            double a = now_ms();
            int ret;
            if (g_ents[i].is_jxl) {
                /* base 产物图: 解码还原 jpg (读文件 + 解码 + 落盘),
                 * 与恢复主流程同一路径 (.jxl→restore_jxl_entry,
                 * .jls→restore_jls_entry) */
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
            if (ret != 0) {
                if (g_ents[i].is_jxl) fail_jxl++; else fail++;
                fprintf(stderr, "\n[bench] 恢复失败: %s\n", g_ents[i].abs);
                continue;
            }
            if (g_ents[i].is_jxl) {
                jxl_samples[ns_jxl++] = b - a;
            } else {
                samples[ns++] = b - a;
            }
            if (csvf)
                fprintf(csvf, "%s,%d,%d,%.3f\n", g_ents[i].rel, g_ents[i].depth,
                        r, b - a);
        }
    }
    double wall_s = (now_ms() - t0) / 1e3;
    printf("\n");
    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    /* 压实: cmp 失败留下的空隙前移, 使 [cmp+jxl] 连续段恰为非base 口径 */
    if (ns_jxl > 0 && ns < cap_cmp)
        memmove(samples + ns, jxl_samples, ns_jxl * sizeof(double));
    /* base 0ms 样本 (未压缩/回退保留原图, 恢复时延恒 0) 追加在非base 段
     * 之后, 仅计入含 base 口径 */
    for (size_t i = 0; i < base_samples; i++)
        samples[ns + ns_jxl + i] = 0.0;

    box_stats_t box_with, box_without;
    int rc = 0;
    if (g_jxl_mode || g_jls_mode) {
        /* jxl/jls 模式: 与默认模式同构的两段口径 + 附加归因段
         *   [含 base]    全体 = cmp + base 产物实测 + 回退jpg 0ms;
         *   [不含 base]  非base = cmp + base 产物全实测;
         *   [仅 jxl/jls] 仅 base 产物解码恢复 (附加段, 代价归因)。
         * 空池 (极端: 全部图都是 base 产物 / 全部都是 cmp) 以全零块占位 */
        box_stats_t box_jxl, box_zero;
        memset(&box_zero, 0, sizeof(box_zero));
        const size_t ns_nb = ns + ns_jxl;   /* 非base 样本数 (cmp+jxl) */
        if ((ns_nb > 0 && box_compute(samples, ns_nb, &box_without) != 0) ||
            (ns_jxl > 0 && box_compute(samples + ns, ns_jxl, &box_jxl) != 0)) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            free(samples);
            free(g_ents);
            return 1;
        }
        if (ns_nb + base_samples == 0 ||
            box_compute(samples, ns_nb + base_samples, &box_with) != 0) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            box_free(&box_without);
            box_free(&box_jxl);
            free(samples);
            free(g_ents);
            return 1;
        }
        const box_stats_t *b_jxlp = ns_jxl > 0 ? &box_jxl : &box_zero;
        if (sum && box_save_jxl(sum, &box_with, &box_without, b_jxlp,
                                fail, fail_jxl, ns, ns_jxl,
                                (size_t)base_imgs, wall_s,
                                g_jls_mode) == 0)
            printf("[bench] 箱线图统计: %s (含 base / 不含 base / 仅 %s 三段)\n",
                   sum, art);
        box_print(g_jls_mode ? "含 base (全体: cmp+jls+回退jpg)"
                             : "含 base (全体: cmp+jxl+回退jpg)",
                  &box_with, base_samples, fail + fail_jxl, wall_s);
        if (ns_nb > 0)
            box_print(g_jls_mode ? "不含 base (非base: cmp+jls)"
                                 : "不含 base (非base: cmp+jxl)",
                      &box_without, 0, fail + fail_jxl, wall_s);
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
        if (box_compute(samples, ns + base_samples, &box_with) != 0) {
            fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
            box_free(&box_without);
            free(samples);
            free(g_ents);
            return 1;
        }
        if (sum && box_save(sum, &box_with, &box_without, fail, ns, wall_s) == 0)
            printf("[bench] 箱线图统计: %s (含 base / 不含 base 两段)\n", sum);
        box_print("含 base", &box_with, base_samples, fail, wall_s);
        box_print("不含 base", &box_without, 0, fail, wall_s);
        rc = fail > 0 ? 1 : 0;
    }

    box_free(&box_with);
    box_free(&box_without);
    free(samples);
    free(g_ents);
    return rc;
}
