/**
 * exp_stats.h - PXDedup 实验统计模块 (仿照主项目 exp_stats)
 */
#ifndef PXDEDUP_EXP_STATS_H
#define PXDEDUP_EXP_STATS_H

#include <stddef.h>
#include <stdint.h>

#define PXDEDUP_PIPE_COUNT  7   /* read/dct_decode/pixel_decode/fp/dedup/compress/write */

/* 单个 pipe 阶段的计时统计 */
typedef struct {
    const char *name;
    uint64_t    total_us;
    uint32_t    item_count;
} pxd_pipe_timing_t;

/* 实验统计主结构 */
typedef struct {
    /* 基本信息 */
    char     start_time[32];
    char     input_dir[512];
    char     output_dir[512];
    char     program_path[512];

    /* 图片与大小统计 */
    uint64_t orig_total;         /* 输入原始 JPEG 大小和 */
    uint64_t output_total;       /* 输出总大小 (cmp + 保留jpg) */
    uint32_t total_images;       /* 总图片数 */
    uint32_t cmp_images;         /* 生成 .cmp 的图片数 (非base) */
    uint32_t fallback_images;    /* 保留原 jpg 的图片数 (base) */
    uint64_t nonbase_orig;       /* 非base(生成.cmp)图原始大小和 */
    uint64_t nonbase_output;     /* 非base(生成.cmp)图输出大小和 */

    /* 总耗时 */
    uint64_t total_elapsed_us;

    /* 各 pipe 耗时 */
    pxd_pipe_timing_t pipe_timing[PXDEDUP_PIPE_COUNT];

    /* 指纹索引统计 (序列化后由 main 填入) */
    uint32_t fp_entries[3];      /* Y/Cb/Cr 条目数 */
    uint64_t fp_bytes[3];        /* Y/Cb/Cr 索引文件字节数 */
    uint64_t fp_total_bytes;     /* 三路索引文件字节数合计 (stats_finish 汇总;
                                  * 索引是恢复端定位源块的唯一依据, 故整体
                                  * 压缩率的分子计入其大小) */

    /* 块级去重统计 (pipe_dedup 收集) */
    uint64_t block_total[3];     /* Y/Cb/Cr 分出的总块数 (含边缘块) */
    uint64_t block_dup[3];       /* 成功找到冗余的块数 (指纹已存在, 不保留;
                                  * 边缘块不查索引, 恒不计入) */

    /* 结果文件路径 */
    char     result_filepath[600];
} pxd_exp_stats_t;

extern pxd_exp_stats_t g_pxd_stats;

void     pxd_stats_init(const char *input_dir, const char *output_dir,
                        const char *program_path);
void     pxd_stats_finish(void);
uint64_t pxd_stats_pipe_start(int pipe_index);
void     pxd_stats_pipe_end(int pipe_index, uint64_t start_us);

#endif /* PXDEDUP_EXP_STATS_H */
