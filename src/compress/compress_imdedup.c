/**
 * compress_imdedup.c - IMDEDUP 方法的压缩处理逻辑
 */
#include "compress_common.h"
#include <jpeglib.h>
#include "common/image_utils.h"

/**
 * imdedup_encode_unique_dct - 编码非重复DCT块为JPEG
 */
static int imdedup_encode_unique_dct(pipe_item_t *item,
                                     uint8_t **unique_jpeg_out,
                                     size_t *unique_jpeg_len_out)
{
    if (!item->diff.unique_bitmap || !item->dct || !item->jpeg_head) {
        *unique_jpeg_out = NULL;
        *unique_jpeg_len_out = 0;
        return 0;
    }

    /* 解析 cur 的 jpeg_head 获取编码参数 */
    size_t fake_len = item->jpeg_head_len + 3;
    uint8_t *fake_jpeg = g_malloc(fake_len);
    if (!fake_jpeg) return -1;
    memcpy(fake_jpeg, item->jpeg_head, item->jpeg_head_len);
    fake_jpeg[item->jpeg_head_len] = 0x00;
    fake_jpeg[item->jpeg_head_len + 1] = 0xFF;
    fake_jpeg[item->jpeg_head_len + 2] = 0xD9;

    struct jpeg_decompress_struct dcinfo;
    struct jpeg_error_mgr djerr;
    dcinfo.err = jpeg_std_error(&djerr);
    jpeg_create_decompress(&dcinfo);
    jpeg_mem_src(&dcinfo, fake_jpeg, fake_len);

    if (jpeg_read_header(&dcinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[pipe_compress:imdedup] 假JPEG头部读取失败\n");
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    jvirt_barray_ptr *src_coef = jpeg_read_coefficients(&dcinfo);
    if (!src_coef) {
        fprintf(stderr, "[pipe_compress:imdedup] 读取假JPEG系数引用失败\n");
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    int max_v = dcinfo.max_v_samp_factor;
    int h_samp[3];
    for (int c = 0; c < 3; c++) {
        h_samp[c] = dcinfo.comp_info[c].h_samp_factor;
    }

    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *outbuf = NULL;
    unsigned long outbuf_size = 0;
    jpeg_mem_dest(&cinfo, &outbuf, &outbuf_size);
    jpeg_copy_critical_parameters(&dcinfo, &cinfo);
    cinfo.progressive_mode = FALSE;

    for (int i = 0; i < 4; i++) {
        if (dcinfo.dc_huff_tbl_ptrs[i] && cinfo.dc_huff_tbl_ptrs[i])
            memcpy(cinfo.dc_huff_tbl_ptrs[i], dcinfo.dc_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
        if (dcinfo.ac_huff_tbl_ptrs[i] && cinfo.ac_huff_tbl_ptrs[i])
            memcpy(cinfo.ac_huff_tbl_ptrs[i], dcinfo.ac_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
    }
    cinfo.restart_interval = dcinfo.restart_interval;

    /* 写入 DCT 系数: 只保留 unique_bitmap 中标记的块, 其余填零 */
    jvirt_barray_ptr coe[3] = {NULL, NULL, NULL};
    const dct_coeff_t *cur_dct = item->dct;
    int comp_offsets[3];
    comp_offsets[0] = 0;
    comp_offsets[1] = cur_dct->blocks_w[0] * cur_dct->blocks_h[0];
    comp_offsets[2] = comp_offsets[1] + cur_dct->blocks_w[1] * cur_dct->blocks_h[1];

    JBLOCKROW data_bufs[3] = {NULL, NULL, NULL};
    JBLOCKROW *jbrow_ptrs[3] = {NULL, NULL, NULL};

    for (int c = 0; c < 3; c++) {
        JDIMENSION bw = (JDIMENSION)cur_dct->blocks_w[c];
        JDIMENSION bh = (JDIMENSION)cur_dct->blocks_h[c];
        JDIMENSION padded_bw = bw;
        JDIMENSION padded_bh = bh;
        int h_samp_c = h_samp[c];
        if (padded_bw % (JDIMENSION)h_samp_c != 0)
            padded_bw += (JDIMENSION)h_samp_c - padded_bw % (JDIMENSION)h_samp_c;
        if (padded_bh % (JDIMENSION)max_v != 0)
            padded_bh += (JDIMENSION)max_v - padded_bh % (JDIMENSION)max_v;

        size_t total_blocks = (size_t)padded_bh * padded_bw;
        JBLOCKROW data_buf = (JBLOCKROW)g_malloc0(total_blocks * sizeof(JBLOCK));
        data_bufs[c] = data_buf;

        /* 只拷贝 unique_bitmap 中标记的块 */
        for (JDIMENSION row = 0; row < bh; row++) {
            for (JDIMENSION col = 0; col < bw; col++) {
                int linear = comp_offsets[c] + (int)(row * bw + col);
                if (linear / 8 >= (int)item->diff.unique_bitmap_len) continue;
                if (!(item->diff.unique_bitmap[linear / 8] & (1 << (linear % 8))))
                    continue;  /* 不是 unique 块, 保持零 */
                const int16_t *src = &cur_dct->coeffs[c][((size_t)row * bw + col) * 64];
                memcpy(data_buf[(size_t)row * padded_bw + col], src, 64 * sizeof(JCOEF));
            }
        }

        JBLOCKROW *jbrow = (JBLOCKROW *)g_malloc(padded_bh * sizeof(JBLOCKROW));
        jbrow_ptrs[c] = jbrow;
        for (JDIMENSION row = 0; row < padded_bh; row++)
            jbrow[row] = &data_buf[(size_t)row * padded_bw];

        coe[c] = (jvirt_barray_ptr)g_malloc0(sizeof(struct jvirt_barray_control));
        coe[c]->mem_buffer      = (JBLOCKARRAY)jbrow;
        coe[c]->blocksperrow    = padded_bw;
        coe[c]->rows_in_array   = padded_bh;
        coe[c]->maxaccess       = max_v;
        coe[c]->rows_in_mem     = padded_bh;
        coe[c]->rowsperchunk    = padded_bh;
        coe[c]->first_undef_row = padded_bh;
        coe[c]->pre_zero        = 1;
        coe[c]->dirty           = 0;
    }

    coe[2]->next = coe[1];
    coe[1]->next = coe[0];
    coe[0]->next = NULL;

    jpeg_write_coefficients(&cinfo, coe);
    jpeg_finish_compress(&cinfo);

    *unique_jpeg_out = outbuf;
    *unique_jpeg_len_out = outbuf_size;

    jpeg_destroy_compress(&cinfo);
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);
    for (int c = 0; c < 3; c++) {
        g_free(coe[c]);
        g_free(jbrow_ptrs[c]);
        g_free(data_bufs[c]);
    }

    return 0;
}

/* ============================================================
 *  Compress init/cleanup/process (注册到方法表)
 * ============================================================ */

int compress_imdedup_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: IMDEDUP, 压缩器: %s)\n", compress_name());
    return 0;
}
void compress_imdedup_cleanup(void) { }

/**
 * compress_imdedup_process - IMDEDUP 方法的压缩处理
 */
int compress_imdedup_process(pipe_item_t *item)
{
    const method_desc_t *m = method_get_current();
    const char *filename = get_filename_from_path(item->filepath);
    if (!filename) {
        fprintf(stderr, "[pipe_compress] 无法提取文件名\n");
        return -1;
    }

    if (!item->diff.commands || item->diff.commands_len == 0) {
        item->diff.compressed     = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0]      = '\0';
        DPRINTF("[pipe_compress] 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    /* 1. 编码非重复DCT块为JPEG */
    uint8_t *unique_jpeg = NULL;
    size_t unique_jpeg_len = 0;
    if (imdedup_encode_unique_dct(item, &unique_jpeg, &unique_jpeg_len) != 0) {
        return -1;
    }

    item->diff.unique_jpeg = unique_jpeg;
    item->diff.unique_jpeg_len = unique_jpeg_len;
    DPRINTF("[pipe_compress:imdedup] 非重复DCT块JPEG编码完成: %s (%zu bytes)\n",
           filename, unique_jpeg_len);

    /* 2. 压缩指令流 */
    size_t cmds_comp_len = 0;
    uint8_t *cmds_comp = compress_plane(item->diff.commands,
                                         item->diff.commands_len,
                                         &cmds_comp_len);
    if (!cmds_comp) {
        fprintf(stderr, "[pipe_compress:imdedup] 指令流压缩失败\n");
        return -1;
    }

    /* 3. 组装 cmp 文件 */
    uint32_t base_path_len = (uint32_t)strlen(item->match_filepath);
    uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);
    uint32_t ujpeg_len = (uint32_t)unique_jpeg_len;

    size_t header_size = CMP_MAGIC_LEN + 2 + 2 + 2;
    size_t total_len = header_size
                     + 4 + base_path_len
                     + 4 + jhead_len
                     + 12
                     + 4 + cmds_comp_len
                     + 4 + ujpeg_len;

    uint8_t *combined = g_malloc(total_len);
    if (!combined) {
        g_free(cmds_comp);
        return -1;
    }

    size_t offset = 0;
    memcpy(combined + offset, CMP_MAGIC, CMP_MAGIC_LEN);  offset += CMP_MAGIC_LEN;
    write_u16_le(combined + offset, CMP_VERSION);          offset += 2;
    write_u16_le(combined + offset, (uint16_t)m->method_id);  offset += 2;
    write_u16_le(combined + offset, (uint16_t)m->compress_method_id); offset += 2;

    write_u32_le(combined + offset, base_path_len);        offset += 4;
    memcpy(combined + offset, item->match_filepath, base_path_len); offset += base_path_len;

    write_u32_le(combined + offset, jhead_len);            offset += 4;
    if (jhead_len > 0 && item->jpeg_head) {
        memcpy(combined + offset, item->jpeg_head, jhead_len);
        offset += jhead_len;
    }

    if (item->dct) {
        for (int c = 0; c < 3; c++)
            write_u16_le(combined + offset + c * 2, (uint16_t)item->dct->blocks_w[c]);
        offset += 6;
        for (int c = 0; c < 3; c++)
            write_u16_le(combined + offset + c * 2, (uint16_t)item->dct->blocks_h[c]);
        offset += 6;
    } else {
        memset(combined + offset, 0, 12);
        offset += 12;
    }

    write_u32_le(combined + offset, (uint32_t)cmds_comp_len); offset += 4;
    memcpy(combined + offset, cmds_comp, cmds_comp_len);       offset += cmds_comp_len;

    write_u32_le(combined + offset, ujpeg_len);               offset += 4;
    if (ujpeg_len > 0 && unique_jpeg) {
        memcpy(combined + offset, unique_jpeg, ujpeg_len);
        offset += ujpeg_len;
    }

    g_free(cmds_comp);

    item->diff.compressed     = combined;
    item->diff.compressed_len = total_len;

    /* 设置输出路径: 保留原始输入目录的子目录结构 */
    {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path : filename;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(item->output_path, base, blen);
        memcpy(item->output_path + blen, ".cmp", 5);  /* 含 '\0' */
    }

    /* 累积各部分大小统计 (IMDEDUP) */
    exp_stats_section_add(
        CMP_MAGIC_LEN + 2 + 2 + 2 + 4 + base_path_len + 4 + jhead_len + 12,
        base_path_len, jhead_len,
        0, 0, 0,  /* y/cb/cr_diff */
        0, 0,     /* kept_bitmap, kept_jpeg */
        0, 0, 0,  /* y/cb/cr_dct_res */
        4 + cmds_comp_len, 4 + ujpeg_len);

    DPRINTF("[pipe_compress] IMDEDUP差量已压缩[%s]: %s (cmds: %zu->%zu, ujpeg: %zu, total: %zu bytes)\n",
           compress_name(), filename,
           item->diff.commands_len, cmds_comp_len,
           unique_jpeg_len, total_len);

    return 0;
}
