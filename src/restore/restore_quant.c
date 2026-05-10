/**
 * restore_quant.c - METHOD_DELTA_QUANT 恢复
 *
 * 与 restore_selective.c 几乎相同，区别在于：
 * 解压像素差量后，先进行反量化 (diff *= DELTA_QUANT_DIV)，
 * 再进行后续的 base+diff 恢复步骤。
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

/**
 * dequantize_diff - 反量化像素差量 (lossy: diff *= DELTA_QUANT_DIV)
 */
static void dequantize_diff(uint8_t *diff, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        int val = (int)diff[i] * DELTA_QUANT_DIV;
        // diff[i] = (uint8_t)(val > 255 ? 255 : val);
        diff[i] = (uint8_t)val; // 允许溢出，保持与量化前的差量分布一致
    }
}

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
        fprintf(stderr, "[restore:quant] 差量解压失败\n");
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    DPRINTF("[restore:quant] 像素差量解压完成 (RLE前): Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);

    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    diff->y = rle_decode_zeros(y_decomp, diff->y_len, &y_rle_len);
    diff->cb = rle_decode_zeros(cb_decomp, diff->cb_len, &cb_rle_len);
    diff->cr = rle_decode_zeros(cr_decomp, diff->cr_len, &cr_rle_len);

    g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);

    if (!diff->y || !diff->cb || !diff->cr) {
        fprintf(stderr, "[restore:quant] RLE 解码失败\n");
        g_free(diff->y); g_free(diff->cb); g_free(diff->cr);
        return -1;
    }

    diff->y_len = y_rle_len;
    diff->cb_len = cb_rle_len;
    diff->cr_len = cr_rle_len;

    DPRINTF("[restore:quant] 像素差量RLE解码完成: Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);

    /* 反量化 (与 restore_by_selective 的关键区别) */
    dequantize_diff(diff->y, diff->y_len);
    dequantize_diff(diff->cb, diff->cb_len);
    dequantize_diff(diff->cr, diff->cr_len);
    DPRINTF("[restore:quant] 像素差量已反量化 (div=%d)\n", DELTA_QUANT_DIV);

    return 0;
}

/* ============================================================
 *  主恢复函数
 * ============================================================ */

int restore_by_quant(const char *output_path, const cmp_data_t *cmp,
                     const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    (void)base_dct;

    pixel_diff_t diff = {NULL, NULL, NULL, 0, 0, 0};
    cur_pixel_buf_t cur_buf = {NULL, NULL, NULL, 0, 0, 0, 0};
    kept_data_t kept = {NULL, NULL, NULL, NULL, 0, 0, 0, 0};
    image_t *base_img = NULL;
    int ret = -1;

    /* 1. 解压像素域差量 (zstd+RLE) + 反量化 */
    if (decompress_pixel_diff(cmp, cur_bw, cur_bh, &diff) != 0) {
        goto cleanup;
    }

    /* 2. base+diff 恢复像素 + fill kept 像素 → 得到完整像素图 */
    if (jpeg_decode_file_to_pixels(cmp->base_path, &base_img) != 0) goto cleanup;
    if (init_cur_pixel_buf(cmp, cur_bw, cur_bh, &cur_buf) != 0) goto cleanup;

    if (cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED) {
        if (apply_pixel_layout_optimized(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;
    } else {
        if (apply_base_plus_diff(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;
    }

    if (decode_kept_jpeg(cmp, &kept) != 0) goto cleanup;
    fill_kept_pixels(cmp, &kept, &cur_buf);

    /* 3. 直接用像素编码为 JPEG (有损方法，无需 DCT 残差/apply_kept_dct) */
    ret = encode_jpeg_pixels_with_head_replace(output_path,
                                                cur_buf.y, cur_buf.cb, cur_buf.cr,
                                                cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch,
                                                cmp->jpeg_head, cmp->jpeg_head_len);

cleanup:
    if (kept.dct) dct_coeff_destroy(kept.dct);
    if (base_img) image_destroy(base_img);
    g_free(cur_buf.y); g_free(cur_buf.cb); g_free(cur_buf.cr);
    g_free(diff.y); g_free(diff.cb); g_free(diff.cr);
    g_free(kept.y); g_free(kept.cb); g_free(kept.cr);

    return ret;
}
