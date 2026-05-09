/**
 * restore_pixel_png.c - METHOD_PIXEL_SUB_PNG 恢复
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *png_pred_decompress_plane(const uint8_t *src, size_t src_len,
                                         int width, int height,
                                         size_t *dest_len);

extern uint8_t *downsample_plane_2x(const uint8_t *src, int w, int h, int *out_w, int *out_h);
extern uint8_t *upsample_plane_2x(const uint8_t *src, int w, int h, int *out_w, int *out_h);
extern int jpeg_pixels_roundtrip(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                  int w, int h, int cw, int ch,
                                  const uint8_t *jpeg_head, size_t jpeg_head_len,
                                  image_t **out_img);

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
