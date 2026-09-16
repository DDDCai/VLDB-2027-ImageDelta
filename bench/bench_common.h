/**
 * bench_common.h - bench_restore* 公共设施
 *
 * 供 bench_restore_pxdedup.c / bench_restore_recompress.c 复用
 * (bench_restore.c 先于本文件存在, 保持自包含不动):
 *   - 条目收集 (按扩展名递归收集, mtime 新→旧排序)
 *   - 预热读盘 (-w)
 *   - CLOCK_MONOTONIC 计时
 *   - 箱线图统计 (线性插值分位数, 与 numpy.percentile/R type-7 一致;
 *     全部指标按所有样本计算, 不做离群点检测与剔除)
 *
 * 各 bench 二进制 = 本头文件 + 单一 main 源, 项目间不互相链接。
 */
#ifndef BENCH_COMMON_H
#define BENCH_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

#define BENCH_PATH_MAX  1024

/* ---- 条目收集 (路径超长则跳过并告警) ---- */
typedef struct {
    char   abs[BENCH_PATH_MAX];
    char   rel[BENCH_PATH_MAX];
    time_t m_sec;   /* mtime 秒: 处理顺序键 */
    long   m_nsec;  /* mtime 纳秒: 区分同一秒内落盘的链序节点 */
    int    depth;   /* 链深度/引用文件数 (0=未统计, -1=未知), 语义由各 bench 定义 */
} bench_ent_t;

static bench_ent_t *bench_ents  = NULL;
static size_t       bench_nents = 0, bench_cap = 0;

static int bench_is_ext(const char *name, const char *ext)
{
    const char *e = strrchr(name, '.');
    return e && strcasecmp(e, ext) == 0;
}

static int bench_ents_push(const char *abs, const char *rel, const struct stat *st)
{
    if (bench_nents == bench_cap) {
        size_t ncap = bench_cap ? bench_cap * 2 : 4096;
        bench_ent_t *ne = realloc(bench_ents, ncap * sizeof(bench_ent_t));
        if (!ne) return -1;
        bench_ents = ne;
        bench_cap = ncap;
    }
    bench_ent_t *e = &bench_ents[bench_nents];
    if (snprintf(e->abs, sizeof(e->abs), "%s", abs) >= (int)sizeof(e->abs) ||
        snprintf(e->rel, sizeof(e->rel), "%s", rel) >= (int)sizeof(e->rel)) {
        fprintf(stderr, "[bench] 路径过长, 跳过: %s\n", abs);
        return 0;
    }
    e->m_sec  = st->st_mtim.tv_sec;
    e->m_nsec = st->st_mtim.tv_nsec;
    e->depth  = 0;
    bench_nents++;
    return 0;
}

/* 递归收集全树指定扩展名文件 (rel 为相对数据集根的路径) */
static void bench_collect(const char *dir, const char *rel_prefix, const char *ext)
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
        char full[BENCH_PATH_MAX], rel[BENCH_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        snprintf(rel, sizeof(rel), "%s%s%s",
                 rel_prefix, rel_prefix[0] ? "/" : "", e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            bench_collect(full, rel, ext);
            continue;
        }
        if (S_ISREG(st.st_mode) && bench_is_ext(e->d_name, ext))
            bench_ents_push(full, rel, &st);
    }
    closedir(d);
}

/* 排序键: mtime 新→旧 (压缩端 base 先于引用者落盘, 新→旧 ≈ 链层
 * 深→浅); 同刻按 rel 字典序保持确定 */
static int bench_ents_time_desc(const void *a, const void *b)
{
    const bench_ent_t *ea = a, *eb = b;
    if (ea->m_sec != eb->m_sec) return ea->m_sec > eb->m_sec ? -1 : 1;
    if (ea->m_nsec != eb->m_nsec) return ea->m_nsec > eb->m_nsec ? -1 : 1;
    return strcmp(ea->rel, eb->rel);
}

static void bench_sort_ents(void)
{
    qsort(bench_ents, bench_nents, sizeof(bench_ent_t), bench_ents_time_desc);
}

/* 单文件输入: 拆出数据集根目录 (所在目录) 与 rel (basename) 并入列 */
static int bench_push_single_file(const char *input, const char *ext)
{
    if (!bench_is_ext(input, ext)) {
        fprintf(stderr, "[bench] 单文件输入必须是 %s: %s\n", ext, input);
        return -1;
    }
    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return -1;
    }
    char root[BENCH_PATH_MAX];
    snprintf(root, sizeof(root), "%s", input);
    char *slash = strrchr(root, '/');
    const char *rel;
    if (slash) {
        rel = slash + 1;
        *slash = '\0';
    } else {
        rel = input;
        snprintf(root, sizeof(root), ".");
    }
    bench_ents_push(input, rel, &st);
    return 0;
}

/* ---- 预热: 读全部普通文件进 page cache, 消除冷盘噪声 ---- */
static void bench_warm_read_file(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return;
    static char buf[1 << 18];
    while (fread(buf, 1, sizeof(buf), f) > 0) {}
    fclose(f);
}

