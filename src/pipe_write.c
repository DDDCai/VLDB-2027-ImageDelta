/**
 * pipe_write.c - 写入输出文件
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "image_dedup.h"

static const char *g_output_dir = NULL;

/* ============================================================
 *  base 图片路径记录 (仅 compass 方法)
 *
 *  compass 实验需要 base 图清单 (最终保留原图、未压缩的图)。write 阶段
 *  是 base 判定的权威位置 (无差量 / 反压缩放弃均在此计入 base_images),
 *  故在此累计 base 图片绝对路径, 流水线结束时写入
 *  <输出目录>/base_images.txt (与 compress.log 同级, 每行一个绝对路径)。
 * ============================================================ */
static GPtrArray *g_base_paths    = NULL;   /* char* 元素, g_free 释放 */
static gboolean   g_base_paths_on = FALSE;  /* 仅 compass 方法启用 */

/* 记录一条 base 图片绝对路径 (write 阶段单线程调用, 无需加锁)。
 * item->filepath 通常已是绝对路径 (pipeline 输入目录为绝对路径),
 * 仍统一经 g_canonicalize_filename 归一化, 保证落盘恒为绝对路径 */
static void record_base_path(const pipe_item_t *item)
{
    if (!g_base_paths_on || !g_base_paths) return;
    char *abs = g_canonicalize_filename(item->filepath, NULL);
    if (!abs) return;
    g_ptr_array_add(g_base_paths, abs);
}

/* 流水线结束: base 图片绝对路径清单写入 <输出目录>/base_images.txt */
static void flush_base_paths(void)
{
    const char *odir = g_pipeline_output_dir;
    if (!g_base_paths || !odir) return;

    char path[MAX_PATH_LEN * 2];
    int n = snprintf(path, sizeof(path), "%s/base_images.txt", odir);
    if (n < 0 || (size_t)n >= sizeof(path)) {
        fprintf(stderr, "[pipe_write] base 路径记录文件名过长: %s\n", odir);
        return;
    }

    ensure_dir_exists(odir);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "[pipe_write] 无法写入 base 路径记录: %s\n", path);
        return;
    }
    for (guint i = 0; i < g_base_paths->len; i++)
        fprintf(fp, "%s\n", (const char *)g_ptr_array_index(g_base_paths, i));
    fclose(fp);

    DPRINTF("[pipe_write] base 图片路径记录: %s (%u 条)\n",
            path, g_base_paths->len);
}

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

int pipe_write_init(void)
{
    /* base 图片路径记录: 仅 compass 方法启用 (实验分析用) */
    const method_desc_t *m = method_get_current();
    if (m && m->method_id == METHOD_COMPASS) {
        g_base_paths = g_ptr_array_new_with_free_func(g_free);
        g_base_paths_on = TRUE;
    }
    return 0;
}

void pipe_write_cleanup(void)
{
    if (g_base_paths) {
        flush_base_paths();
        g_ptr_array_free(g_base_paths, TRUE);
        g_base_paths = NULL;
    }
    g_base_paths_on = FALSE;
    g_output_dir = NULL;
}

/* cmp 头布局: magic(4) + version(2) + method_id(2) + compress_method_id(2)
 * + base_path_len(4, 偏移10, LE) + base_path(偏移14, 变长) + ... */
#define CMP_HDR_BASE_PATH_LEN_OFF 10
#define CMP_HDR_BASE_PATH_OFF     14

static inline void put_u32_le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

/**
 * locate_base_cmp - 计算 base 的 cmp 落盘路径并检查其存在性
 *
 * write 阶段单线程 FIFO 保证 base 先于其引用者被本阶段处理, 因此 stat
 * base 的 cmp 落盘路径即可确定 base 的最终形态, 无需回退表。
 * 返回 TRUE = base 的 cmp 已存在 (base 已压缩); FALSE = base 保留 jpg
 * (base图/反压缩放弃/write IO失败) 或路径信息缺失。
 * 供 base_path 形态改写与差量链层数修正 (§7.7) 共用。
 */
static gboolean locate_base_cmp(pipe_item_t *item, const char *odir,
                                char *base_cmp, size_t cap)
{
    if (item->match_filepath[0] == '\0') return FALSE;
    if (!odir || !g_pipeline_input_dir) return FALSE;

    /* base 的 rel_path: match_filepath 剥离 input_dir 前缀 */
    const char *rel = item->match_filepath;
    size_t ilen = strlen(g_pipeline_input_dir);
    if (strncmp(rel, g_pipeline_input_dir, ilen) == 0) {
        rel += ilen;
        while (*rel == '/') rel++;
    }

    /* base 的 cmp 落盘路径: rel 的 .jpg/.jpeg → .cmp, 前缀输出目录 */
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    if (dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0))
        rlen = (size_t)(dot - rel);
    int n = snprintf(base_cmp, cap, "%s/%.*s.cmp", odir, (int)rlen, rel);
    if (n < 0 || (size_t)n >= cap) return FALSE;

    struct stat st;
    return stat(base_cmp, &st) == 0;
}

