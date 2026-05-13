/**
 * selective_common.c - PIXEL_ENTROPY / DELTA_JPEG 共享函数实现
 *
 * 提取两个方法的公共代码:
 *   - 压缩阶段: kept DCT编码, DCT残差压缩
 *   - 恢复阶段: 像素差量还原, kept区域填充, DCT残差应用
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "../include/common/image_utils.h"
#include "../include/common/selective_common.h"
#include "../compress/compress_common.h"
#include "../restore/restore_common.h"

/* ============================================================
 *  压缩阶段共享函数
 * ============================================================ */

int selective_encode_kept_dct(pipe_item_t *item)
{
    if (item->diff.kept_count > 0 && item->dct && item->jpeg_head) {
        int grid = item->diff.grid_size;
        int sg_y_cols  = item->diff.sg_cols[0], sg_y_rows  = item->diff.sg_rows[0];
        int sg_cb_cols = item->diff.sg_cols[1], sg_cb_rows = item->diff.sg_rows[1];

        size_t bmp_y_len  = ((size_t)sg_y_cols * sg_y_rows + 7) / 8;
        size_t bmp_cb_len = ((size_t)sg_cb_cols * sg_cb_rows + 7) / 8;

        uint8_t *bmp_y  = item->diff.kept_bitmap;
        uint8_t *bmp_cb = bmp_y + bmp_y_len;
        uint8_t *bmp_cr = bmp_cb + bmp_cb_len;

        const uint8_t *kept_bmps[3] = { bmp_y, bmp_cb, bmp_cr };

        uint8_t *kept_jpeg = NULL;
        size_t kept_jpeg_len = 0;
        if (jpeg_encode_dct_to_mem(item->dct, item->jpeg_head, item->jpeg_head_len,
                                  kept_bmps, item->diff.sg_cols, item->diff.sg_rows, grid,
                                  0, /* include_header = 0 */
                                  &kept_jpeg, &kept_jpeg_len) != 0) {
            fprintf(stderr, "[pipe_compress] 保留DCT块JPEG编码失败: %s\n",
                    get_filename_from_path(item->filepath));
            return -1;
        }
        item->diff.kept_jpeg     = kept_jpeg;
        item->diff.kept_jpeg_len = kept_jpeg_len;
        DPRINTF("[pipe_compress] 保留DCT块JPEG扫描数据编码完成: %s (%zu bytes)\n",
                get_filename_from_path(item->filepath), kept_jpeg_len);
    }
    return 0;
}

