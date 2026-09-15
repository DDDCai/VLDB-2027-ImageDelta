/**
 * pipe_write.c - Stage 6: 写入 .cmp 文件
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include "pxdedup.h"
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

    /* cmp 被放弃或上游 (decode/fp/dedup) 失败时, 需在拼接 out_path 前
     * 先补全 output_path (上游失败时该字段未被设置) */
    if ((!item->cmp_data || item->cmp_len == 0) && item->output_path[0] == '\0') {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path
                                                       : item->filepath;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(item->output_path, base, blen);
        memcpy(item->output_path + blen, ".jpg", 5);  /* 含 '\0' */
        DPRINTF("[pipe_write] 上游失败, 回退保留原 JPEG: %s\n", item->filepath);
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
        /* 回退: 保留原始 JPEG。
         *
         * 优先硬链接 (输入与输出通常在同一文件系统): 原图字节无需搬运,
         * 省掉整文件复制 (本数据集约 9.3 万张、~21GB 读 + ~21GB 写), 且
         * 输出侧仍是一份完整可读的 JPEG, 恢复端按同路径 .jpg 读取即可;
         * 删除输出目录只减少链接数, 不影响输入数据集。
         * 跨设备 (EXDEV)、权限受限或不支持硬链接时回退为字节复制。
         * 注意: 硬链接与原图共享 inode, 因此压缩输出目录内的 .jpg
         * 与输入数据集是同一份数据, 不要对其做原地修改。 */
        int linked = 0;
        if (link(item->filepath, out_path) == 0) {
            linked = 1;
        } else if (errno == EEXIST) {
            /* 目标已存在 (输出目录未清理): 覆盖, 与复制分支的语义一致 */
            if (unlink(out_path) == 0 && link(item->filepath, out_path) == 0)
                linked = 1;
        }

        if (linked) {
            DPRINTF("[pipe_write] 保留原 JPEG (硬链接): %s\n", out_path);
        } else {
            /* 字节复制 (跨设备/不支持硬链接时的回退) */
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
            while (remain > 0 && (n = fread(buf, 1, sizeof(buf) < remain ? sizeof(buf) : remain, src)) > 0) {
                fwrite(buf, 1, n, dst);
                remain -= n;
            }
            fclose(src);
            fclose(dst);

            DPRINTF("[pipe_write] 保留原 JPEG (复制): %s\n", out_path);
        }

        g_pxd_stats.total_images++;
        g_pxd_stats.fallback_images++;
        g_pxd_stats.orig_total += item->orig_size;
        g_pxd_stats.output_total += item->orig_size;  /* 保留原图, 大小不变 */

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

    g_pxd_stats.total_images++;
    g_pxd_stats.cmp_images++;
    g_pxd_stats.orig_total += item->orig_size;
    g_pxd_stats.output_total += item->cmp_len;
    g_pxd_stats.nonbase_orig += item->orig_size;
    g_pxd_stats.nonbase_output += item->cmp_len;

    DPRINTF("[pipe_write] 已写入: %s (%zu bytes)\n", out_path, written);

    return 0;
}

void pipe_write_cleanup(void)
{
    g_output_dir = NULL;
    DPRINTF("[pipe_write] 资源已释放\n");
}
