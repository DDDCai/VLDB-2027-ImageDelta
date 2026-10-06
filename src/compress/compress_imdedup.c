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

    /* 注意: 不调用 jpeg_read_coefficients。假 JPEG 的扫描数据只有 1 字节,
     * 熵解码立刻撞上 EOI, libjpeg 报 "Corrupt JPEG data: premature end of
     * data segment" 警告, 且会污染 dcinfo 的 Huffman/entropy 状态 (同
     * jpeg_encode_dct_to_mem 的规避注释)。本函数只需要 dcinfo 的
     * comp_info/量化表等 header 参数, jpeg_read_header 后即已就绪。 */

    int max_v = dcinfo.max_v_samp_factor;
    /* comp_info 由 libjpeg 按 num_components 分配, 访问必须以 ncomp 为界
     * (灰度 head 只有 1 个分量槽, 越界读是未定义行为: 读到的堆垃圾若为 0,
     *  下方 padded_bw % h_samp_c 即除零 SIGFPE) */
    int ncomp = (dcinfo.num_components >= 1 && dcinfo.num_components <= 3)
                ? dcinfo.num_components : 3;
    int h_samp[3] = {1, 1, 1};
    for (int c = 0; c < ncomp; c++) {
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

    /* 关键: optimize_coding=TRUE, 哈夫曼表按 unique 数据的符号频率重新生成.
     * 不能复用原 JPEG head 的表: 非 unique 块清零改变 DC 差分链, 符号集
     * 随之变化, head 的窄优化表可能缺符号, libjpeg 对缺码符号静默丢码字
     * (ehufsi=0 发 0 位), 熵流错位 → 恢复端解码 unique_jpeg 报大量
     * "Corrupt JPEG data" 且系数损坏 (与 compass 方法当年修复的问题一致).
     * 新表随 DHT 写入 unique_jpeg (自包含), 恢复端直接解码, 无需额外保存. */
    cinfo.optimize_coding = TRUE;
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

    for (int c = 0; c < ncomp; c++) {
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

    /* 虚拟数组链: next 指向前一分量, 灰度 (ncomp=1) 时 coe[0]->next=NULL */
    for (int c = 0; c < ncomp; c++)
        coe[c]->next = (c > 0) ? coe[c - 1] : NULL;

    jpeg_write_coefficients(&cinfo, coe);
    jpeg_finish_compress(&cinfo);

    *unique_jpeg_out = outbuf;
    *unique_jpeg_len_out = outbuf_size;

    jpeg_destroy_compress(&cinfo);
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);
    for (int c = 0; c < ncomp; c++) {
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

    /* base_jxl/base_jpegls 每次流转权威化 (防角色交换重注入项残留,
     * 见 compress_adaptive.c) */
    item->base_jxl = 0;
    item->base_jpegls = 0;   /* jpegls+imdedup 组合在启动时已拒绝, 防御性清零 */

    if (!item->diff.commands || item->diff.commands_len == 0) {
        /* base 图 (无差量): 默认不处理; --jxl-base 开启时 JPEG-XL 压缩 */
        if (g_compress_base_jxl)
            return compress_base_jxl(item, filename);
        item->diff.compressed     = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0]      = '\0';
        DPRINTF("[pipe_compress] 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    /* 0. 读取原图文件大小与末 4 字节, 作为尾部修复信息追加到指令流末尾
     * (CMD_TAIL_FIX 记录)。恢复端 libjpeg 重编码的熵流与原图位级一致,
     * 但部分来源编码器会在 EOI 前多写 2 字节 (全 1 填充字节 FF 00, 或
     * 对齐重启边界时的尾部 RSTn 标记), 导致恢复文件与原图差 2 字节。
     * 记录原图尾部信息后, 恢复端可精确还原文件级字节一致 (见
     * restore_imdedup.c 的尾部修复逻辑)。旧恢复程序在块填满后即退出
     * 指令循环, 会自动忽略该记录, 前后向兼容。 */
    uint64_t orig_size = 0;
    uint8_t tail4[4] = {0, 0, 0, 0};
    int has_tail = 0;
    FILE *srcfp = fopen(item->filepath, "rb");
    if (srcfp) {
        if (fseek(srcfp, 0, SEEK_END) == 0) {
            long fsz = ftell(srcfp);
            if (fsz >= 4) {
                orig_size = (uint64_t)fsz;
                if (fseek(srcfp, -4, SEEK_END) == 0 &&
                    fread(tail4, 1, 4, srcfp) == 4)
                    has_tail = 1;
            }
        }
        fclose(srcfp);
    }
    if (!has_tail)
        DPRINTF("[pipe_compress:imdedup] 无法读取原图尾部信息, 跳过: %s\n", filename);

    size_t cmds_raw_len = item->diff.commands_len + (has_tail ? 13 : 0);
    uint8_t *cmds_raw = (uint8_t *)g_malloc(cmds_raw_len);
    if (!cmds_raw)
        return -1;
    memcpy(cmds_raw, item->diff.commands, item->diff.commands_len);
    if (has_tail) {
        uint8_t *t = cmds_raw + item->diff.commands_len;
        t[0] = 0x02;  /* CMD_TAIL_FIX */
        for (int i = 0; i < 8; i++)
            t[1 + i] = (uint8_t)((orig_size >> (8 * i)) & 0xFF);
        memcpy(t + 9, tail4, 4);
    }

    /* 1. 编码非重复DCT块为JPEG */
    uint8_t *unique_jpeg = NULL;
    size_t unique_jpeg_len = 0;
    if (imdedup_encode_unique_dct(item, &unique_jpeg, &unique_jpeg_len) != 0) {
        g_free(cmds_raw);
        return -1;
    }

    item->diff.unique_jpeg = unique_jpeg;
    item->diff.unique_jpeg_len = unique_jpeg_len;
    DPRINTF("[pipe_compress:imdedup] 非重复DCT块JPEG编码完成: %s (%zu bytes)\n",
           filename, unique_jpeg_len);

    /* 2. 压缩指令流 */
    size_t cmds_comp_len = 0;
    uint8_t *cmds_comp = compress_plane(cmds_raw, cmds_raw_len,
                                         &cmds_comp_len);
    g_free(cmds_raw);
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

    /* 累积各部分大小统计 (IMDEDUP): header 只计固定字段 (magic/version/method/
     * cmid + 两个长度字段 + 块尺寸; 本格式无偏移/flags), base_path 与 jpeg_head
     * 本体由各自的行统计, 避免在 header 行重复累计 */
    exp_stats_section_add(
        CMP_MAGIC_LEN + 2 + 2 + 2 + 4 + 4 + 12,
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