/**
 * rewrite_base_path_to_cmp - 形态记录: base 已写成 cmp 时改写 cur 的 base_path
 *
 * base 的 cmp 存在 → base 已压缩, 其 jpg 将来可能被删除 → cur 的
 * base_path 改写为 base 的 cmp 路径 (恢复端据此先恢复 base 再恢复 cur);
 * 不存在 → base 保留 jpg → 保持 compress 阶段写入的原始 jpg 路径
 * (match_filepath) 不动。
 *
 * base_path 是变长字段, 改写需重组 buffer (base_path 之后各段整体搬移),
 * base_path_len 同步更新。改写失败 (内存不足) 不致命: base_path 仍指 jpg,
 * 实验场景下 jpg 存在, 恢复不受影响。
 */
static void rewrite_base_path_to_cmp(pipe_item_t *item, const char *odir)
{
    if (!item->diff.compressed || item->diff.compressed_len == 0) return;

    uint8_t *buf = item->diff.compressed;
    size_t total = item->diff.compressed_len;
    if (total < CMP_HDR_BASE_PATH_OFF ||
        memcmp(buf, CMP_MAGIC, CMP_MAGIC_LEN) != 0)
        return;

    char base_cmp[MAX_PATH_LEN * 2];
    if (!locate_base_cmp(item, odir, base_cmp, sizeof(base_cmp)))
        return;   /* base 未写成 cmp (保留 jpg), base_path 不动 */

    uint32_t old_len;
    memcpy(&old_len, buf + CMP_HDR_BASE_PATH_LEN_OFF, 4);   /* LE 读 */
    if ((size_t)CMP_HDR_BASE_PATH_OFF + old_len > total) return;  /* 防御 */

    uint32_t new_len = (uint32_t)strlen(base_cmp);
    size_t tail = total - CMP_HDR_BASE_PATH_OFF - old_len;
    size_t new_total = CMP_HDR_BASE_PATH_OFF + (size_t)new_len + tail;

    uint8_t *nb = g_malloc(new_total);
    if (!nb) return;
    memcpy(nb, buf, CMP_HDR_BASE_PATH_LEN_OFF);
    put_u32_le(nb + CMP_HDR_BASE_PATH_LEN_OFF, new_len);
    memcpy(nb + CMP_HDR_BASE_PATH_OFF, base_cmp, new_len);
    memcpy(nb + CMP_HDR_BASE_PATH_OFF + new_len,
           buf + CMP_HDR_BASE_PATH_OFF + old_len, tail);
    g_free(buf);
    item->diff.compressed = nb;
    item->diff.compressed_len = new_total;

    DPRINTF("[pipe_write] base 已压缩为 cmp, base_path 改写: %s\n", base_cmp);
}

