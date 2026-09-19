#ifndef EXP_STATS_H
#define EXP_STATS_H

#include <stddef.h>
#include <stdint.h>

/* ============================================================
 *  实验统计模块 - 在实验过程中收集统计指标,
 *  实验结束时统一输出到 exp_results/ 下的文件
 * ============================================================ */

/* 单个 pipe 阶段的计时统计 */
typedef struct {
    const char *name;       /* 阶段名称 */
    uint64_t    total_us;   /* 累计耗时 (微秒) */
    uint32_t    item_count; /* 处理的 item 数 */
} exp_pipe_timing_t;

#define EXP_PIPE_COUNT  8   /* read/dct_decode/pixel_decode/feature/select/search+diff/compress/write
                             * (search 与 diff 合并为单线程, search 行含 diff 耗时) */
#define EXP_SUBPIPE_COUNT 5 /* feature 图像级流水线子阶段 S1~S5 (线性变换选择已剥离为独立 select pipe) */

/* 实验统计主结构 */
typedef struct {
    /* (0) 基本信息 */
    char     start_time[32];            /* 实验开始时间 "YYYYMMDD_HHMMSS" */
    char     input_dir[512];            /* 输入路径 */
    char     output_dir[512];           /* 输出路径 */
    char     program_path[512];         /* 程序路径 */
    int      feature_method;            /* FEATURE_METHOD */
    int      num_features;              /* NUM_FEATURES */
    int      feature_dim;               /* FEATURE_DIM */
    int      diff_method;               /* DIFF_METHOD */
    double   selective_threshold;       /* SELECTIVE_THRESHOLD_FACTOR */
    double   selective_entropy_thresh;  /* SELECTIVE_ENTROPY_THRESHOLD */
    int      compress_method;           /* COMPRESS_METHOD */
    int      quant_div;                 /* QUANT_DIV (量化除数) */

    /* (1) 整体压缩率 */
    uint64_t orig_total;                /* 所有图原始大小之和 */
    uint64_t output_total;              /* 输出总大小 (base原图 + 非base .cmp) */

    /* (2) 非base压缩率 */
    uint64_t nonbase_orig;              /* 非base图原始大小之和 */
    uint64_t nonbase_output;            /* 非base图 .cmp 大小之和 */

    /* (3) 总图片数量 */
    uint32_t total_images;

    /* (4) 非base数量和 base 数量 */
    uint32_t nonbase_images;
    uint32_t base_images;
    uint32_t fallback_images;           /* 放弃压缩数 (cmp 不小于原图, 未写输出) */
    uint32_t swap_images;               /* 角色交换次数 (§7.9, search 口径:
                                         * cur 质量更优时与未引用原图 base
                                         * 交换, 原 base 重走差量) */

    /* (4b) 压缩状态二态统计 (write 权威口径, 链纯度):
     * 无差量的原图 = base_images (未压缩); 此处
     * lossless_images = 无损差量 (DCT_SUB 纯链) 数 */
    uint32_t lossless_images;
    uint32_t lossy_images;
    uint32_t abandon_blocked;     /* 反压缩被子代引用否决, 强制写 cmp 次数
                                   * (闭环: 有子代捕获过重建参考的 LOSSY 项
                                   * 不得放弃, 保证参考与解码端一致) */

    /* (4d) reload 重建统计 (闭环差量: reload 回来的 LOSSY base 以 cmp
     * 恢复路径取回解码端一致 Y, 替换 jpg 解码的原图) */
    uint32_t reload_base_count;   /* reload 完成入库的 base 数 */
    uint32_t reload_recon_count;  /* 其中执行 lossy 重建的次数 */
    uint64_t reload_recon_us;     /* 重建累计耗时 (微秒) */
    uint32_t reload_recon_fail;   /* 重建失败次数 (保留原图, 退化为开环参考) */

    /* (4c) g_item_table LRU 逐出统计 (search 阶段, §7.2):
     * 高水位触发; 摘除在锁内完成, 大块内存销毁移交后台回收线程锁外完成 */
    uint32_t evict_events;        /* 触发逐出的次数 (每次至少逐出 1 条) */
    uint64_t evict_items;         /* 累计逐出 item 数 */
    uint64_t evict_bytes;         /* 累计逐出字节数 (est_mem 口径) */
    uint64_t evict_hold_us;       /* 逐出临界区累计耗时 (微秒, 含摘除+交接) */
    uint64_t evict_pending_max;   /* 待后台回收字节数峰值 */
    uint64_t table_mem_peak;      /* g_item_table 表内占用峰值 (字节) */

    /* (5) 总耗时 */
    uint64_t total_elapsed_us;          /* 总耗时 (微秒) */

    /* (6) 总吞吐 */
    /* 计算方式: orig_total / (total_elapsed_us / 1e6) bytes/s */

    /* (7) 各pipe总耗时 */
    exp_pipe_timing_t pipe_timing[EXP_PIPE_COUNT];

    /* (7b) feature 子阶段耗时 (图像级流水线 S1~S5, 并行累计 CPU 时间) */
    exp_pipe_timing_t sub_pipe_timing[EXP_SUBPIPE_COUNT];

    /* (7c) 特征投票规模: 一次投票 = NUM_FEATURES 次桶查询 + 逐候选建
     * match_counter + 并列候选逐个查表比较, 代价正比于被扫到的桶条目总数。
     * 桶长由 FEATURE_BUCKET_MAX_LEN 在写入侧封顶, 故该组计数既反映索引
     * 规模, 也用于核对"投票代价与数据集规模解耦"这一性质。 */
    uint64_t vote_bucket_total;     /* 累计扫到的桶条目数 */
    uint64_t vote_bucket_max;       /* 单次投票扫到的桶条目数峰值 */
    uint64_t vote_cand_total;       /* 累计候选 (match_counter 条目) 数 */
    uint64_t vote_cand_max;         /* 单次投票候选数峰值 */
    uint32_t vote_count;            /* 投票次数 */

    /* 调试统计: 差量分布直方图 (DEBUG_DIFF_DISTRIBUTION) */
    uint64_t diff_hist[256];            /* 差量值直方图 */
    uint64_t diff_total_pixels;         /* 差量像素总数 */
    int      diff_file_count;           /* 已统计的非base图片数 */
    int      diff_dist_enabled;         /* 是否启用差量分布统计 */

    /* 调试统计: cmp 各部分占比 (DEBUG_SECTION_SIZE) */
    uint64_t sec_header;
    uint64_t sec_base_path;
    uint64_t sec_jpeg_head;
    uint64_t sec_y_diff;
    uint64_t sec_cb_diff;
    uint64_t sec_cr_diff;
    uint64_t sec_kept_bitmap;
    uint64_t sec_kept_jpeg;
    uint64_t sec_y_dct_res;
    uint64_t sec_cb_dct_res;
    uint64_t sec_cr_dct_res;
    uint64_t sec_commands;
    uint64_t sec_unique_jpeg;
    int      sec_file_count;
    int      sec_stats_enabled;         /* 是否启用 section 统计 */

    /* 内部: 结果文件句柄 (实验期间累积调试输出) */
    char     result_filepath[600];      /* 结果文件完整路径 */
} exp_stats_t;

