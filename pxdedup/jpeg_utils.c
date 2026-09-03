/**
 * jpeg_utils.c - JPEG 编解码工具、质量估计
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "pxdedup.h"

/* 标准 JPEG Annex K 亮度量化表 (quality 50 时的值) */
static const uint16_t std_lum_table[64] = {
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99
};

/* ============================================================
 *  JPEG 解码为 YCbCr 像素 (raw_data_out 模式)
 * ============================================================ */

int jpeg_decode_to_pixels(const uint8_t *data, size_t data_len, image_t **image_out)
{
    if (!data || data_len == 0 || !image_out)
        return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, data_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* pxdedup 三路(Y/Cb/Cr)架构仅支持 1/3 分量。4 分量 (CMYK/YCCK) 图在
     * raw_data_out 模式下, libjpeg 会按 num_components 索引行指针数组,
     * 只提供 3 路将发生越界写 (段错误), 故直接拒绝;
     * decode 失败后条目流转到 write 阶段自动回退保留原始 JPEG。 */
    if (cinfo.num_components < 1 || cinfo.num_components > 3) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    cinfo.out_color_space     = JCS_YCbCr;
    cinfo.raw_data_out        = TRUE;
    cinfo.do_fancy_upsampling = FALSE;

    if (!jpeg_start_decompress(&cinfo)) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数感知: 1=灰度, 3=YCbCr。comp_info 由 libjpeg 按 num_components
     * 分配, 访问必须以 ncomp 为界, 越界是未定义行为 (灰度图段错误的根源)。 */
    int ncomp = (cinfo.num_components >= 1 && cinfo.num_components <= 3)
                ? cinfo.num_components : 1;

    int width         = (int)cinfo.output_width;
    int height        = (int)cinfo.output_height;
    int chroma_width  = (ncomp >= 2) ? (int)cinfo.comp_info[1].downsampled_width : 0;
    int chroma_height = (ncomp >= 2) ? (int)cinfo.comp_info[1].downsampled_height : 0;

    image_t *img = image_create(width, height, chroma_width, chroma_height, ncomp);
    if (!img) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;
    uint8_t *y_ptr  = img->data;
    uint8_t *cb_ptr = img->data + y_size;
    uint8_t *cr_ptr = img->data + y_size + cb_size;

    int max_v_samp     = cinfo.max_v_samp_factor;
    int lines_per_mcu  = max_v_samp * DCTSIZE;
    int y_row_stride   = cinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride  = (ncomp >= 2) ? cinfo.comp_info[1].width_in_blocks * DCTSIZE : 0;
    int cb_samp        = (ncomp >= 2) ? cinfo.comp_info[1].v_samp_factor : 0;
    int cb_valid_lines = cb_samp * DCTSIZE;

    size_t y_buf_size  = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_size = (ncomp >= 2) ? (size_t)lines_per_mcu * cb_row_stride : 1;

    uint8_t *y_buf  = malloc(y_buf_size);
    uint8_t *cb_buf = malloc(cb_buf_size);
    uint8_t *cr_buf = malloc(cb_buf_size);
    JSAMPROW *y_row_ptrs  = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_row_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_row_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);

    if (!y_buf || !cb_buf || !cr_buf || !y_row_ptrs || !cb_row_ptrs || !cr_row_ptrs) {
        free(y_buf); free(cb_buf); free(cr_buf);
        free(y_row_ptrs); free(cb_row_ptrs); free(cr_row_ptrs);
        image_destroy(img);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    JSAMPARRAY scanlines[3] = { y_row_ptrs, cb_row_ptrs, cr_row_ptrs };
    int y_row = 0, cb_row = 0;

    while (cinfo.output_scanline < cinfo.output_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_row_ptrs[i]  = y_buf  + (size_t)i * y_row_stride;
            cb_row_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
            cr_row_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
        }

        jpeg_read_raw_data(&cinfo, scanlines, lines_per_mcu);

        int y_lines = lines_per_mcu;
        if (y_row + y_lines > height) y_lines = height - y_row;
        for (int i = 0; i < y_lines; i++)
            memcpy(y_ptr + (size_t)(y_row + i) * width, y_row_ptrs[i], width);

        int cb_lines = cb_valid_lines;
        if (cb_row + cb_lines > chroma_height) cb_lines = chroma_height - cb_row;
        for (int i = 0; i < cb_lines; i++) {
            memcpy(cb_ptr + (size_t)(cb_row + i) * chroma_width, cb_row_ptrs[i], chroma_width);
            memcpy(cr_ptr + (size_t)(cb_row + i) * chroma_width, cr_row_ptrs[i], chroma_width);
        }

        y_row  += lines_per_mcu;
        cb_row += cb_valid_lines;
    }

    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_row_ptrs); free(cb_row_ptrs); free(cr_row_ptrs);

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    *image_out = img;
    return 0;
}

