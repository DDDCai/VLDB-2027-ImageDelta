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

    /* 采样一致性: 本函数的色度缓冲与输出平面均按 comp_info[1] (Cb)
     * 的几何分配, 隐含 Cb/Cr 采样因子相同 (所有标准 4:2:0/4:2:2/4:4:4
     * 均满足)。Cb 与 Cr 不同的非常规 JPEG (如 OpenImages 的 Cr=2x2/
     * Cb=1x1) 会使 Cr 实际解码尺寸 (宽×高各 2 倍) 远超缓冲 → libjpeg
     * 解码越界写破坏堆 (曾致压缩端 SIGABRT: corrupted size vs.
     * prev_size while consolidating), 直接拒绝, 调用方按失败处理
     * (方法回退保留原文件)。与主项目 image_utils.c 同款防护。 */
    if (ncomp == 3 &&
        (cinfo.comp_info[1].h_samp_factor != cinfo.comp_info[2].h_samp_factor ||
         cinfo.comp_info[1].v_samp_factor != cinfo.comp_info[2].v_samp_factor)) {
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
 *  RGB crop: 从全尺寸 (可能 padded) 缓冲取左上 crop_w x crop_h
 *  (恢复端免编码 raw 模式取原始尺寸像素用; 行间连续拷贝)
 * ============================================================ */

int crop_rgb(const uint8_t *src, int src_w, int src_h,
             int crop_w, int crop_h, uint8_t **dst_out)
{
    if (!src || !dst_out || src_w <= 0 || src_h <= 0 ||
        crop_w <= 0 || crop_h <= 0 || crop_w > src_w || crop_h > src_h)
        return -1;

    uint8_t *dst = g_malloc((size_t)crop_w * crop_h * 3);
    if (!dst) return -1;

    for (int y = 0; y < crop_h; y++)
        memcpy(dst + (size_t)y * crop_w * 3,
               src + (size_t)y * src_w * 3,
               (size_t)crop_w * 3);

    *dst_out = dst;
    return 0;
}

/* ============================================================
 *  JPEG 头部提取 (SOI ~ SOS 标记数据结束, 含 SOS 标记本身)
 *  (从 pxdedup/jpeg_utils.c 引入: decode 拆分后 pixel 阶段
 *   需用头部重建 cinfo 做像素重建)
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

        /* 其他标记: 读取长度并跳过 */
        if (pos + 3 >= data_len) return -1;
        uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
        if (seg_len < 2) return -1;
        pos += 2 + seg_len;
    }

    return -1;  /* 未找到 SOS */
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
 *  RGB → JPEG 编码 (使用源 JPEG 头的量化表/采样因子, 恢复端用)
 * ============================================================ */

/**
 * jpeg_encode_from_rgb_with_head - 以源 JPEG 头部参数将 RGB 编码为 JPEG
 *
 * 与 jpeg_encode_from_rgb (估计质量 + 默认参数) 不同, 本函数从
 * jpeg_head (SOI~SOS) 解析出原始量化表 / 采样因子 / Huffman 表 /
 * restart interval 并复用, 保证: 对恢复出的像素 (与原图解码像素一致)
 * 做 DCT+量化后得到与原图相同的量化系数, 解码像素逐位一致 (仅受
 * YCbCr↔RGB 整数转换往返误差影响, 个别系数可能偏移 1)。
 *
 * 渐进式源图按 baseline 编码 (系数相同, 解码像素不变, 仅文件布局不同)。
 * 灰度源图 (num_components=1) 按 RGB 输入转灰度编码 (r=g=b 时精确还原)。
 */
