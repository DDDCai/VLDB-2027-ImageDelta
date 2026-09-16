/**
 * exp_stats.c - XDelta 实验统计模块实现
 *
 * 收集各项统计指标, 实验结束时写入 exp_results/ 下的结果文件
 * (与 pxdedup / recompress / 主项目 同一套约定)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <glib.h>
#include "xdelta.h"

/* 全局单例 */
xd_exp_stats_t g_xd_stats;

/* 结果文件句柄 */
static FILE     *g_result_fp = NULL;
static uint64_t  g_start_wall_us = 0;

static uint64_t now_us(void)
{
    return (uint64_t)g_get_monotonic_time();
}

static void format_time(char *buf, size_t len)
{
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(buf, len, "%Y%m%d_%H%M%S", tm_info);
}

static void format_time_readable(char *buf, size_t len)
{
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(buf, len, "%Y-%m-%d %H:%M:%S", tm_info);
}

void xd_stats_init(const char *input_dir, const char *output_dir,
                   const char *program_path)
{
    memset(&g_xd_stats, 0, sizeof(g_xd_stats));
    g_start_wall_us = now_us();

    format_time(g_xd_stats.start_time, sizeof(g_xd_stats.start_time));
    snprintf(g_xd_stats.input_dir, sizeof(g_xd_stats.input_dir), "%s", input_dir);
    snprintf(g_xd_stats.output_dir, sizeof(g_xd_stats.output_dir), "%s", output_dir);
    snprintf(g_xd_stats.program_path, sizeof(g_xd_stats.program_path), "%s", program_path);

    static const char *pipe_names[XDELTA_STATS_PIPE_COUNT] = {
        "read", "odess", "select", "search", "xdelta", "write"
    };
    for (int i = 0; i < XDELTA_STATS_PIPE_COUNT; i++)
        g_xd_stats.pipe_timing[i].name = pipe_names[i];

    /* 创建结果文件: exp_results/<时间>+xdelta.txt */
    char dir[600];
    snprintf(dir, sizeof(dir), "%s/exp_results", PROJECT_ROOT_DIR);
    ensure_dir_exists(dir);

    snprintf(g_xd_stats.result_filepath, sizeof(g_xd_stats.result_filepath),
             "%s/exp_results/%s+xdelta.txt",
             PROJECT_ROOT_DIR, g_xd_stats.start_time);

    g_result_fp = fopen(g_xd_stats.result_filepath, "w");
    if (g_result_fp) {
        char readable[64];
        format_time_readable(readable, sizeof(readable));
        fprintf(g_result_fp, "=== 实验开始: %s ===\n\n", readable);
    }
}

