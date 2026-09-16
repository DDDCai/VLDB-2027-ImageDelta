/**
 * exp_stats.c - PXDedup 实验统计模块实现
 *
 * 收集各项统计指标, 实验结束时写入 exp_results/ 下的结果文件。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <glib.h>
#include "pxdedup.h"
#include "exp_stats.h"

/* 全局单例 */
pxd_exp_stats_t g_pxd_stats;

/* 结果文件句柄 */
static FILE     *g_result_fp = NULL;
static uint64_t  g_start_wall_us = 0;

/* 当前单调时间 (微秒) */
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

void pxd_stats_init(const char *input_dir, const char *output_dir,
                    const char *program_path)
{
    memset(&g_pxd_stats, 0, sizeof(g_pxd_stats));
    g_start_wall_us = now_us();

    format_time(g_pxd_stats.start_time, sizeof(g_pxd_stats.start_time));
    snprintf(g_pxd_stats.input_dir, sizeof(g_pxd_stats.input_dir), "%s", input_dir);
    snprintf(g_pxd_stats.output_dir, sizeof(g_pxd_stats.output_dir), "%s", output_dir);
    snprintf(g_pxd_stats.program_path, sizeof(g_pxd_stats.program_path), "%s", program_path);

    static const char *pipe_names[PXDEDUP_PIPE_COUNT] = {
        "read", "dct_decode", "pixel_decode", "fp", "dedup", "compress", "write"
    };
    for (int i = 0; i < PXDEDUP_PIPE_COUNT; i++)
        g_pxd_stats.pipe_timing[i].name = pipe_names[i];

    /* 创建结果文件: exp_results/<时间>+pxdedup.txt */
    char dir[600];
    snprintf(dir, sizeof(dir), "%s/exp_results", PROJECT_ROOT_DIR);
    ensure_dir_exists(dir);

    snprintf(g_pxd_stats.result_filepath, sizeof(g_pxd_stats.result_filepath),
             "%s/exp_results/%s+pxdedup.txt",
             PROJECT_ROOT_DIR, g_pxd_stats.start_time);

    g_result_fp = fopen(g_pxd_stats.result_filepath, "w");
    if (g_result_fp) {
        char readable[64];
        format_time_readable(readable, sizeof(readable));
        fprintf(g_result_fp, "=== 实验开始: %s ===\n\n", readable);
    }
}

