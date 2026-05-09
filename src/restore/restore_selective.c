/**
 * restore_selective.c - METHOD_PIXEL_ENTROPY 恢复
 *
 * 步骤1 (解压像素差量) 使用 zstd+RLE, 其余步骤使用 selective_common 共享函数。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

extern uint8_t *rle_decode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len);

/* ============================================================
 *  步骤1: 解压像素域差量 (zstd + RLE)
 * ============================================================ */

static int decompress_pixel_diff(const cmp_data_t *cmp,
                                  const int cur_bw[3], const int cur_bh[3],
                                  pixel_diff_t *diff)
{
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    size_t y_plane_size = (size_t)cur_w * cur_h;
    size_t cb_plane_size = (size_t)cur_cw * cur_ch;

    uint8_t *y_decomp = cmp_decompress_plane(cmp->y_comp, cmp->y_comp_len,
                                              y_plane_size * 2, cmp->compress_method, &diff->y_len);
    uint8_t *cb_decomp = cmp_decompress_plane(cmp->cb_comp, cmp->cb_comp_len,
                                               cb_plane_size * 4, cmp->compress_method, &diff->cb_len);
    uint8_t *cr_decomp = cmp_decompress_plane(cmp->cr_comp, cmp->cr_comp_len,
                                               cb_plane_size * 4, cmp->compress_method, &diff->cr_len);

    if (!y_decomp || !cb_decomp || !cr_decomp) {
        fprintf(stderr, "[restore:sel] 差量解压失败\n");
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    DPRINTF("[restore:sel] 像素差量解压完成 (RLE前): Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);

    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    diff->y = rle_decode_zeros(y_decomp, diff->y_len, &y_rle_len);
    diff->cb = rle_decode_zeros(cb_decomp, diff->cb_len, &cb_rle_len);
    diff->cr = rle_decode_zeros(cr_decomp, diff->cr_len, &cr_rle_len);

    g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);

    if (!diff->y || !diff->cb || !diff->cr) {
        fprintf(stderr, "[restore:sel] RLE 解码失败\n");
        g_free(diff->y); g_free(diff->cb); g_free(diff->cr);
        return -1;
    }

    diff->y_len = y_rle_len;
    diff->cb_len = cb_rle_len;
    diff->cr_len = cr_rle_len;

    DPRINTF("[restore:sel] 像素差量RLE解码完成: Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);
    return 0;
}

/* ============================================================
 *  主恢复函数
 * ============================================================ */

int restore_by_selective(const char *output_path, const cmp_data_t *cmp,
                         const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    (void)base_dct;

    pixel_diff_t diff = {NULL, NULL, NULL, 0, 0, 0};
    cur_pixel_buf_t cur_buf = {NULL, NULL, NULL, 0, 0, 0, 0};
    kept_data_t kept = {NULL, NULL, NULL, NULL, 0, 0, 0, 0};
    dct_residual_t dct_res = {NULL, NULL, NULL, 0, 0, 0};
    image_t *base_img = NULL;
    dct_coeff_t *cur_dct = NULL;
    int ret = -1;

    /* 1. 解压像素域差量 (zstd+RLE) */
    if (decompress_pixel_diff(cmp, cur_bw, cur_bh, &diff) != 0) {
        goto cleanup;
    }

    /* 2-11: 共享恢复步骤 */
    if (jpeg_decode_file_to_pixels(cmp->base_path, &base_img) != 0) goto cleanup;
    if (init_cur_pixel_buf(cmp, cur_bw, cur_bh, &cur_buf) != 0) goto cleanup;

    if (cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED) {
        if (apply_pixel_layout_optimized(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;
    } else {
        if (apply_base_plus_diff(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;
    }

    if (decode_kept_jpeg(cmp, &kept) != 0) goto cleanup;
    fill_kept_pixels(cmp, &kept, &cur_buf);

    if (decompress_dct_residuals(cmp, cur_bw, cur_bh, &cur_buf, &dct_res) != 0) goto cleanup;

    if (jpeg_encode_pixels_to_dct_direct(cur_buf.y, cur_buf.cb, cur_buf.cr,
                                         cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch,
                                         cmp->jpeg_head, cmp->jpeg_head_len, &cur_dct) != 0) {
        fprintf(stderr, "[restore] 像素→DCT编码失败\n");
        goto cleanup;
    }

    apply_dct_residuals(cur_dct, &dct_res, cur_bw, cur_bh);
    apply_kept_dct(cmp, &kept, cur_dct, &cur_buf, cur_bw, cur_bh);

    if (cur_dct) {
        ret = encode_jpeg_from_dct(output_path, cur_dct,
                                    cmp->jpeg_head, cmp->jpeg_head_len,
                                    cmp->base_path);
    }

cleanup:
    if (cur_dct) dct_coeff_destroy(cur_dct);
    if (kept.dct) dct_coeff_destroy(kept.dct);
    if (base_img) image_destroy(base_img);
    g_free(cur_buf.y); g_free(cur_buf.cb); g_free(cur_buf.cr);
    g_free(diff.y); g_free(diff.cb); g_free(diff.cr);
    g_free(kept.y); g_free(kept.cb); g_free(kept.cr);
    g_free(dct_res.y); g_free(dct_res.cb); g_free(dct_res.cr);

    return ret;
}