int jpeg_encode_from_rgb_with_head(const uint8_t *rgb_full, int w, int h,
                                   const uint8_t *jpeg_head, size_t jpeg_head_len,
                                   uint8_t **out_data, size_t *out_len)
{
    if (!rgb_full || w <= 0 || h <= 0 || !jpeg_head || jpeg_head_len == 0 ||
        !out_data || !out_len)
        return -1;

    /* 构造假 JPEG: jpeg_head + 假扫描 + EOI, 用于读取编码参数 */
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
    int ncomp = dcinfo.num_components;
    if (ncomp < 1 || ncomp > 3) {
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *enc_buf = NULL;
    unsigned long enc_sz = 0;
    jpeg_mem_dest(&cinfo, &enc_buf, &enc_sz);

    /* RGB 输入 (恢复端像素统一为 RGB); 灰度源走 JCS_GRAYSCALE 输出 */
    cinfo.input_components = 3;
    cinfo.in_color_space   = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    if (ncomp == 1) {
        jpeg_set_colorspace(&cinfo, JCS_GRAYSCALE);
    } else {
        jpeg_set_colorspace(&cinfo, JCS_YCbCr);
    }

    cinfo.image_width  = (JDIMENSION)w;
    cinfo.image_height = (JDIMENSION)h;
    cinfo.progressive_mode = FALSE;   /* 渐进源按 baseline 编码 (系数不变) */
    cinfo.optimize_coding  = FALSE;   /* 使用复制的 Huffman 表 */

    /* 复制源图采样因子 */
    cinfo.max_h_samp_factor = dcinfo.max_h_samp_factor;
    cinfo.max_v_samp_factor = dcinfo.max_v_samp_factor;
    for (int c = 0; c < ncomp; c++) {
        cinfo.comp_info[c].h_samp_factor = dcinfo.comp_info[c].h_samp_factor;
        cinfo.comp_info[c].v_samp_factor = dcinfo.comp_info[c].v_samp_factor;
    }

    /* 复制源图量化表 (关键: 保证量化系数与原图一致)。
     * 注意: 不复制源 Huffman 表 —— 非规范源图 (自定义/损坏优化表) 的
     * DHT 会破坏重编码的熵编码, 且 Huffman 表只影响文件大小、不影响
     * 解码像素, 使用 libjpeg 标准表即可。 */
    for (int i = 0; i < NUM_QUANT_TBLS; i++) {
        if (dcinfo.quant_tbl_ptrs[i] && cinfo.quant_tbl_ptrs[i]) {
            memcpy(cinfo.quant_tbl_ptrs[i], dcinfo.quant_tbl_ptrs[i],
                   sizeof(JQUANT_TBL));
            cinfo.quant_tbl_ptrs[i]->sent_table = FALSE;
        }
    }

    jpeg_start_compress(&cinfo, TRUE);

    size_t row_stride = (size_t)w * 3;
    JSAMPROW row_buf = g_malloc(row_stride);
    if (!row_buf) {
        jpeg_destroy_compress(&cinfo);
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    while (cinfo.next_scanline < cinfo.image_height) {
        memcpy(row_buf, rgb_full + cinfo.next_scanline * row_stride, row_stride);
        jpeg_write_scanlines(&cinfo, &row_buf, 1);
    }

    g_free(row_buf);

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);
    jpeg_destroy_decompress(&dcinfo);
    g_free(fake_jpeg);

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
        jpeg_simple_progression(&cinfo);
    } else {
        cinfo.progressive_mode = FALSE;
    }

    /* 不要复制源 JPEG 的 Huffman 表: 重新量化改变了系数分布, 源图的
     * 优化表可能缺少新数据需要的符号 (例如更长的零游程/新的幅值类别),
     * libjpeg 遇到表中缺失的符号会输出空码, 导致解码端 DC 漂移、码流
     * 损坏 (表现为 Corrupt JPEG data / 极低 PSNR)。
     * 改为按重新量化后的系数统计生成最优 Huffman 表。 */
    cinfo.optimize_coding = TRUE;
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

/* ============================================================
 *  从 DCT 系数重建 RGB 像素 (像素解码阶段用, cheng/mlic 方法)
 *
 *  decode 拆分后 cheng/mlic 不再走 jpeg_decode_to_rgb (全量熵解码),
 *  而是由上游 dct_decode 阶段熵解码出 DCT 系数, 本实现从系数出发
 *  复刻 libjpeg-turbo 1.5.2 的像素重建全链路:
 *    逆量化+IDCT (jddctmgr/jidctint) → 上采样 (jdsample, fancy) →
 *    YCbCr→RGB / 灰度→RGB (jdcolor),
 *  结果与 jpeg_decode_to_rgb (out_color_space=RGB,
 *  do_fancy_upsampling=TRUE) 位级一致。
 * ============================================================ */

/* jinit_inverse_dct 是 libjpeg 导出的符号, jpeglib.h 未声明, 这里补声明 */
void jinit_inverse_dct(struct jpeg_decompress_struct *cinfo);

typedef void (*libjpeg_inverse_DCT_method_ptr)(struct jpeg_decompress_struct *cinfo,
                                               jpeg_component_info *compptr,
                                               JCOEFPTR coef_block,
                                               JSAMPARRAY output_buf,
                                               JDIMENSION output_col);

/* 复刻 libjpeg-turbo 1.5.2 jpegint.h 中 struct jpeg_inverse_dct 的布局 */
struct jpeg_inverse_dct_replica {
    void (*start_pass)(struct jpeg_decompress_struct *cinfo);
    libjpeg_inverse_DCT_method_ptr inverse_DCT[MAX_COMPONENTS];
};

/**
 * jpeg_init_range_limit - 初始化 sample_range_limit 表 (IDCT 输出范围限制用)
 * 对应 libjpeg jdmaster.c prepare_range_limit_table() 的逻辑。
 */
static void jpeg_init_range_limit(struct jpeg_decompress_struct *cinfo)
{
    JSAMPLE *table;
    int i;

    if (cinfo->sample_range_limit != NULL)
        return;

    table = (JSAMPLE *)(*cinfo->mem->alloc_small)(
        (j_common_ptr)cinfo, JPOOL_IMAGE,
        (5 * (MAXJSAMPLE + 1) + CENTERJSAMPLE) * sizeof(JSAMPLE));
    table += (MAXJSAMPLE + 1);      /* 允许负数下标 */
    cinfo->sample_range_limit = table;

    /* 简单表: x < 0 -> 0 */
    memset(table - (MAXJSAMPLE + 1), 0, (MAXJSAMPLE + 1) * sizeof(JSAMPLE));
    /* 简单表: 0 <= x <= MAXJSAMPLE -> x */
    for (i = 0; i <= MAXJSAMPLE; i++)
        table[i] = (JSAMPLE)i;
    table += CENTERJSAMPLE;         /* 指向 IDCT 后表起始 */
    /* IDCT 后表前半: CENTERJSAMPLE..2*(MAXJSAMPLE+1) -> MAXJSAMPLE */
    for (i = CENTERJSAMPLE; i < 2 * (MAXJSAMPLE + 1); i++)
        table[i] = MAXJSAMPLE;
    /* IDCT 后表后半: 前半段 -> 0 */
    memset(table + (2 * (MAXJSAMPLE + 1)), 0,
           (2 * (MAXJSAMPLE + 1) - CENTERJSAMPLE) * sizeof(JSAMPLE));
    /* 后半段: 负值映射回 [0, CENTERJSAMPLE] */
    memcpy(table + (4 * (MAXJSAMPLE + 1) - CENTERJSAMPLE),
           cinfo->sample_range_limit, CENTERJSAMPLE * sizeof(JSAMPLE));
}

/* ============================================================
 *  上采样 (复刻 jdsample.c 1.5.2, do_fancy_upsampling=TRUE 语义)
 * ============================================================ */

typedef enum {
    UP_FULLSIZE,      /* 分量已满分辨率, 直接引用输入行 */
    UP_H2V1_FANCY,    /* 2h1v 三角滤波 */
    UP_H2V1_BOX,      /* 2h1v 盒滤波 (downsampled_width <= 2) */
    UP_H1V2_FANCY,    /* 1h2v 三角滤波 (4:4:0) */
    UP_H2V2_FANCY,    /* 2h2v 三角滤波 */
    UP_H2V2_BOX,      /* 2h2v 盒滤波 (downsampled_width <= 2) */
    UP_INT            /* 整数倍最近邻复制 (jdsample int_upsample) */
} up_method_t;

typedef struct {
    up_method_t  method;
    int          h_expand, v_expand;   /* UP_INT 用 */
    const uint8_t *plane;              /* 分量平面 (dh 行, 每行 stride 字节) */
    int          stride;
    int          dw, dh;               /* downsampled 尺寸 */
} up_comp_t;

/* 生成 up 输出的第 out_y 行 (全分辨率, out_w 字节), 写入 scratch 或直接返回平面行 */
static void upsample_row(const up_comp_t *up, int out_y, int out_w,
                         int *colsum_scratch, uint8_t *scratch, uint8_t **row_out)
{
    const uint8_t *in_row;

    switch (up->method) {
    case UP_FULLSIZE:
        *row_out = (uint8_t *)(up->plane + (size_t)out_y * up->stride);
        return;

    case UP_H2V1_BOX: {
        /* 盒滤波: 2 倍水平最近邻复制, 垂直 1:1 (h2v1_upsample) */
        in_row = up->plane + (size_t)out_y * up->stride;
        for (int x = 0; x < out_w; x++)
            scratch[x] = in_row[x >> 1];
        break;
    }

    case UP_H2V2_BOX: {
        /* 盒滤波: 2 倍水平最近邻复制, 垂直两行同源 (h2v2_upsample) */
        in_row = up->plane + (size_t)(out_y >> 1) * up->stride;
        for (int x = 0; x < out_w; x++)
            scratch[x] = in_row[x >> 1];
        break;
    }

    case UP_INT: {
        in_row = up->plane + (size_t)(out_y / up->v_expand) * up->stride;
        for (int x = 0; x < out_w; x++)
            scratch[x] = in_row[x / up->h_expand];
        break;
    }

    case UP_H1V2_FANCY: {
        /* 垂直三角滤波: thiscolsum = 3*cur + adj, 输出 = (sum + 1) >> 2
         * (jdsample.c h1v2_fancy_upsample; 边缘行由上下文机制镜像) */
        int r = out_y >> 1;
        const uint8_t *in0 = up->plane + (size_t)r * up->stride;
        const uint8_t *in1 = (out_y & 1) ? in0 + (r + 1 < up->dh ?  up->stride : 0)
                                         : in0 - (r > 0           ?  up->stride : 0);
        for (int x = 0; x < out_w; x++)
            scratch[x] = (uint8_t)((in0[x] * 3 + in1[x] + 1) >> 2);
        break;
    }

    case UP_H2V1_FANCY: {
        /* 水平三角滤波 (jdsample.c h2v1_fancy_upsample): 偶数输出
         * 3/4 自身 + 1/4 左邻, 奇数输出 3/4 自身 + 1/4 右邻, 有序
         * dither 舍入 (+1/+2); 边缘复刻 libjpeg 特例 (自复制精确等价) */
        in_row = up->plane + (size_t)(out_y) * up->stride;
        for (int j = 0; j < up->dw; j++) {
            int left  = (j > 0)              ? in_row[j - 1] : in_row[j];
            int right = (j + 1 < up->dw)     ? in_row[j + 1] : in_row[j];
            int o = j << 1;
            if (o     < out_w) scratch[o]     = (uint8_t)((in_row[j] * 3 + left  + 1) >> 2);
            if (o + 1 < out_w) scratch[o + 1] = (uint8_t)((in_row[j] * 3 + right + 2) >> 2);
        }
        break;
    }

    case UP_H2V2_FANCY: {
        /* 水平+垂直三角滤波 (jdsample.c h2v2_fancy_upsample): colsum =
         * 3*cur + adj (adj 为上/下相邻输入行, 边缘镜像); 偶数输出
         * 3/4 自身 + 1/4 左邻 (+8 舍入), 奇数输出 3/4 自身 + 1/4 右邻
         * (+7 舍入); 边缘复刻 libjpeg 特例 (4*colsum 等价于邻项=自身) */
        int r = out_y >> 1;
        const uint8_t *in0 = up->plane + (size_t)r * up->stride;
        const uint8_t *in1 = (out_y & 1) ? in0 + (r + 1 < up->dh ?  up->stride : 0)
                                         : in0 - (r > 0           ?  up->stride : 0);
        for (int j = 0; j < up->dw; j++)
            colsum_scratch[j] = in0[j] * 3 + in1[j];
        for (int j = 0; j < up->dw; j++) {
            int prev = (j > 0)           ? colsum_scratch[j - 1] : colsum_scratch[j];
            int next = (j + 1 < up->dw)  ? colsum_scratch[j + 1] : colsum_scratch[j];
            int o = j << 1;
            if (o     < out_w) scratch[o]     = (uint8_t)((colsum_scratch[j] * 3 + prev + 8) >> 4);
            if (o + 1 < out_w) scratch[o + 1] = (uint8_t)((colsum_scratch[j] * 3 + next + 7) >> 4);
        }
        break;
    }

    default:
        memset(scratch, 0, (size_t)out_w);
        break;
    }

    *row_out = scratch;
}

/* ============================================================
 *  颜色转换 (复刻 jdcolor.c 1.5.2)
 * ============================================================ */

#define RC_SCALEBITS 16
#define RC_ONE_HALF  ((int32_t)1 << (RC_SCALEBITS - 1))
#define RC_FIX(x)    ((int32_t)((x) * 65536 + 0.5))

typedef struct {
    int32_t crr_tab[256];   /* Cr => R */
    int32_t cbb_tab[256];   /* Cb => B */
    int32_t cbg_tab[256];   /* Cb => G (含 ONE_HALF 舍入) */
    int32_t crg_tab[256];   /* Cr => G */
} ycc_rgb_tables_t;

static void build_ycc_rgb_tables(ycc_rgb_tables_t *t)
{
    for (int i = 0; i < 256; i++) {
        int32_t x = (int32_t)(i - CENTERJSAMPLE);
        /* Cr=>R 值为 1.40200 * x 的最近整数 */
        t->crr_tab[i] = (int32_t)((RC_FIX(1.40200) * x + RC_ONE_HALF) >> RC_SCALEBITS);
        /* Cb=>B 值为 1.77200 * x 的最近整数 */
        t->cbb_tab[i] = (int32_t)((RC_FIX(1.77200) * x + RC_ONE_HALF) >> RC_SCALEBITS);
        /* Cr=>G 为放大定标后的 -0.71414 * x */
        t->crg_tab[i] = (-RC_FIX(0.71414)) * x;
        /* Cb=>G 为放大定标后的 -0.34414 * x + ONE_HALF (G 求和后右移即含舍入) */
        t->cbg_tab[i] = (-RC_FIX(0.34414)) * x + RC_ONE_HALF;
    }
}

static inline uint8_t clamp255(int v)
{
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* 一行 YCbCr(全分辨率三平面行) → RGB; range_limit 直接下标访问的
 * 定义域 ([-256, 639]) 内 clamp 与 libjpeg 表查值逐位等价 */
static void ycc_rgb_row(const uint8_t *y_row, const uint8_t *cb_row,
                        const uint8_t *cr_row, const ycc_rgb_tables_t *t,
                        uint8_t *rgb, int w)
{
    for (int x = 0; x < w; x++) {
        int y  = y_row[x];
        int cb = cb_row[x];
        int cr = cr_row[x];
        rgb[x * 3 + 0] = clamp255(y + t->crr_tab[cr]);
        rgb[x * 3 + 1] = clamp255(y + ((t->cbg_tab[cb] + t->crg_tab[cr]) >> RC_SCALEBITS));
        rgb[x * 3 + 2] = clamp255(y + t->cbb_tab[cb]);
    }
}

/* 一行灰度 → RGB (jdcolor gray_rgb_convert: r=g=b=y) */
static void gray_rgb_row(const uint8_t *y_row, uint8_t *rgb, int w)
{
    for (int x = 0; x < w; x++) {
        rgb[x * 3 + 0] = y_row[x];
        rgb[x * 3 + 1] = y_row[x];
        rgb[x * 3 + 2] = y_row[x];
    }
}

/**
 * jpeg_decode_rgb_from_dct_coeffs - 从 dct_coeff_t 缓冲重建全分辨率 RGB
 *
 * 供 pixel_decode 阶段使用 (cheng/mlic 方法): DCT 系数由上游 dct_decode
 * 阶段熵解码产出, 本函数用 jpeg_head 重建 cinfo 后逐块逆量化+IDCT,
 * 再按 libjpeg (do_fancy_upsampling=TRUE, out_color_space=RGB) 的
 * 上采样与颜色转换语义重建 RGB, 与 jpeg_decode_to_rgb 位级一致。
 *
 * @cinfo:        JPEG 解码器 (须已调用 jpeg_read_header)
 * @dct:          DCT 系数 (熵解码产物)
 * @rgb_out:      [输出] RGB (w*h*3 连续存储, 需 g_free 释放)
 * @w_out/@h_out: [输出] 图像尺寸
 * 返回:          0 成功, -1 失败
 */
int jpeg_decode_rgb_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                    const dct_coeff_t *dct,
                                    uint8_t **rgb_out, int *w_out, int *h_out)
{
    if (!cinfo || !dct || !rgb_out || !w_out || !h_out)
        return -1;

    int ncomp = cinfo->num_components;
    if (ncomp < 1 || ncomp > 3)
        return -1;

    /* 1. IDCT 输出范围限制表 + 手动 latch 量化表 (transcode 场景) */
    jpeg_init_range_limit(cinfo);
    for (int ci = 0; ci < ncomp; ci++) {
        jpeg_component_info *compptr = &cinfo->comp_info[ci];
        if (compptr->quant_table == NULL
            && compptr->quant_tbl_no >= 0
            && compptr->quant_tbl_no < NUM_QUANT_TBLS
            && cinfo->quant_tbl_ptrs[compptr->quant_tbl_no] != NULL) {
            JQUANT_TBL *qtbl = (JQUANT_TBL *)(*cinfo->mem->alloc_small)(
                (j_common_ptr)cinfo, JPOOL_IMAGE, sizeof(JQUANT_TBL));
            memcpy(qtbl, cinfo->quant_tbl_ptrs[compptr->quant_tbl_no],
                   sizeof(JQUANT_TBL));
            compptr->quant_table = qtbl;
        }
    }

    /* 2. IDCT 引擎 */
    if (cinfo->idct == NULL) {
        jinit_inverse_dct(cinfo);
        ((struct jpeg_inverse_dct_replica *)cinfo->idct)->start_pass(cinfo);
    }

    int width  = (int)cinfo->output_width;
    int height = (int)cinfo->output_height;
    if (width == 0)  width  = (int)cinfo->image_width;
    if (height == 0) height = (int)cinfo->image_height;
    if (width <= 0 || height <= 0)
        return -1;

    /* 3. 输出 RGB */
    uint8_t *rgb = malloc((size_t)width * height * 3);
    if (!rgb)
        return -1;

    /* 4. 逐分量: 选上采样方法 (复刻 jinit_upsampler 选择逻辑) 并 IDCT
     *    全部分量块到分量平面 (行步长为块对齐, 仅有效区被写/读) */
    const struct jpeg_inverse_dct_replica *idct =
        (const struct jpeg_inverse_dct_replica *)cinfo->idct;

    up_comp_t ups[3];
    uint8_t *planes[3] = { NULL, NULL, NULL };

    for (int c = 0; c < ncomp; c++) {
        jpeg_component_info *compptr = &cinfo->comp_info[c];
        int h_samp = compptr->h_samp_factor;
        int v_samp = compptr->v_samp_factor;
        int max_h  = cinfo->max_h_samp_factor;
        int max_v  = cinfo->max_v_samp_factor;
        int dw = (int)compptr->downsampled_width;
        int dh = (int)compptr->downsampled_height;
        int stride = (int)compptr->width_in_blocks * DCTSIZE;

        ups[c].plane  = NULL;
        ups[c].stride = stride;
        ups[c].dw     = dw;
        ups[c].dh     = dh;

        /* 上采样方法选择 (1.5.2 jinit_upsampler; do_fancy 恒 TRUE) */
        if (h_samp == max_h && v_samp == max_v) {
            ups[c].method = UP_FULLSIZE;
        } else if (h_samp * 2 == max_h && v_samp == max_v) {
            ups[c].method = (dw > 2) ? UP_H2V1_FANCY : UP_H2V1_BOX;
        } else if (h_samp == max_h && v_samp * 2 == max_v) {
            ups[c].method = UP_H1V2_FANCY;
        } else if (h_samp * 2 == max_h && v_samp * 2 == max_v) {
            ups[c].method = (dw > 2) ? UP_H2V2_FANCY : UP_H2V2_BOX;
        } else if (max_h % h_samp == 0 && max_v % v_samp == 0) {
            ups[c].method   = UP_INT;
            ups[c].h_expand = max_h / h_samp;
            ups[c].v_expand = max_v / v_samp;
        } else {
            free(rgb);
            return -1;  /* libjpeg 对不可处理的采样因子 ERREXIT */
        }

        /* 分量平面: dh 行 x 块对齐步长; 有效区 (dw x dh) 由 IDCT 逐块填充,
         * 上采样只读有效区, 无需清零 */
        planes[c] = malloc((size_t)stride * dh);
        if (!planes[c]) {
            for (int k = 0; k < c; k++) free(planes[k]);
            free(rgb);
            return -1;
        }
        ups[c].plane = planes[c];
    }

    {
        JSAMPLE tmp_block[DCTSIZE][DCTSIZE];
        JSAMPROW tmp_rows[DCTSIZE];
        for (int i = 0; i < DCTSIZE; i++)
            tmp_rows[i] = tmp_block[i];

        for (int c = 0; c < ncomp; c++) {
            jpeg_component_info *compptr = &cinfo->comp_info[c];
            JDIMENSION blocks_per_row = compptr->width_in_blocks;
            JDIMENSION blocks_per_col = compptr->height_in_blocks;
            uint8_t *plane = planes[c];
            int dw = ups[c].dw;
            int dh = ups[c].dh;

            for (JDIMENSION blk_row = 0; blk_row < blocks_per_col; blk_row++) {
                for (JDIMENSION blk_col = 0; blk_col < blocks_per_row; blk_col++) {
                    JCOEFPTR block = (JCOEFPTR)&dct->coeffs[c]
                        [((size_t)blk_row * blocks_per_row + blk_col) * 64];
                    idct->inverse_DCT[c](cinfo, compptr, block, tmp_rows, 0);

                    int px = (int)blk_col * DCTSIZE;
                    int py = (int)blk_row * DCTSIZE;
                    int copy_w = DCTSIZE, copy_h = DCTSIZE;
                    if (px + copy_w > dw) copy_w = dw - px;
                    if (py + copy_h > dh) copy_h = dh - py;
                    if (copy_w <= 0 || copy_h <= 0)
                        continue;

                    for (int r = 0; r < copy_h; r++) {
                        memcpy(plane + (size_t)(py + r) * ups[c].stride + px,
                               tmp_block[r], (size_t)copy_w);
                    }
                }
            }
        }
    }

    /* 5. 逐输出行: 上采样 → 颜色转换 */
    ycc_rgb_tables_t tables;
    if (ncomp >= 2)
        build_ycc_rgb_tables(&tables);

    uint8_t *scratch[3] = { NULL, NULL, NULL };
    int     *colsum     = NULL;
    int max_dw = 0;
    for (int c = 0; c < ncomp; c++) {
        if (ups[c].method != UP_FULLSIZE) {
            scratch[c] = malloc((size_t)width);
            if (!scratch[c]) {
                for (int k = 0; k < 3; k++) { free(scratch[k]); free(planes[k]); }
                free(rgb);
                return -1;
            }
            if (ups[c].dw > max_dw)
                max_dw = ups[c].dw;
        }
    }
    if (max_dw > 0) {
        colsum = malloc((size_t)max_dw * sizeof(int));
        if (!colsum) {
            for (int c = 0; c < 3; c++) { free(scratch[c]); free(planes[c]); }
            free(rgb);
            return -1;
        }
    }

    for (int y = 0; y < height; y++) {
        uint8_t *rows[3];
        for (int c = 0; c < ncomp; c++)
            upsample_row(&ups[c], y, width, colsum, scratch[c], &rows[c]);

        if (ncomp >= 2)
            ycc_rgb_row(rows[0], rows[1], rows[2], &tables,
                        rgb + (size_t)y * width * 3, width);
        else
            gray_rgb_row(rows[0], rgb + (size_t)y * width * 3, width);
    }

    /* 6. 清理 */
    for (int c = 0; c < 3; c++) {
        free(scratch[c]);
        free(planes[c]);
    }
    free(colsum);

    *rgb_out = rgb;
    *w_out   = width;
    *h_out   = height;
    return 0;
}
