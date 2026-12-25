/**
 * bench_tie_break.c - Compass tie-breaking 窗口统计 (tie_break 实验)
 *
 * 对输入数据集逐张 JPEG 解码 Y 平面 (与特征提取同一像素口径: 不上采样
 * YCbCr, 只取 Y), 计算 FEATURE_WIN_SIZE×FEATURE_WIN_SIZE 滑窗的 Compass
 * 起点/方向判定, 统计因 tie-breaking 被丢弃的窗口数:
 *   - start_tie: 四个 4×4 角块 popcount 最大值不唯一 → 放弃;
 *   - dir_tie:   起点相邻(水平/垂直)两角 popcount 相等 → 放弃;
 *   - kept:      起点与方向均唯一, 正常拼装 hash。
 * 不改变特征提取/压缩流程, 仅复用 feature_window.c 的同一套 bits 与
 * classify_start_dir_from_ones 判定 (compute_window_tie_stats)。
 *
 * 输出:
 *   -s summary.txt     key=value: 窗口总数、kept/start_tie/dir_tie 与百分比、
 *                     逐图窗口数/丢弃率分布、耗时等
 *   -c per_image.csv   逐图明细 rel,status,width,height,windows,kept,
 *                     start_tie,dir_tie,discard_rate_pct
 *
 * 用法:
 *   bin/bench_tie_break -d <数据集目录|单张jpg> -s <summary> -c <csv>
 *                       [-j <线程数>] [-n <最多处理图片数>]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <glib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "../src/feature/feature_common.h"

extern int feature_window_init(void);

#define TB_PATH_MAX 2048

typedef struct {
    char abs[TB_PATH_MAX];
    char rel[TB_PATH_MAX];
} tb_ent_t;

typedef struct {
    int      status;       /* 0=成功, 1=解码/统计失败 */
    int      width;
    int      height;
    uint64_t windows;
    uint64_t kept;
    uint64_t start_tie;
    uint64_t dir_tie;
} tb_res_t;

static tb_ent_t *g_ents = NULL;
static size_t    g_nents = 0, g_cap = 0;

static int tb_is_jpeg(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0;
}

static int tb_push(const char *abs, const char *rel)
{
    if (g_nents == g_cap) {
        size_t ncap = g_cap ? g_cap * 2 : 4096;
        tb_ent_t *ne = realloc(g_ents, ncap * sizeof(tb_ent_t));
        if (!ne) return -1;
        g_ents = ne;
        g_cap = ncap;
    }
    if (snprintf(g_ents[g_nents].abs, sizeof(g_ents[g_nents].abs), "%s", abs) >=
            (int)sizeof(g_ents[g_nents].abs) ||
        snprintf(g_ents[g_nents].rel, sizeof(g_ents[g_nents].rel), "%s", rel) >=
            (int)sizeof(g_ents[g_nents].rel)) {
        fprintf(stderr, "[bench_tie] 路径过长, 跳过: %s\n", abs);
        return 0;
    }
    g_nents++;
    return 0;
}

static void tb_collect(const char *dir, const char *rel_prefix)
{
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "[bench_tie] opendir 失败: %s\n", dir);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char full[TB_PATH_MAX], rel[TB_PATH_MAX];
        if (snprintf(full, sizeof(full), "%s/%s", dir, e->d_name) >= (int)sizeof(full))
            continue;
        if (snprintf(rel, sizeof(rel), "%s%s%s",
                     rel_prefix, rel_prefix[0] ? "/" : "", e->d_name) >= (int)sizeof(rel))
            continue;
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            tb_collect(full, rel);
            continue;
        }
        if (S_ISREG(st.st_mode) && tb_is_jpeg(e->d_name))
            tb_push(full, rel);
    }
    closedir(d);
}

static int tb_ent_cmp(const void *a, const void *b)
{
    const tb_ent_t *ea = a, *eb = b;
    return strcmp(ea->rel, eb->rel);
}

typedef struct {
    tb_ent_t *ents;
    tb_res_t *res;
    gint      n;
    gint      next;
    gint      done;
} tb_ctx_t;

