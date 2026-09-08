/**
 * exp_stats.h - recompress 实验统计模块 (仿照主项目 exp_stats)
 */
#ifndef RECOMPRESS_EXP_STATS_H
#define RECOMPRESS_EXP_STATS_H

#include <stddef.h>
#include <stdint.h>

#define RECOMPRESS_PIPE_COUNT  5   /* read/dct_decode/pixel_decode/recompress/write */

/* 单个 pipe 阶段的计时统计 */
typedef struct {
    const char *name;
    uint64_t    total_us;
    uint32_t    item_count;
} rc_pipe_timing_t;

/* 实验统计主结构 */
typedef struct {
    /* 基本信息 */
    char     start_time[32];
    char     input_dir[512];
    char     output_dir[512];
    char     program_path[512];
    char     method_name[64];
    int      quality;

    /* 图片与大小统计 */
    uint64_t orig_total;         /* 输入原始大小和 */
    uint64_t output_total;       /* 输出总大小 */
    uint32_t total_images;       /* 总文件数 */
    uint32_t compressed_images;  /* 实际重压缩的文件数 */
    uint32_t fallback_images;    /* 回退保留原文件的文件数 */

    /* 总耗时 */
    uint64_t total_elapsed_us;

    /* 各 pipe 耗时 */
    rc_pipe_timing_t pipe_timing[RECOMPRESS_PIPE_COUNT];

    /* 结果文件路径 */
    char     result_filepath[600];
} rc_exp_stats_t;

extern rc_exp_stats_t g_rc_stats;

void     rc_stats_init(const char *input_dir, const char *output_dir,
                       const char *program_path,
                       const char *method_name, int quality);
void     rc_stats_finish(void);
uint64_t rc_stats_pipe_start(int pipe_index);
void     rc_stats_pipe_end(int pipe_index, uint64_t start_us);

#endif /* RECOMPRESS_EXP_STATS_H */