/* 全局单例 (定义在 exp_stats.c 中) */
extern exp_stats_t g_exp_stats;

/**
 * exp_stats_init - 初始化实验统计模块
 * @input_dir:   输入目录
 * @output_dir:  输出目录
 * @program_path: 程序路径 (argv[0])
 * 在 pipeline 创建前调用, 记录开始时间, 创建结果文件
 */
void exp_stats_init(const char *input_dir, const char *output_dir,
                    const char *program_path);

/**
 * exp_stats_finish - 结束实验, 计算总耗时, 写入完整统计报告
 * 在 pipeline 结束后调用
 */
void exp_stats_finish(void);

/**
 * exp_stats_pipe_start - 记录 pipe 阶段开始时间
 * @pipe_index: pipe 索引 (0~6)
 * 返回: 开始时间戳 (微秒), 传给 exp_stats_pipe_end
 */
uint64_t exp_stats_pipe_start(int pipe_index);

/**
 * exp_stats_pipe_end - 记录 pipe 阶段结束, 累加耗时
 * @pipe_index: pipe 索引
 * @start_us:   exp_stats_pipe_start 返回的开始时间
 */
void exp_stats_pipe_end(int pipe_index, uint64_t start_us);

/**
 * exp_stats_pipe_record - 整体覆盖某个 pipe 阶段的耗时统计
 * 供并行流水线阶段 (如 feature 图像级流水线) 一次性记录墙钟耗时,
 * 避免 per-item 停留时间累加导致量纲虚高。
 * @pipe_index:  pipe 索引
 * @total_us:    阶段墙钟总耗时 (微秒)
 * @item_count:  处理的 item 数
 */
void exp_stats_pipe_record(int pipe_index, uint64_t total_us, uint32_t item_count);

/**
 * exp_stats_subpipe_record - 整体覆盖 feature 子阶段耗时统计
 * 供图像级流水线 join 完成后一次性写入 5 个子阶段累计 CPU 时间,
 * 由"各Pipe耗时"表格随 feature 行缩进输出。
 * @sub_sec:     各阶段累计 CPU 耗时 (秒), 长度 EXP_SUBPIPE_COUNT
 * @item_count:  处理的图片数
 */
void exp_stats_subpipe_record(const double sub_sec[EXP_SUBPIPE_COUNT], uint32_t item_count);

/**
 * exp_stats_diff_hist_add - 累加差量直方图 (替代原 debug_diff_histogram_add)
 * @data: 差量数据
 * @len:  数据长度
 */
void exp_stats_diff_hist_add(const uint8_t *data, size_t len);

/**
 * exp_stats_section_add - 累加 cmp 各部分大小 (替代原 #if DEBUG_SECTION_SIZE 块)
 *
 * 口径: 每段 = 该段实际写入字节数 (含段自身的长度字段; 数据体为空时段
 * 仍计入其长度字段)。@header 只含固定字段 (magic/version/method/cmid +
 * 两个长度字段 + 块尺寸 [+ 偏移/flags, 视压缩器格式]), 不含 base_path 与
 * jpeg_head 本体; 二者分别由 @base_path / @jpeg_head 统计。
 * @header, @base_path, ... : 各部分大小
 */
void exp_stats_section_add(uint64_t header, uint64_t base_path, uint64_t jpeg_head,
                           uint64_t y_diff, uint64_t cb_diff, uint64_t cr_diff,
                           uint64_t kept_bitmap, uint64_t kept_jpeg,
                           uint64_t y_dct_res, uint64_t cb_dct_res, uint64_t cr_dct_res,
                           uint64_t commands, uint64_t unique_jpeg);

/**
 * exp_stats_printf - 输出到实验结果文件 (替代调试 printf)
 * 格式同 printf, 输出追加到 exp_results/ 下的结果文件
 */
void exp_stats_printf(const char *fmt, ...);

#endif /* EXP_STATS_H */