int compress_dct_residuals(pipe_item_t *item,
                           uint8_t **yr_res_comp_out, size_t *yr_comp_len_out,
                           uint8_t **cbr_res_comp_out, size_t *cbr_comp_len_out,
                           uint8_t **crr_res_comp_out, size_t *crr_comp_len_out)
{
    *yr_res_comp_out = NULL;
    *cbr_res_comp_out = NULL;
    *crr_res_comp_out = NULL;
    *yr_comp_len_out = 0;
    *cbr_comp_len_out = 0;
    *crr_comp_len_out = 0;

    /* Y 分量: 紧凑存储, 只保留非 kept 块 */
    if (item->diff.y_dct_res && item->diff.y_dct_res_len > 0 && item->diff.kept_bitmap) {
        int bw = item->dct->blocks_w[0], bh = item->dct->blocks_h[0];
        int grid = item->diff.grid_size;
        int sg_cols = item->diff.sg_cols[0], sg_rows = item->diff.sg_rows[0];
        int blocks_per_sg = grid / DCTSIZE;
        size_t bmp_y_len = ((size_t)sg_cols * sg_rows + 7) / 8;
        uint8_t *bmp_y = item->diff.kept_bitmap;

        int non_kept_blocks = 0;
        for (int by = 0; by < bh; by++) {
            for (int bx = 0; bx < bw; bx++) {
                int sgx = bx / blocks_per_sg, sgy = by / blocks_per_sg;
                int sg_idx = sgy * sg_cols + sgx;
                if (sg_idx / 8 < (int)bmp_y_len &&
                    !(bmp_y[sg_idx / 8] & (1 << (sg_idx % 8))))
                    non_kept_blocks++;
            }
        }

        size_t y_compact_count = (size_t)non_kept_blocks * 64;
        if (y_compact_count > 0) {
            int16_t *y_compact = g_malloc(y_compact_count * sizeof(int16_t));
            if (y_compact) {
                int16_t *dst = y_compact;
                for (int by = 0; by < bh; by++) {
                    for (int bx = 0; bx < bw; bx++) {
                        int sgx = bx / blocks_per_sg, sgy = by / blocks_per_sg;
                        int sg_idx = sgy * sg_cols + sgx;
                        if (sg_idx / 8 < (int)bmp_y_len &&
                            !(bmp_y[sg_idx / 8] & (1 << (sg_idx % 8)))) {
                            int16_t *src = &item->diff.y_dct_res[((size_t)by * bw + bx) * 64];
                            memcpy(dst, src, 64 * sizeof(int16_t));
                            dst += 64;
                        }
                    }
                }
                *yr_res_comp_out = compress_plane((const uint8_t *)y_compact,
                                                   y_compact_count * sizeof(int16_t), yr_comp_len_out);
                g_free(y_compact);
            } else {
                *yr_res_comp_out = compress_plane((const uint8_t *)item->diff.y_dct_res,
                                                   item->diff.y_dct_res_len, yr_comp_len_out);
            }
        }
    } else if (item->diff.y_dct_res && item->diff.y_dct_res_len > 0) {
        *yr_res_comp_out = compress_plane((const uint8_t *)item->diff.y_dct_res,
                                           item->diff.y_dct_res_len, yr_comp_len_out);
    }

    if (item->diff.cb_dct_res && item->diff.cb_dct_res_len > 0) {
        *cbr_res_comp_out = compress_plane((const uint8_t *)item->diff.cb_dct_res,
                                           item->diff.cb_dct_res_len, cbr_comp_len_out);
    }
    if (item->diff.cr_dct_res && item->diff.cr_dct_res_len > 0) {
        *crr_res_comp_out = compress_plane((const uint8_t *)item->diff.cr_dct_res,
                                           item->diff.cr_dct_res_len, crr_comp_len_out);
    }
    return 0;
}

/* ============================================================
 *  恢复阶段共享函数
 * ============================================================ */

int init_cur_pixel_buf(const cmp_data_t *cmp, const int cur_bw[3], const int cur_bh[3],
                        cur_pixel_buf_t *buf)
{
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    buf->w = cur_w;
    buf->h = cur_h;
    buf->cw = cur_cw;
    buf->ch = cur_ch;

    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    buf->y = g_malloc0(cur_y_sz);
    buf->cb = g_malloc0(cur_cb_sz);
    buf->cr = g_malloc0(cur_cb_sz);

    if (!buf->y || !buf->cb || !buf->cr) {
        g_free(buf->y); g_free(buf->cb); g_free(buf->cr);
        buf->y = buf->cb = buf->cr = NULL;
        return -1;
    }

    return 0;
}

int apply_pixel_layout_optimized(const cmp_data_t *cmp,
                                 const image_t *base_img,
                                 const pixel_diff_t *diff,
                                 cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;
    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    const uint8_t *by_ptr = base_img->data;
    const uint8_t *bcb_ptr = base_img->data + base_y_sz;
    const uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    int cur_subsampled = (cur_cw < cur_w || cur_ch < cur_h);
    int base_subsampled = (bcw < bw || bch < bh);
    int optimize_chroma = (cur_subsampled == base_subsampled);

    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    uint8_t *fit_buf_y = g_malloc(cur_y_sz);
    uint8_t *fit_buf_cb = g_malloc(cur_cb_sz);
    uint8_t *fit_buf_cr = g_malloc(cur_cb_sz);
    if (!fit_buf_y || !fit_buf_cb || !fit_buf_cr) {
        g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);
        return -1;
    }
    memset(fit_buf_y, 128, cur_y_sz);
    memset(fit_buf_cb, 128, cur_cb_sz);
    memset(fit_buf_cr, 128, cur_cb_sz);

    for (int cy = 0; cy < cur_h; cy++) {
        int by = cy + off_y_px;
        if (by < 0 || by >= bh) continue;
        for (int cx = 0; cx < cur_w; cx++) {
            int bx = cx + off_x_px;
            if (bx < 0 || bx >= bw) continue;
            fit_buf_y[cy * cur_w + cx] = by_ptr[by * bw + bx];
        }
    }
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
                buf->y[y * cur_w + x] = fi_y[y * fi_w + x] + diff->y[y * cur_w + x];
        for (int y = 0; y < cur_ch; y++)
            for (int x = 0; x < cur_cw; x++) {
                buf->cb[y * cur_cw + x] = fi_cb[y * fi_cw + x] + diff->cb[y * cur_cw + x];
                buf->cr[y * cur_cw + x] = fi_cr[y * fi_cw + x] + diff->cr[y * cur_cw + x];
            }
        image_destroy(fitted_img);
    }

    return 0;
}

