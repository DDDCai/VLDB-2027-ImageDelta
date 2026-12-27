/**
 * exp_stats.c - 实验统计模块实现
 *
 * 在实验过程中收集各项统计指标, 实验结束时统一写入
 * exp_results/ 下的结果文件。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <sys/stat.h>
#include <glib.h>
#include "image_dedup.h"
#include "common/exp_stats.h"
#include "omp_threads.h"   /* COMPASS_NTHREADS 兜底 (USE_OPENMP=0 时未传 -D) */

/* 全局单例 */
exp_stats_t g_exp_stats;

/* 结果文件句柄 */
static FILE *g_result_fp = NULL;

/* 实验开始时的单调时间 (微秒), 供 finish 计算总耗时 */
static uint64_t g_start_wall_us = 0;

/* ============================================================
 *  内部辅助
 * ============================================================ */

/* 获取当前单调时间 (微秒) */
static uint64_t now_us(void)
{
    return (uint64_t)g_get_monotonic_time();
}

/* 格式化时间 "YYYYMMDD_HHMMSS" */
static void format_time(char *buf, size_t len)
{
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(buf, len, "%Y%m%d_%H%M%S", tm_info);
}

/* 格式化时间 "YYYY-MM-DD HH:MM:SS" (可读) */
static void format_time_readable(char *buf, size_t len)
{
    time_t t = time(NULL);
    struct tm *tm_info = localtime(&t);
    strftime(buf, len, "%Y-%m-%d %H:%M:%S", tm_info);
}

/* 确保目录存在 */
static int ensure_dir(const char *path)
{
    return ensure_dir_exists(path);
}

/* 获取方法名称 (使用方法注册表) */
static const char *method_name(void)
{
    const method_desc_t *m = method_get_current();
    return m ? m->name : "Unknown";
}

/* 压缩策略短名 (用于结果文件名): auto/dct/pixel
 * g_compress_mode 由 main 解析 CLI -m 后设置, 先于 exp_stats_init */
static const char *compress_mode_tag(void)
{
    switch (g_compress_mode) {
        case COMPRESS_MODE_DCT:   return "dct";
        case COMPRESS_MODE_PIXEL: return "pixel";
        default:                  return "auto";
    }
}

/* ============================================================
 *  公开 API
 * ============================================================ */

void exp_stats_init(const char *input_dir, const char *output_dir,
                    const char *program_path)
{
    memset(&g_exp_stats, 0, sizeof(g_exp_stats));
    g_start_wall_us = now_us();   /* 记录开始时间, 供 finish 计算总耗时 */

    /* 基本信息 */
    format_time(g_exp_stats.start_time, sizeof(g_exp_stats.start_time));
    snprintf(g_exp_stats.input_dir, sizeof(g_exp_stats.input_dir), "%s", input_dir);
    snprintf(g_exp_stats.output_dir, sizeof(g_exp_stats.output_dir), "%s", output_dir);
    snprintf(g_exp_stats.program_path, sizeof(g_exp_stats.program_path), "%s", program_path);

    const method_desc_t *cur_method = method_get_current();
    g_exp_stats.feature_method = METHOD;
    g_exp_stats.num_features = NUM_FEATURES;
    g_exp_stats.feature_dim = FEATURE_DIM;
    g_exp_stats.diff_method = METHOD;
    g_exp_stats.selective_threshold = SELECTIVE_THRESHOLD_FACTOR;
    g_exp_stats.selective_entropy_thresh = SELECTIVE_ENTROPY_THRESHOLD;
    g_exp_stats.compress_method = cur_method ? cur_method->compress_method_id : 1;
    g_exp_stats.quant_div = QUANT_DIV;

    /* 初始化 pipe 计时 */
    static const char *pipe_names[EXP_PIPE_COUNT] = {
        "read", "dct_decode", "pixel_decode", "feature", "select",
        "search+diff", "compress", "write"
    };
    for (int i = 0; i < EXP_PIPE_COUNT; i++) {
        g_exp_stats.pipe_timing[i].name = pipe_names[i];
    }

    /* 初始化 feature 子阶段计时 */
    static const char *subpipe_names[EXP_SUBPIPE_COUNT] = {
        "S1 矩阵构建", "S2 bits组合", "S3 4角popcount", "S4 选起点+方向", "S5 拼装hash"
    };
    for (int i = 0; i < EXP_SUBPIPE_COUNT; i++) {
        g_exp_stats.sub_pipe_timing[i].name = subpipe_names[i];
    }

    /* 根据编译开关标记调试统计是否启用 */
    g_exp_stats.diff_dist_enabled = DEBUG_DIFF_DISTRIBUTION;
    g_exp_stats.sec_stats_enabled = DEBUG_SECTION_SIZE;

    /* 创建结果文件: <结果目录>/<时间>+<方法>+<压缩策略>.txt
     * 结果目录默认 <项目根>/exp_results, 可用环境变量 EXP_STATS_DIR 覆盖
     * (供实验脚本把压缩日志重定向到自定义目录, 如 compress_results/<数据集>) */
    char dir[600];
    const char *env_stats_dir = getenv("EXP_STATS_DIR");
    if (env_stats_dir && env_stats_dir[0]) {
        snprintf(dir, sizeof(dir), "%s", env_stats_dir);
    } else {
        snprintf(dir, sizeof(dir), "%s/exp_results", PROJECT_ROOT_DIR);
    }
    ensure_dir(dir);

    snprintf(g_exp_stats.result_filepath, sizeof(g_exp_stats.result_filepath),
             "%s/%s+%s+%s.txt",
             dir,
             g_exp_stats.start_time,
             method_name(),
             compress_mode_tag());

    g_result_fp = fopen(g_exp_stats.result_filepath, "w");
    if (g_result_fp) {
        char readable_time[64];
        format_time_readable(readable_time, sizeof(readable_time));
        fprintf(g_result_fp, "=== 实验开始: %s ===\n\n", readable_time);
    }
}

