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
 *         最小值 / P10(10%) / Q1(25%) / 中位数 / Q3(75%) / P90(90%) /
 *         最大值 / 平均值 / IQR
 *       summary 另含总耗时 (wall_s)、成功恢复图片数与总吞吐
 *       (throughput_imgs_per_s = 成功恢复图片数 / 总耗时)
 *
 * 用法:
 *   bin/bench_restore -d <cmp数据集目录|单个.cmp> -o <输出目录> \
 *       [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] [-w <预热遍数>]
 *
 *   -c csv:     逐样本明细 "cmp,rep,ms" (离群点判定可自行复现)
 *   -s summary: 箱线图统计汇总 (key=value, outlier 逐行)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0 不预热)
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
} cmp_ent_t;

static cmp_ent_t *g_ents  = NULL;
static size_t     g_nents = 0, g_cap = 0;

static int is_cmp_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    return ext && strcasecmp(ext, ".cmp") == 0;
}

static int ents_push(const char *abs, const char *rel, const struct stat *st)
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

/* 递归收集全树 .cmp (rel 为相对数据集根的路径) */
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
        if (S_ISREG(st.st_mode) && is_cmp_file(e->d_name))
            ents_push(full, rel, &st);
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
    double  p10;                         /* 10% 分位 */
    double  q1, median, q3;              /* 25%/50%/75% 分位 */
    double  p90;                         /* 90% 分位 */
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

    b->p10    = pct_lin(s, n, 0.10);
    b->q1     = pct_lin(s, n, 0.25);
    b->median = pct_lin(s, n, 0.50);
    b->q3     = pct_lin(s, n, 0.75);
    b->p90    = pct_lin(s, n, 0.90);
    b->iqr    = b->q3 - b->q1;
    return 0;
}

/* 控制台打印 */
static void box_print(const box_stats_t *b, int fail, double wall_s)
{
    printf("\n[bench] 单图恢复时延 (ms, %zu 样本, 失败 %d, 总耗时 %.1fs):\n",
           b->count, fail, wall_s);
    printf("[bench]   均值=%.3f  最小=%.3f  Q1=%.3f  中位=%.3f  Q3=%.3f  最大=%.3f\n",
           b->mean, b->vmin, b->q1, b->median, b->q3, b->vmax);
    printf("[bench]   IQR=%.3f (全部指标按所有样本计算, 不剔除离群点)\n",
           b->iqr);
}

/* summary 文件: key=value; 时延分位 + 总耗时/总吞吐统计 */
static int box_save(const char *path, const box_stats_t *b,
                    int fail, size_t ok_imgs, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "count=%zu\n", b->count);
    fprintf(f, "fail=%d\n", fail);
    fprintf(f, "wall_s=%.2f\n", wall_s);
    fprintf(f, "mean=%.6f\n", b->mean);
    fprintf(f, "min=%.6f\n", b->vmin);
    fprintf(f, "p10=%.6f\n", b->p10);
    fprintf(f, "q1=%.6f\n", b->q1);
    fprintf(f, "median=%.6f\n", b->median);
    fprintf(f, "q3=%.6f\n", b->q3);
    fprintf(f, "p90=%.6f\n", b->p90);
    fprintf(f, "max=%.6f\n", b->vmax);
    fprintf(f, "iqr=%.6f\n", b->iqr);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ok_imgs / wall_s : 0.0);
    fclose(f);
    return 0;
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    int reps = 1, warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else {
            fprintf(stderr, "用法: %s -d <cmp目录|单个.cmp> -o <输出目录>"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || !out || reps < 1) {
        fprintf(stderr, "用法: %s -d <cmp目录|单个.cmp> -o <输出目录>"
                        " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]\n",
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
        ents_push(input, base ? base + 1 : input, &st);
    } else if (S_ISDIR(st.st_mode)) {
        collect_cmps(input, "");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (g_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .cmp: %s\n", input);
        free(g_ents);
        return 1;
    }
    /* 处理顺序: mtime 新→旧 (与 restore 目录模式一致) */
    qsort(g_ents, g_nents, sizeof(cmp_ent_t), ents_time_desc);

    const method_desc_t *m = method_get_current();
    printf("[bench] 方法: %s (ID=%d)\n", m->name, m->method_id);
    printf("[bench] 数据集: %s (%zu 个 cmp), 每图 %d 次, 预热 %d 遍, 输出: %s\n",
           input, g_nents, reps, warm, out);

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
        fprintf(csvf, "cmp,rep,ms\n");
    }

    double *samples = malloc(g_nents * (size_t)reps * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        free(g_ents);
        return 1;
    }
    size_t ns = 0;
    int fail = 0;
    double t0 = now_ms();

    char entry_out[MAX_PATH_LEN * 2];
    for (size_t i = 0; i < g_nents; i++) {
        /* 保持相对子目录结构: 恢复输出落到 <out>/<rel 父目录>/ 下 */
        if (ensure_entry_out_dir(out, g_ents[i].rel, entry_out, sizeof(entry_out)) != 0) {
            fprintf(stderr, "[bench] 输出路径过长, 跳过: %s\n", g_ents[i].abs);
            fail++;
            continue;
        }
        for (int r = 1; r <= reps; r++) {
            double a = now_ms();
            int ret = restore_run(g_ents[i].abs, entry_out);
            double b = now_ms();
            if (ret != 0) {
                fail++;
                fprintf(stderr, "\n[bench] 恢复失败: %s\n", g_ents[i].abs);
                continue;
            }
            samples[ns++] = b - a;
            if (csvf)
                fprintf(csvf, "%s,%d,%.3f\n", g_ents[i].rel, r, b - a);
        }
    }
    double wall_s = (now_ms() - t0) / 1e3;
    printf("\n");
    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    box_stats_t box;
    if (box_compute(samples, ns, &box) != 0) {
        fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
        free(samples);
        free(g_ents);
        return 1;
    }
    if (sum && box_save(sum, &box, fail, ns, wall_s) == 0)
        printf("[bench] 箱线图统计: %s\n", sum);
    box_print(&box, fail, wall_s);

    box_free(&box);
    free(samples);
    free(g_ents);
    return fail > 0 ? 1 : 0;
}
