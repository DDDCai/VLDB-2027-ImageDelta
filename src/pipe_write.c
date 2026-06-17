/**
 * pipe_write.c - 写入输出文件
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "image_dedup.h"

static const char *g_output_dir = NULL;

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
        DPRINTF("[pipe_write] base 图片, 跳过: %s\n",
                get_filename_from_path(item->filepath));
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

    ensure_dir_exists(odir);

    char out_path[MAX_PATH_LEN];
    snprintf(out_path, sizeof(out_path), "%s/%s", odir, item->output_path);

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
    g_exp_stats.nonbase_images_size += item->orig_jpg_size;

    DPRINTF("[pipe_write] 已写入: %s (%zu bytes)\n", out_path, written);

    /* 释放压缩数据 */
    g_free(item->diff.compressed);
    item->diff.compressed = NULL;
    item->diff.compressed_len = 0;

    return 0;
}
