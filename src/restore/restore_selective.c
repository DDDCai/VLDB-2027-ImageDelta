/**
 * restore_selective.c - METHOD_PIXEL_ENTROPY 恢复
 *
 * 步骤1 (解压像素差量) 使用 zstd+RLE, 其余步骤使用 selective_common 共享函数。
 */
#include <stdio.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include "restore_common.h"
#include "restore_methods.h"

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