/**
 * apply_pixel_layout_optimized_signed - signed 版本: 拟合 base + diff
 *
 * 与 apply_pixel_layout_optimized 结构相同, 但 diff 按 (int8_t) 符号扩展:
 *   buf = (uint8_t)((int16_t)(uint16_t)fitted_base + (int16_t)(int8_t)diff)
 */
int apply_pixel_layout_optimized_signed(const cmp_data_t *cmp,
                                        const image_t *base_img,
                                        const pixel_diff_t *diff,
                                        cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;
    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    const uint8_t *by_ptr = base_img->data;
    const uint8_t *bcb_ptr = base_img->data + base_y_sz;
    const uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    int cur_subsampled = (cur_cw < cur_w || cur_ch < cur_h);
    int base_subsampled = (bcw < bw || bch < bh);
    int optimize_chroma = (cur_subsampled == base_subsampled);

    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    uint8_t *fit_buf_y = g_malloc(cur_y_sz);
    uint8_t *fit_buf_cb = g_malloc(cur_cb_sz);
    uint8_t *fit_buf_cr = g_malloc(cur_cb_sz);
    if (!fit_buf_y || !fit_buf_cb || !fit_buf_cr) {
        g_free(fit_buf_y); g_free(fit_buf_cb); g_free(fit_buf_cr);
        return -1;
    }
    memset(fit_buf_y, 128, cur_y_sz);
    memset(fit_buf_cb, 128, cur_cb_sz);
    memset(fit_buf_cr, 128, cur_cb_sz);

    for (int cy = 0; cy < cur_h; cy++) {
        int by = cy + off_y_px;
        if (by < 0 || by >= bh) continue;
        for (int cx = 0; cx < cur_w; cx++) {
            int bx = cx + off_x_px;
            if (bx < 0 || bx >= bw) continue;
            fit_buf_y[cy * cur_w + cx] = by_ptr[by * bw + bx];
        }
    }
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
                buf->y[y * cur_w + x] = (uint8_t)(
                    (int16_t)(uint16_t)fi_y[y * fi_w + x] +
                    (int16_t)(int8_t)diff->y[y * cur_w + x]);
        for (int y = 0; y < cur_ch; y++)
            for (int x = 0; x < cur_cw; x++) {
                buf->cb[y * cur_cw + x] = (uint8_t)(
                    (int16_t)(uint16_t)fi_cb[y * fi_cw + x] +
                    (int16_t)(int8_t)diff->cb[y * cur_cw + x]);
                buf->cr[y * cur_cw + x] = (uint8_t)(
                    (int16_t)(uint16_t)fi_cr[y * fi_cw + x] +
                    (int16_t)(int8_t)diff->cr[y * cur_cw + x]);
            }
        image_destroy(fitted_img);
    }

    return 0;
}