int jpeg_decode_file_to_pixels(const char *filepath, image_t **image_out)
{
    FILE *fp = fopen(filepath, "rb");
    if (!fp) return -1;

    fseek(fp, 0, SEEK_END);
    long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (file_size <= 0) { fclose(fp); return -1; }

    uint8_t *data = g_malloc((size_t)file_size);
    if (!data) { fclose(fp); return -1; }

    size_t nread = fread(data, 1, (size_t)file_size, fp);
    fclose(fp);
    if ((long)nread != file_size) { g_free(data); return -1; }

    int ret = jpeg_decode_to_pixels(data, (size_t)file_size, image_out);
    g_free(data);
    return ret;
}

/* ============================================================
 *  JPEG 头部提取 (SOI ~ SOS 标记数据结束, 含 SOS 标记本身)
 * ============================================================ */

int jpeg_extract_head(const uint8_t *data, size_t data_len,
                      uint8_t **head_out, size_t *head_len_out)
{
    if (!data || data_len < 4 || !head_out || !head_len_out)
        return -1;

    if (data[0] != 0xFF || data[1] != 0xD8)
        return -1;

    size_t pos = 2;
    while (pos + 1 < data_len) {
        if (data[pos] != 0xFF) { pos++; continue; }

        uint8_t marker = data[pos + 1];
        if (marker == 0xFF) { pos++; continue; }
        if (marker >= 0xD0 && marker <= 0xD7) { pos += 2; continue; }

        if (marker == 0xDA) {
            if (pos + 3 >= data_len) return -1;
            uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
            size_t head_end = pos + 2 + seg_len;
            if (head_end > data_len) return -1;

            *head_out = g_malloc(head_end);
            if (!*head_out) return -1;
            memcpy(*head_out, data, head_end);
            *head_len_out = head_end;
            return 0;
        }

        if (pos + 3 >= data_len) return -1;
        uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
        if (seg_len < 2) return -1;
        pos += 2 + seg_len;
    }

    return -1;
}

/* ============================================================
 *  JPEG 质量系数 Q 估计
 * ============================================================ */

int estimate_jpeg_quality(const uint8_t *raw_data, size_t raw_size, int *q_out)
{
    if (!raw_data || raw_size == 0 || !q_out)
        return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, raw_data, raw_size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    int Q = 75; /* 默认值 */

    JQUANT_TBL *qtbl = cinfo.quant_tbl_ptrs[0];
    if (qtbl) {
        /* 计算平均缩放比例: scale = avg(std_table[i] / actual_table[i]) */
        double sum_ratio = 0.0;
        int valid_count = 0;
        for (int i = 0; i < 64; i++) {
            if (qtbl->quantval[i] > 0 && std_lum_table[i] > 0) {
                sum_ratio += (double)std_lum_table[i] / (double)qtbl->quantval[i];
                valid_count++;
            }
        }

        if (valid_count > 0) {
            double avg_scale = sum_ratio / (double)valid_count;

            /* IJG 反解: avg_scale ≈ 100/S, S=5000/Q(Q<50) 或 200-2Q(Q≥50)
             * avg_scale ≤ 1 → Q = 50*avg_scale;  avg_scale > 1 → Q = 100-50/avg_scale */
            if (avg_scale <= 1.0) {
                Q = (int)(50.0 * avg_scale + 0.5);
            } else {
                Q = (int)(100.0 - 50.0 / avg_scale + 0.5);
            }

            if (Q < 1)  Q = 1;
            if (Q > 100) Q = 100;
        }
    }

    jpeg_destroy_decompress(&cinfo);

    *q_out = Q;
    DPRINTF("[jpeg_utils] 估计质量系数 Q = %d\n", Q);
    return 0;
}

