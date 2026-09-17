/**
 * compress_format.c - cmp 文件格式写入辅助函数
 */
#include "compress_common.h"

/**
 * jhead_stored_size - jpeg_head 段数据体的实际落盘字节数
 *
 * 差量化时 = 4B 原长字段 + xdelta 载荷; 否则 = head 原始长度。
 * 供调用方计算 total_len 与 finalize_compress 统计 (段数据体口径,
 * 不含段自身的 jhead_len 长度字段——后者已计入 header 固定部分)。
 */
uint32_t jhead_stored_size(const pipe_item_t *item)
{
    if (item->jpeg_head_delta && item->jpeg_head_delta_len > 0)
        return (uint32_t)(4 + item->jpeg_head_delta_len);
    return (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);
}

/**
 * write_cmp_header - 写入 cmp 文件头部
 */
void write_cmp_header(uint8_t *combined, pipe_item_t *item,
                     uint32_t base_path_len, size_t *offset)
{
    const method_desc_t *m = method_get_current();

    /* 文件头 */
    memcpy(combined + *offset, CMP_MAGIC, CMP_MAGIC_LEN);  *offset += CMP_MAGIC_LEN;
    write_u16_le(combined + *offset, CMP_VERSION);          *offset += 2;
    write_u16_le(combined + *offset, (uint16_t)m->method_id);  *offset += 2;
    write_u16_le(combined + *offset, (uint16_t)m->compress_method_id); *offset += 2;

    /* base 路径 */
    write_u32_le(combined + *offset, base_path_len);        *offset += 4;
    memcpy(combined + *offset, item->match_filepath, base_path_len); *offset += base_path_len;

    /* JPEG 头部: diff 阶段差量化且有收益时, jhead_len 高位置 1 标记,
     * 后跟 u32 原始 head 长度 + xdelta 载荷 (以 base head 为源); 恢复端
     * 经 base 产物 head 解码 (见 jhead_delta.h)。否则原样存储。 */
    if (item->jpeg_head_delta && item->jpeg_head_delta_len > 0) {
        write_u32_le(combined + *offset,
                     CMP_JHEAD_DELTA_FLAG | (uint32_t)item->jpeg_head_delta_len);
        *offset += 4;
        write_u32_le(combined + *offset, (uint32_t)item->jpeg_head_len);
        *offset += 4;
        memcpy(combined + *offset, item->jpeg_head_delta,
               item->jpeg_head_delta_len);
        *offset += item->jpeg_head_delta_len;

        /* 统计 (compress 阶段口径, 与 sec_* 系列一致) */
        g_exp_stats.jhead_delta_images++;
        g_exp_stats.jhead_delta_raw_bytes    += item->jpeg_head_len;
        g_exp_stats.jhead_delta_stored_bytes += 4 + item->jpeg_head_delta_len;
    } else {
        uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);
        write_u32_le(combined + *offset, jhead_len);            *offset += 4;
        if (jhead_len > 0 && item->jpeg_head) {
            memcpy(combined + *offset, item->jpeg_head, jhead_len);
            *offset += jhead_len;
        }
    }

    /* cur 的块结构 */
    if (item->dct) {
        for (int c = 0; c < 3; c++)
            write_u16_le(combined + *offset + c * 2, (uint16_t)item->dct->blocks_w[c]);
        *offset += 6;
        for (int c = 0; c < 3; c++)
            write_u16_le(combined + *offset + c * 2, (uint16_t)item->dct->blocks_h[c]);
        *offset += 6;
    } else {
        memset(combined + *offset, 0, 12);
        *offset += 12;
    }

    /* 裁剪偏移 (始终写入, 非 pixel 方法时为 0) */
    write_u16_le(combined + *offset, (uint16_t)item->diff.offset_x);  *offset += 2;
    write_u16_le(combined + *offset, (uint16_t)item->diff.offset_y);  *offset += 2;
    write_u16_le(combined + *offset, (uint16_t)item->diff.flags);     *offset += 2;
}

/**
 * write_cmp_diff_data - 写入 Y/Cb/Cr 压缩后的差量数据
 * (像素差量模式下 cb/cr 恒为 0 长度: 色度差量已废除, 全部走 kept_jpeg)
 */
void write_cmp_diff_data(uint8_t *combined,
                        uint8_t *y_comp, size_t y_comp_len,
                        uint8_t *cb_comp, size_t cb_comp_len,
                        uint8_t *cr_comp, size_t cr_comp_len,
                        size_t *offset)
{
    write_u32_le(combined + *offset, (uint32_t)y_comp_len);  *offset += 4;
    if (y_comp_len > 0 && y_comp) {
        memcpy(combined + *offset, y_comp, y_comp_len);
        *offset += y_comp_len;
    }
    write_u32_le(combined + *offset, (uint32_t)cb_comp_len); *offset += 4;
    if (cb_comp_len > 0 && cb_comp) {
        memcpy(combined + *offset, cb_comp, cb_comp_len);
        *offset += cb_comp_len;
    }
    write_u32_le(combined + *offset, (uint32_t)cr_comp_len); *offset += 4;
    if (cr_comp_len > 0 && cr_comp) {
        memcpy(combined + *offset, cr_comp, cr_comp_len);
        *offset += cr_comp_len;
    }
}

/**
 * encode_kept_bitmap - 编码 kept_bitmap 写入载荷 (zstd 压缩, 无收益回退 raw)
 *
 * 格式契约 (与 restore_common.c 解析端一致):
 *   u32 stored_len + u32 orig_len + payload
 *   stored_len == orig_len → payload 为未压缩原始位图
 *
 * 返回新分配的载荷缓冲 (调用方负责 g_free), *out_len 为存储长度。
 * 位图为空或失败返回 NULL (*out_len = 0)。
 */
