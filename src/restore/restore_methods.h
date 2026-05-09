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

#endif /* RESTORE_METHODS_H */