void exp_stats_finish(void)
{
    /* 计算总耗时 (init → finish 的单调时间差) */
    g_exp_stats.total_elapsed_us = now_us() - g_start_wall_us;

    if (!g_result_fp) return;

    FILE *fp = g_result_fp;
    char readable_time[64];

    /* (0) 基本信息 */
    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结果报告\n");
    fprintf(fp, "============================================================\n\n");

    fprintf(fp, "--- 基本信息 ---\n");
    fprintf(fp, "开始时间:           %s\n", g_exp_stats.start_time);
    format_time_readable(readable_time, sizeof(readable_time));
    fprintf(fp, "结束时间:           %s\n", readable_time);
    fprintf(fp, "输入路径:           %s\n", g_exp_stats.input_dir);
    fprintf(fp, "输出路径:           %s\n", g_exp_stats.output_dir);
    fprintf(fp, "程序路径:           %s\n", g_exp_stats.program_path);
    fprintf(fp, "总方法:             %s (%d)\n",
            method_name(), METHOD);
    fprintf(fp, "Feature数量/维度:   %d / %d\n",
            g_exp_stats.num_features, g_exp_stats.feature_dim);
    fprintf(fp, "SELECTIVE_THRESHOLD_FACTOR: %.4f\n", g_exp_stats.selective_threshold);
    fprintf(fp, "SELECTIVE_ENTROPY_THRESHOLD: %.4f\n", g_exp_stats.selective_entropy_thresh);
    fprintf(fp, "压缩器ID:           %d\n", g_exp_stats.compress_method);
    fprintf(fp, "QUANT_DIV:          %d\n", g_exp_stats.quant_div);
    fprintf(fp, "\n");

    /* (0b) 编译配置: 只补充"基本信息"未打印的 Makefile 参数, 已打印项不重复 */
    fprintf(fp, "--- 编译配置 (Makefile, 其余参数) ---\n");
    fprintf(fp, "%-29s %d\n", "FEATURE_WIN_SIZE:", FEATURE_WIN_SIZE);
    fprintf(fp, "%-29s %d\n", "SEARCH_MATCH_THRESHOLD:", SEARCH_MATCH_THRESHOLD);
    fprintf(fp, "%-29s %d\n", "CHAIN_MAX_DEPTH:", CHAIN_MAX_DEPTH);
    fprintf(fp, "%-29s %d\n", "KEPT_BITMAP_BLOCK_SIZE:", 8);
    fprintf(fp, "%-29s %d\n", "DELTA_QUANT_DIV:", DELTA_QUANT_DIV);
    fprintf(fp, "%-29s %d\n", "FEATURE_BUCKET_MAX_LEN:", FEATURE_BUCKET_MAX_LEN);
#ifdef _OPENMP
    fprintf(fp, "%-29s %d\n", "USE_OPENMP:", 1);
    fprintf(fp, "%-29s %d\n", "COMPASS_NTHREADS:", COMPASS_NTHREADS);
#else
    fprintf(fp, "%-29s %d\n", "USE_OPENMP:", 0);
    fprintf(fp, "%-29s %s\n", "COMPASS_NTHREADS:", "- (未启用OpenMP)");
#endif
    fprintf(fp, "%-29s %d\n", "SIMD_LEVEL:", SIMD_LEVEL);
    fprintf(fp, "%-29s %d\n", "COMPASS_HASH_MODE:", COMPASS_HASH_MODE);
    fprintf(fp, "%-29s %.2f GB\n", "ITEM_TABLE_MAX_MEMORY:",
            (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024.0 * 1024.0));
    fprintf(fp, "%-29s %d%%\n", "ITEM_TABLE_HIGH_WATERMARK:", ITEM_TABLE_HIGH_WATERMARK_PCT);
    fprintf(fp, "%-29s %d%%\n", "ITEM_TABLE_LOW_WATERMARK:", ITEM_TABLE_LOW_WATERMARK_PCT);
    fprintf(fp, "\n");

    /* (7d) 特征投票规模: 直接反映索引条目/桶长 (链深影响 search 代价的入口) */
    if (g_exp_stats.vote_count > 0) {
        fprintf(fp, "--- 特征投票规模 ---\n");
        fprintf(fp, "投票次数:           %u\n", g_exp_stats.vote_count);
        fprintf(fp, "平均扫桶条目:       %.1f\n",
                (double)g_exp_stats.vote_bucket_total / g_exp_stats.vote_count);
        fprintf(fp, "扫桶条目峰值:       %llu\n",
                (unsigned long long)g_exp_stats.vote_bucket_max);
        fprintf(fp, "平均候选数:         %.1f\n",
                (double)g_exp_stats.vote_cand_total / g_exp_stats.vote_count);
        fprintf(fp, "候选数峰值:         %llu\n",
                (unsigned long long)g_exp_stats.vote_cand_max);
        fprintf(fp, "\n");
    }

    /* (5) 总耗时 */
    double elapsed_sec = g_exp_stats.total_elapsed_us / 1e6;
    fprintf(fp, "--- 时间统计 ---\n");
    fprintf(fp, "总耗时:             %.3f 秒\n", elapsed_sec);
    fprintf(fp, "\n");

    /* (6) 总吞吐 */
    double throughput_bps = 0;
    if (elapsed_sec > 0)
        throughput_bps = (double)g_exp_stats.orig_total / elapsed_sec;
    fprintf(fp, "--- 吞吐统计 ---\n");
    fprintf(fp, "总吞吐:             %.2f MB/s (%.0f bytes/s)\n",
            throughput_bps / (1024.0 * 1024.0), throughput_bps);
    fprintf(fp, "\n");

    /* (7) 各pipe耗时 */
    fprintf(fp, "--- 各Pipe耗时 ---\n");
    fprintf(fp, "%-12s %10s %10s %10s\n", "Pipe", "耗时(秒)", "占比", "Item数");
    fprintf(fp, "%-12s %10s %10s %10s\n", "----", "--------", "----", "-------");
    for (int i = 0; i < EXP_PIPE_COUNT; i++) {
        /* feature 主行无独立计时 (内部 5 阶段并行流水线, 线程存活墙钟
         * ≈ 总时长无区分度), 实际开销见其 S1~S5 子阶段行, 跳过全零行 */
        if (strcmp(g_exp_stats.pipe_timing[i].name, "feature") == 0 &&
            g_exp_stats.pipe_timing[i].item_count == 0)
            continue;

        double sec = g_exp_stats.pipe_timing[i].total_us / 1e6;
        double pct = (g_exp_stats.total_elapsed_us > 0)
                     ? 100.0 * g_exp_stats.pipe_timing[i].total_us / g_exp_stats.total_elapsed_us
                     : 0;
        fprintf(fp, "%-12s %10.3f %9.1f%% %10u\n",
                g_exp_stats.pipe_timing[i].name, sec, pct,
                g_exp_stats.pipe_timing[i].item_count);
        /* feature 子阶段 (图像级流水线): 随父行缩进, 有数据才输出 */
        if (i == 2 && g_exp_stats.sub_pipe_timing[0].item_count > 0) {
            for (int s = 0; s < EXP_SUBPIPE_COUNT; s++) {
                double ssec = g_exp_stats.sub_pipe_timing[s].total_us / 1e6;
                double spct = (g_exp_stats.total_elapsed_us > 0)
                              ? 100.0 * g_exp_stats.sub_pipe_timing[s].total_us
                                / g_exp_stats.total_elapsed_us
                              : 0;
                fprintf(fp, "  %-10s %10.3f %9.1f%% %10u\n",
                        g_exp_stats.sub_pipe_timing[s].name, ssec, spct,
                        g_exp_stats.sub_pipe_timing[s].item_count);
            }
        }
    }
    fprintf(fp, "\n");

    /* (3)(4) 图片计数 */
    fprintf(fp, "--- 图片统计 ---\n");
    fprintf(fp, "总图片数:           %u\n", g_exp_stats.total_images);
    fprintf(fp, "Base图片数:         %u\n", g_exp_stats.base_images);
    fprintf(fp, "非Base图片数:       %u\n", g_exp_stats.nonbase_images);
    fprintf(fp, "未压缩图片数:       %u (原图保留, =Base图片数)\n",
            g_exp_stats.base_images);
    if (g_compress_base_jxl)
        fprintf(fp, "无损压缩图片数:     %u (DCT_SUB纯链+JPEG-XL, write口径)\n",
                g_exp_stats.lossless_images);
    else
        fprintf(fp, "无损压缩图片数:     %u (DCT_SUB纯链, write口径)\n",
                g_exp_stats.lossless_images);
    if (g_base_codec == BASE_CODEC_JPEGLS)
        fprintf(fp, "有损压缩图片数:     %u (SIGNED_QUANT/旋转翻转/JPEG-LS base, Near=%d)\n",
                g_exp_stats.lossy_images, DELTA_QUANT_DIV - 1);
    else
        fprintf(fp, "有损压缩图片数:     %u (SIGNED_QUANT/旋转翻转/有损base)\n",
                g_exp_stats.lossy_images);
    if (g_exp_stats.swap_images > 0) {
        fprintf(fp, "角色交换次数:       %u (cur质量更优时与未引用原图base交换, §7.9)\n",
                g_exp_stats.swap_images);
    }
    if (g_exp_stats.fallback_images > 0) {
        if (g_compress_base_jxl)
            fprintf(fp, "放弃压缩图片数:     %u (cmp不小于原图, 退化为JPEG-XL, 已计入非Base数)\n",
                    g_exp_stats.fallback_images);
        else
            fprintf(fp, "放弃压缩图片数:     %u (cmp不小于原图, 按原样保留, 已计入Base数)\n",
                    g_exp_stats.fallback_images);
    }
    if (g_exp_stats.abandon_blocked > 0) {
        fprintf(fp, "放弃被否决数:       %u (子代已引用重建参考, 强制写cmp)\n",
                g_exp_stats.abandon_blocked);
    }
    if (g_exp_stats.reload_base_count > 0) {
        fprintf(fp, "reload重建:         %u/%u 次 lossy (base数 %u, 累计 %.3f 秒, 失败 %u)\n",
                g_exp_stats.reload_recon_count, g_exp_stats.reload_base_count,
                g_exp_stats.reload_base_count,
                g_exp_stats.reload_recon_us / 1e6,
                g_exp_stats.reload_recon_fail);
    }
    fprintf(fp, "原始总大小:         %.2f MB\n",
            (double)g_exp_stats.orig_total / (1024.0 * 1024.0));
    fprintf(fp, "非Base原始大小:     %.2f MB\n",
            (double)g_exp_stats.nonbase_orig / (1024.0 * 1024.0));
    fprintf(fp, "\n");

    /* (4c) LRU 逐出 (g_item_table): 高水位触发, 锁内摘除 + 后台锁外销毁 */
    if (g_exp_stats.evict_events > 0) {
        fprintf(fp, "--- 缓存逐出 (g_item_table LRU) ---\n");
        fprintf(fp, "逐出触发次数:       %u\n", g_exp_stats.evict_events);
        fprintf(fp, "逐出条目数:         %llu\n",
                (unsigned long long)g_exp_stats.evict_items);
        fprintf(fp, "逐出总字节:         %.2f GB\n",
                (double)g_exp_stats.evict_bytes / (1024.0 * 1024.0 * 1024.0));
        fprintf(fp, "逐出临界区耗时:     %.3f 秒 (摘除+交接, 不含后台 free)\n",
                g_exp_stats.evict_hold_us / 1e6);
        fprintf(fp, "待回收字节峰值:     %.2f GB\n",
                (double)g_exp_stats.evict_pending_max / (1024.0 * 1024.0 * 1024.0));
        fprintf(fp, "表内占用峰值:       %.2f GB\n",
                (double)g_exp_stats.table_mem_peak / (1024.0 * 1024.0 * 1024.0));
        fprintf(fp, "\n");
    }

    /* (1)(2) 压缩率 */
    fprintf(fp, "--- 压缩率 ---\n");
    fprintf(fp, "输出总大小:         %.2f MB\n",
            (double)g_exp_stats.output_total / (1024.0 * 1024.0));
    if (g_exp_stats.orig_total > 0) {
        fprintf(fp, "整体压缩率:         %.2f%% (输出/原始, 含base图)\n",
                100.0 * (double)g_exp_stats.output_total / (double)g_exp_stats.orig_total);
    }
    if (g_exp_stats.nonbase_orig > 0) {
        fprintf(fp, "非Base压缩率:       %.2f%% (非base输出/非base原始)\n",
                100.0 * (double)g_exp_stats.nonbase_output / (double)g_exp_stats.nonbase_orig);
    }
    fprintf(fp, "\n");

    /* 同时输出到 stdout，方便脚本解析 */
    fprintf(stdout, "总图片数:   %u (base: %u, 非base: %u)\n",
            g_exp_stats.total_images, g_exp_stats.base_images, g_exp_stats.nonbase_images);
    if (g_compress_base_jxl)
        fprintf(stdout, "压缩状态:   未压缩 %u / 无损 %u (含JPEG-XL) / 有损 %u\n",
                g_exp_stats.base_images,
                g_exp_stats.lossless_images, g_exp_stats.lossy_images);
    else if (g_base_codec == BASE_CODEC_JPEGLS)
        fprintf(stdout, "压缩状态:   未压缩 %u / 无损 %u / 有损 %u (含JPEG-LS base)\n",
                g_exp_stats.base_images,
                g_exp_stats.lossless_images, g_exp_stats.lossy_images);
    else
        fprintf(stdout, "压缩状态:   未压缩 %u / 无损 %u / 有损 %u\n",
                g_exp_stats.base_images,
                g_exp_stats.lossless_images, g_exp_stats.lossy_images);
    if (g_exp_stats.swap_images > 0) {
        fprintf(stdout, "角色交换:   %u (高质量cur取代未引用的原图base)\n",
                g_exp_stats.swap_images);
    }
    if (g_exp_stats.fallback_images > 0) {
        if (g_compress_base_jxl)
            fprintf(stdout, "放弃压缩:   %u (退化JXL, 计入非base)\n",
                    g_exp_stats.fallback_images);
        else
            fprintf(stdout, "放弃压缩:   %u (计入base)\n", g_exp_stats.fallback_images);
    }
    if (g_exp_stats.abandon_blocked > 0) {
        fprintf(stdout, "放弃否决:   %u (子代引用重建, 强制写cmp)\n",
                g_exp_stats.abandon_blocked);
    }
    fprintf(stdout, "原始总大小: %.2f MB\n", (double)g_exp_stats.orig_total / (1024.0 * 1024.0));
    fprintf(stdout, "输出总大小: %.2f MB\n", (double)g_exp_stats.output_total / (1024.0 * 1024.0));
    if (g_exp_stats.orig_total > 0) {
        fprintf(stdout, "整体压缩率: %.2f%% (输出/原始, 均含base图)\n",
                100.0 * (double)g_exp_stats.output_total / (double)g_exp_stats.orig_total);
    }
    if (g_exp_stats.nonbase_orig > 0) {
        fprintf(stdout, "非base压缩率: %.2f%% (非base输出/非base原始, 均不含base图)\n",
                100.0 * (double)g_exp_stats.nonbase_output / (double)g_exp_stats.nonbase_orig);
    }
    fprintf(stdout, "\n");

    /* 差量分布直方图 (DEBUG_DIFF_DISTRIBUTION) */
    if (g_exp_stats.diff_dist_enabled && g_exp_stats.diff_total_pixels > 0) {
        fprintf(fp, "============================================================\n");
        fprintf(fp, "  差量分布直方图 (非base图: %d 张, 像素: %llu)\n",
                g_exp_stats.diff_file_count,
                (unsigned long long)g_exp_stats.diff_total_pixels);
        fprintf(fp, "============================================================\n");
        fprintf(fp, "%-8s %8s %14s %10s\n", "值", "数量", "占比", "累积");
        fprintf(fp, "%-8s %8s %14s %10s\n", "----", "------", "----", "----");
        uint64_t cumulative = 0;
        for (int i = 0; i < 256; i++) {
            if (g_exp_stats.diff_hist[i] == 0) continue;
            cumulative += g_exp_stats.diff_hist[i];
            fprintf(fp, "%-8d %8llu %13.4f%% %9.4f%%\n",
                    i,
                    (unsigned long long)g_exp_stats.diff_hist[i],
                    100.0 * (double)g_exp_stats.diff_hist[i] / (double)g_exp_stats.diff_total_pixels,
                    100.0 * (double)cumulative / (double)g_exp_stats.diff_total_pixels);
        }
        fprintf(fp, "\n");
    }

    /* cmp 各部分占比 (DEBUG_SECTION_SIZE) */
    if (g_exp_stats.sec_stats_enabled && g_exp_stats.sec_file_count > 0) {
        uint64_t sec_total =
            g_exp_stats.sec_header + g_exp_stats.sec_base_path + g_exp_stats.sec_jpeg_head +
            g_exp_stats.sec_y_diff + g_exp_stats.sec_cb_diff + g_exp_stats.sec_cr_diff +
            g_exp_stats.sec_kept_bitmap + g_exp_stats.sec_kept_jpeg +
            g_exp_stats.sec_y_dct_res + g_exp_stats.sec_cb_dct_res + g_exp_stats.sec_cr_dct_res +
            g_exp_stats.sec_commands + g_exp_stats.sec_unique_jpeg;

        fprintf(fp, "============================================================\n");
        fprintf(fp, "  cmp文件各部分空间占比统计 (compress 阶段口径)\n");
        fprintf(fp, "============================================================\n");
        double total_mb = (double)sec_total / (1024.0 * 1024.0);
        double landed_mb = (double)g_exp_stats.nonbase_output / (1024.0 * 1024.0);
        fprintf(fp, "  统计记录数: %d 张 (compress 阶段产出 cmp 的图片数, 含随后放弃压缩的 %u 张,\n",
                g_exp_stats.sec_file_count, g_exp_stats.fallback_images);
        fprintf(fp, "              不等于最终非base图片数 %u)\n", g_exp_stats.nonbase_images);
        fprintf(fp, "  分项合计:   %.2f MB (仅 compress 阶段各段字节之和; base_path 为改写前长度)\n",
                total_mb);
        fprintf(fp, "  实际落盘:   %.2f MB (write 口径: 非base图片 %u 张的 .cmp 字节)\n",
                landed_mb, g_exp_stats.nonbase_images);
        fprintf(fp, "  %-20s %14s %10s\n", "部分", "大小 (bytes)", "占比");
        fprintf(fp, "  %-20s %14s %10s\n", "--------------------", "--------------", "----------");

        #define PRINT_SEC(name, field) do { \
            if (g_exp_stats.field > 0 || 1) { \
                fprintf(fp, "  %-20s %14llu %9.2f%%\n", (name), \
                        (unsigned long long)g_exp_stats.field, \
                        sec_total > 0 ? 100.0 * (double)g_exp_stats.field / (double)sec_total : 0); \
            } \
        } while(0)

        PRINT_SEC("header (固定头)", sec_header);
        PRINT_SEC("base_path", sec_base_path);
        PRINT_SEC("jpeg_head", sec_jpeg_head);
        PRINT_SEC("Y 压缩差量", sec_y_diff);
        PRINT_SEC("Cb 压缩差量", sec_cb_diff);
        PRINT_SEC("Cr 压缩差量", sec_cr_diff);
        PRINT_SEC("kept_bitmap", sec_kept_bitmap);
        PRINT_SEC("kept_jpeg/KJLS", sec_kept_jpeg);
        PRINT_SEC("Y DCT残差", sec_y_dct_res);
        PRINT_SEC("Cb DCT残差", sec_cb_dct_res);
        PRINT_SEC("Cr DCT残差", sec_cr_dct_res);
        PRINT_SEC("commands", sec_commands);
        PRINT_SEC("unique_jpeg", sec_unique_jpeg);

        #undef PRINT_SEC
        fprintf(fp, "  注: 占比相对分项合计; 某段数据体为 0 时该行仅含其长度字段\n");
        fprintf(fp, "      (如 Cb/Cr 压缩差量、三路 DCT 残差); base_path 为 compress 阶段\n");
        fprintf(fp, "      记录的 base 原图路径, write 阶段可能改写为 base 的 .cmp 路径\n");
        fprintf(fp, "\n");
    }

    /* 结束标记 */
    fprintf(fp, "============================================================\n");
    fprintf(fp, "  实验结束: %s\n", readable_time);
    fprintf(fp, "============================================================\n");

    fclose(fp);
    g_result_fp = NULL;
}

