#ifndef RESTORE_METHODS_H
#define RESTORE_METHODS_H

#include "../include/image_dedup.h"
#include "restore_common.h"

/**
 * restore_by_imdedup - METHOD_IMDEDUP 恢复 (DCT块去重指令流)
 */
int restore_by_imdedup(const char *output_path, const cmp_data_t *cmp,
                       const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_adaptive - 自适应双路径恢复 (DCT_SUB / SIGNED_QUANT)
 *
 * compass 恒等变换时经 restore_by_compass 调用;
 * 按 cmp->flags 的 CMP_FLAG_ADAPTIVE_DCT_SUB 位自动分派。
 */
int restore_by_adaptive(const char *output_path, const cmp_data_t *cmp,
                        const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

/**
 * restore_by_compass - METHOD_COMPASS 恢复 (旋转/翻转自适应)
 */
int restore_by_compass(const char *output_path, const cmp_data_t *cmp,
                       const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3]);

#endif /* RESTORE_METHODS_H */
