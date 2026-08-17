/**
 * compress_format.c - cmp 文件格式写入辅助函数
 */
#include "compress_common.h"

/**
 * write_cmp_header - 写入 cmp 文件头部
 */
void write_cmp_header(uint8_t *combined, pipe_item_t *item,
                     uint32_t base_path_len, uint32_t jhead_len,
                     size_t *offset)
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

    /* JPEG 头部 */
    write_u32_le(combined + *offset, jhead_len);            *offset += 4;
    if (jhead_len > 0 && item->jpeg_head) {
        memcpy(combined + *offset, item->jpeg_head, jhead_len);
        *offset += jhead_len;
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
 */
void write_cmp_diff_data(uint8_t *combined,
                        uint8_t *y_comp, size_t y_comp_len,
                        uint8_t *cb_comp, size_t cb_comp_len,
                        uint8_t *cr_comp, size_t cr_comp_len,
                        size_t *offset)
{
    write_u32_le(combined + *offset, (uint32_t)y_comp_len);  *offset += 4;
    memcpy(combined + *offset, y_comp, y_comp_len);           *offset += y_comp_len;
    write_u32_le(combined + *offset, (uint32_t)cb_comp_len); *offset += 4;
    memcpy(combined + *offset, cb_comp, cb_comp_len);         *offset += cb_comp_len;
    write_u32_le(combined + *offset, (uint32_t)cr_comp_len); *offset += 4;
    memcpy(combined + *offset, cr_comp, cr_comp_len);         *offset += cr_comp_len;
}

/**
 * write_cmp_selective_data - 写入选择性差量的额外数据
 * (非 selective/entropy 方法时, 长度字段为 0, 无数据体)
 */
void write_cmp_selective_data(uint8_t *combined, pipe_item_t *item,
                             uint32_t kbmp_len, uint32_t kjpeg_len,
                             uint8_t *yr_res_comp, uint32_t yr_comp_len,
                             uint8_t *cbr_res_comp, uint32_t cbr_comp_len,
                             uint8_t *crr_res_comp, uint32_t crr_comp_len,
                             size_t *offset)
{
    /* kept bitmap */
    write_u32_le(combined + *offset, kbmp_len);               *offset += 4;
    if (kbmp_len > 0 && item->diff.kept_bitmap) {
        memcpy(combined + *offset, item->diff.kept_bitmap, kbmp_len);
        *offset += kbmp_len;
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
        4 + kbmp_len, 4 + kjpeg_len,
        4 + yr_comp_len, 4 + cbr_comp_len, 4 + crr_comp_len,
        0, 0);

    size_t src_total = item->diff.y_diff_len + item->diff.cb_diff_len + item->diff.cr_diff_len;
    src_total += item->diff.kept_bitmap_len + item->diff.kept_jpeg_len;
    src_total += item->diff.y_dct_res_len + item->diff.cb_dct_res_len + item->diff.cr_dct_res_len;
    DPRINTF("[pipe_compress] 差量已压缩[%s]: %s (%zu -> %zu bytes, %.1f%%)\n",
           compress_name(), filename, src_total, total_len,
           src_total > 0 ? 100.0 * total_len / src_total : 0.0);
}
