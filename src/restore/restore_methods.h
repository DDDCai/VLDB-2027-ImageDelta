#ifndef RESTORE_METHODS_H
#define RESTORE_METHODS_H

#include "../include/image_dedup.h"
#include "restore_common.h"

/**
 * restore_by_imdedup - METHOD_IMDEDUP 恢复 (DCT块去重指令流)
 *
 * @base:    差量链内存产物 (DCT/head), 免落盘重解码
 * @out_dct: [输出] 重建 DCT 所有权外传 (可 NULL), 供父层作 base 产物
 * @decode_pixels: bench 像素口径 (0=否): 为 1 时在编码落盘前立即把
 *           重建 DCT IDCT 解码为像素, 并把产出时刻写入
 *           g_restore_pixel_ready_ms (bench 的 restore 止于像素)
 */
int restore_by_imdedup(const char *output_path, const cmp_data_t *cmp,
                       const restore_product_t *base,
                       const int cur_bw[3], const int cur_bh[3],
                       dct_coeff_t **out_dct, int decode_pixels);

/**
 * restore_by_adaptive - 自适应双路径恢复 (DCT_SUB / SIGNED_QUANT)
 *
 * compass 恒等变换时经 restore_by_compass 调用;
 * 按 cmp->flags 的 CMP_FLAG_ADAPTIVE_DCT_SUB 位自动分派。
 * @output_path: 为 NULL 时跳过编码落盘, 仅产出内存产物 (链上中间图场景)
 */
int restore_by_adaptive(const char *output_path, const cmp_data_t *cmp,
                        const restore_product_t *base,
                        const int cur_bw[3], const int cur_bh[3],
                        dct_coeff_t **out_dct, image_t **out_img);

/**
 * restore_by_compass - METHOD_COMPASS 恢复 (旋转/翻转自适应)
 */
int restore_by_compass(const char *output_path, const cmp_data_t *cmp,
                       const restore_product_t *base,
                       const int cur_bw[3], const int cur_bh[3],
                       dct_coeff_t **out_dct, image_t **out_img);

#endif /* RESTORE_METHODS_H */