void pxd_stats_finish(void)
{
    g_pxd_stats.total_elapsed_us = now_us() - g_start_wall_us;

    /* 指纹索引合计: fp_index_{Y,Cb,Cr}.dat 与 cmp/jpg 一样必须落盘 (恢复端
     * 定位 non-kept 块源数据的唯一依据), 故整体压缩率把它的字节数计入输出 */
    g_pxd_stats.fp_total_bytes = g_pxd_stats.fp_bytes[0] + g_pxd_stats.fp_bytes[1]
                                 + g_pxd_stats.fp_bytes[2];

    if (!g_result_fp) return;
    FILE *fp = g_result_fp;
    char readable[64];
    format_time_readable(readable, sizeof(readable));

    /* 含索引的输出总大小 (整体压缩率分子) */
    const uint64_t output_with_index =
        g_pxd_stats.output_total + g_pxd_stats.fp_total_bytes;

    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结果报告 (PXDedup)\n");
    fprintf(fp, "============================================================\n\n");

    /* 基本信息 */
    fprintf(fp, "--- 基本信息 ---\n");
    fprintf(fp, "开始时间:           %s\n", g_pxd_stats.start_time);
    fprintf(fp, "结束时间:           %s\n", readable);
    fprintf(fp, "输入路径:           %s\n", g_pxd_stats.input_dir);
    fprintf(fp, "输出路径:           %s\n", g_pxd_stats.output_dir);
    fprintf(fp, "程序路径:           %s\n", g_pxd_stats.program_path);
    fprintf(fp, "\n");

    /* 总耗时 */
    double elapsed_sec = g_pxd_stats.total_elapsed_us / 1e6;
    fprintf(fp, "--- 时间统计 ---\n");
    fprintf(fp, "总耗时:             %.3f 秒\n", elapsed_sec);
    fprintf(fp, "\n");

    /* 吞吐 */
    double throughput_bps = 0;
    if (elapsed_sec > 0)
        throughput_bps = (double)g_pxd_stats.orig_total / elapsed_sec;
    fprintf(fp, "--- 吞吐统计 ---\n");
    fprintf(fp, "总吞吐:             %.2f MB/s (%.0f bytes/s)\n",
            throughput_bps / (1024.0 * 1024.0), throughput_bps);
    fprintf(fp, "\n");

    /* 各 pipe 耗时 */
    fprintf(fp, "--- 各Pipe耗时 ---\n");
    fprintf(fp, "%-12s %10s %10s %10s\n", "Pipe", "耗时(秒)", "占比", "Item数");
    fprintf(fp, "%-12s %10s %10s %10s\n", "----", "--------", "----", "-------");
    for (int i = 0; i < PXDEDUP_PIPE_COUNT; i++) {
        double sec = g_pxd_stats.pipe_timing[i].total_us / 1e6;
        double pct = (g_pxd_stats.total_elapsed_us > 0)
                     ? 100.0 * g_pxd_stats.pipe_timing[i].total_us / g_pxd_stats.total_elapsed_us
                     : 0;
        fprintf(fp, "%-12s %10.3f %9.1f%% %10u\n",
                g_pxd_stats.pipe_timing[i].name, sec, pct,
                g_pxd_stats.pipe_timing[i].item_count);
    }
    fprintf(fp, "\n");

    /* 图片统计 */
    fprintf(fp, "--- 图片统计 ---\n");
    fprintf(fp, "总图片数:           %u\n", g_pxd_stats.total_images);
    fprintf(fp, "生成 .cmp 数:       %u\n", g_pxd_stats.cmp_images);
    fprintf(fp, "保留原 JPEG 数:     %u\n", g_pxd_stats.fallback_images);
    fprintf(fp, "输入总大小:         %.2f MB\n",
            (double)g_pxd_stats.orig_total / (1024.0 * 1024.0));
    fprintf(fp, "输出总大小:         %.2f MB (cmp + 保留 jpg)\n",
            (double)g_pxd_stats.output_total / (1024.0 * 1024.0));
    fprintf(fp, "指纹索引大小:       %.2f MB (fp_index_{Y,Cb,Cr}.dat)\n",
            (double)g_pxd_stats.fp_total_bytes / (1024.0 * 1024.0));
    fprintf(fp, "输出总大小(含索引): %.2f MB (cmp + 保留 jpg + 指纹索引)\n",
            (double)output_with_index / (1024.0 * 1024.0));
    fprintf(fp, "\n");

    /* 压缩率: 指纹索引是恢复端必不可少的一部分, 整体压缩率计入其大小;
     * 同时给出不含索引的口径, 便于与单纯看 cmp 大小的情况对比 */
    fprintf(fp, "--- 压缩率 ---\n");
    if (g_pxd_stats.orig_total > 0) {
        fprintf(fp, "整体压缩率:         %.2f%% (含指纹索引: (输出+索引)/输入)\n",
                100.0 * (double)output_with_index / (double)g_pxd_stats.orig_total);
    }
    if (g_pxd_stats.nonbase_orig > 0) {
        fprintf(fp, "非Base压缩率:       %.2f%% (非base输出/非base原始, 不含索引)\n",
                100.0 * (double)g_pxd_stats.nonbase_output / (double)g_pxd_stats.nonbase_orig);
    }
    if (g_pxd_stats.orig_total > 0) {
        fprintf(fp, "整体压缩率(无索引): %.2f%% (输出/输入)\n",
                100.0 * (double)g_pxd_stats.output_total / (double)g_pxd_stats.orig_total);
    }
    fprintf(fp, "\n");

    /* 块级去重统计: 冗余块 = 指纹在索引中已存在 (kept=0, 内容由源块回填)。
     * 边缘块 (实际像素 < 50x50) 不查索引、必然保留, 仍计入总块数 */
    {
        uint64_t blk_total = g_pxd_stats.block_total[0] + g_pxd_stats.block_total[1]
                             + g_pxd_stats.block_total[2];
        uint64_t blk_dup   = g_pxd_stats.block_dup[0] + g_pxd_stats.block_dup[1]
                             + g_pxd_stats.block_dup[2];
        double blk_dup_pct = (blk_total > 0)
                             ? 100.0 * (double)blk_dup / (double)blk_total : 0.0;

        fprintf(fp, "--- 块去重统计 ---\n");
        fprintf(fp, "Y 总块数:           %llu (冗余 %llu)\n",
                (unsigned long long)g_pxd_stats.block_total[0],
                (unsigned long long)g_pxd_stats.block_dup[0]);
        fprintf(fp, "Cb 总块数:          %llu (冗余 %llu)\n",
                (unsigned long long)g_pxd_stats.block_total[1],
                (unsigned long long)g_pxd_stats.block_dup[1]);
        fprintf(fp, "Cr 总块数:          %llu (冗余 %llu)\n",
                (unsigned long long)g_pxd_stats.block_total[2],
                (unsigned long long)g_pxd_stats.block_dup[2]);
        fprintf(fp, "总块数:             %llu\n", (unsigned long long)blk_total);
        fprintf(fp, "冗余块数:           %llu (指纹已存在, 不保留)\n",
                (unsigned long long)blk_dup);
        fprintf(fp, "冗余率:             %.2f%% (冗余块数/总块数)\n", blk_dup_pct);
        fprintf(fp, "\n");
    }

    /* 指纹索引统计 */
    {
        uint32_t entries = g_pxd_stats.fp_entries[0] + g_pxd_stats.fp_entries[1]
                           + g_pxd_stats.fp_entries[2];
        double idx_pct = (g_pxd_stats.output_total > 0)
                         ? 100.0 * (double)g_pxd_stats.fp_total_bytes
                           / (double)g_pxd_stats.output_total
                         : 0.0;
        fprintf(fp, "--- 指纹索引 ---\n");
        fprintf(fp, "Y 条目数:           %u (%.2f MB)\n",
                g_pxd_stats.fp_entries[0], (double)g_pxd_stats.fp_bytes[0] / (1024.0 * 1024.0));
        fprintf(fp, "Cb 条目数:          %u (%.2f MB)\n",
                g_pxd_stats.fp_entries[1], (double)g_pxd_stats.fp_bytes[1] / (1024.0 * 1024.0));
        fprintf(fp, "Cr 条目数:          %u (%.2f MB)\n",
                g_pxd_stats.fp_entries[2], (double)g_pxd_stats.fp_bytes[2] / (1024.0 * 1024.0));
        fprintf(fp, "索引合计:           %u 条目 (%.2f MB, 占数据输出的 %.2f%%)\n",
                entries, (double)g_pxd_stats.fp_total_bytes / (1024.0 * 1024.0), idx_pct);
        fprintf(fp, "\n");
    }

    /* 结束标记 */
    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结束: %s\n", readable);
    fprintf(fp, "============================================================\n");

    fclose(fp);
    g_result_fp = NULL;
}

uint64_t pxd_stats_pipe_start(int pipe_index)
{
    (void)pipe_index;
    return now_us();
}

void pxd_stats_pipe_end(int pipe_index, uint64_t start_us)
{
    if (pipe_index < 0 || pipe_index >= PXDEDUP_PIPE_COUNT) return;
    uint64_t elapsed = now_us() - start_us;
    g_pxd_stats.pipe_timing[pipe_index].total_us += elapsed;
    g_pxd_stats.pipe_timing[pipe_index].item_count++;
}