static void bench_warm_tree(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char full[BENCH_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            bench_warm_tree(full);
        } else if (S_ISREG(st.st_mode)) {
            bench_warm_read_file(full);
        }
    }
    closedir(d);
}

/* ---- 计时 ---- */
static double bench_now_ms(void)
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
 *
 *  口径: 去重类方法只压缩匹配上的图, 仅作 base 的未压缩图 (不产生
 *  cmp, 恢复时延实为 0); 与全量压缩方法对比需按两种口径各出一份
 *  统计 —— [含 base] 样本 = cmp + base 0ms 样本 (完整数据集口径),
 *  [不含 base] 仅 cmp (旧口径)。所有 box 辅助均为 header 内 static
 *  inline, 各 bench 按需取用 (单口径 / 两段) 不产生未使用告警。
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
} bench_box_t;

/* 线性插值分位数, v 升序, q ∈ [0,1] */
static double bench_pct_lin(const double *v, size_t n, double q)
{
    if (n == 1) return v[0];
    double pos = (double)(n - 1) * q;
    size_t i = (size_t)pos;
    if (i + 1 >= n) return v[n - 1];
    double frac = pos - (double)i;
    return v[i] + frac * (v[i + 1] - v[i]);
}

static int bench_dbl_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void bench_box_free(bench_box_t *b)
{
    free(b->sorted);
    memset(b, 0, sizeof(*b));
}

static int bench_box_compute(const double *v, size_t n, bench_box_t *b)
{
    memset(b, 0, sizeof(*b));
    if (n == 0) return -1;

    b->sorted = malloc(n * sizeof(double));
    if (!b->sorted) {
        bench_box_free(b);
        return -1;
    }
    memcpy(b->sorted, v, n * sizeof(double));
    qsort(b->sorted, n, sizeof(double), bench_dbl_cmp);

    const double *s = b->sorted;
    b->count = n;

    double sum = 0;
    for (size_t i = 0; i < n; i++) sum += s[i];
    b->mean = sum / (double)n;
    b->vmin = s[0];
    b->vmax = s[n - 1];

    b->p1     = bench_pct_lin(s, n, 0.01);
    b->p10    = bench_pct_lin(s, n, 0.10);
    b->q1     = bench_pct_lin(s, n, 0.25);
    b->median = bench_pct_lin(s, n, 0.50);
    b->q3     = bench_pct_lin(s, n, 0.75);
    b->p90    = bench_pct_lin(s, n, 0.90);
    b->p99    = bench_pct_lin(s, n, 0.99);
    b->iqr    = b->q3 - b->q1;
    return 0;
}

/* 控制台打印: tag = 口径名 (含 base / 不含 base; NULL = 不加口径标注),
 * zero_cnt = 该口径中计 0ms 的 base 样本数 (>0 时样本构成按 cmp + base 展开) */
static inline void bench_box_print_tag(const char *tag, const bench_box_t *b,
                                       size_t zero_cnt, int fail, double wall_s)
{
    if (tag && zero_cnt > 0)
        printf("\n[bench] 单图恢复时延 (%s, ms, %zu 样本 = cmp %zu + base %zu,"
               " 失败 %d, 总耗时 %.1fs):\n",
               tag, b->count, b->count - zero_cnt, zero_cnt, fail, wall_s);
    else if (tag)
        printf("\n[bench] 单图恢复时延 (%s, ms, %zu 样本, 失败 %d, 总耗时 %.1fs):\n",
               tag, b->count, fail, wall_s);
    else
        printf("\n[bench] 单图恢复时延 (ms, %zu 样本, 失败 %d, 总耗时 %.1fs):\n",
               b->count, fail, wall_s);
    printf("[bench]   均值=%.3f  最小=%.3f  Q1=%.3f  中位=%.3f  Q3=%.3f  最大=%.3f\n",
           b->mean, b->vmin, b->q1, b->median, b->q3, b->vmax);
    printf("[bench]   IQR=%.3f (全部指标按所有样本计算, 不剔除离群点)\n",
           b->iqr);
}

/* 控制台打印 (单口径, 无口径标注) */
static inline void bench_box_print(const bench_box_t *b, int fail, double wall_s)
{
    bench_box_print_tag(NULL, b, 0, fail, wall_s);
}

/* summary 单段时延统计 (key=value, 键名顺序与旧版一致)。
 * prefix: 不含 base 段用 "nonbase_" 与含 base 段同名键并存互不覆盖 */
static inline void bench_box_save_block(FILE *f, const bench_box_t *b,
                                        const char *prefix,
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

/* summary 文件 (单口径): 时延分位 + 总耗时/总吞吐统计 (key=value) */
static inline int bench_box_save(const char *path, const bench_box_t *b,
                                 int fail, size_t ok_imgs, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    bench_box_save_block(f, b, "", fail, wall_s);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ok_imgs / wall_s : 0.0);
    fclose(f);
    return 0;
}

#endif /* BENCH_COMMON_H */
