/**
 * exp_stats.h - XDelta 实验统计模块 (仿照 pxdedup / recompress 的 exp_stats)
 */
#ifndef XDELTA_EXP_STATS_H
#define XDELTA_EXP_STATS_H

#include <stddef.h>
#include <stdint.h>

#define XDELTA_STATS_PIPE_COUNT  6   /* read/odess/select/search/xdelta/write */

/* 层数直方图容量 (索引 1..N); 默认与差量链上限一致 */
#ifndef XDELTA_STATS_MAX_DEPTH
#ifdef XDELTA_CHAIN_MAX_DEPTH
#define XDELTA_STATS_MAX_DEPTH  XDELTA_CHAIN_MAX_DEPTH
#else
#define XDELTA_STATS_MAX_DEPTH  8
#endif
#endif

/* 单个 pipe 阶段的计时统计 */
typedef struct {
    const char *name;
    uint64_t    total_us;
    uint32_t    item_count;
} xd_pipe_timing_t;

/* 实验统计主结构 */
typedef struct {
    /* 基本信息 */
    char     start_time[32];
    char     input_dir[512];
    char     output_dir[512];
    char     program_path[512];

    /* 图片与大小统计 */
    uint64_t orig_total;         /* 输入文件总字节数 */
    uint64_t output_total;       /* 输出总字节数 (.cmp + 回退保留的原图) */
    uint64_t delta_payload_total;/* .cmp 中差量载荷字节数 (不含头) */
    uint32_t total_images;
    uint32_t delta_images;       /* 写成 .cmp 的文件数 */
    uint32_t fallback_images;    /* 回退保留原图的文件数 (含未匹配/放弃) */
    uint32_t matched_images;     /* search 找到可靠 base 的文件数 */
    uint32_t abandoned_images;   /* 匹配到 base 但差量不划算而放弃的文件数 */
    uint64_t nonbase_orig;       /* 写成 .cmp 的文件原始大小和 */
    uint64_t nonbase_output;     /* 写成 .cmp 的输出大小和 (含头) */

    /* 差量链层数直方图 (索引 1..XDELTA_STATS_MAX_DEPTH) */
    uint32_t depth_hist[XDELTA_STATS_MAX_DEPTH + 1];

    /* 总耗时 */
    uint64_t total_elapsed_us;

    /* 各 pipe 耗时 */
    xd_pipe_timing_t pipe_timing[XDELTA_STATS_PIPE_COUNT];

    /* 特征索引统计 (压缩期内存结构, 恢复不需要) */
    uint32_t fea_entries;        /* 桶内条目总数 */
    uint32_t fea_buckets;        /* 非空桶数 */
    uint64_t fea_bytes_estimate; /* 索引内存占用估算 */

    /* base 字节缓存统计 */
    uint64_t cache_hits;
    uint64_t cache_misses;
    uint64_t cache_evictions;

    /* 结果文件路径 */
    char     result_filepath[600];
} xd_exp_stats_t;

extern xd_exp_stats_t g_xd_stats;

void     xd_stats_init(const char *input_dir, const char *output_dir,
                       const char *program_path);
void     xd_stats_finish(void);
uint64_t xd_stats_pipe_start(int pipe_index);
void     xd_stats_pipe_end(int pipe_index, uint64_t start_us);

#endif /* XDELTA_EXP_STATS_H */
