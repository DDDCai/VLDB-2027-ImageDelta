/**
 * jpeg_utils.c - JPEG 编解码工具、质量估计
 *
 * 从 pxdedup/jpeg_utils.c 精简，保留 recompress 所需函数。
 * 新增 jpeg_decode_to_rgb() 用于 JPEG XL 方法。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "recompress.h"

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

    /* 分量数感知: 1=灰度, 3=YCbCr; 4 分量 (CMYK/YCCK) 在 raw_data_out
     * 模式下 libjpeg 按 num_components 索引行指针数组, 只提供 3 路会
     * 越界写 (段错误), 直接拒绝。 */
    int ncomp = cinfo.num_components;
    if (ncomp < 1 || ncomp > 3) {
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

    int width         = (int)cinfo.output_width;
    int height        = (int)cinfo.output_height;
    int chroma_width  = (ncomp >= 2) ? (int)cinfo.comp_info[1].downsampled_width : 0;
    int chroma_height = (ncomp >= 2) ? (int)cinfo.comp_info[1].downsampled_height : 0;

    image_t *img = image_create(width, height, chroma_width, chroma_height);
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

/* ============================================================
 *  JPEG 解码为 RGB 像素 (用于 JPEG XL 方法)
 * ============================================================ */

int jpeg_decode_to_rgb(const uint8_t *data, size_t data_len,
                       uint8_t **rgb_out, int *w_out, int *h_out)
{
    if (!data || data_len == 0 || !rgb_out || !w_out || !h_out)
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

    /* 4 分量 (CMYK/YCCK) → RGB 是 libjpeg 不支持的色彩转换,
     * 会触发 ERREXIT (默认 error_exit 直接 exit 整个进程), 必须拒绝 */
    if (cinfo.num_components < 1 || cinfo.num_components > 3) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    cinfo.out_color_space = JCS_RGB;
    cinfo.do_fancy_upsampling = TRUE;
    jpeg_start_decompress(&cinfo);

    int width  = (int)cinfo.output_width;
    int height = (int)cinfo.output_height;
    int row_stride = width * 3;

    uint8_t *rgb = malloc((size_t)height * row_stride);
    if (!rgb) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    JSAMPROW row_ptr;
    while (cinfo.output_scanline < cinfo.output_height) {
        row_ptr = rgb + (size_t)cinfo.output_scanline * row_stride;
        jpeg_read_scanlines(&cinfo, &row_ptr, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    *rgb_out = rgb;
    *w_out   = width;
    *h_out   = height;
    return 0;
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
 *  RGB → JPEG 编码 (interleaved 模式, 简单接口)
 * ============================================================ */

int jpeg_encode_from_rgb(const uint8_t *rgb_full, int w_full, int h_full,
                          int crop_w, int crop_h, int quality,
                          uint8_t **out_data, size_t *out_len)
{
    if (!rgb_full || w_full < crop_w || h_full < crop_h || !out_data || !out_len)
        return -1;
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;

    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *enc_buf = NULL;
    unsigned long enc_sz = 0;
    jpeg_mem_dest(&cinfo, &enc_buf, &enc_sz);

    cinfo.image_width      = (JDIMENSION)crop_w;
    cinfo.image_height     = (JDIMENSION)crop_h;
    cinfo.input_components = 3;
    cinfo.in_color_space   = JCS_RGB;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, quality, TRUE);

    jpeg_start_compress(&cinfo, TRUE);

    /* 按行写入, 从 rgb_full 中 crop */
    size_t row_stride = (size_t)w_full * 3;
    JSAMPROW row_buf = g_malloc((size_t)crop_w * 3);
    if (!row_buf) {
        jpeg_destroy_compress(&cinfo);
        return -1;
    }

    while (cinfo.next_scanline < cinfo.image_height) {
        memcpy(row_buf, rgb_full + cinfo.next_scanline * row_stride,
               (size_t)crop_w * 3);
        jpeg_write_scanlines(&cinfo, &row_buf, 1);
    }

    g_free(row_buf);

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    *out_data = enc_buf;
    *out_len  = (size_t)enc_sz;
    return 0;
}

/* ============================================================
 *  JPEG 像素编码 (含 quality 参数)
 * ============================================================ */

int jpeg_encode_pixels_with_quality(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                    int w, int h, int cw, int ch,
                                    const uint8_t *jpeg_head, size_t jpeg_head_len,
                                    int quality, int include_head,
                                    uint8_t **out_data, size_t *out_len)
{
    if (!y || !cb || !cr || !jpeg_head || jpeg_head_len == 0 || !out_data || !out_len)
        return -1;

    (void)include_head;  /* 统一使用编码器产出的完整 JPEG */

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

    ccinfo.num_components    = 3;
    ccinfo.input_components  = 3;
    ccinfo.in_color_space    = JCS_YCbCr;

    jpeg_set_defaults(&ccinfo);

    /* 用原始图像的采样因子覆盖默认值 */
    ccinfo.max_h_samp_factor = dcinfo.max_h_samp_factor;
    ccinfo.max_v_samp_factor = dcinfo.max_v_samp_factor;
    for (int i = 0; i < dcinfo.num_components; i++) {
        ccinfo.comp_info[i].h_samp_factor = dcinfo.comp_info[i].h_samp_factor;
        ccinfo.comp_info[i].v_samp_factor = dcinfo.comp_info[i].v_samp_factor;
    }
    ccinfo.image_width      = (JDIMENSION)w;
    ccinfo.image_height     = (JDIMENSION)h;
    ccinfo.input_components = 3;
    ccinfo.in_color_space   = JCS_YCbCr;
    ccinfo.raw_data_in      = TRUE;
    ccinfo.progressive_mode = FALSE;

    jpeg_set_quality(&ccinfo, quality, TRUE);

    jpeg_start_compress(&ccinfo, TRUE);

    int max_v_samp    = ccinfo.max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;
    int y_row_stride  = ccinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = ccinfo.comp_info[1].width_in_blocks * DCTSIZE;
    int cb_samp       = ccinfo.comp_info[1].v_samp_factor;

    size_t y_buf_sz  = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_sz = (size_t)lines_per_mcu * cb_row_stride;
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

    return 0;
}

/* ============================================================
 *  DCT 系数数据结构
 * ============================================================ */

dct_coeff_t *dct_coeff_create(const int blocks_w[3], const int blocks_h[3])
{
    dct_coeff_t *dct = calloc(1, sizeof(dct_coeff_t));
    if (!dct) return NULL;

    for (int c = 0; c < 3; c++) {
        dct->blocks_w[c] = blocks_w[c];
        dct->blocks_h[c] = blocks_h[c];
        size_t nblocks = (size_t)blocks_w[c] * blocks_h[c];
        if (nblocks > 0) {
            dct->coeffs[c] = malloc(nblocks * 64 * sizeof(int16_t));
            if (!dct->coeffs[c]) {
                for (int k = 0; k < c; k++) free(dct->coeffs[k]);
                free(dct);
                return NULL;
            }
        }
    }
    return dct;
}

void dct_coeff_destroy(dct_coeff_t *dct)
{
    if (!dct) return;
    for (int c = 0; c < 3; c++) free(dct->coeffs[c]);
    free(dct);
}

/* ============================================================
 *  JPEG 解码到量化后 DCT 系数
 * ============================================================ */

/**
 * jpeg_decode_to_dct - 将 JPEG 解码为量化后 DCT 系数 (不解码到像素)
 *
 * 使用 jpeg_read_coefficients() 读取 DCT 系数 (熵解码), 通过
 * access_virt_barray 逐块复制到 dct_coeff_t。完全不经过 IDCT。
 */
int jpeg_decode_to_dct(const uint8_t *data, size_t data_len, dct_coeff_t **dct_out)
{
    if (!data || data_len == 0 || !dct_out)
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

    /* 分量数感知: 1=灰度, 3=YCbCr。comp_info/coef_arrays 由 libjpeg 按
     * num_components 分配, 硬编码 3 路访问灰度图会越界读到垃圾指针;
     * 4 分量 (CMYK/YCCK) 无法按 YCbCr 语义处理, 直接拒绝,
     * 由 pipe_decode 的失败路径 (dec_dct=NULL) 兜底。 */
    int ncomp = cinfo.num_components;
    if (ncomp < 1 || ncomp > 3) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jvirt_barray_ptr *coef_arrays = jpeg_read_coefficients(&cinfo);
    if (!coef_arrays) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    int blocks_w[3] = {0, 0, 0}, blocks_h[3] = {0, 0, 0};
    for (int c = 0; c < ncomp; c++) {
        blocks_w[c] = (int)cinfo.comp_info[c].width_in_blocks;
        blocks_h[c] = (int)cinfo.comp_info[c].height_in_blocks;
    }

    dct_coeff_t *dct = dct_coeff_create(blocks_w, blocks_h);
    if (!dct) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 灰度图: dct_coeff_create 对 0 块的路不分配 coeffs (NULL), 此处跳过 */
    for (int c = 0; c < ncomp; c++) {
        JDIMENSION blocks_per_row = cinfo.comp_info[c].width_in_blocks;
        for (JDIMENSION blk_row = 0; blk_row < cinfo.comp_info[c].height_in_blocks; blk_row++) {
            JBLOCKARRAY row_buf = cinfo.mem->access_virt_barray(
                (j_common_ptr)&cinfo, coef_arrays[c], blk_row, 1, FALSE);
            for (JDIMENSION blk_col = 0; blk_col < blocks_per_row; blk_col++) {
                int16_t *dst = &dct->coeffs[c][((size_t)blk_row * blocks_per_row + blk_col) * 64];
                memcpy(dst, row_buf[0][blk_col], 64 * sizeof(JCOEF));
            }
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    *dct_out = dct;
    return 0;
}

/* ============================================================
 *  DCT 系数重新量化 → JPEG 编码 (DCT 域转码)
 * ============================================================ */

/* 暴露 libjpeg-turbo 私有的 jvirt_barray_control 结构 (libjpeg-turbo 1.5.2 jmemmgr.h),
 * 用于向 jpeg_write_coefficients 传递平坦的 DCT 系数缓冲区。
 * 必须以带标签的 struct 定义补全 libjpeg 中的不完整类型声明。 */
struct jvirt_barray_control {
    JBLOCKARRAY mem_buffer;
    JDIMENSION  rows_in_array;
    JDIMENSION  blocksperrow;
    JDIMENSION  maxaccess;
    JDIMENSION  rows_in_mem;
    JDIMENSION  rowsperchunk;
    JDIMENSION  cur_start_row;
    JDIMENSION  first_undef_row;
    boolean     pre_zero;
    boolean     dirty;
    boolean     b_s_open;
    jvirt_barray_ptr next;
};

/**
 * jpeg_requantize_encode_dct - DCT 域重新量化并编码为 JPEG
 *
 * 流程:
 *   1. 从 raw_data 解析编码参数 (采样因子/尺寸/Huffman表)
 *   2. 用新质量 Q 生成新量化表 (jpeg_set_quality, 标准表缩放)
 *   3. 对每个 DCT 块重新量化: new_coef = round(old_coef * old_q[i] / new_q[i])
 *   4. jpeg_write_coefficients 熵编码输出完整 JPEG
 */
int jpeg_requantize_encode_dct(const uint8_t *raw_data, size_t raw_size,
                               const dct_coeff_t *dct, int new_Q,
                               uint8_t **out_data, size_t *out_len)
{
    if (!raw_data || raw_size == 0 || !dct || !out_data || !out_len)
        return -1;

    /* ---- 第1步: 解码源 JPEG 头部, 获取编码参数 ---- */
    struct jpeg_decompress_struct srcinfo;
    struct jpeg_error_mgr         sjerr;
    srcinfo.err = jpeg_std_error(&sjerr);
    jpeg_create_decompress(&srcinfo);
    jpeg_mem_src(&srcinfo, raw_data, raw_size);

    if (jpeg_read_header(&srcinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&srcinfo);
        return -1;
    }

    /* ---- 第2步: 创建压缩对象并复制关键参数 ---- */
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr       jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *outbuf = NULL;
    unsigned long outbuf_size = 0;
    jpeg_mem_dest(&cinfo, &outbuf, &outbuf_size);

    jpeg_copy_critical_parameters(&srcinfo, &cinfo);

    /* libjpeg-turbo 的 jpeg_copy_critical_parameters 不复制采样因子,
     * 需从源解码器显式设置 (与主项目 image_utils.c 相同处理) */
    int max_h = srcinfo.max_h_samp_factor;
    int max_v = srcinfo.max_v_samp_factor;
    /* 输出分量数与源一致 (1=灰度→灰度, 3=YCbCr); 越界分量防御性 clamp
     * (正常流程 CMYK 已在解码端拒绝, 不会流入此处)。
     * comp_info 由 libjpeg 按 num_components 分配, 访问必须以 ncomp 为界 */
    int ncomp = (srcinfo.num_components >= 1 && srcinfo.num_components <= 3)
                ? srcinfo.num_components : 3;
    int h_samp[3] = {1, 1, 1}, v_samp[3] = {1, 1, 1};
    for (int c = 0; c < ncomp; c++) {
        h_samp[c] = srcinfo.comp_info[c].h_samp_factor;
        v_samp[c] = srcinfo.comp_info[c].v_samp_factor;
    }
    cinfo.num_components    = ncomp;
    cinfo.max_h_samp_factor = max_h;
    cinfo.max_v_samp_factor = max_v;
    cinfo.image_width       = srcinfo.image_width;
    cinfo.image_height      = srcinfo.image_height;
    for (int c = 0; c < ncomp; c++) {
        cinfo.comp_info[c].h_samp_factor = h_samp[c];
        cinfo.comp_info[c].v_samp_factor = v_samp[c];
    }

    /* 渐进式处理: copy_critical_parameters 会复制 progressive_mode,
     * 直接用它会导致 jpeg_finish_compress 死循环, 需要显式处理 */
    if (srcinfo.progressive_mode) {
        cinfo.progressive_mode = TRUE;
        cinfo.optimize_coding  = FALSE;
        jpeg_simple_progression(&cinfo);
    } else {
        cinfo.progressive_mode = FALSE;
    }

    /* 复制 Huffman 表 (与源一致, 熵编码更紧凑) */
    for (int i = 0; i < 4; i++) {
        if (srcinfo.dc_huff_tbl_ptrs[i] && cinfo.dc_huff_tbl_ptrs[i]) {
            memcpy(cinfo.dc_huff_tbl_ptrs[i], srcinfo.dc_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
            cinfo.dc_huff_tbl_ptrs[i]->sent_table = FALSE;
        }
        if (srcinfo.ac_huff_tbl_ptrs[i] && cinfo.ac_huff_tbl_ptrs[i]) {
            memcpy(cinfo.ac_huff_tbl_ptrs[i], srcinfo.ac_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
            cinfo.ac_huff_tbl_ptrs[i]->sent_table = FALSE;
        }
    }
    cinfo.restart_interval = srcinfo.restart_interval;

    /* ---- 第3步: 用新质量生成新量化表 ---- */
    jpeg_set_quality(&cinfo, new_Q, TRUE);

    /* ---- 第4步: 重新量化 DCT 系数并填入平坦缓冲区 ---- */
    JBLOCKROW data_bufs[3] = {NULL, NULL, NULL};
    JBLOCKROW *jbrow_ptrs[3] = {NULL, NULL, NULL};
    jvirt_barray_ptr coe[3] = {NULL, NULL, NULL};

    for (int c = 0; c < ncomp; c++) {
        JDIMENSION bw = (JDIMENSION)dct->blocks_w[c];
        JDIMENSION bh = (JDIMENSION)dct->blocks_h[c];

        JDIMENSION padded_bw = bw;
        JDIMENSION padded_bh = bh;
        int h_samp_c = h_samp[c];
        if (padded_bw % (JDIMENSION)h_samp_c != 0)
            padded_bw += (JDIMENSION)h_samp_c - padded_bw % (JDIMENSION)h_samp_c;
        if (padded_bh % (JDIMENSION)max_v != 0)
            padded_bh += (JDIMENSION)max_v - padded_bh % (JDIMENSION)max_v;

        size_t total_blocks = (size_t)padded_bh * padded_bw;
        JBLOCKROW data_buf = calloc(total_blocks, sizeof(JBLOCK));
        if (!data_buf) goto encode_fail;
        data_bufs[c] = data_buf;

        int qindex_src = srcinfo.comp_info[c].quant_tbl_no;
        int qindex_dst = cinfo.comp_info[c].quant_tbl_no;
        JQUANT_TBL *old_q = srcinfo.quant_tbl_ptrs[qindex_src];
        JQUANT_TBL *new_q = cinfo.quant_tbl_ptrs[qindex_dst];

        for (JDIMENSION row = 0; row < bh; row++) {
            for (JDIMENSION col = 0; col < bw; col++) {
                const int16_t *src = &dct->coeffs[c][((size_t)row * bw + col) * 64];
                JCOEF *dst = data_buf[(size_t)row * padded_bw + col];
                for (int i = 0; i < 64; i++) {
                    int qo = old_q ? old_q->quantval[i] : 1;
                    int qn = new_q ? new_q->quantval[i] : 1;
                    if (qn < 1) qn = 1;
                    /* 还原到原始 DCT 域再按新表量化 (四舍五入) */
                    long t = (long)src[i] * qo;
                    long r = t / qn;
                    long rem = t % qn;
                    if (2 * rem >= qn) r += (t >= 0 ? 1 : -1);
                    dst[i] = (JCOEF)r;
                }
            }
        }

        JBLOCKROW *jbrow = malloc((size_t)padded_bh * sizeof(JBLOCKROW));
        if (!jbrow) goto encode_fail;
        jbrow_ptrs[c] = jbrow;
        for (JDIMENSION row = 0; row < padded_bh; row++)
            jbrow[row] = &data_buf[(size_t)row * padded_bw];

        struct jvirt_barray_control *vc = calloc(1, sizeof(struct jvirt_barray_control));
        if (!vc) goto encode_fail;
        vc->mem_buffer      = (JBLOCKARRAY)jbrow;
        vc->blocksperrow    = padded_bw;
        vc->rows_in_array   = padded_bh;
        vc->maxaccess       = max_v;
        vc->rows_in_mem     = padded_bh;
        vc->rowsperchunk    = padded_bh;
        vc->first_undef_row = padded_bh;
        vc->pre_zero        = 1;
        vc->dirty           = 0;
        coe[c] = (jvirt_barray_ptr)vc;
    }

    /* 按 ncomp 串链 (jpeg_write_coefficients 期望 num_components 个虚拟数组) */
    for (int c = ncomp - 1; c > 0; c--)
        coe[c]->next = coe[c - 1];
    coe[0]->next = NULL;

    /* ---- 第5步: 编码 JPEG ---- */
    jpeg_write_coefficients(&cinfo, coe);
    jpeg_finish_compress(&cinfo);

    jpeg_destroy_compress(&cinfo);
    jpeg_destroy_decompress(&srcinfo);

    for (int c = 0; c < 3; c++) {
        free(data_bufs[c]);
        free(jbrow_ptrs[c]);
        free(coe[c]);
    }

    *out_data = outbuf;
    *out_len  = (size_t)outbuf_size;
    return 0;

encode_fail:
    jpeg_destroy_compress(&cinfo);
    jpeg_destroy_decompress(&srcinfo);
    for (int c = 0; c < 3; c++) {
        free(data_bufs[c]);
        free(jbrow_ptrs[c]);
        free(coe[c]);
    }
    free(outbuf);
    return -1;
}
