/**
 * restore_delta_jpeg.c - METHOD_DELTA_JPEG 恢复
 *
 * 步骤1 (解压像素差量) 使用 JPEG 解码, 其余步骤使用 selective_common 共享函数。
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

/* ============================================================
 *  步骤1: JPEG解码像素域差量
 * ============================================================ */

static int decompress_pixel_diff_jpeg(const cmp_data_t *cmp,
                                       const int cur_bw[3], const int cur_bh[3],
                                       pixel_diff_t *diff)
{
    (void)cur_bw; (void)cur_bh;

    if (!cmp->y_comp || cmp->y_comp_len == 0) {
        fprintf(stderr, "[restore:dj] 无delta JPEG数据\n");
        return -1;
    }

    image_t *delta_img = NULL;
    if (jpeg_decode_to_pixels(cmp->y_comp, cmp->y_comp_len, &delta_img) != 0) {
        fprintf(stderr, "[restore:dj] delta JPEG解码失败\n");
        return -1;
    }

    int w = delta_img->width;
    int h = delta_img->height;
    int cw = delta_img->chroma_width;
    int ch = delta_img->chroma_height;

    size_t y_sz = (size_t)w * h;
    size_t cb_sz = (size_t)cw * ch;

    diff->y = g_malloc(y_sz);
    diff->cb = g_malloc(cb_sz);
    diff->cr = g_malloc(cb_sz);

    if (!diff->y || !diff->cb || !diff->cr) {
        g_free(diff->y); g_free(diff->cb); g_free(diff->cr);
        image_destroy(delta_img);
        return -1;
    }

    memcpy(diff->y,  delta_img->data, y_sz);
    memcpy(diff->cb, delta_img->data + y_sz, cb_sz);
    memcpy(diff->cr, delta_img->data + y_sz + cb_sz, cb_sz);

    diff->y_len = y_sz;
    diff->cb_len = cb_sz;
    diff->cr_len = cb_sz;

    DPRINTF("[restore:dj] delta JPEG解码完成: Y=%zu, Cb=%zu, Cr=%zu bytes (图像 %dx%d, CbCr %dx%d)\n",
           diff->y_len, diff->cb_len, diff->cr_len, w, h, cw, ch);

    image_destroy(delta_img);
    return 0;
}

/* ============================================================
 *  主恢复函数
 * ============================================================ */

int restore_by_delta_jpeg(const char *output_path, const cmp_data_t *cmp,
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

    /* 1. JPEG解码像素域差量 */
    if (decompress_pixel_diff_jpeg(cmp, cur_bw, cur_bh, &diff) != 0) {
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
