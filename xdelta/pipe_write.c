/**
 * pipe_write.c - Stage 6: 写输出
 *
 *   is_delta = 1 → 写 <rel>.cmp (头 + VCDIFF 差量)
 *   is_delta = 0 → 回退: 保留原图 (优先硬链接, 失败则字节复制) 写 <rel>.jpg
 *
 * 回退保留的 .jpg 是恢复端的 base 来源之一 (另一个来源是 base 自身的
 * .cmp, 即差量链), 与 pxdedup 的 kept jpg / fp_index 同等的必要性。
 *
 * 统计在本阶段统一计数 (权威口径): search 的匹配数在此按最终形态区分
 * "写成差量" / "匹配但放弃" / "未匹配"。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include "xdelta.h"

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

    /* 输出路径: 差量 → .cmp; 回退 → .jpg (保留目录结构) */
    path_replace_ext(item->rel_path[0] ? item->rel_path : item->filepath,
                     item->is_delta ? ".cmp" : ".jpg",
                     item->output_path, sizeof(item->output_path));

    char out_path[MAX_PATH_LEN * 2];
    int n = snprintf(out_path, sizeof(out_path), "%s/%s", odir, item->output_path);
    if (n < 0 || (size_t)n >= sizeof(out_path)) {
        fprintf(stderr, "[pipe_write] 输出路径过长: %s/%s\n", odir, item->output_path);
        return -1;
    }

    /* 创建输出文件的父目录 (output_path 可能含子目录结构) */
    {
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    /* ---- 统计 (写前统一计数) ---- */
    const int matched = (item->base_id != UINT32_MAX);
    g_xd_stats.total_images++;
    g_xd_stats.orig_total += item->orig_size;
    if (matched) {
        g_xd_stats.matched_images++;
        if (!item->is_delta)
            g_xd_stats.abandoned_images++;
    }
    /* 层数直方图用"最终形态"的层数: 回退保留原图 = 第 1 层 */
    {
        int depth = item->is_delta ? item->depth : 1;
        if (depth < 1) depth = 1;
        if (depth > XDELTA_STATS_MAX_DEPTH) depth = XDELTA_STATS_MAX_DEPTH;
        g_xd_stats.depth_hist[depth]++;
    }

    /* ---- 回退: 保留原图 ---- */
    if (!item->is_delta || !item->cmp_data || item->cmp_len == 0) {
        /* 优先硬链接 (输入与输出通常同文件系统): 原图字节无需搬运, 省掉
         * 整文件复制; 输出侧仍是一份完整可读的 JPEG, 删除输出目录只减少
         * 链接数, 不影响输入数据集。跨设备 (EXDEV)/不支持时回退字节复制。
         * 注意: 硬链接与原图共享 inode, 不要对输出目录内的 .jpg 做原地修改。 */
        int linked = 0;
        if (link(item->filepath, out_path) == 0) {
            linked = 1;
        } else if (errno == EEXIST) {
            /* 目标已存在 (输出目录未清理): 覆盖, 与复制分支语义一致 */
            if (unlink(out_path) == 0 && link(item->filepath, out_path) == 0)
                linked = 1;
        }

        if (linked) {
            DPRINTF("[pipe_write] 保留原 JPEG (硬链接): %s\n", out_path);
        } else {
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
            size_t remain = item->orig_size, got;
            while (remain > 0 &&
                   (got = fread(buf, 1, sizeof(buf) < remain ? sizeof(buf) : remain, src)) > 0) {
                fwrite(buf, 1, got, dst);
                remain -= got;
            }
            fclose(src);
            fclose(dst);
            DPRINTF("[pipe_write] 保留原 JPEG (复制): %s\n", out_path);
        }

        g_xd_stats.fallback_images++;
        g_xd_stats.output_total += item->orig_size;   /* 保留原图, 大小不变 */
        return 0;
    }

    /* ---- 写差量 .cmp ---- */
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

    g_xd_stats.delta_images++;
    g_xd_stats.output_total += item->cmp_len;
    g_xd_stats.nonbase_orig += item->orig_size;
    g_xd_stats.nonbase_output += item->cmp_len;
    g_xd_stats.delta_payload_total +=
        item->cmp_len - xdlt_hdr_size(item->base_rel_path);

    DPRINTF("[pipe_write] 已写入: %s (%zu bytes)\n", out_path, written);
    return 0;
}

void pipe_write_cleanup(void)
{
    g_output_dir = NULL;
    DPRINTF("[pipe_write] 资源已释放\n");
}