/* ============================================================
 *  质量系数 q 推导 (用于保留像素图的压缩)
 *
 *  规则:
 *    95 <= Q <= 100  →  q = Q - 5
 *    90 <= Q < 95    →  q = 90
 *    40 <= Q < 90    →  q = Q
 *    Q < 40          →  q = 40
 * ============================================================ */

int derive_compress_q(int quality_Q)
{
    if (quality_Q >= 95 && quality_Q <= 100)
        return quality_Q - 5;
    else if (quality_Q >= 90 && quality_Q < 95)
        return 90;
    else if (quality_Q >= 40 && quality_Q < 90)
        return quality_Q;
    else
        return 40;
}

/* ============================================================
 *  JPEG 像素编码 (含 quality 参数)
 *  仿 src/restore/restore_common.c encode_jpeg_pixels_with_head_replace
 * ============================================================ */

int jpeg_encode_pixels_with_quality(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                    int w, int h, int cw, int ch,
                                    const uint8_t *jpeg_head, size_t jpeg_head_len,
                                    int quality, int include_head,
                                    uint8_t **out_data, size_t *out_len)
{
    if (!y || !cb || !cr || !jpeg_head || jpeg_head_len == 0 || !out_data || !out_len)
        return -1;

    /* 构造假 JPEG: jpeg_head + 假扫描 + EOI, 用于获取编码参数 */
    size_t fake_len = jpeg_head_len + 3;
    uint8_t *fake_jpeg = g_malloc(fake_len);
    if (!fake_jpeg) return -1;
    memcpy(fake_jpeg, jpeg_head, jpeg_head_len);
    fake_jpeg[jpeg_head_len] = 0x00;
    fake_jpeg[jpeg_head_len + 1] = 0xFF;
    fake_jpeg[jpeg_head_len + 2] = 0xD9;

    struct jpeg_decompress_struct dcinfo;
    struct jpeg_error_mgr djerr;
    dcinfo.err = jpeg_std_error(&djerr);
    jpeg_create_decompress(&dcinfo);
    jpeg_mem_src(&dcinfo, fake_jpeg, fake_len);

    if (jpeg_read_header(&dcinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    /* 创建压缩对象, 设置质量参数 */
    struct jpeg_compress_struct ccinfo;
    struct jpeg_error_mgr cjerr;
    ccinfo.err = jpeg_std_error(&cjerr);
    jpeg_create_compress(&ccinfo);

    uint8_t *enc_buf = NULL;
    unsigned long enc_buf_sz = 0;
    jpeg_mem_dest(&ccinfo, &enc_buf, &enc_buf_sz);

    /* 用原始图像的采样因子覆盖默认值，保持色度子采样一致。
     * 源格式分量数由 jpeg_head 决定: 1=灰度, 3=YCbCr, 输出与源保持一致。
     * 必须在 jpeg_set_defaults 前设置 num_components,
     * 因为该版本的 jpeg_set_defaults 会提前校验 num_components > 0 */
    int ncomp = (dcinfo.num_components >= 1 && dcinfo.num_components <= 3)
                ? dcinfo.num_components : 1;

    ccinfo.num_components    = ncomp;
    ccinfo.input_components  = ncomp;
    ccinfo.in_color_space    = (ncomp == 1) ? JCS_GRAYSCALE : JCS_YCbCr;

    /* 建立完整默认参数 (量化表默认值等, 稍后由 jpeg_set_quality 覆盖) */
    jpeg_set_defaults(&ccinfo);

    ccinfo.max_h_samp_factor = dcinfo.max_h_samp_factor;
    ccinfo.max_v_samp_factor = dcinfo.max_v_samp_factor;
    for (int i = 0; i < ncomp; i++) {
        ccinfo.comp_info[i].h_samp_factor = dcinfo.comp_info[i].h_samp_factor;
        ccinfo.comp_info[i].v_samp_factor = dcinfo.comp_info[i].v_samp_factor;
    }
    ccinfo.image_width      = (JDIMENSION)w;
    ccinfo.image_height     = (JDIMENSION)h;
    ccinfo.raw_data_in      = TRUE;
    ccinfo.progressive_mode = FALSE;

    /* quality 支配量化表 + Huffman 表, 不再从原始 JPEG 复制任何老表 */
    jpeg_set_quality(&ccinfo, quality, TRUE);

    jpeg_start_compress(&ccinfo, TRUE);

    int max_v_samp    = ccinfo.max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;
    int y_row_stride  = ccinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = (ncomp >= 2) ? ccinfo.comp_info[1].width_in_blocks * DCTSIZE : 0;
    int cb_samp       = (ncomp >= 2) ? ccinfo.comp_info[1].v_samp_factor : 0;

    size_t y_buf_sz  = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_sz = (ncomp >= 2) ? (size_t)lines_per_mcu * cb_row_stride : 1;
    uint8_t *y_buf  = calloc(y_buf_sz, 1);
    uint8_t *cb_buf = calloc(cb_buf_sz, 1);
    uint8_t *cr_buf = calloc(cb_buf_sz, 1);
    JSAMPROW *y_ptrs  = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPARRAY scanlines[3] = { y_ptrs, cb_ptrs, cr_ptrs };

    int y_row = 0, cb_row = 0;
    while (ccinfo.next_scanline < ccinfo.image_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_ptrs[i]  = y_buf  + (size_t)i * y_row_stride;
            cb_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
            cr_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
        }
        for (int i = 0; i < lines_per_mcu && y_row + i < h; i++) {
            int row = y_row + i;
            int copy_w = y_row_stride < w ? y_row_stride : w;
            memcpy(y_ptrs[i], y + (size_t)row * w, copy_w);
            if (copy_w < y_row_stride)
                memset(y_ptrs[i] + copy_w, 0, y_row_stride - copy_w);
        }
        int cb_lines = cb_samp * DCTSIZE;
        for (int i = 0; i < cb_lines && cb_row + i < ch; i++) {
            int row = cb_row + i;
            int copy_w = cb_row_stride < cw ? cb_row_stride : cw;
            memcpy(cb_ptrs[i], cb + (size_t)row * cw, copy_w);
            if (copy_w < cb_row_stride)
                memset(cb_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
            memcpy(cr_ptrs[i], cr + (size_t)row * cw, copy_w);
            if (copy_w < cb_row_stride)
                memset(cr_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
        }
        jpeg_write_raw_data(&ccinfo, scanlines, lines_per_mcu);
        y_row  += lines_per_mcu;
        cb_row += cb_samp * DCTSIZE;
    }

    jpeg_finish_compress(&ccinfo);

    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_ptrs); free(cb_ptrs); free(cr_ptrs);

    *out_data = enc_buf;
    *out_len  = (size_t)enc_buf_sz;

    jpeg_destroy_compress(&ccinfo);
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);

    (void)include_head;  /* 统一使用编码器产出的完整 JPEG */
    return 0;
}