int apply_base_plus_diff(const cmp_data_t *cmp,
                         const image_t *base_img,
                         const pixel_diff_t *diff,
                         cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;
    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    const uint8_t *by_ptr = base_img->data;
    const uint8_t *bcb_ptr = base_img->data + base_y_sz;
    const uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    /* Y 分量 */
    if (off_x_px != 0 || off_y_px != 0) {
        for (int y = 0; y < cur_h; y++)
            memcpy(buf->y + y * cur_w, diff->y + y * cur_w, cur_w);
        for (int cy = 0; cy < cur_h; cy++) {
            int by = cy + off_y_px;
            if (by < 0 || by >= bh) continue;
            for (int cx = 0; cx < cur_w; cx++) {
                int bx = cx + off_x_px;
                if (bx < 0 || bx >= bw) continue;
                buf->y[cy * cur_w + cx] = by_ptr[by * bw + bx] + diff->y[cy * cur_w + cx];
            }
        }
    } else {
        int overlap_w = cur_w < bw ? cur_w : bw;
        int overlap_h = cur_h < bh ? cur_h : bh;
        for (int y = 0; y < cur_h; y++) {
            for (int x = 0; x < cur_w; x++) {
                if (y < overlap_h && x < overlap_w)
                    buf->y[y * cur_w + x] = by_ptr[y * bw + x] + diff->y[y * cur_w + x];
                else
                    buf->y[y * cur_w + x] = diff->y[y * cur_w + x];
            }
        }
    }

    /* Cb/Cr 分量 */
    int chr_off_x = (cur_w > 0) ? (int)cmp->offset_x * cur_cw / cur_w : 0;
    int chr_off_y = (cur_h > 0) ? (int)cmp->offset_y * cur_ch / cur_h : 0;
    int cur_subsampled = (cur_cw < cur_w || cur_ch < cur_h);
    int base_subsampled = (bcw < bw || bch < bh);
    const uint8_t *use_bcb = bcb_ptr;
    const uint8_t *use_bcr = bcr_ptr;
    int use_bcw = bcw, use_bch = bch;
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

    for (int y = 0; y < cur_ch; y++)
        memcpy(buf->cb + y * cur_cw, diff->cb + y * cur_cw, cur_cw);
    for (int y = 0; y < cur_ch; y++)
        memcpy(buf->cr + y * cur_cw, diff->cr + y * cur_cw, cur_cw);
    for (int cy = 0; cy < cur_ch; cy++) {
        int by = cy + chr_off_y;
        if (by < 0 || by >= use_bch) continue;
        for (int cx = 0; cx < cur_cw; cx++) {
            int bx = cx + chr_off_x;
            if (bx < 0 || bx >= use_bcw) continue;
            buf->cb[cy * cur_cw + cx] = use_bcb[by * use_bcw + bx] + diff->cb[cy * cur_cw + cx];
            buf->cr[cy * cur_cw + cx] = use_bcr[by * use_bcw + bx] + diff->cr[cy * cur_cw + cx];
        }
    }
    g_free(tmp_cb_buf);
    g_free(tmp_cr_buf);

    return 0;
}

/**
 * apply_base_plus_diff_signed - signed 版本: base + diff (diff 为 int8 存于 uint8)
 *
 * 与 apply_base_plus_diff 结构相同, 但 diff 按 (int8_t) 符号扩展后与 base 相加:
 *   buf = (uint8_t)((int16_t)(uint16_t)base + (int16_t)(int8_t)diff)
 * 保证 int8 符号位正确解释。
 */