int pipe_write_process(pipe_item_t *item, const char *output_dir)
{
    if (!item) return -1;

    /* base 图片 (无差量): 不写输出文件, 但仍计入统计数据 */
    if (!item->diff.compressed || item->diff.compressed_len == 0) {
        item->state = ITEM_LOSSLESS;       /* write 权威化: 原图保留 = 无损链 */
        /* 差量链层数权威化 (§7.7): 未压缩 = 第 1 层; 原第 M 层者补入索引 */
        search_write_fallback_publish(item);
        /* 角色交换重注入项 (§7.9) 再走无差量 (diff skip/放弃) → 最终
         * 形态仍是原图, 首次 write 已按 base 计过, 跳过统计防双计 */
        if (!item->swapped_recompress) {
            g_exp_stats.orig_total   += item->orig_jpg_size;
            g_exp_stats.output_total += item->orig_jpg_size;  /* base 保持原样 */
            g_exp_stats.base_images++;
            g_exp_stats.total_images++;
            record_base_path(item);       /* base 绝对路径清单 (仅 compass) */
        }
        DPRINTF("[pipe_write] base 图片, 跳过: %s\n",
                get_filename_from_path(item->filepath));
        diff_clear_all(item);
        return 0;
    }

    /* 反压缩检查: 生成 cmp 后、写入前比较 cmp 与原图大小,
     * 若 cmp 不小于原图则放弃压缩, 不写输出文件 (视为原样保留)。
     * 放弃仲裁为锁内判定 (search_write_try_abandon): 闭环差量下有子代
     * 捕获过解码端重建参考的 LOSSY 项不得放弃 (否则子代参考与解码端
     * 脱节) → 否决时强制写 cmp, 继续走下方写路径。
     * 层数 < M 的图 search 阶段已入索引/表, 放弃压缩不影响其作为
     * base 候选 (层数权威化为 1); 第 M 层图在此回退补入库 (§7.7)。 */
    if (item->diff.compressed_len >= item->orig_jpg_size &&
        search_write_try_abandon(item)) {
        DPRINTF("[pipe_write] cmp (%zu bytes) >= 原图 (%zu bytes), 放弃压缩: %s\n",
                item->diff.compressed_len, item->orig_jpg_size,
                get_filename_from_path(item->filepath));
        /* 统计上视同 base: 保持原样、不产生 cmp 输出, 计入 base 图片数,
         * 不计入非base压缩率 (避免同一张图既算 base 又算非base) */
        /* 差量链层数权威化 (§7.7): 放弃压缩 = 未压缩 = 第 1 层;
         * 原第 M 层者 (search 未入索引) 在此以第 1 层身份补入索引/表 */
        search_write_fallback_publish(item);
        /* 释放解码端重建, 保留原图 (放弃 ⟹ 解码端 = jpg 解码 = 原图) */
        free(item->recon_y);
        item->recon_y = NULL;
        /* 角色交换重注入项 (§7.9) 反压缩放弃 → 最终形态仍是原图,
         * 首次 write 已按 base 计过, 跳过统计防双计 */
        if (!item->swapped_recompress) {
            g_exp_stats.orig_total   += item->orig_jpg_size;
            g_exp_stats.output_total += item->orig_jpg_size;
            g_exp_stats.base_images++;
            g_exp_stats.fallback_images++;
            g_exp_stats.total_images++;
            record_base_path(item);       /* base 绝对路径清单 (仅 compass) */
        }
        diff_clear_all(item);
        return 0;
    }
    /* 放弃被否决 (子代引用重建参考): state 保持 LOSSY, 强制写 cmp */

    const char *odir = output_dir ? output_dir : g_output_dir;
    if (!odir) {
        odir = item->output_dir;
    }
    if (!odir) {
        fprintf(stderr, "[pipe_write] 无输出目录\n");
        return -1;
    }

    /* 形态记录: base 已写成 cmp 时把 cur 的 base_path 改写为 base 的 cmp 路径 */
    rewrite_base_path_to_cmp(item, odir);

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

    /* 差量链层数修正 (§7.7): base 未写成 cmp (回退保留原图 = 第 1 层)
     * → 自身真实层数必为 2; 记录层数不为 2 说明 base 是回退图,
     * 权威化修正 (只改小, 孙代层数不回溯——已知缺陷, 见文档 §7.7)。
     * base 已压缩 (cmp 存在) 时层数不变, 无需修正。 */
    {
        char base_cmp[MAX_PATH_LEN * 2];
        if (!locate_base_cmp(item, odir, base_cmp, sizeof(base_cmp)))
            search_write_fix_depth(item, 2);
    }

    /* 角色交换重注入项 (§7.9) 成功落盘: 统计净额修正——撤销首次
     * write 的 base 口径 (output 计过原图大小、base_images++), 按
     * 最终 cmp 形态重计; orig/total 已各计一次, 不再累加 */
    if (item->swapped_recompress) {
        g_exp_stats.output_total += item->diff.compressed_len - item->orig_jpg_size;
        g_exp_stats.base_images--;
    } else {
        g_exp_stats.orig_total += item->orig_jpg_size;
        g_exp_stats.output_total += item->diff.compressed_len;
        g_exp_stats.total_images++;
    }
    g_exp_stats.nonbase_orig += item->orig_jpg_size;
    g_exp_stats.nonbase_output += item->diff.compressed_len;
    g_exp_stats.nonbase_images++;

    /* 压缩状态统计 (write 权威口径): 无差量的原图已计入 base_images */
    if (item->state == ITEM_LOSSY)
        g_exp_stats.lossy_images++;
    else
        g_exp_stats.lossless_images++;

    /* 闭环内存纪律: 写成功的 LOSSY 项 → 释放原图 Y, image->data 指向
     * 解码端重建 (稳态每表项只留 1 份 Y, 且表项像素 = 解码端像素)。
     * 子代捕获规则统一 (LOSSY 且重建存在 → 恒取重建指针), 故任何子代
     * 都不可能持有"输家" (原图) 缓冲; 若重建生成失败 (recon_y 为 NULL)
     * 则无从交换, 保持原图 (OOM 级退化, 见 diff_adaptive.c)。 */
    if (item->recon_y && item->image && item->image->y_only) {
        free(item->image->data);
        item->image->data = item->recon_y;
        item->recon_y = NULL;
    }

    DPRINTF("[pipe_write] 已写入: %s (%zu bytes)\n", out_path, written);

    /* 释放所有 diff 中间数据 (含 compressed) */
    diff_clear_all(item);

    return 0;
}