static gpointer tb_worker(gpointer p)
{
    tb_ctx_t *ctx = (tb_ctx_t *)p;
    for (;;) {
        gint i = g_atomic_int_add(&ctx->next, 1);
        if (i >= ctx->n) break;

        tb_res_t *r = &ctx->res[i];
        memset(r, 0, sizeof(*r));
        r->status = 1;
        image_t *img = NULL;
        if (jpeg_decode_file_to_pixels(ctx->ents[i].abs, &img) == 0 && img) {
            feature_tie_stats_t st;
            if (compute_window_tie_stats(img, &st) == 0) {
                r->status    = 0;
                r->width     = img->width;
                r->height    = img->height;
                r->windows   = st.total_windows;
                r->kept      = st.kept_windows;
                r->start_tie = st.start_tie_windows;
                r->dir_tie   = st.dir_tie_windows;
            }
            image_destroy(img);
        }
        gint done = g_atomic_int_add(&ctx->done, 1) + 1;
        if (done % 20000 == 0)
            g_print("[bench_tie] 进度: %d / %d\n", done, ctx->n);
    }
    return NULL;
}

static double tb_now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static int tb_dbl_cmp(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double tb_pct_lin(const double *v, size_t n, double q)
{
    if (n == 0) return 0.0;
    if (n == 1) return v[0];
    double pos = (double)(n - 1) * q;
    size_t i = (size_t)pos;
    if (i + 1 >= n) return v[n - 1];
    double frac = pos - (double)i;
    return v[i] + frac * (v[i + 1] - v[i]);
}

static void tb_sort_doubles(double *v, size_t n)
{
    if (n > 1) qsort(v, n, sizeof(double), tb_dbl_cmp);
}

static double tb_mean(const double *v, size_t n)
{
    if (n == 0) return 0.0;
    double s = 0.0;
    for (size_t i = 0; i < n; i++) s += v[i];
    return s / (double)n;
}

static void tb_usage(const char *prog)
{
    fprintf(stderr,
        "用法: %s -d <数据集目录|单张jpg> -s <summary.txt> -c <per_image.csv>\n"
        "          [-j <线程数>] [-n <最多处理图片数>]\n"
        "  -d  输入 JPEG 目录 (递归) 或单个 JPEG 文件\n"
        "  -s  summary 输出路径 (key=value)\n"
        "  -c  逐图 CSV 输出路径\n"
        "  -j  工作线程数 (默认: min(32, CPU 核数))\n"
        "  -n  只处理排序后的前 N 张 (冒烟/抽样用; 默认全部)\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *input = NULL, *sum_path = NULL, *csv_path = NULL;
    int threads = 0;
    long limit = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum_path = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv_path = argv[++i];
        else if (strcmp(argv[i], "-j") == 0 && i + 1 < argc) threads = atoi(argv[++i]);
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) limit = atol(argv[++i]);
        else if (strcmp(argv[i], "-h") == 0) { tb_usage(argv[0]); return 0; }
        else { tb_usage(argv[0]); return 1; }
    }
    if (!input || !sum_path || !csv_path) {
        tb_usage(argv[0]);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench_tie] 输入不存在: %s\n", input);
        return 1;
    }
    if (S_ISDIR(st.st_mode)) {
        tb_collect(input, "");
    } else if (S_ISREG(st.st_mode) && tb_is_jpeg(input)) {
        const char *base = strrchr(input, '/');
        base = base ? base + 1 : input;
        tb_push(input, base);
    } else {
        fprintf(stderr, "[bench_tie] 输入不是 JPEG 目录或文件: %s\n", input);
        return 1;
    }
    if (g_nents == 0) {
        fprintf(stderr, "[bench_tie] 未找到 JPEG 文件: %s\n", input);
        return 1;
    }

    qsort(g_ents, g_nents, sizeof(tb_ent_t), tb_ent_cmp);
    size_t n = g_nents;
    if (limit > 0 && (size_t)limit < n) n = (size_t)limit;

    if (threads <= 0) {
        int ncpu = (int)g_get_num_processors();
        threads = ncpu > 32 ? 32 : ncpu;
        if (threads < 1) threads = 1;
    }
    if ((size_t)threads > n) threads = (int)n;

    feature_window_init();

    tb_res_t *res = calloc(n, sizeof(tb_res_t));
    if (!res) {
        fprintf(stderr, "[bench_tie] 结果数组分配失败\n");
        return 1;
    }

    tb_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.ents = g_ents;
    ctx.res  = res;
    ctx.n    = (gint)n;

    double t0 = tb_now_s();
    if (threads == 1) {
        tb_worker(&ctx);
    } else {
        GThread **th = calloc((size_t)threads, sizeof(GThread *));
        if (!th) {
            fprintf(stderr, "[bench_tie] 线程数组分配失败\n");
            free(res);
            return 1;
        }
        for (int t = 0; t < threads; t++)
            th[t] = g_thread_new("tie_worker", tb_worker, &ctx);
        for (int t = 0; t < threads; t++)
            g_thread_join(th[t]);
        free(th);
    }
    double wall_s = tb_now_s() - t0;

    /* ---- 汇总 ---- */
    size_t total_files = n;
    size_t decoded = 0, failed = 0, small = 0, with_win = 0;
    uint64_t total_windows = 0, kept = 0, start_tie = 0, dir_tie = 0;
    for (size_t i = 0; i < n; i++) {
        tb_res_t *r = &res[i];
        if (r->status != 0) { failed++; continue; }
        decoded++;
        if (r->windows == 0) { small++; continue; }
        with_win++;
        total_windows += r->windows;
        kept      += r->kept;
        start_tie += r->start_tie;
        dir_tie   += r->dir_tie;
    }
    uint64_t discarded = start_tie + dir_tie;
    double pct_kept = total_windows ? 100.0 * (double)kept / (double)total_windows : 0.0;
    double pct_start = total_windows ? 100.0 * (double)start_tie / (double)total_windows : 0.0;
    double pct_dir = total_windows ? 100.0 * (double)dir_tie / (double)total_windows : 0.0;
    double pct_discard = total_windows ? 100.0 * (double)discarded / (double)total_windows : 0.0;

    double *arr_win = malloc((with_win ? with_win : 1) * sizeof(double));
    double *arr_rate = malloc((with_win ? with_win : 1) * sizeof(double));
    if (!arr_win || !arr_rate) {
        fprintf(stderr, "[bench_tie] 统计数组分配失败\n");
        free(arr_win); free(arr_rate); free(res);
        return 1;
    }
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        tb_res_t *r = &res[i];
        if (r->status != 0 || r->windows == 0) continue;
        arr_win[k] = (double)r->windows;
        arr_rate[k] = 100.0 * (double)(r->start_tie + r->dir_tie) / (double)r->windows;
        k++;
    }
    double mean_win = tb_mean(arr_win, with_win);
    double mean_rate = tb_mean(arr_rate, with_win);
    tb_sort_doubles(arr_win, with_win);
    tb_sort_doubles(arr_rate, with_win);
    double med_win = tb_pct_lin(arr_win, with_win, 0.5);
    double med_rate = tb_pct_lin(arr_rate, with_win, 0.5);
    double p10_rate = tb_pct_lin(arr_rate, with_win, 0.10);
    double p90_rate = tb_pct_lin(arr_rate, with_win, 0.90);

    /* per_image.csv */
    FILE *cf = fopen(csv_path, "w");
    if (!cf) {
        fprintf(stderr, "[bench_tie] 无法写 CSV: %s\n", csv_path);
        free(arr_win); free(arr_rate); free(res);
        return 1;
    }
    fprintf(cf, "rel,status,width,height,windows,kept,start_tie,dir_tie,discard_rate_pct\n");
    for (size_t i = 0; i < n; i++) {
        tb_res_t *r = &res[i];
        if (r->status != 0) {
            fprintf(cf, "%s,1,0,0,0,0,0,0,\n", g_ents[i].rel);
            continue;
        }
        if (r->windows == 0)
            fprintf(cf, "%s,0,%d,%d,0,0,0,0,\n",
                    g_ents[i].rel, r->width, r->height);
        else
            fprintf(cf, "%s,0,%d,%d,%llu,%llu,%llu,%llu,%.6f\n",
                    g_ents[i].rel, r->width, r->height,
                    (unsigned long long)r->windows,
                    (unsigned long long)r->kept,
                    (unsigned long long)r->start_tie,
                    (unsigned long long)r->dir_tie,
                    100.0 * (double)(r->start_tie + r->dir_tie) / (double)r->windows);
    }
    fclose(cf);

    /* summary.txt */
    FILE *sf = fopen(sum_path, "w");
    if (!sf) {
        fprintf(stderr, "[bench_tie] 无法写 summary: %s\n", sum_path);
        free(arr_win); free(arr_rate); free(res);
        return 1;
    }
    fprintf(sf, "# bench_tie_break Compass tie-breaking 窗口统计\n");
    fprintf(sf, "# 输入: %s\n", input);
    fprintf(sf, "# 口径: Y 平面; FEATURE_WIN_SIZE=%d; COMPASS_CHECK_K=4; QUANT_DIV=%d\n",
            FEATURE_WIN_SIZE, QUANT_DIV);
    fprintf(sf, "input_path=%s\n", input);
    fprintf(sf, "threads=%d\n", threads);
    fprintf(sf, "wall_s=%.3f\n", wall_s);
    fprintf(sf, "total_files=%zu\n", total_files);
    fprintf(sf, "decoded_images=%zu\n", decoded);
    fprintf(sf, "failed_images=%zu\n", failed);
    fprintf(sf, "images_with_windows=%zu\n", with_win);
    fprintf(sf, "images_small=%zu\n", small);
    fprintf(sf, "total_windows=%llu\n", (unsigned long long)total_windows);
    fprintf(sf, "kept_windows=%llu\n", (unsigned long long)kept);
    fprintf(sf, "start_tie_windows=%llu\n", (unsigned long long)start_tie);
    fprintf(sf, "dir_tie_windows=%llu\n", (unsigned long long)dir_tie);
    fprintf(sf, "discarded_windows=%llu\n", (unsigned long long)discarded);
    fprintf(sf, "kept_pct=%.6f\n", pct_kept);
    fprintf(sf, "start_tie_pct=%.6f\n", pct_start);
    fprintf(sf, "dir_tie_pct=%.6f\n", pct_dir);
    fprintf(sf, "discard_pct=%.6f\n", pct_discard);
    fprintf(sf, "windows_per_image_mean=%.3f\n", mean_win);
    fprintf(sf, "windows_per_image_median=%.3f\n", med_win);
    fprintf(sf, "image_discard_rate_pct_mean=%.6f\n", mean_rate);
    fprintf(sf, "image_discard_rate_pct_median=%.6f\n", med_rate);
    fprintf(sf, "image_discard_rate_pct_p10=%.6f\n", p10_rate);
    fprintf(sf, "image_discard_rate_pct_p90=%.6f\n", p90_rate);
    fprintf(sf, "feature_win_size=%d\n", FEATURE_WIN_SIZE);
    fprintf(sf, "compass_check_k=4\n");
    fprintf(sf, "quant_div=%d\n", QUANT_DIV);
    fclose(sf);

    printf("[bench_tie] 输入: %s\n", input);
    printf("[bench_tie] 图片: %zu (解码成功 %zu, 失败 %zu, 有窗口 %zu, 小图 %zu)\n",
           total_files, decoded, failed, with_win, small);
    printf("[bench_tie] 窗口: 总计 %llu | kept %llu (%.3f%%) | "
           "start_tie %llu (%.3f%%) | dir_tie %llu (%.3f%%) | discarded %llu (%.3f%%)\n",
           (unsigned long long)total_windows,
           (unsigned long long)kept, pct_kept,
           (unsigned long long)start_tie, pct_start,
           (unsigned long long)dir_tie, pct_dir,
           (unsigned long long)discarded, pct_discard);
    printf("[bench_tie] 逐图丢弃率: mean=%.3f%% median=%.3f%% p10=%.3f%% p90=%.3f%%; "
           "窗口数/图: mean=%.1f median=%.1f\n",
           mean_rate, med_rate, p10_rate, p90_rate, mean_win, med_win);
    printf("[bench_tie] 耗时 %.2fs (%d 线程) -> %s, %s\n",
           wall_s, threads, sum_path, csv_path);

    free(arr_win);
    free(arr_rate);
    free(res);
    free(g_ents);
    return 0;
}
