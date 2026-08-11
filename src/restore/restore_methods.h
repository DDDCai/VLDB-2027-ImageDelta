#ifndef RESTORE_METHODS_H
#define RESTORE_METHODS_H

#include "../include/image_dedup.h"
#include "restore_common.h"

/**
 * restore_by_pixel - DIFF_METHOD_PIXEL 恢复 (使用RLE+zstd)
 */
int restore_by_pixel(const char *output_path, const cmp_data_t *cmp,
                     const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_pixel_png - DIFF_METHOD_PIXEL 恢复 (使用PNG_pred+zstd)
 */
int restore_by_pixel_png(const char *output_path, const cmp_data_t *cmp,
                        const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_dct - DIFF_METHOD_DCT 恢复
 */
int restore_by_dct(const char *output_path, const cmp_data_t *cmp,
                   const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_selective - DIFF_METHOD_PIXEL_SELECTIVE/ENTROPY 恢复
 */
int restore_by_selective(const char *output_path, const cmp_data_t *cmp,
                         const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_imdedup - DIFF_METHOD_IMDEDUP 恢复
 */
int restore_by_imdedup(const char *output_path, const cmp_data_t *cmp,
                       const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_delta_jpeg - METHOD_DELTA_JPEG 恢复 (JPEG解码差量图)
 */
int restore_by_delta_jpeg(const char *output_path, const cmp_data_t *cmp,
                           const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_quant - METHOD_DELTA_QUANT 恢复 (量化差量反量化+恢复)
 */
int restore_by_quant(const char *output_path, const cmp_data_t *cmp,
                     const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_signed_quant - METHOD_DELTA_SIGNED_QUANT 恢复 (无量化差量+恢复)
 */
int restore_by_signed_quant(const char *output_path, const cmp_data_t *cmp,
                             const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_dct_sub - METHOD_DCT_SUB 恢复 (DCT域减法差量+恢复)
 */
int restore_by_dct_sub(const char *output_path, const cmp_data_t *cmp,
                       const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_adaptive - METHOD_ADAPTIVE 恢复 (自适应 DCT_SUB / SIGNED_QUANT)
 */
int restore_by_adaptive(const char *output_path, const cmp_data_t *cmp,
                        const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_compass - METHOD_COMPASS 恢复 (旋转/翻转自适应)
 */
int restore_by_compass(const char *output_path, const cmp_data_t *cmp,
                       const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

#endif /* RESTORE_METHODS_H */