uint8_t *encode_kept_bitmap(const pipe_item_t *item, uint32_t *out_len)
{
    size_t orig = item->diff.kept_bitmap_len;
    if (!item->diff.kept_bitmap || orig == 0) { *out_len = 0; return NULL; }

    /* 位图内容高度规律 (Y 段低熵, Cb/Cr 段常为全 1), zstd 收益显著 */
    size_t comp_len = 0;
    uint8_t *comp = compress_plane_zstd(item->diff.kept_bitmap, orig, &comp_len);
    if (comp && comp_len < orig) {
        *out_len = (uint32_t)comp_len;
        return comp;
    }
    g_free(comp);

    /* 回退: 压缩无收益, 存原始 */
    uint8_t *raw = g_malloc(orig);
    if (!raw) { *out_len = 0; return NULL; }
    memcpy(raw, item->diff.kept_bitmap, orig);
    *out_len = (uint32_t)orig;
    return raw;
}

/**
 * write_cmp_selective_data - 写入选择性差量的额外数据
 * (非 selective/entropy 方法时, 长度字段为 0, 无数据体)
 * kbmp_payload 为 encode_kept_bitmap() 的产物 (zstd 载荷或 raw 回退),
 * 实际写入 u32 stored + u32 orig + payload。
 */
void write_cmp_selective_data(uint8_t *combined, pipe_item_t *item,
                             const uint8_t *kbmp_payload, uint32_t kbmp_stored,
                             uint32_t kjpeg_len,
                             uint8_t *yr_res_comp, uint32_t yr_comp_len,
                             uint8_t *cbr_res_comp, uint32_t cbr_comp_len,
                             uint8_t *crr_res_comp, uint32_t crr_comp_len,
                             size_t *offset)
{
    /* kept bitmap: u32 stored_len + u32 orig_len + payload */
    write_u32_le(combined + *offset, kbmp_stored);              *offset += 4;
    write_u32_le(combined + *offset,
                 (uint32_t)item->diff.kept_bitmap_len);         *offset += 4;
    if (kbmp_stored > 0 && kbmp_payload) {
        memcpy(combined + *offset, kbmp_payload, kbmp_stored);
        *offset += kbmp_stored;
    }

    /* kept jpeg */
    write_u32_le(combined + *offset, kjpeg_len);              *offset += 4;
    if (kjpeg_len > 0 && item->diff.kept_jpeg) {
        memcpy(combined + *offset, item->diff.kept_jpeg, kjpeg_len);
        *offset += kjpeg_len;
    }

    /* DCT 残差数据 */
    write_u32_le(combined + *offset, yr_comp_len);  *offset += 4;
    if (yr_res_comp && yr_comp_len > 0) {
        memcpy(combined + *offset, yr_res_comp, yr_comp_len);
        *offset += yr_comp_len;
    }
    write_u32_le(combined + *offset, cbr_comp_len); *offset += 4;
    if (cbr_res_comp && cbr_comp_len > 0) {
        memcpy(combined + *offset, cbr_res_comp, cbr_comp_len);
        *offset += cbr_comp_len;
    }
    write_u32_le(combined + *offset, crr_comp_len); *offset += 4;
    if (crr_res_comp && crr_comp_len > 0) {
        memcpy(combined + *offset, crr_res_comp, crr_comp_len);
        *offset += crr_comp_len;
    }
}

/**
 * finalize_compress - 完成压缩：设置输出路径、统计数据、打印日志
 */
void finalize_compress(pipe_item_t *item, uint8_t *combined, size_t total_len,
                     const char *filename,
                     uint32_t base_path_len, uint32_t jhead_len,
                     size_t y_comp_len, size_t cb_comp_len, size_t cr_comp_len,
                     uint32_t kbmp_len, uint32_t kjpeg_len,
                     uint32_t yr_comp_len, uint32_t cbr_comp_len, uint32_t crr_comp_len)
{
    item->diff.compressed     = combined;
    item->diff.compressed_len = total_len;

    /* 设置输出路径: 保留原始输入目录的子目录结构 (rel_path = "subdir/xxx.jpg" → "subdir/xxx.cmp") */
    {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path : filename;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(item->output_path, base, blen);
        memcpy(item->output_path + blen, ".cmp", 5);  /* 含 '\0' */
    }

    /* 累积各部分大小统计 */
    exp_stats_section_add(
        CMP_MAGIC_LEN + 2 + 2 + 2 + 4 + 4 + 12 + 6,
        base_path_len, jhead_len,
        4 + y_comp_len, 4 + cb_comp_len, 4 + cr_comp_len,
        /* kept_bitmap 段含双长度字段 (u32 stored + u32 orig);
         * 载荷为空时两个长度字段仍写入, 口径与写入端一致 (恒 8 + 载荷) */
        8 + kbmp_len, 4 + kjpeg_len,
        4 + yr_comp_len, 4 + cbr_comp_len, 4 + crr_comp_len,
        0, 0);

    size_t src_total = item->diff.y_diff_len + item->diff.cb_diff_len + item->diff.cr_diff_len;
    src_total += item->diff.kept_bitmap_len + item->diff.kept_jpeg_len;
    src_total += item->diff.y_dct_res_len + item->diff.cb_dct_res_len + item->diff.cr_dct_res_len;
    DPRINTF("[pipe_compress] 差量已压缩[%s]: %s (%zu -> %zu bytes, %.1f%%)\n",
           compress_name(), filename, src_total, total_len,
           src_total > 0 ? 100.0 * total_len / src_total : 0.0);
}
