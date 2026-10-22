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
 *  像素模型支持判定
 *
 *  image_t 是 "Y 全尺寸 + Cb/Cr 共用同一色度尺寸" 的三平面模型, 故只
 *  接受 1/3 分量且 3 分量时 Cb/Cr 采样因子一致:
 *    - 4 分量 (CMYK/YCCK) 无 YCbCr 语义, raw_data_out 下 libjpeg 按
 *      num_components 索引行指针数组, 只给 3 路会越界写;
 *    - Cb/Cr 采样不一致 (如 Y=2x2 / Cb=1x1 / Cr=2x2) 时, libjpeg 按各
 *      分量自身宽度写行缓冲, 而 cr_buf 是按 Cb 尺寸分配的 → 越界写并
 *      破坏堆 (实测该变体在后续 free 时 abort)。
 *  不可支持的图由压缩端回退保留原 JPEG; bench 侧按 "解码器不支持的
 *  变体" 跳过, 不计为流水线失败。
 * ============================================================ */
static int jpeg_planes_supported(const struct jpeg_decompress_struct *cinfo)
{
    if (cinfo->num_components < 1 || cinfo->num_components > 3)
        return 0;
    if (cinfo->num_components == 3 &&
        (cinfo->comp_info[1].h_samp_factor != cinfo->comp_info[2].h_samp_factor ||
         cinfo->comp_info[1].v_samp_factor != cinfo->comp_info[2].v_samp_factor))
        return 0;
    return 1;
}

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

    /* 三平面模型只支持 1/3 分量且 Cb/Cr 采样一致 (详见上方判定注释);
     * decode 失败后条目流转到 write 阶段自动回退保留原始 JPEG。 */
    if (!jpeg_planes_supported(&cinfo)) {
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

/* ============================================================
 *  DCT 系数数据结构 (与 recompress/jpeg_utils.c 同布局)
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
 *  JPEG 解码到量化后 DCT 系数 (仅熵解码, 不经过 IDCT)
 * ============================================================ */

/**
 * jpeg_decode_to_dct - 将 JPEG 解码为量化后 DCT 系数 (不解码到像素)
 *
 * 使用 jpeg_read_coefficients() 读取 DCT 系数 (熵解码), 通过
 * access_virt_barray 逐块复制到 dct_coeff_t。decode 拆分后由
 * dct_decode 阶段调用, 熵解码只在此执行一次。
 */
int jpeg_decode_to_dct(const uint8_t *data, size_t data_len,
                       const char *filepath, dct_coeff_t **dct_out)
{
    if (!data || data_len == 0 || !dct_out)
        return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, data_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[pipe_dct_decode] JPEG 头部解析失败: %s\n",
                filepath ? filepath : "?");
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数感知: 1=灰度, 3=YCbCr。comp_info/coef_arrays 由 libjpeg 按
     * num_components 分配, 硬编码 3 路访问灰度图会越界读到垃圾指针;
     * 4 分量 (CMYK/YCCK) 无法按 YCbCr 语义处理, 直接拒绝 (对齐主项目
     * src/pipe_decode.c)。失败经 pipe_decode 的 decode_failed 标记兜底:
     * 下游 fp/dedup/compress 静默空走, write 回退保留原图。 */
    int ncomp = cinfo.num_components;
    if (ncomp < 1 || ncomp > 3) {
        fprintf(stderr, "[pipe_dct_decode] 不支持的分量数 %d (仅支持灰度/YCbCr), 跳过: %s\n",
                ncomp, filepath ? filepath : "?");
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    /* Cb/Cr 采样因子不一致: 三平面模型无法表示 (色度共用尺寸), 且像素
     * 重建会越界写, 与 4 分量同处理 —— 回退保留原图 */
    if (!jpeg_planes_supported(&cinfo)) {
        fprintf(stderr, "[pipe_dct_decode] Cb/Cr 采样因子不一致 (不支持的变体), 跳过: %s\n",
                filepath ? filepath : "?");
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
        fprintf(stderr, "[pipe_dct_decode] DCT 系数缓冲分配失败: %s\n",
                filepath ? filepath : "?");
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
 *  从 DCT 系数重建不上采样 YCbCr 平面 (像素解码阶段用)
 *
 *  仿主项目 src/common/image_utils.c jpeg_decode_pixels_impl:
 *  手动初始化 libjpeg 导出的 IDCT 引擎 (jinit_inverse_dct),
 *  逐块逆量化+IDCT, 结果与 raw_data_out 模式 (jpeg_decode_to_pixels)
 *  位级一致——熵解码已由上游 dct_decode 阶段完成, 此处不重复。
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

/**
 * jpeg_prepare_idct_engine - 补齐 transcode (read_coefficients) 模式的 IDCT 前置
 *
 * 只经 jpeg_read_header / jpeg_read_coefficients 的 cinfo 既未初始化
 * sample_range_limit 表, 也未 latch 各分量量化表、未创建 IDCT 引擎,
 * 直接逐块 IDCT 会输出常量。此处复刻 jdmaster.c prepare_range_limit_table、
 * jdinput.c latch_quant_tables 与 jdmaster.c master_selection 的 IDCT 初始化。
 */
static void jpeg_prepare_idct_engine(struct jpeg_decompress_struct *cinfo)
{
    /* 1. IDCT 输出范围限制表 (transcode 模式不会自动初始化) */
    jpeg_init_range_limit(cinfo);

    /* 2. 手动 latch 各分量量化表: 未经历熵解码时 quant_table 为 NULL,
     *    IDCT start_pass 会跳过构建反量化乘数表 (乘数表保持全零,
     *    输出恒为 CENTERJSAMPLE)。 */
    for (int ci = 0; ci < cinfo->num_components; ci++) {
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

    /* 3. IDCT 引擎: jinit_inverse_dct 是 libjpeg 导出的符号 */
    if (cinfo->idct == NULL) {
        jinit_inverse_dct(cinfo);
        ((struct jpeg_inverse_dct_replica *)cinfo->idct)->start_pass(cinfo);
    }
}

/**
 * jpeg_decode_pixels_from_dct_coeffs - 从 dct_coeff_t 缓冲重建不上采样 YCbCr 平面
 *
 * 供 pixel_decode 阶段使用: DCT 系数由上游 dct_decode 阶段以 dct_coeff_t
 * 形式传递 (熵解码已完成一次), 本函数用 jpeg_head 重建 cinfo 后逐块
 * 逆量化+IDCT, 系数直接读 dct->coeffs, 不再触碰虚拟数组。
 *
 * @cinfo:        JPEG 解码器 (须已调用 jpeg_read_header, quant 表/comp_info 就绪)
 * @dct:          DCT 系数 (熵解码产物, 与 jpeg_read_coefficients 输出逐位一致)
 * @image_out:    [输出] YCbCr 像素 (需用 image_destroy 释放)
 * 返回:          0 成功, -1 失败
 */
int jpeg_decode_pixels_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                       const dct_coeff_t *dct,
                                       image_t **image_out)
{
    if (!cinfo || !dct || !image_out)
        return -1;

    /* 与 jpeg_decode_to_pixels 同口径: 三平面模型不支持的变体直接拒绝
     * (正常流程在 dct_decode 阶段已拦下, 此处为防御性检查) */
    if (!jpeg_planes_supported(cinfo))
        return -1;

    /* 1. IDCT 前置 (范围限制表 / 量化表 latch / IDCT 引擎) */
    jpeg_prepare_idct_engine(cinfo);

    /* 2. 分配输出图像 (与 jpeg_decode_to_pixels 的 raw_data_out 一致:
     *    不上采样色度, chroma 为 downsampled 尺寸, 灰度图为 0) */
    int width  = (int)cinfo->output_width;
    int height = (int)cinfo->output_height;
    if (width == 0)  width  = (int)cinfo->image_width;
    if (height == 0) height = (int)cinfo->image_height;
    int chroma_width  = (cinfo->num_components >= 2)
                        ? (int)cinfo->comp_info[1].downsampled_width : 0;
    int chroma_height = (cinfo->num_components >= 2)
                        ? (int)cinfo->comp_info[1].downsampled_height : 0;
    int ncomp = (cinfo->num_components >= 1 && cinfo->num_components <= 3)
                ? cinfo->num_components : 1;

    image_t *img = image_create(width, height, chroma_width, chroma_height, ncomp);
    if (!img)
        return -1;

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;

    uint8_t *planes[3];
    planes[0] = img->data;
    planes[1] = (ncomp >= 2) ? img->data + y_size : NULL;
    planes[2] = (ncomp >= 2) ? img->data + y_size + cb_size : NULL;

    const int plane_w[3] = { width, chroma_width, chroma_width };
    const int plane_h[3] = { height, chroma_height, chroma_height };

    /* 5. 逐块逆量化+IDCT */
    JSAMPLE tmp_block[DCTSIZE][DCTSIZE];
    JSAMPROW tmp_rows[DCTSIZE];
    for (int i = 0; i < DCTSIZE; i++)
        tmp_rows[i] = tmp_block[i];

    const struct jpeg_inverse_dct_replica *idct =
        (const struct jpeg_inverse_dct_replica *)cinfo->idct;

    for (int c = 0; c < ncomp; c++) {
        jpeg_component_info *compptr = &cinfo->comp_info[c];
        JDIMENSION blocks_per_row = compptr->width_in_blocks;
        JDIMENSION blocks_per_col = compptr->height_in_blocks;
        uint8_t *plane = planes[c];
        int pw = plane_w[c];
        int ph = plane_h[c];

        for (JDIMENSION blk_row = 0; blk_row < blocks_per_col; blk_row++) {
            for (JDIMENSION blk_col = 0; blk_col < blocks_per_row; blk_col++) {
                JCOEFPTR block = (JCOEFPTR)&dct->coeffs[c]
                    [((size_t)blk_row * blocks_per_row + blk_col) * 64];
                idct->inverse_DCT[c](cinfo, compptr, block, tmp_rows, 0);

                int px = (int)blk_col * DCTSIZE;
                int py = (int)blk_row * DCTSIZE;
                int copy_w = DCTSIZE, copy_h = DCTSIZE;
                if (px + copy_w > pw) copy_w = pw - px;
                if (py + copy_h > ph) copy_h = ph - py;
                if (copy_w <= 0 || copy_h <= 0)
                    continue;

                for (int r = 0; r < copy_h; r++) {
                    memcpy(plane + (size_t)(py + r) * pw + px,
                           tmp_block[r], (size_t)copy_w);
                }
            }
        }
    }

    *image_out = img;
    return 0;
}

/* ============================================================
 *  按区域解码 (恢复端按需取源块)
 * ============================================================ */

/**
 * jpeg_decode_regions - 只解出请求区域内的像素, 不做整帧 IDCT
 *
 * 恢复端从源 cmp 的 kept_jpeg (或回退源 jpg) 中取回 non-kept 块时,
 * 往往只需源图上的少数几个 50x50 区域。熵解码无法在 scan 内跳过, 故
 * 整帧熵解码仍执行一次 (jpeg_read_coefficients), 但每个请求只对覆盖其
 * 像素范围的 8x8 DCT 块做逆量化+IDCT, 结果直接写入调用方给的目标位置:
 * 相比整帧像素解码 (jpeg_decode_to_pixels) 省掉无关块的 IDCT、中间行
 * 缓冲与整平面拷贝, 输出像素与 jpeg_decode_pixels_from_dct_coeffs 一致。
 *
 * 请求区域不必与 8x8 DCT 块对齐 (50x50 块 = 6个8 + 2), 覆盖区域所需的
 * DCT 块集合由 (src_x, src_y, w, h) 推导; 源平面边界处 w/h 自动收缩,
 * 目标位置不做边界检查 (调用方保证落点在目标平面内)。
 *
 * @skipped_out: [可选] 因分量不存在/区域越界而未能写入的区域数
 * 返回:          0 = 已处理全部请求 (含被跳过的); -1 = JPEG 解码失败
 *                (此时未写入任何像素, 调用方可回退其他源)
 */
int jpeg_decode_regions(const uint8_t *data, size_t data_len,
                        const jpeg_region_t *regions, int nregions,
                        int *skipped_out)
{
    if (skipped_out) *skipped_out = 0;
    if (!data || data_len == 0 || !regions || nregions <= 0)
        return (nregions <= 0) ? 0 : -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, data_len);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 分量数感知: 1=灰度, 3=YCbCr; 4 分量 (CMYK/YCCK) 无 YCbCr 语义, 拒绝 */
    int ncomp = cinfo.num_components;
    if (ncomp < 1 || ncomp > 3) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* 整帧熵解码 (仅熵解码, 不做 IDCT/色彩转换) */
    jvirt_barray_ptr *coef_arrays = jpeg_read_coefficients(&cinfo);
    if (!coef_arrays) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jpeg_prepare_idct_engine(&cinfo);

    const struct jpeg_inverse_dct_replica *idct =
        (const struct jpeg_inverse_dct_replica *)cinfo.idct;

    /* 各分量平面尺寸 (与 jpeg_decode_to_pixels 的 raw 模式一致:
     * Y = 图像尺寸, 色度 = downsampled 尺寸) */
    int plane_w[3] = { (int)cinfo.image_width,  0, 0 };
    int plane_h[3] = { (int)cinfo.image_height, 0, 0 };
    for (int c = 1; c < ncomp; c++) {
        plane_w[c] = (int)cinfo.comp_info[c].downsampled_width;
        plane_h[c] = (int)cinfo.comp_info[c].downsampled_height;
    }

    JSAMPLE tmp_block[DCTSIZE][DCTSIZE];
    JSAMPROW tmp_rows[DCTSIZE];
    for (int i = 0; i < DCTSIZE; i++)
        tmp_rows[i] = tmp_block[i];

    int skipped = 0;
    for (int i = 0; i < nregions; i++) {
        const jpeg_region_t *r = &regions[i];
        int c = r->component;
        if (c < 0 || c >= ncomp || !r->dst || r->w <= 0 || r->h <= 0) {
            skipped++;
            continue;
        }

        int sx = r->src_x, sy = r->src_y;
        int w  = r->w,     h  = r->h;
        if (sx < 0 || sy < 0 || sx >= plane_w[c] || sy >= plane_h[c]) {
            skipped++;
            continue;
        }
        if (w > plane_w[c] - sx) w = plane_w[c] - sx;
        if (h > plane_h[c] - sy) h = plane_h[c] - sy;

        /* 覆盖 [sx, sx+w) x [sy, sy+h) 的 8x8 DCT 块范围 */
        jpeg_component_info *compptr = &cinfo.comp_info[c];
        int bc0 = sx / DCTSIZE, bc1 = (sx + w - 1) / DCTSIZE;
        int br0 = sy / DCTSIZE, br1 = (sy + h - 1) / DCTSIZE;
        if (bc1 > (int)compptr->width_in_blocks  - 1)
            bc1 = (int)compptr->width_in_blocks  - 1;
        if (br1 > (int)compptr->height_in_blocks - 1)
            br1 = (int)compptr->height_in_blocks - 1;
        if (bc0 > bc1 || br0 > br1) {
            skipped++;
            continue;
        }

        for (int br = br0; br <= br1; br++) {
            JBLOCKARRAY row_buf = cinfo.mem->access_virt_barray(
                (j_common_ptr)&cinfo, coef_arrays[c], (JDIMENSION)br, 1, FALSE);
            if (!row_buf) continue;

            int py0 = br * DCTSIZE, py1 = py0 + DCTSIZE;
            if (py0 < sy)     py0 = sy;
            if (py1 > sy + h) py1 = sy + h;
            if (py0 >= py1) continue;

            for (int bc = bc0; bc <= bc1; bc++) {
                int px0 = bc * DCTSIZE, px1 = px0 + DCTSIZE;
                if (px0 < sx)     px0 = sx;
                if (px1 > sx + w) px1 = sx + w;
                if (px0 >= px1) continue;

                idct->inverse_DCT[c](&cinfo, compptr, row_buf[0][bc], tmp_rows, 0);

                int nbytes = px1 - px0;
                int col_in = px0 - bc * DCTSIZE;   /* 8x8 块内列偏移 */
                int x_in   = px0 - sx;             /* 请求区域内列偏移 */
                for (int y = py0; y < py1; y++) {
                    memcpy(r->dst + (size_t)(r->dst_y + (y - sy)) * r->dst_stride
                                   + (r->dst_x + x_in),
                           tmp_block[y - br * DCTSIZE] + col_in, (size_t)nbytes);
                }
            }
        }
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    if (skipped_out) *skipped_out = skipped;
    return 0;
}