int apply_base_plus_diff_signed(const cmp_data_t *cmp,
                                const image_t *base_img,
                                const pixel_diff_t *diff,
                                cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;
    int bw = base_img->width, bh = base_img->height;
    int bcw = base_img->chroma_width, bch = base_img->chroma_height;
    size_t base_y_sz = (size_t)bw * bh;
    size_t base_cb_sz = (size_t)bcw * bch;
    const uint8_t *by_ptr = base_img->data;
    const uint8_t *bcb_ptr = base_img->data + base_y_sz;
    const uint8_t *bcr_ptr = base_img->data + base_y_sz + base_cb_sz;

    /* Y 分量 */
    if (off_x_px != 0 || off_y_px != 0) {
        for (int y = 0; y < cur_h; y++)
            memcpy(buf->y + y * cur_w, diff->y + y * cur_w, cur_w);
        for (int cy = 0; cy < cur_h; cy++) {
            int by = cy + off_y_px;
            if (by < 0 || by >= bh) continue;
            for (int cx = 0; cx < cur_w; cx++) {
                int bx = cx + off_x_px;
                if (bx < 0 || bx >= bw) continue;
                buf->y[cy * cur_w + cx] = (uint8_t)(
                    (int16_t)(uint16_t)by_ptr[by * bw + bx] +
                    (int16_t)(int8_t)diff->y[cy * cur_w + cx]);
            }
        }
    } else {
        int overlap_w = cur_w < bw ? cur_w : bw;
        int overlap_h = cur_h < bh ? cur_h : bh;
        for (int y = 0; y < cur_h; y++) {
            for (int x = 0; x < cur_w; x++) {
                if (y < overlap_h && x < overlap_w)
                    buf->y[y * cur_w + x] = (uint8_t)(
                        (int16_t)(uint16_t)by_ptr[y * bw + x] +
                        (int16_t)(int8_t)diff->y[y * cur_w + x]);
                else
                    buf->y[y * cur_w + x] = diff->y[y * cur_w + x];
            }
        }
    }

    /* Cb/Cr 分量 */
    int chr_off_x = (cur_w > 0) ? (int)cmp->offset_x * cur_cw / cur_w : 0;
    int chr_off_y = (cur_h > 0) ? (int)cmp->offset_y * cur_ch / cur_h : 0;
    int cur_subsampled = (cur_cw < cur_w || cur_ch < cur_h);
    int base_subsampled = (bcw < bw || bch < bh);
    const uint8_t *use_bcb = bcb_ptr;
    const uint8_t *use_bcr = bcr_ptr;
    int use_bcw = bcw, use_bch = bch;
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

    for (int y = 0; y < cur_ch; y++)
        memcpy(buf->cb + y * cur_cw, diff->cb + y * cur_cw, cur_cw);
    for (int y = 0; y < cur_ch; y++)
        memcpy(buf->cr + y * cur_cw, diff->cr + y * cur_cw, cur_cw);
    for (int cy = 0; cy < cur_ch; cy++) {
        int by = cy + chr_off_y;
        if (by < 0 || by >= use_bch) continue;
        for (int cx = 0; cx < cur_cw; cx++) {
            int bx = cx + chr_off_x;
            if (bx < 0 || bx >= use_bcw) continue;
            buf->cb[cy * cur_cw + cx] = (uint8_t)(
                (int16_t)(uint16_t)use_bcb[by * use_bcw + bx] +
                (int16_t)(int8_t)diff->cb[cy * cur_cw + cx]);
            buf->cr[cy * cur_cw + cx] = (uint8_t)(
                (int16_t)(uint16_t)use_bcr[by * use_bcw + bx] +
                (int16_t)(int8_t)diff->cr[cy * cur_cw + cx]);
        }
    }
    g_free(tmp_cb_buf);
    g_free(tmp_cr_buf);

    return 0;
}

int decode_kept_jpeg(const cmp_data_t *cmp, kept_data_t *kept)
{
    if (!cmp->kept_jpeg || cmp->kept_jpeg_len <= 0) {
        memset(kept, 0, sizeof(*kept));
        return 0;
    }

    size_t full_jpeg_len = cmp->jpeg_head_len + cmp->kept_jpeg_len;
    uint8_t *full_jpeg = g_malloc(full_jpeg_len);
    if (!full_jpeg) {
        fprintf(stderr, "[restore] 无法分配内存拼接 kept_jpeg\n");
        return -1;
    }
    memcpy(full_jpeg, cmp->jpeg_head, cmp->jpeg_head_len);
    memcpy(full_jpeg + cmp->jpeg_head_len, cmp->kept_jpeg, cmp->kept_jpeg_len);

    if (jpeg_decode_dct_from_mem(full_jpeg, full_jpeg_len, &kept->dct) != 0) {
        fprintf(stderr, "[restore] kept DCT 解码失败\n");
        g_free(full_jpeg);
        return -1;
    }

    image_t *kept_img = NULL;
    if (jpeg_decode_to_pixels(full_jpeg, full_jpeg_len, &kept_img) == 0) {
        kept->w = kept_img->width;
        kept->h = kept_img->height;
        kept->cw = kept_img->chroma_width;
        kept->ch = kept_img->chroma_height;
        size_t ky_sz = (size_t)kept->w * kept->h;
        size_t kcb_sz = (size_t)kept->cw * kept->ch;
        kept->y = g_malloc(ky_sz);
        kept->cb = g_malloc(kcb_sz);
        kept->cr = g_malloc(kcb_sz);
        if (kept->y && kept->cb && kept->cr) {
            memcpy(kept->y, kept_img->data, ky_sz);
            memcpy(kept->cb, kept_img->data + ky_sz, kcb_sz);
            memcpy(kept->cr, kept_img->data + ky_sz + kcb_sz, kcb_sz);
        }
        image_destroy(kept_img);
    }

    g_free(full_jpeg);

    DPRINTF("[restore] kept_jpeg 解码完成: DCT %s, 像素 %s (%dx%d, CbCr %dx%d)\n",
           kept->dct ? "OK" : "FAIL",
           kept->y ? "OK" : "FAIL",
           kept->w, kept->h, kept->cw, kept->ch);

    return 0;
}