void xd_stats_finish(void)
{
    g_xd_stats.total_elapsed_us = now_us() - g_start_wall_us;

    if (!g_result_fp) return;
    FILE *fp = g_result_fp;
    char readable[64];
    format_time_readable(readable, sizeof(readable));

    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结果报告 (XDelta: 文件级差量压缩)\n");
    fprintf(fp, "============================================================\n\n");

    /* 基本信息 */
    fprintf(fp, "--- 基本信息 ---\n");
    fprintf(fp, "开始时间:           %s\n", g_xd_stats.start_time);
    fprintf(fp, "结束时间:           %s\n", readable);
    fprintf(fp, "输入路径:           %s\n", g_xd_stats.input_dir);
    fprintf(fp, "输出路径:           %s\n", g_xd_stats.output_dir);
    fprintf(fp, "程序路径:           %s\n", g_xd_stats.program_path);
    fprintf(fp, "匹配阈值:           %d / %d 个特征\n",
            XDELTA_MATCH_THRESHOLD, XDELTA_FEA_NUM);
    fprintf(fp, "差量链最大层数:     %d\n", XDELTA_CHAIN_MAX_DEPTH);
    fprintf(fp, "base 缓存上限:      %.2f GB\n",
            (double)XDELTA_BASE_CACHE_MAX / (1024.0 * 1024.0 * 1024.0));
    fprintf(fp, "\n");

    /* 总耗时与吞吐 */
    double elapsed_sec = g_xd_stats.total_elapsed_us / 1e6;
    double throughput_bps = (elapsed_sec > 0)
                            ? (double)g_xd_stats.orig_total / elapsed_sec : 0;
    fprintf(fp, "--- 时间统计 ---\n");
    fprintf(fp, "总耗时:             %.3f 秒\n", elapsed_sec);
    fprintf(fp, "总吞吐:             %.2f MB/s (%.0f bytes/s)\n",
            throughput_bps / (1024.0 * 1024.0), throughput_bps);
    fprintf(fp, "\n");

    /* 各 pipe 耗时 */
    fprintf(fp, "--- 各Pipe耗时 ---\n");
    fprintf(fp, "%-10s %10s %10s %10s\n", "Pipe", "耗时(秒)", "占比", "Item数");
    fprintf(fp, "%-10s %10s %10s %10s\n", "----", "--------", "----", "-------");
    for (int i = 0; i < XDELTA_STATS_PIPE_COUNT; i++) {
        double sec = g_xd_stats.pipe_timing[i].total_us / 1e6;
        double pct = (g_xd_stats.total_elapsed_us > 0)
                     ? 100.0 * g_xd_stats.pipe_timing[i].total_us
                       / g_xd_stats.total_elapsed_us
                     : 0;
        fprintf(fp, "%-10s %10.3f %9.1f%% %10u\n",
                g_xd_stats.pipe_timing[i].name, sec, pct,
                g_xd_stats.pipe_timing[i].item_count);
    }
    fprintf(fp, "\n");

    /* 文件统计 */
    fprintf(fp, "--- 文件统计 ---\n");
    fprintf(fp, "总文件数:           %u\n", g_xd_stats.total_images);
    fprintf(fp, "差量 .cmp 数:       %u\n", g_xd_stats.delta_images);
    fprintf(fp, "回退保留原图数:     %u\n", g_xd_stats.fallback_images);
    fprintf(fp, "  其中未匹配:       %u\n",
            g_xd_stats.fallback_images - g_xd_stats.abandoned_images);
    fprintf(fp, "  其中匹配但放弃:   %u (差量不小于原图)\n", g_xd_stats.abandoned_images);
    fprintf(fp, "匹配到 base 数:     %u\n", g_xd_stats.matched_images);
    fprintf(fp, "输入总大小:         %.2f MB\n",
            (double)g_xd_stats.orig_total / (1024.0 * 1024.0));
    fprintf(fp, "输出总大小:         %.2f MB (cmp 头 + 差量载荷 + 保留原图)\n",
            (double)g_xd_stats.output_total / (1024.0 * 1024.0));
    fprintf(fp, "  其中差量载荷:     %.2f MB (不含 .cmp 头)\n",
            (double)g_xd_stats.delta_payload_total / (1024.0 * 1024.0));
    fprintf(fp, "\n");

    /* 差量链层数分布 */
    fprintf(fp, "--- 差量链层数分布 ---\n");
    for (int d = 1; d <= XDELTA_STATS_MAX_DEPTH; d++) {
        if (g_xd_stats.depth_hist[d] == 0) continue;
        fprintf(fp, "第 %d 层:            %u\n", d, g_xd_stats.depth_hist[d]);
    }
    fprintf(fp, "\n");

    /* 压缩率 */
    fprintf(fp, "--- 压缩率 ---\n");
    if (g_xd_stats.orig_total > 0) {
        fprintf(fp, "整体压缩率:         %.2f%% (输出/输入)\n",
                100.0 * (double)g_xd_stats.output_total
                / (double)g_xd_stats.orig_total);
    }
    if (g_xd_stats.nonbase_orig > 0) {
        fprintf(fp, "差量项压缩率:       %.2f%% (差量输出/差量项原始)\n",
                100.0 * (double)g_xd_stats.nonbase_output
                / (double)g_xd_stats.nonbase_orig);
    }
    fprintf(fp, "\n");

    /* 特征索引 (压缩期内存结构, 恢复不需要) */
    fprintf(fp, "--- 特征索引 (压缩期, 恢复不需要) ---\n");
    fprintf(fp, "非空桶数:           %u\n", g_xd_stats.fea_buckets);
    fprintf(fp, "桶内条目总数:       %u (单桶上限 %d)\n",
            g_xd_stats.fea_entries, XDELTA_FEATURE_BUCKET_MAX);
    fprintf(fp, "内存占用估算:       %.2f MB\n",
            (double)g_xd_stats.fea_bytes_estimate / (1024.0 * 1024.0));
    fprintf(fp, "\n");

    /* base 字节缓存 */
    fprintf(fp, "--- base 字节缓存 ---\n");
    fprintf(fp, "命中 / 未命中:      %lu / %lu\n",
            (unsigned long)g_xd_stats.cache_hits,
            (unsigned long)g_xd_stats.cache_misses);
    fprintf(fp, "淘汰次数:           %lu\n",
            (unsigned long)g_xd_stats.cache_evictions);
    fprintf(fp, "\n");

    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结束: %s\n", readable);
    fprintf(fp, "============================================================\n");

    fclose(fp);
    g_result_fp = NULL;
}

uint64_t xd_stats_pipe_start(int pipe_index)
{
    (void)pipe_index;
    return now_us();
}

void xd_stats_pipe_end(int pipe_index, uint64_t start_us)
{
    if (pipe_index < 0 || pipe_index >= XDELTA_STATS_PIPE_COUNT) return;
    uint64_t elapsed = now_us() - start_us;
    g_xd_stats.pipe_timing[pipe_index].total_us += elapsed;
    g_xd_stats.pipe_timing[pipe_index].item_count++;
}
