/**
 * exp_stats.c - recompress 实验统计模块实现
 *
 * 收集各项统计指标, 实验结束时写入 exp_results/ 下的结果文件。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <glib.h>
#include "recompress.h"
#include "exp_stats.h"

/* 全局单例 */
rc_exp_stats_t g_rc_stats;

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

void rc_stats_init(const char *input_dir, const char *output_dir,
                   const char *program_path,
                   const char *method_name, int quality)
{
    memset(&g_rc_stats, 0, sizeof(g_rc_stats));
    g_start_wall_us = now_us();

    format_time(g_rc_stats.start_time, sizeof(g_rc_stats.start_time));
    snprintf(g_rc_stats.input_dir, sizeof(g_rc_stats.input_dir), "%s", input_dir);
    snprintf(g_rc_stats.output_dir, sizeof(g_rc_stats.output_dir), "%s", output_dir);
    snprintf(g_rc_stats.program_path, sizeof(g_rc_stats.program_path), "%s", program_path);
    snprintf(g_rc_stats.method_name, sizeof(g_rc_stats.method_name), "%s", method_name);
    g_rc_stats.quality = quality;

    static const char *pipe_names[RECOMPRESS_PIPE_COUNT] = {
        "read", "dct_decode", "pixel_decode", "recompress", "write"
    };
    for (int i = 0; i < RECOMPRESS_PIPE_COUNT; i++)
        g_rc_stats.pipe_timing[i].name = pipe_names[i];

    /* 创建结果文件: exp_results/<时间>+<方法>.txt */
    char dir[600];
    snprintf(dir, sizeof(dir), "%s/exp_results", PROJECT_ROOT_DIR);
    ensure_dir_exists(dir);

    snprintf(g_rc_stats.result_filepath, sizeof(g_rc_stats.result_filepath),
             "%s/exp_results/%s+%s.txt",
             PROJECT_ROOT_DIR, g_rc_stats.start_time, g_rc_stats.method_name);

    g_result_fp = fopen(g_rc_stats.result_filepath, "w");
    if (g_result_fp) {
        char readable[64];
        format_time_readable(readable, sizeof(readable));
        fprintf(g_result_fp, "=== 实验开始: %s ===\n\n", readable);
    }
}

void rc_stats_finish(void)
{
    g_rc_stats.total_elapsed_us = now_us() - g_start_wall_us;

    if (!g_result_fp) return;
    FILE *fp = g_result_fp;
    char readable[64];
    format_time_readable(readable, sizeof(readable));

    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结果报告 (recompress)\n");
    fprintf(fp, "============================================================\n\n");

    /* 基本信息 */
    fprintf(fp, "--- 基本信息 ---\n");
    fprintf(fp, "开始时间:           %s\n", g_rc_stats.start_time);
    fprintf(fp, "结束时间:           %s\n", readable);
    fprintf(fp, "输入路径:           %s\n", g_rc_stats.input_dir);
    fprintf(fp, "输出路径:           %s\n", g_rc_stats.output_dir);
    fprintf(fp, "程序路径:           %s\n", g_rc_stats.program_path);
    fprintf(fp, "方法:               %s\n", g_rc_stats.method_name);
    fprintf(fp, "质量等级:           %d\n", g_rc_stats.quality);
    fprintf(fp, "\n");

    /* 总耗时 */
    double elapsed_sec = g_rc_stats.total_elapsed_us / 1e6;
    fprintf(fp, "--- 时间统计 ---\n");
    fprintf(fp, "总耗时:             %.3f 秒\n", elapsed_sec);
    fprintf(fp, "\n");

    /* 吞吐 */
    double throughput_bps = 0;
    if (elapsed_sec > 0)
        throughput_bps = (double)g_rc_stats.orig_total / elapsed_sec;
    fprintf(fp, "--- 吞吐统计 ---\n");
    fprintf(fp, "总吞吐:             %.2f MB/s (%.0f bytes/s)\n",
            throughput_bps / (1024.0 * 1024.0), throughput_bps);
    fprintf(fp, "\n");

    /* 各 pipe 耗时 */
    fprintf(fp, "--- 各Pipe耗时 ---\n");
    fprintf(fp, "%-12s %10s %10s %10s\n", "Pipe", "耗时(秒)", "占比", "Item数");
    fprintf(fp, "%-12s %10s %10s %10s\n", "----", "--------", "----", "-------");
    for (int i = 0; i < RECOMPRESS_PIPE_COUNT; i++) {
        double sec = g_rc_stats.pipe_timing[i].total_us / 1e6;
        double pct = (g_rc_stats.total_elapsed_us > 0)
                     ? 100.0 * g_rc_stats.pipe_timing[i].total_us / g_rc_stats.total_elapsed_us
                     : 0;
        fprintf(fp, "%-12s %10.3f %9.1f%% %10u\n",
                g_rc_stats.pipe_timing[i].name, sec, pct,
                g_rc_stats.pipe_timing[i].item_count);
    }
    fprintf(fp, "\n");

    /* 图片统计 */
    fprintf(fp, "--- 图片统计 ---\n");
    fprintf(fp, "总文件数:           %u\n", g_rc_stats.total_images);
    fprintf(fp, "实际重压缩数:       %u\n", g_rc_stats.compressed_images);
    fprintf(fp, "回退保留原文件数:   %u\n", g_rc_stats.fallback_images);
    fprintf(fp, "输入总大小:         %.2f MB\n",
            (double)g_rc_stats.orig_total / (1024.0 * 1024.0));
    fprintf(fp, "输出总大小:         %.2f MB\n",
            (double)g_rc_stats.output_total / (1024.0 * 1024.0));
    fprintf(fp, "\n");

    /* 压缩率 */
    fprintf(fp, "--- 压缩率 ---\n");
    if (g_rc_stats.orig_total > 0) {
        fprintf(fp, "整体压缩率:         %.2f%% (输出/输入)\n",
                100.0 * (double)g_rc_stats.output_total / (double)g_rc_stats.orig_total);
    }
    fprintf(fp, "\n");

    /* 结束标记 */
    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结束: %s\n", readable);
    fprintf(fp, "============================================================\n");

    fclose(fp);
    g_result_fp = NULL;
}

uint64_t rc_stats_pipe_start(int pipe_index)
{
    (void)pipe_index;
    return now_us();
}

void rc_stats_pipe_end(int pipe_index, uint64_t start_us)
{
    if (pipe_index < 0 || pipe_index >= RECOMPRESS_PIPE_COUNT) return;
    uint64_t elapsed = now_us() - start_us;
    g_rc_stats.pipe_timing[pipe_index].total_us += elapsed;
    g_rc_stats.pipe_timing[pipe_index].item_count++;
}
