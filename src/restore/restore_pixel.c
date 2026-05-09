/**
 * restore_pixel.c - DIFF_METHOD_PIXEL 恢复
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

extern uint8_t *png_pred_decompress_plane(const uint8_t *src, size_t src_len,
                                         int width, int height,
                                         size_t *dest_len);

extern uint8_t *rle_decode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len);

extern uint8_t *downsample_plane_2x(const uint8_t *src, int w, int h, int *out_w, int *out_h);
extern uint8_t *upsample_plane_2x(const uint8_t *src, int w, int h, int *out_w, int *out_h);
extern int jpeg_pixels_roundtrip(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                  int w, int h, int cw, int ch,
                                  const uint8_t *jpeg_head, size_t jpeg_head_len,
                                  image_t **out_img);

/* encode_jpeg_pixels_with_head_replace 的实现 (从 restore.c 提取) */
static int encode_jpeg_pixels_with_head_replace(const char *output_path,
                                                const uint8_t *cur_y, const uint8_t *cur_cb, const uint8_t *cur_cr,
                                                int cur_w, int cur_h, int cur_cw, int cur_ch,
                                                const uint8_t *jpeg_head, size_t jpeg_head_len)
{
    if (!jpeg_head || jpeg_head_len == 0) {
        fprintf(stderr, "[restore] 无 JPEG 头部, 无法编码\n");
        return -1;
    }

    struct jpeg_compress_struct ccinfo;
    struct jpeg_error_mgr cjerr;
    ccinfo.err = jpeg_std_error(&cjerr);
    jpeg_create_compress(&ccinfo);

    struct jpeg_decompress_struct dcinfo;
    struct jpeg_error_mgr djerr;
    dcinfo.err = jpeg_std_error(&djerr);
    jpeg_create_decompress(&dcinfo);

    size_t fake_jpeg_len = jpeg_head_len + 3;
    uint8_t *fake_jpeg = g_malloc(fake_jpeg_len);
    if (!fake_jpeg) {
        jpeg_destroy_compress(&ccinfo);
        jpeg_destroy_decompress(&dcinfo);
        return -1;
    }
    memcpy(fake_jpeg, jpeg_head, jpeg_head_len);
    fake_jpeg[jpeg_head_len] = 0x00;
    fake_jpeg[jpeg_head_len + 1] = 0xFF;
    fake_jpeg[jpeg_head_len + 2] = 0xD9;

    jpeg_mem_src(&dcinfo, fake_jpeg, fake_jpeg_len);
    if (jpeg_read_header(&dcinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_compress(&ccinfo);
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    uint8_t *tmp_outbuf = NULL;
    unsigned long tmp_outbuf_sz = 0;
    jpeg_mem_dest(&ccinfo, &tmp_outbuf, &tmp_outbuf_sz);
    jpeg_copy_critical_parameters(&dcinfo, &ccinfo);
    ccinfo.progressive_mode = FALSE;

    for (int i = 0; i < 4; i++) {
        if (dcinfo.dc_huff_tbl_ptrs[i] && ccinfo.dc_huff_tbl_ptrs[i])
            memcpy(ccinfo.dc_huff_tbl_ptrs[i], dcinfo.dc_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
        if (dcinfo.ac_huff_tbl_ptrs[i] && ccinfo.ac_huff_tbl_ptrs[i])
            memcpy(ccinfo.ac_huff_tbl_ptrs[i], dcinfo.ac_huff_tbl_ptrs[i], sizeof(JHUFF_TBL));
    }

    ccinfo.image_width = (JDIMENSION)cur_w;
    ccinfo.image_height = (JDIMENSION)cur_h;
    ccinfo.input_components = 3;
    ccinfo.in_color_space = JCS_YCbCr;
    ccinfo.raw_data_in = TRUE;

    jpeg_start_compress(&ccinfo, TRUE);

    int max_v_samp = ccinfo.max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;
    int y_row_stride = ccinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = ccinfo.comp_info[1].width_in_blocks * DCTSIZE;
    int cb_samp = ccinfo.comp_info[1].v_samp_factor;

    size_t y_buf_sz = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_sz = (size_t)lines_per_mcu * cb_row_stride;
    uint8_t *y_buf = calloc(y_buf_sz, 1);
    uint8_t *cb_buf = calloc(cb_buf_sz, 1);
    uint8_t *cr_buf = calloc(cb_buf_sz, 1);
    JSAMPROW *y_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPARRAY scanlines[3] = { y_ptrs, cb_ptrs, cr_ptrs };

    int y_row = 0, cb_row = 0;

    while (ccinfo.next_scanline < ccinfo.image_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_ptrs[i] = y_buf + (size_t)i * y_row_stride;
            cb_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
            cr_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
        }

        for (int i = 0; i < lines_per_mcu && y_row + i < cur_h; i++) {
            int row = y_row + i;
            int copy_w = y_row_stride < cur_w ? y_row_stride : cur_w;
            memcpy(y_ptrs[i], cur_y + (size_t)row * cur_w, copy_w);
            if (copy_w < y_row_stride)
                memset(y_ptrs[i] + copy_w, 0, y_row_stride - copy_w);
        }
        int cb_lines = cb_samp * DCTSIZE;
        for (int i = 0; i < cb_lines && cb_row + i < cur_ch; i++) {
            int row = cb_row + i;
            int copy_w = cb_row_stride < cur_cw ? cb_row_stride : cur_cw;
            memcpy(cb_ptrs[i], cur_cb + (size_t)row * cur_cw, copy_w);
            if (copy_w < cb_row_stride)
                memset(cb_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
            memcpy(cr_ptrs[i], cur_cr + (size_t)row * cur_cw, copy_w);
            if (copy_w < cb_row_stride)
                memset(cr_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
        }

        jpeg_write_raw_data(&ccinfo, scanlines, lines_per_mcu);
        y_row += lines_per_mcu;
        cb_row += cb_samp * DCTSIZE;
    }

    jpeg_finish_compress(&ccinfo);

    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_ptrs); free(cb_ptrs); free(cr_ptrs);

    int ret = -1;

    /* 用 jpeg_head 替换编码输出的头部, 写出 JPG */
    size_t scan_start = check_jpeg_header(tmp_outbuf, tmp_outbuf_sz, 0xDA);
    if (scan_start == 0) {
        fprintf(stderr, "[restore] 编码输出中未找到 SOS 标记, 直接写入\n");
        FILE *outfp = fopen(output_path, "wb");
        if (outfp) {
            fwrite(tmp_outbuf, 1, tmp_outbuf_sz, outfp);
            fclose(outfp);
            ret = 0;
        } else {
            fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
        }
    } else {
        size_t scan_data_len = tmp_outbuf_sz - scan_start;
        FILE *outfp = fopen(output_path, "wb");
        if (outfp) {
            fwrite(jpeg_head, 1, jpeg_head_len, outfp);
            fwrite(tmp_outbuf + scan_start, 1, scan_data_len, outfp);
            fclose(outfp);
            ret = 0;
        } else {
            fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
        }
    }

    g_free(tmp_outbuf);
    g_free(fake_jpeg);
    jpeg_destroy_compress(&ccinfo);
    jpeg_destroy_decompress(&dcinfo);

    if (ret == 0)
        DPRINTF("[restore] JPG 已恢复: %s\n", output_path);

    return ret;
}

int restore_by_pixel(const char *output_path, const cmp_data_t *cmp,
                     const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    (void)base_dct; /* PIXEL 方法不使用 base_dct */
    int ret = -1;

    /* 1. 解压像素域差量 */
    size_t cur_y_plane = (size_t)cur_bw[0] * 8 * cur_bh[0] * 8;
    size_t cur_cb_plane = (size_t)cur_bw[1] * 8 * cur_bh[1] * 8;
    size_t max_decomp_y = cur_y_plane * 2;
    size_t max_decomp_cb = cur_cb_plane * 4;

    size_t y_decomp_len = 0, cb_decomp_len = 0, cr_decomp_len = 0;
    uint8_t *y_decomp = cmp_decompress_plane(cmp->y_comp, cmp->y_comp_len,
                                              max_decomp_y, cmp->compress_method, &y_decomp_len);
    uint8_t *cb_decomp = cmp_decompress_plane(cmp->cb_comp, cmp->cb_comp_len,
                                               max_decomp_cb, cmp->compress_method, &cb_decomp_len);
    uint8_t *cr_decomp = cmp_decompress_plane(cmp->cr_comp, cmp->cr_comp_len,
                                               max_decomp_cb, cmp->compress_method, &cr_decomp_len);

    if (!y_decomp || !cb_decomp || !cr_decomp) {
        fprintf(stderr, "[restore:pixel] 差量解压失败\n");
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    DPRINTF("[restore:pixel] 像素差量解压完成 (RLE前): Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           y_decomp_len, cb_decomp_len, cr_decomp_len);

    /* 2. RLE 解码 */
    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    uint8_t *y_rle = rle_decode_zeros(y_decomp, y_decomp_len, &y_rle_len);
    uint8_t *cb_rle = rle_decode_zeros(cb_decomp, cb_decomp_len, &cb_rle_len);
    uint8_t *cr_rle = rle_decode_zeros(cr_decomp, cr_decomp_len, &cr_rle_len);

    g_free(y_decomp);
    g_free(cb_decomp);
    g_free(cr_decomp);

    if (!y_rle || !cb_rle || !cr_rle) {
        fprintf(stderr, "[restore:pixel] RLE解码失败\n");
        g_free(y_rle); g_free(cb_rle); g_free(cr_rle);
        return -1;
    }

    DPRINTF("[restore:pixel] RLE解码完成: Y=%zu->%zu, Cb=%zu->%zu, Cr=%zu->%zu bytes\n",
           y_decomp_len, y_rle_len, cb_decomp_len, cb_rle_len, cr_decomp_len, cr_rle_len);

    /* 3. 解码 base JPG 像素 */
    image_t *base_img = NULL;
    if (jpeg_decode_file_to_pixels(cmp->base_path, &base_img) != 0) {
        g_free(y_rle); g_free(cb_rle); g_free(cr_rle);
        return -1;
    }

    /* 3. 从 jpeg_head 获取 cur 的实际像素尺寸 */
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    /* 4. 恢复 cur 像素 */
    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    uint8_t *cur_y = g_malloc0(cur_y_sz);
    uint8_t *cur_cb = g_malloc0(cur_cb_sz);
    uint8_t *cur_cr = g_malloc0(cur_cb_sz);
    if (!cur_y || !cur_cb || !cur_cr) {
        image_destroy(base_img);
        g_free(cur_y); g_free(cur_cb); g_free(cur_cr);
        g_free(y_rle); g_free(cb_rle); g_free(cr_rle);
        return -1;
    }

    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    uint8_t *by_ptr = base_img->data;
    uint8_t *bcb_ptr = base_img->data + base_y_sz;
    uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    if (cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED) {
        /* ---- 像素布局优化恢复: cur = fitted + diff ---- */
        int off_x_px = (int)cmp->offset_x;
        int off_y_px = (int)cmp->offset_y;
        int cur_subsampled  = (cur_cw < cur_w || cur_ch < cur_h);
        int base_subsampled = (bcw < bw || bch < bh);
        int optimize_chroma = (cur_subsampled == base_subsampled);

        uint8_t *fit_buf_y = g_malloc(cur_y_sz);
        uint8_t *fit_buf_cb = g_malloc(cur_cb_sz);
        uint8_t *fit_buf_cr = g_malloc(cur_cb_sz);
        if (!fit_buf_y || !fit_buf_cb || !fit_buf_cr) {
            g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);
            image_destroy(base_img);
            g_free(cur_y); g_free(cur_cb); g_free(cur_cr);
            g_free(y_rle); g_free(cb_rle); g_free(cr_rle);
            return -1;
        }
        memset(fit_buf_y, 128, cur_y_sz);
        memset(fit_buf_cb, 128, cur_cb_sz);
        memset(fit_buf_cr, 128, cur_cb_sz);

        /* Y 分量: 重叠区域填 base 像素 */
        for (int cy = 0; cy < cur_h; cy++) {
            int by = cy + off_y_px;
            if (by < 0 || by >= bh) continue;
            for (int cx = 0; cx < cur_w; cx++) {
                int bx = cx + off_x_px;
                if (bx < 0 || bx >= bw) continue;
                fit_buf_y[cy * cur_w + cx] = by_ptr[by * bw + bx];
            }
        }

        /* 色度分量 */
        if (optimize_chroma) {
            int chr_ox = (cur_w > 0) ? off_x_px * cur_cw / cur_w : 0;
            int chr_oy = (cur_h > 0) ? off_y_px * cur_ch / cur_h : 0;
            for (int cy = 0; cy < cur_ch; cy++) {
                int by = cy + chr_oy;
                if (by < 0 || by >= bch) continue;
                for (int cx = 0; cx < cur_cw; cx++) {
                    int bx = cx + chr_ox;
                    if (bx < 0 || bx >= bcw) continue;
                    fit_buf_cb[cy * cur_cw + cx] = bcb_ptr[by * bcw + bx];
                    fit_buf_cr[cy * cur_cw + cx] = bcr_ptr[by * bcw + bx];
                }
            }
        }

        /* DCT 量化往返变换 */
        image_t *fitted_img = NULL;
        int fit_ret = jpeg_pixels_roundtrip(fit_buf_y, fit_buf_cb, fit_buf_cr,
                                             cur_w, cur_h, cur_cw, cur_ch,
                                             cmp->jpeg_head, cmp->jpeg_head_len,
                                             &fitted_img);
        g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);

        if (fit_ret == 0 && fitted_img) {
            size_t fi_y_sz = (size_t)fitted_img->width * fitted_img->height;
            size_t fi_cb_sz = (size_t)fitted_img->chroma_width * fitted_img->chroma_height;
            const uint8_t *fi_y = fitted_img->data;
            const uint8_t *fi_cb = fitted_img->data + fi_y_sz;
            const uint8_t *fi_cr = fitted_img->data + fi_y_sz + fi_cb_sz;

            int fi_w = fitted_img->width;
            int fi_cw = fitted_img->chroma_width;
            for (int y = 0; y < cur_h; y++)
                for (int x = 0; x < cur_w; x++)
                    cur_y[y * cur_w + x] = fi_y[y * fi_w + x] + y_rle[y * cur_w + x];
            for (int y = 0; y < cur_ch; y++)
                for (int x = 0; x < cur_cw; x++) {
                    cur_cb[y * cur_cw + x] = fi_cb[y * fi_cw + x] + cb_rle[y * cur_cw + x];
                    cur_cr[y * cur_cw + x] = fi_cr[y * fi_cw + x] + cr_rle[y * cur_cw + x];
                }
            image_destroy(fitted_img);
        } else {
            fprintf(stderr, "[restore:pixel] 像素布局优化拟合失败, 回退到旧方法\n");
            /* 回退到旧方法 (continue below) */
        }
    }

    if (!(cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED)) {
        /* ---- 旧方法: cur = base + diff ---- */
        int off_x_px = (int)cmp->offset_x;
        int off_y_px = (int)cmp->offset_y;

        if (off_x_px != 0 || off_y_px != 0) {
            for (int cy = 0; cy < cur_h; cy++) {
                int by = cy + off_y_px;
                if (by < 0 || by >= bh) continue;
                for (int cx = 0; cx < cur_w; cx++) {
                    int bx = cx + off_x_px;
                    if (bx < 0 || bx >= bw) continue;
                    cur_y[cy * cur_w + cx] = by_ptr[by * bw + bx] + y_rle[cy * cur_w + cx];
                }
            }
        } else {
            int overlap_w = cur_w < bw ? cur_w : bw;
            int overlap_h = cur_h < bh ? cur_h : bh;
            for (int y = 0; y < cur_h; y++) {
                for (int x = 0; x < cur_w; x++) {
                    if (y < overlap_h && x < overlap_w)
                        cur_y[y * cur_w + x] = by_ptr[y * bw + x] + y_rle[y * cur_w + x];
                    else
                        cur_y[y * cur_w + x] = y_rle[y * cur_w + x];
                }
            }
        }

        /* Cb/Cr: 裁剪偏移 + 采样率对齐 */
        int chr_off_x = (cur_w > 0) ? (int)cmp->offset_x * cur_cw / cur_w : 0;
        int chr_off_y = (cur_h > 0) ? (int)cmp->offset_y * cur_ch / cur_h : 0;
        int cur_subsampled  = (cur_cw < cur_w || cur_ch < cur_h);
        int base_subsampled = (bcw < bw || bch < bh);
        const uint8_t *use_bcb = bcb_ptr;
        const uint8_t *use_bcr = bcr_ptr;
        int use_bcw = bcw;
        int use_bch = bch;
        uint8_t *tmp_cb_buf = NULL;
        uint8_t *tmp_cr_buf = NULL;

        if (cur_subsampled && !base_subsampled) {
            int ds_w, ds_h;
            tmp_cb_buf = downsample_plane_2x(bcb_ptr, bcw, bch, &ds_w, &ds_h);
            tmp_cr_buf = downsample_plane_2x(bcr_ptr, bcw, bch, &ds_w, &ds_h);
            if (tmp_cb_buf && tmp_cr_buf) {
                use_bcb = tmp_cb_buf; use_bcr = tmp_cr_buf;
                use_bcw = ds_w; use_bch = ds_h;
            }
        } else if (!cur_subsampled && base_subsampled) {
            int us_w, us_h;
            tmp_cb_buf = upsample_plane_2x(bcb_ptr, bcw, bch, &us_w, &us_h);
            tmp_cr_buf = upsample_plane_2x(bcr_ptr, bcw, bch, &us_w, &us_h);
            if (tmp_cb_buf && tmp_cr_buf) {
                use_bcb = tmp_cb_buf; use_bcr = tmp_cr_buf;
                use_bcw = us_w; use_bch = us_h;
            }
        }

        for (int cy = 0; cy < cur_ch; cy++) {
            int by = cy + chr_off_y;
            if (by < 0 || by >= use_bch) continue;
            for (int cx = 0; cx < cur_cw; cx++) {
                int bx = cx + chr_off_x;
                if (bx < 0 || bx >= use_bcw) continue;
                cur_cb[cy * cur_cw + cx] = use_bcb[by * use_bcw + bx] + cb_rle[cy * cur_cw + cx];
                cur_cr[cy * cur_cw + cx] = use_bcr[by * use_bcw + bx] + cr_rle[cy * cur_cw + cx];
            }
        }
        g_free(tmp_cb_buf);
        g_free(tmp_cr_buf);
    }

    DPRINTF("[restore:pixel] 像素减法恢复完成: cur=%dx%d, chroma=%dx%d\n",
           cur_w, cur_h, cur_cw, cur_ch);

    /* 5. 将恢复的像素编码为 JPG */
    ret = encode_jpeg_pixels_with_head_replace(output_path, cur_y, cur_cb, cur_cr,
                                               cur_w, cur_h, cur_cw, cur_ch,
                                               cmp->jpeg_head, cmp->jpeg_head_len);

    image_destroy(base_img);
    g_free(cur_y); g_free(cur_cb); g_free(cur_cr);
    g_free(y_rle); g_free(cb_rle); g_free(cr_rle);

    return ret;
}

/* ============================================================
 *  METHOD_PIXEL_SUB_PNG 恢复 (PNG_pred+zstd)
 * ============================================================ */

int restore_by_pixel_png(const char *output_path, const cmp_data_t *cmp,
                        const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    (void)base_dct; /* PIXEL 方法不使用 base_dct */
    int ret = -1;

    /* 1. 从 jpeg_head 获取 cur 的实际像素尺寸 */
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    DPRINTF("[restore:pixel_png] cur尺寸: Y=%dx%d, Cb=%dx%d\n", cur_w, cur_h, cur_cw, cur_ch);

    /* 2. 解压像素域差量 (使用PNG_pred解压) */
    size_t y_diff_len = 0, cb_diff_len = 0, cr_diff_len = 0;
    uint8_t *y_diff = png_pred_decompress_plane(cmp->y_comp, cmp->y_comp_len,
                                                cur_w, cur_h, &y_diff_len);
    uint8_t *cb_diff = png_pred_decompress_plane(cmp->cb_comp, cmp->cb_comp_len,
                                                 cur_cw, cur_ch, &cb_diff_len);
    uint8_t *cr_diff = png_pred_decompress_plane(cmp->cr_comp, cmp->cr_comp_len,
                                                 cur_cw, cur_ch, &cr_diff_len);

    if (!y_diff || !cb_diff || !cr_diff) {
        fprintf(stderr, "[restore:pixel_png] 差量解压失败\n");
        g_free(y_diff); g_free(cb_diff); g_free(cr_diff);
        return -1;
    }

    DPRINTF("[restore:pixel_png] 差量解压完成: Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           y_diff_len, cb_diff_len, cr_diff_len);

    /* 3. 解码 base JPG 像素 */
    image_t *base_img = NULL;
    if (jpeg_decode_file_to_pixels(cmp->base_path, &base_img) != 0) {
        g_free(y_diff); g_free(cb_diff); g_free(cr_diff);
        return -1;
    }

    /* 4. 恢复 cur 像素 */
    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    uint8_t *cur_y = g_malloc0(cur_y_sz);
    uint8_t *cur_cb = g_malloc0(cur_cb_sz);
    uint8_t *cur_cr = g_malloc0(cur_cb_sz);
    if (!cur_y || !cur_cb || !cur_cr) {
        image_destroy(base_img);
        g_free(cur_y); g_free(cur_cb); g_free(cur_cr);
        g_free(y_diff); g_free(cb_diff); g_free(cr_diff);
        return -1;
    }

    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    uint8_t *by_ptr = base_img->data;
    uint8_t *bcb_ptr = base_img->data + base_y_sz;
    uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    if (cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED) {
        /* ---- 像素布局优化恢复: cur = fitted + diff ---- */
        int off_x_px = (int)cmp->offset_x;
        int off_y_px = (int)cmp->offset_y;
        int cur_subsampled  = (cur_cw < cur_w || cur_ch < cur_h);
        int base_subsampled = (bcw < bw || bch < bh);
        int optimize_chroma = (cur_subsampled == base_subsampled);

        uint8_t *fit_buf_y = g_malloc(cur_y_sz);
        uint8_t *fit_buf_cb = g_malloc(cur_cb_sz);
        uint8_t *fit_buf_cr = g_malloc(cur_cb_sz);
        if (!fit_buf_y || !fit_buf_cb || !fit_buf_cr) {
            g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);
            image_destroy(base_img);
            g_free(cur_y); g_free(cur_cb); g_free(cur_cr);
            g_free(y_diff); g_free(cb_diff); g_free(cr_diff);
            return -1;
        }
        memset(fit_buf_y, 128, cur_y_sz);
        memset(fit_buf_cb, 128, cur_cb_sz);
        memset(fit_buf_cr, 128, cur_cb_sz);

        /* Y 分量: 重叠区域填 base 像素 */
        for (int cy = 0; cy < cur_h; cy++) {
            int by = cy + off_y_px;
            if (by < 0 || by >= bh) continue;
            for (int cx = 0; cx < cur_w; cx++) {
                int bx = cx + off_x_px;
                if (bx < 0 || bx >= bw) continue;
                fit_buf_y[cy * cur_w + cx] = by_ptr[by * bw + bx];
            }
        }

        /* 色度分量 */
        if (optimize_chroma) {
            int chr_ox = (cur_w > 0) ? off_x_px * cur_cw / cur_w : 0;
            int chr_oy = (cur_h > 0) ? off_y_px * cur_ch / cur_h : 0;
            for (int cy = 0; cy < cur_ch; cy++) {
                int by = cy + chr_oy;
                if (by < 0 || by >= bch) continue;
                for (int cx = 0; cx < cur_cw; cx++) {
                    int bx = cx + chr_ox;
                    if (bx < 0 || bx >= bcw) continue;
                    fit_buf_cb[cy * cur_cw + cx] = bcb_ptr[by * bcw + bx];
                    fit_buf_cr[cy * cur_cw + cx] = bcr_ptr[by * bcw + bx];
                }
            }
        }

        /* DCT 量化往返变换 */
        image_t *fitted_img = NULL;
        int fit_ret = jpeg_pixels_roundtrip(fit_buf_y, fit_buf_cb, fit_buf_cr,
                                             cur_w, cur_h, cur_cw, cur_ch,
                                             cmp->jpeg_head, cmp->jpeg_head_len,
                                             &fitted_img);
        g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);

        if (fit_ret == 0 && fitted_img) {
            size_t fi_y_sz = (size_t)fitted_img->width * fitted_img->height;
            size_t fi_cb_sz = (size_t)fitted_img->chroma_width * fitted_img->chroma_height;
            const uint8_t *fi_y = fitted_img->data;
            const uint8_t *fi_cb = fitted_img->data + fi_y_sz;
            const uint8_t *fi_cr = fitted_img->data + fi_y_sz + fi_cb_sz;

            int fi_w = fitted_img->width;
            int fi_cw = fitted_img->chroma_width;
            for (int y = 0; y < cur_h; y++)
                for (int x = 0; x < cur_w; x++)
                    cur_y[y * cur_w + x] = fi_y[y * fi_w + x] + y_diff[y * cur_w + x];
            for (int y = 0; y < cur_ch; y++)
                for (int x = 0; x < cur_cw; x++) {
                    cur_cb[y * cur_cw + x] = fi_cb[y * fi_cw + x] + cb_diff[y * cur_cw + x];
                    cur_cr[y * cur_cw + x] = fi_cr[y * fi_cw + x] + cr_diff[y * cur_cw + x];
                }
            image_destroy(fitted_img);
        } else {
            fprintf(stderr, "[restore:pixel_png] 像素布局优化拟合失败, 回退到旧方法\n");
            /* 回退到旧方法 (continue below) */
        }
    }

    if (!(cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED)) {
        /* ---- 旧方法: cur = base + diff ---- */
        int off_x_px = (int)cmp->offset_x;
        int off_y_px = (int)cmp->offset_y;

        if (off_x_px != 0 || off_y_px != 0) {
            for (int cy = 0; cy < cur_h; cy++) {
                int by = cy + off_y_px;
                if (by < 0 || by >= bh) continue;
                for (int cx = 0; cx < cur_w; cx++) {
                    int bx = cx + off_x_px;
                    if (bx < 0 || bx >= bw) continue;
                    cur_y[cy * cur_w + cx] = by_ptr[by * bw + bx] + y_diff[cy * cur_w + cx];
                }
            }
        } else {
            int overlap_w = cur_w < bw ? cur_w : bw;
            int overlap_h = cur_h < bh ? cur_h : bh;
            for (int y = 0; y < cur_h; y++) {
                for (int x = 0; x < cur_w; x++) {
                    if (y < overlap_h && x < overlap_w)
                        cur_y[y * cur_w + x] = by_ptr[y * bw + x] + y_diff[y * cur_w + x];
                    else
                        cur_y[y * cur_w + x] = y_diff[y * cur_w + x];
                }
            }
        }

        /* Cb/Cr: 裁剪偏移 + 采样率对齐 */
        int chr_off_x = (cur_w > 0) ? (int)cmp->offset_x * cur_cw / cur_w : 0;
        int chr_off_y = (cur_h > 0) ? (int)cmp->offset_y * cur_ch / cur_h : 0;
        int cur_subsampled  = (cur_cw < cur_w || cur_ch < cur_h);
        int base_subsampled = (bcw < bw || bch < bh);
        const uint8_t *use_bcb = bcb_ptr;
        const uint8_t *use_bcr = bcr_ptr;
        int use_bcw = bcw;
        int use_bch = bch;
        uint8_t *tmp_cb_buf = NULL;
        uint8_t *tmp_cr_buf = NULL;

        if (cur_subsampled && !base_subsampled) {
            int ds_w, ds_h;
            tmp_cb_buf = downsample_plane_2x(bcb_ptr, bcw, bch, &ds_w, &ds_h);
            tmp_cr_buf = downsample_plane_2x(bcr_ptr, bcw, bch, &ds_w, &ds_h);
            if (tmp_cb_buf && tmp_cr_buf) {
                use_bcb = tmp_cb_buf; use_bcr = tmp_cr_buf;
                use_bcw = ds_w; use_bch = ds_h;
            }
        } else if (!cur_subsampled && base_subsampled) {
            int us_w, us_h;
            tmp_cb_buf = upsample_plane_2x(bcb_ptr, bcw, bch, &us_w, &us_h);
            tmp_cr_buf = upsample_plane_2x(bcr_ptr, bcw, bch, &us_w, &us_h);
            if (tmp_cb_buf && tmp_cr_buf) {
                use_bcb = tmp_cb_buf; use_bcr = tmp_cr_buf;
                use_bcw = us_w; use_bch = us_h;
            }
        }

        for (int cy = 0; cy < cur_ch; cy++) {
            int by = cy + chr_off_y;
            if (by < 0 || by >= use_bch) continue;
            for (int cx = 0; cx < cur_cw; cx++) {
                int bx = cx + chr_off_x;
                if (bx < 0 || bx >= use_bcw) continue;
                cur_cb[cy * cur_cw + cx] = use_bcb[by * use_bcw + bx] + cb_diff[cy * cur_cw + cx];
                cur_cr[cy * cur_cw + cx] = use_bcr[by * use_bcw + bx] + cr_diff[cy * cur_cw + cx];
            }
        }
        g_free(tmp_cb_buf);
        g_free(tmp_cr_buf);
    }

    DPRINTF("[restore:pixel_png] 像素减法恢复完成: cur=%dx%d, chroma=%dx%d\n",
           cur_w, cur_h, cur_cw, cur_ch);

    /* 5. 将恢复的像素编码为 JPG */
    ret = encode_jpeg_pixels_with_head_replace(output_path, cur_y, cur_cb, cur_cr,
                                               cur_w, cur_h, cur_cw, cur_ch,
                                               cmp->jpeg_head, cmp->jpeg_head_len);

    image_destroy(base_img);
    g_free(cur_y); g_free(cur_cb); g_free(cur_cr);
    g_free(y_diff); g_free(cb_diff); g_free(cr_diff);

    return ret;
}