uint64_t exp_stats_pipe_start(int pipe_index)
{
    (void)pipe_index;
    return now_us();
}

void exp_stats_pipe_end(int pipe_index, uint64_t start_us)
{
    if (pipe_index < 0 || pipe_index >= EXP_PIPE_COUNT) return;
    uint64_t elapsed = now_us() - start_us;
    g_exp_stats.pipe_timing[pipe_index].total_us += elapsed;
    g_exp_stats.pipe_timing[pipe_index].item_count++;
}

void exp_stats_pipe_record(int pipe_index, uint64_t total_us, uint32_t item_count)
{
    if (pipe_index < 0 || pipe_index >= EXP_PIPE_COUNT) return;
    g_exp_stats.pipe_timing[pipe_index].total_us   = total_us;
    g_exp_stats.pipe_timing[pipe_index].item_count = item_count;
}

void exp_stats_subpipe_record(const double sub_sec[EXP_SUBPIPE_COUNT], uint32_t item_count)
{
    for (int i = 0; i < EXP_SUBPIPE_COUNT; i++) {
        g_exp_stats.sub_pipe_timing[i].total_us   = (uint64_t)(sub_sec[i] * 1e6);
        g_exp_stats.sub_pipe_timing[i].item_count = item_count;
    }
}

void exp_stats_diff_hist_add(const uint8_t *data, size_t len)
{
    if (!g_exp_stats.diff_dist_enabled) return;
    for (size_t i = 0; i < len; i++) {
        g_exp_stats.diff_hist[data[i]]++;
    }
    g_exp_stats.diff_total_pixels += len;
}