void fill_kept_pixels(const cmp_data_t *cmp,
                      const kept_data_t *kept,
                      cur_pixel_buf_t *buf)
{
    if (!kept->y || !kept->cb || !kept->cr || !cmp->kept_bitmap) return;

    int grid = SELECTIVE_SUBGRID_SIZE;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;

    /* Y 分量 */
    int sg_y_cols = (cur_w + grid - 1) / grid;
    int sg_y_rows = (cur_h + grid - 1) / grid;
    size_t bmp_y_len = (sg_y_cols * sg_y_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_y_rows; sgy++) {
        for (int sgx = 0; sgx < sg_y_cols; sgx++) {
            int idx = sgy * sg_y_cols + sgx;
            if (idx / 8 >= (int)bmp_y_len) continue;
            if (!(cmp->kept_bitmap[idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = sgx * grid, py0 = sgy * grid;
            int px1 = px0 + grid, py1 = py0 + grid;
            if (px1 > cur_w) px1 = cur_w;
            if (py1 > cur_h) py1 = cur_h;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->w && y < kept->h)
                        buf->y[y * cur_w + x] = kept->y[y * kept->w + x];
                }
            }
        }
    }

    /* Cb 分量 */
    int sg_cb_cols = (cur_cw + grid - 1) / grid;
    int sg_cb_rows = (cur_ch + grid - 1) / grid;
    size_t bmp_cb_len = (sg_cb_cols * sg_cb_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_cb_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cb_cols; sgx++) {
            int idx = sgy * sg_cb_cols + sgx;
            if (bmp_y_len + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_y_len + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = sgx * grid, py0 = sgy * grid;
            int px1 = px0 + grid, py1 = py0 + grid;
            if (px1 > cur_cw) px1 = cur_cw;
            if (py1 > cur_ch) py1 = cur_ch;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->cw && y < kept->ch)
                        buf->cb[y * cur_cw + x] = kept->cb[y * kept->cw + x];
                }
            }
        }
    }

    /* Cr 分量 */
    int sg_cr_cols = sg_cb_cols;
    int sg_cr_rows = sg_cb_rows;
    size_t bmp_cr_off = bmp_y_len + bmp_cb_len;

    for (int sgy = 0; sgy < sg_cr_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cr_cols; sgx++) {
            int idx = sgy * sg_cr_cols + sgx;
            if (bmp_cr_off + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_cr_off + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = sgx * grid, py0 = sgy * grid;
            int px1 = px0 + grid, py1 = py0 + grid;
            if (px1 > cur_cw) px1 = cur_cw;
            if (py1 > cur_ch) py1 = cur_ch;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->cw && y < kept->ch)
                        buf->cr[y * cur_cw + x] = kept->cr[y * kept->cw + x];
                }
            }
        }
    }

    DPRINTF("[restore] 保留区域像素已填充到 cur 像素\n");
}

