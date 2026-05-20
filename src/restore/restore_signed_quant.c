/**
 * restore_signed_quant.c - METHOD_DELTA_SIGNED_QUANT 恢复
 *
 * 步骤:
 *   1. 解压像素域差量 (zstd+RLE) — decompress_pixel_diff (共享)
 *   2. signed 反量化: diff = (int8_t)diff * DELTA_QUANT_DIV
 *   3. base+diff 恢复像素 — apply_base_plus_diff_signed / apply_pixel_layout_optimized_signed
 *   4. fill kept 像素
 *   5. 用像素编码为 JPEG
 */
#include <stdint.h>
#include <stdio.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include "restore_common.h"
#include "restore_methods.h"

/**
 * dequantize_diff_signed - signed 反量化
 *   diff[i] = (uint8_t)((int8_t)diff[i] * DELTA_QUANT_DIV)
 * (int8_t) cast 符号扩展, 乘以 Q 后截断为 uint8, 保证符号正确。
 */
static void dequantize_diff_signed(uint8_t *diff, size_t len)
{
    for (size_t i = 0; i < len; i++)
        diff[i] = (uint8_t)((int8_t)diff[i] * DELTA_QUANT_DIV);
}

/* ============================================================
 *  主恢复函数
 * ============================================================ */

int restore_by_signed_quant(const char *output_path, const cmp_data_t *cmp,
                             const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    (void)base_dct;

    pixel_diff_t diff = {NULL, NULL, NULL, 0, 0, 0};
    cur_pixel_buf_t cur_buf = {NULL, NULL, NULL, 0, 0, 0, 0};
    kept_data_t kept = {NULL, NULL, NULL, NULL, 0, 0, 0, 0};
    image_t *base_img = NULL;
    int ret = -1;

    /* 1. 解压像素域差量 (zstd+RLE) */
    if (decompress_pixel_diff(cmp, cur_bw, cur_bh, &diff) != 0) {
        goto cleanup;
    }

    /* 2. signed 反量化 */
    dequantize_diff_signed(diff.y, diff.y_len);
    dequantize_diff_signed(diff.cb, diff.cb_len);
    dequantize_diff_signed(diff.cr, diff.cr_len);
    DPRINTF("[restore:signed_quant] signed反量化完成 (Q=%d)\n", DELTA_QUANT_DIV);

    /* 3. base+diff 恢复像素 + fill kept 像素 */
    if (jpeg_decode_file_to_pixels(cmp->base_path, &base_img) != 0) goto cleanup;
    if (init_cur_pixel_buf(cmp, cur_bw, cur_bh, &cur_buf) != 0) goto cleanup;

    if (cmp->flags & CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED) {
        if (apply_pixel_layout_optimized_signed(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;
    } else {
        if (apply_base_plus_diff_signed(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;
    }

    if (decode_kept_jpeg(cmp, &kept) != 0) goto cleanup;
    fill_kept_pixels(cmp, &kept, &cur_buf);

    /* 4. 用像素编码为 JPEG (有损方法, 无需 DCT 残差) */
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