void exp_stats_section_add(uint64_t header, uint64_t base_path, uint64_t jpeg_head,
                           uint64_t y_diff, uint64_t cb_diff, uint64_t cr_diff,
                           uint64_t kept_bitmap, uint64_t kept_jpeg,
                           uint64_t y_dct_res, uint64_t cb_dct_res, uint64_t cr_dct_res,
                           uint64_t commands, uint64_t unique_jpeg)
{
    if (!g_exp_stats.sec_stats_enabled) return;
    g_exp_stats.sec_header      += header;
    g_exp_stats.sec_base_path   += base_path;
    g_exp_stats.sec_jpeg_head   += jpeg_head;
    g_exp_stats.sec_y_diff      += y_diff;
    g_exp_stats.sec_cb_diff     += cb_diff;
    g_exp_stats.sec_cr_diff     += cr_diff;
    g_exp_stats.sec_kept_bitmap += kept_bitmap;
    g_exp_stats.sec_kept_jpeg   += kept_jpeg;
    g_exp_stats.sec_y_dct_res   += y_dct_res;
    g_exp_stats.sec_cb_dct_res  += cb_dct_res;
    g_exp_stats.sec_cr_dct_res  += cr_dct_res;
    g_exp_stats.sec_commands    += commands;
    g_exp_stats.sec_unique_jpeg += unique_jpeg;
    g_exp_stats.sec_file_count++;
}

void exp_stats_printf(const char *fmt, ...)
{
    if (!g_result_fp) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_result_fp, fmt, ap);
    va_end(ap);
    fflush(g_result_fp);
}