int decompress_dct_residuals(const cmp_data_t *cmp,
                              const int cur_bw[3], const int cur_bh[3],
                              const cur_pixel_buf_t *buf,
                              dct_residual_t *res)
{
    memset(res, 0, sizeof(*res));

    if (cmp->y_dct_res_comp && cmp->y_dct_res_comp_len > 0) {
        size_t max_decomp = (size_t)cur_bw[0] * cur_bh[0] * 64 * sizeof(int16_t) * 2;
        size_t decomp_len = 0;
        uint8_t *decomp = cmp_decompress_plane(cmp->y_dct_res_comp,
            cmp->y_dct_res_comp_len, max_decomp, cmp->compress_method, &decomp_len);
        if (decomp && cmp->kept_bitmap) {
            int grid = SELECTIVE_SUBGRID_SIZE;
            int sg_y_cols = (buf->w + grid - 1) / grid;
            int sg_y_rows = (buf->h + grid - 1) / grid;
            int blocks_per_sg = grid / DCTSIZE;
            size_t bmp_y_len = ((size_t)sg_y_cols * sg_y_rows + 7) / 8;
            int total_blocks = cur_bw[0] * cur_bh[0];
            size_t full_size = (size_t)total_blocks * 64 * sizeof(int16_t);
            int16_t *full_res = g_malloc0(full_size);
            if (full_res) {
                int16_t *src = (int16_t *)decomp;
                int16_t *src_end = (int16_t *)(decomp + decomp_len);
                for (int by = 0; by < cur_bh[0]; by++) {
                    for (int bx = 0; bx < cur_bw[0]; bx++) {
                        int sgx = bx / blocks_per_sg, sgy = by / blocks_per_sg;
                        int sg_idx = sgy * sg_y_cols + sgx;
                        if (sg_idx / 8 < (int)bmp_y_len &&
                            !(cmp->kept_bitmap[sg_idx / 8] & (1 << (sg_idx % 8)))) {
                            if (src + 64 <= src_end) {
                                memcpy(&full_res[((size_t)by * cur_bw[0] + bx) * 64],
                                       src, 64 * sizeof(int16_t));
                                src += 64;
                            }
                        }
                    }
                }
                g_free(decomp);
                res->y = full_res;
                res->y_count = (size_t)total_blocks * 64;
            } else {
                res->y_count = decomp_len / sizeof(int16_t);
                res->y = (int16_t *)decomp;
            }
        } else if (decomp) {
            res->y_count = decomp_len / sizeof(int16_t);
            res->y = (int16_t *)decomp;
        }
    }

    if (cmp->cb_dct_res_comp && cmp->cb_dct_res_comp_len > 0) {
        size_t max_decomp = (size_t)cur_bw[1] * cur_bh[1] * 64 * sizeof(int16_t) * 2;
        size_t decomp_len = 0;
        uint8_t *decomp = cmp_decompress_plane(cmp->cb_dct_res_comp,
            cmp->cb_dct_res_comp_len, max_decomp, cmp->compress_method, &decomp_len);
        if (decomp) {
            res->cb_count = decomp_len / sizeof(int16_t);
            res->cb = (int16_t *)decomp;
        }
    }

    if (cmp->cr_dct_res_comp && cmp->cr_dct_res_comp_len > 0) {
        size_t max_decomp = (size_t)cur_bw[2] * cur_bh[2] * 64 * sizeof(int16_t) * 2;
        size_t decomp_len = 0;
        uint8_t *decomp = cmp_decompress_plane(cmp->cr_dct_res_comp,
            cmp->cr_dct_res_comp_len, max_decomp, cmp->compress_method, &decomp_len);
        if (decomp) {
            res->cr_count = decomp_len / sizeof(int16_t);
            res->cr = (int16_t *)decomp;
        }
    }

    if (res->y || res->cb || res->cr) {
        DPRINTF("[restore] DCT残差解压完成: Y=%zu, Cb=%zu, Cr=%zu coeffs\n",
               res->y_count, res->cb_count, res->cr_count);
    }

    return 0;
}

void apply_dct_residuals(dct_coeff_t *cur_dct,
                         const dct_residual_t *res,
                         const int cur_bw[3], const int cur_bh[3])
{
    (void)cur_bh;
    if (!cur_dct) return;

    if (res->y && res->y_count > 0) {
        size_t total = (size_t)cur_bw[0] * cur_bh[0] * 64;
        size_t count = res->y_count < total ? res->y_count : total;
        for (size_t i = 0; i < count; i++) {
            cur_dct->coeffs[0][i] ^= res->y[i];
        }
    }
    if (res->cb && res->cb_count > 0) {
        size_t total = (size_t)cur_bw[1] * cur_bh[1] * 64;
        size_t count = res->cb_count < total ? res->cb_count : total;
        for (size_t i = 0; i < count; i++) {
            cur_dct->coeffs[1][i] ^= res->cb[i];
        }
    }
    if (res->cr && res->cr_count > 0) {
        size_t total = (size_t)cur_bw[2] * cur_bh[2] * 64;
        size_t count = res->cr_count < total ? res->cr_count : total;
        for (size_t i = 0; i < count; i++) {
            cur_dct->coeffs[2][i] ^= res->cr[i];
        }
    }

    if (res->y || res->cb || res->cr)
        DPRINTF("[restore] DCT残差已应用, 非保留区域DCT系数已无损还原\n");
}

