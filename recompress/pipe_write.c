/**
 * pipe_write.c - Stage 3: 写入输出文件 (.jpg 或 .jxl)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recompress.h"
#include "exp_stats.h"

static const char *g_output_dir = NULL;

int pipe_write_init(const char *output_dir)
{
    g_output_dir = output_dir;
    DPRINTF("[pipe_write] 初始化完成, 输出目录: %s\n", output_dir);
    return 0;
}

int pipe_write_process(pipe_item_t *item)
{
    if (!item) return -1;

    const char *odir = g_output_dir;
    if (!odir) {
        fprintf(stderr, "[pipe_write] 无输出目录\n");
        return -1;
    }

    ensure_dir_exists(odir);

    /* 上游 (recompress) 失败时 output_path 未设置, 在拼接 out_path 前
     * 先补全扩展名 (回退保留原始文件: PNG 模式保留 .png, 否则 .jpg) */
    if ((!item->cmp_data || item->cmp_len == 0) && item->output_path[0] == '\0') {
        set_output_path_ext(item, recompress_png_mode() ? ".png" : ".jpg");
        DPRINTF("[pipe_write] 上游失败, 回退保留原%s: %s\n",
                recompress_png_mode() ? "PNG" : "JPEG", item->filepath);
    }

    char out_path[MAX_PATH_LEN];
    snprintf(out_path, sizeof(out_path), "%s/%s", odir, item->output_path);

    /* 创建输出文件的父目录 (output_path 可能含子目录结构) */
    {
        char dir[MAX_PATH_LEN];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    if (!item->cmp_data || item->cmp_len == 0) {
        /* 压缩放弃, 直接复制原始 JPEG */
        FILE *src = fopen(item->filepath, "rb");
        if (!src) {
            fprintf(stderr, "[pipe_write] 无法打开源文件: %s\n", item->filepath);
            return -1;
        }
        FILE *dst = fopen(out_path, "wb");
        if (!dst) {
            fclose(src);
            fprintf(stderr, "[pipe_write] 无法创建文件: %s\n", out_path);
            return -1;
        }
        uint8_t buf[65536];
        size_t remain = item->orig_size, n;
        while (remain > 0 && (n = fread(buf, 1,
               sizeof(buf) < remain ? sizeof(buf) : remain, src)) > 0) {
            fwrite(buf, 1, n, dst);
            remain -= n;
        }
        fclose(src);
        fclose(dst);

        g_rc_stats.total_images++;
        g_rc_stats.fallback_images++;
        g_rc_stats.orig_total += item->orig_size;
        g_rc_stats.output_total += item->orig_size;

        DPRINTF("[pipe_write] 回退保留原 JPEG: %s\n", out_path);
        return 0;
    }

    FILE *fp = fopen(out_path, "wb");
    if (!fp) {
        fprintf(stderr, "[pipe_write] 无法创建文件: %s\n", out_path);
        return -1;
    }

    size_t written = fwrite(item->cmp_data, 1, item->cmp_len, fp);
    fclose(fp);

    if (written != item->cmp_len) {
        fprintf(stderr, "[pipe_write] 写入不完整: %s (%zu/%zu)\n",
                out_path, written, item->cmp_len);
        return -1;
    }

    g_rc_stats.total_images++;
    g_rc_stats.compressed_images++;
    g_rc_stats.orig_total += item->orig_size;
    g_rc_stats.output_total += item->cmp_len;

    double ratio = 100.0 * (double)item->cmp_len / (double)item->orig_size;
    DPRINTF("[pipe_write] 已写入: %s (%zu bytes, %.1f%% of original)\n",
            out_path, written, ratio);

    return 0;
}

void pipe_write_cleanup(void)
{
    g_output_dir = NULL;
    DPRINTF("[pipe_write] 资源已释放\n");
}
