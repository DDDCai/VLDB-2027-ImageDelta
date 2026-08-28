/**
 * pipe_write.c - 写入输出文件
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "image_dedup.h"

static const char *g_output_dir = NULL;

/* 释放 item->diff 的所有中间数据 (含 compressed)。
 * write 阶段结束后 diff 中间数据已完成使命, 不再需要。
 * item 之后可能作为 base 缓存在 g_item_table 中, 提前释放可显著
 * 降低缓存内存占用 (这些字段不计入 pipe_item_estimate_memory)。 */
static void diff_clear_all(pipe_item_t *item)
{
    g_free(item->diff.y_diff);        item->diff.y_diff = NULL;
    g_free(item->diff.cb_diff);       item->diff.cb_diff = NULL;
    g_free(item->diff.cr_diff);       item->diff.cr_diff = NULL;
    g_free(item->diff.kept_bitmap);   item->diff.kept_bitmap = NULL;
    g_free(item->diff.kept_jpeg);     item->diff.kept_jpeg = NULL;
    g_free(item->diff.y_dct_res);     item->diff.y_dct_res = NULL;
    g_free(item->diff.cb_dct_res);    item->diff.cb_dct_res = NULL;
    g_free(item->diff.cr_dct_res);    item->diff.cr_dct_res = NULL;
    g_free(item->diff.commands);      item->diff.commands = NULL;
    g_free(item->diff.unique_bitmap); item->diff.unique_bitmap = NULL;
    g_free(item->diff.unique_jpeg);   item->diff.unique_jpeg = NULL;
    g_free(item->diff.compressed);    item->diff.compressed = NULL;
    item->diff.y_diff_len = 0;
    item->diff.cb_diff_len = 0;
    item->diff.cr_diff_len = 0;
    item->diff.kept_bitmap_len = 0;
    item->diff.kept_jpeg_len = 0;
    item->diff.y_dct_res_len = 0;
    item->diff.cb_dct_res_len = 0;
    item->diff.cr_dct_res_len = 0;
    item->diff.commands_len = 0;
    item->diff.unique_bitmap_len = 0;
    item->diff.unique_jpeg_len = 0;
    item->diff.compressed_len = 0;
}

int pipe_write_init(void) { return 0; }
void pipe_write_cleanup(void) { g_output_dir = NULL; }

int pipe_write_process(pipe_item_t *item, const char *output_dir)
{
    if (!item) return -1;

    /* base 图片 (无差量): 不写输出文件, 但仍计入统计数据 */
    if (!item->diff.compressed || item->diff.compressed_len == 0) {
        g_exp_stats.orig_total   += item->orig_jpg_size;
        g_exp_stats.output_total += item->orig_jpg_size;  /* base 保持原样 */
        g_exp_stats.base_images++;
        g_exp_stats.total_images++;
        DPRINTF("[pipe_write] base 图片, 跳过: %s\n",
                get_filename_from_path(item->filepath));
        diff_clear_all(item);
        return 0;
    }

    /* 反压缩检查: 生成 cmp 后、写入前比较 cmp 与原图大小,
     * 若 cmp 不小于原图则放弃压缩, 不写输出文件 (视为原样保留)。
     * item 在 search 阶段已加入 g_item_table, 放弃压缩不影响其作为 base 候选。 */
    if (item->diff.compressed_len >= item->orig_jpg_size) {
        DPRINTF("[pipe_write] cmp (%zu bytes) >= 原图 (%zu bytes), 放弃压缩: %s\n",
                item->diff.compressed_len, item->orig_jpg_size,
                get_filename_from_path(item->filepath));
        /* 统计上视同 base: 保持原样、不产生 cmp 输出, 计入 base 图片数,
         * 不计入非base压缩率 (避免同一张图既算 base 又算非base) */
        g_exp_stats.orig_total   += item->orig_jpg_size;
        g_exp_stats.output_total += item->orig_jpg_size;
        g_exp_stats.base_images++;
        g_exp_stats.fallback_images++;
        g_exp_stats.total_images++;
        diff_clear_all(item);
        return 0;
    }

    const char *odir = output_dir ? output_dir : g_output_dir;
    if (!odir) {
        odir = item->output_dir;
    }
    if (!odir) {
        fprintf(stderr, "[pipe_write] 无输出目录\n");
        return -1;
    }

    char out_path[MAX_PATH_LEN];
    int n = snprintf(out_path, sizeof(out_path), "%s/%s", odir, item->output_path);
    if (n < 0 || (size_t)n >= sizeof(out_path)) {
        fprintf(stderr, "[pipe_write] 输出路径过长: %s/%s\n", odir, item->output_path);
        return -1;
    }

    /* 创建输出文件的父目录 (output_path 可能含子目录结构, 需逐级创建) */
    {
        char dir[MAX_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "[pipe_write] 无法创建文件: %s\n", out_path);
        return -1;
    }

    size_t written = fwrite(item->diff.compressed, 1, item->diff.compressed_len, fp);
    fclose(fp);

    if (written != item->diff.compressed_len) {
        fprintf(stderr, "[pipe_write] 写入不完整: %s (%zu/%zu)\n",
                out_path, written, item->diff.compressed_len);
        return -1;
    }

    g_exp_stats.orig_total += item->orig_jpg_size;
    g_exp_stats.output_total += item->diff.compressed_len;
    g_exp_stats.nonbase_orig += item->orig_jpg_size;
    g_exp_stats.nonbase_output += item->diff.compressed_len;
    g_exp_stats.nonbase_images++;
    g_exp_stats.total_images++;

    DPRINTF("[pipe_write] 已写入: %s (%zu bytes)\n", out_path, written);

    /* 释放所有 diff 中间数据 (含 compressed) */
    diff_clear_all(item);

    return 0;
}