void apply_kept_dct(const cmp_data_t *cmp,
                    const kept_data_t *kept,
                    dct_coeff_t *cur_dct,
                    const cur_pixel_buf_t *buf,
                    const int cur_bw[3], const int cur_bh[3])
{
    if (!cur_dct || !kept->dct || !cmp->kept_bitmap) return;

    int grid = SELECTIVE_SUBGRID_SIZE;
    int blocks_per_sg = grid / DCTSIZE;
    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;

    /* Y 分量 */
    int sg_y_cols = (cur_w + grid - 1) / grid;
    int sg_y_rows = (cur_h + grid - 1) / grid;
    size_t bmp_y_len = (sg_y_cols * sg_y_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_y_rows; sgy++) {
        for (int sgx = 0; sgx < sg_y_cols; sgx++) {
            int idx = sgy * sg_y_cols + sgx;
            if (idx / 8 >= (int)bmp_y_len) continue;
            if (!(cmp->kept_bitmap[idx / 8] & (1 << (idx % 8)))) continue;

            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > cur_bw[0]) bx1 = cur_bw[0];
            if (by1 > cur_bh[0]) by1 = cur_bh[0];

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    if (bx < kept->dct->blocks_w[0] && by < kept->dct->blocks_h[0]) {
                        int16_t *src = &kept->dct->coeffs[0][((size_t)by * kept->dct->blocks_w[0] + bx) * 64];
                        int16_t *dst = &cur_dct->coeffs[0][((size_t)by * cur_bw[0] + bx) * 64];
                        memcpy(dst, src, 64 * sizeof(int16_t));
                    }
                }
            }
        }
    }

    /* Cb 分量 */
    int sg_cb_cols = (cur_cw + grid - 1) / grid;
    int sg_cb_rows = (cur_ch + grid - 1) / grid;
    size_t bmp_cb_len = (sg_cb_cols * sg_cb_rows + 7) / 8;

    for (int sgy = 0; sgy < sg_cb_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cb_cols; sgx++) {
            int idx = sgy * sg_cb_cols + sgx;
            if (bmp_y_len + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_y_len + idx / 8] & (1 << (idx % 8)))) continue;

            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > cur_bw[1]) bx1 = cur_bw[1];
            if (by1 > cur_bh[1]) by1 = cur_bh[1];

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    if (bx < kept->dct->blocks_w[1] && by < kept->dct->blocks_h[1]) {
                        int16_t *src = &kept->dct->coeffs[1][((size_t)by * kept->dct->blocks_w[1] + bx) * 64];
                        int16_t *dst = &cur_dct->coeffs[1][((size_t)by * cur_bw[1] + bx) * 64];
                        memcpy(dst, src, 64 * sizeof(int16_t));
                    }
                }
            }
        }
    }

    /* Cr 分量 */
    int sg_cr_cols = sg_cb_cols;
    int sg_cr_rows = sg_cb_rows;
    size_t bmp_cr_off = bmp_y_len + bmp_cb_len;

    for (int sgy = 0; sgy < sg_cr_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cr_cols; sgx++) {
            int idx = sgy * sg_cr_cols + sgx;
            if (bmp_cr_off + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_cr_off + idx / 8] & (1 << (idx % 8)))) continue;

            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > cur_bw[2]) bx1 = cur_bw[2];
            if (by1 > cur_bh[2]) by1 = cur_bh[2];

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    if (bx < kept->dct->blocks_w[2] && by < kept->dct->blocks_h[2]) {
                        int16_t *src = &kept->dct->coeffs[2][((size_t)by * kept->dct->blocks_w[2] + bx) * 64];
                        int16_t *dst = &cur_dct->coeffs[2][((size_t)by * cur_bw[2] + bx) * 64];
                        memcpy(dst, src, 64 * sizeof(int16_t));
                    }
                }
            }
        }
    }
}
