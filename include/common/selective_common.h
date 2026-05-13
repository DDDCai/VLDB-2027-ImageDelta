/**
 * selective_common.h - PIXEL_ENTROPY / DELTA_JPEG 共享数据结构与函数声明
 *
 * 两个方法共用: 保留区域编码、DCT残差压缩/解压、像素恢复等步骤。
 */
#ifndef SELECTIVE_COMMON_H
#define SELECTIVE_COMMON_H

#include "../include/image_dedup.h"

/* ============================================================
 *  共享数据结构
 * ============================================================ */

/* 像素域差量 */
typedef struct {
    uint8_t *y;
    uint8_t *cb;
    uint8_t *cr;
    size_t   y_len;
    size_t   cb_len;
    size_t   cr_len;
} pixel_diff_t;

/* cur 像素缓冲区 */
typedef struct {
    uint8_t *y;
    uint8_t *cb;
    uint8_t *cr;
    int      w, h, cw, ch;
} cur_pixel_buf_t;

/* 保留区域解码结果 */
typedef struct {
    dct_coeff_t *dct;
    uint8_t *y, *cb, *cr;
    int      w, h, cw, ch;
} kept_data_t;

/* DCT 残差 */
typedef struct {
    int16_t *y;
    int16_t *cb;
    int16_t *cr;
    size_t   y_count;
    size_t   cb_count;
    size_t   cr_count;
} dct_residual_t;

/* ============================================================
 *  压缩阶段共享函数
 * ============================================================ */

/* 编码保留区域的 DCT 块为 JPEG 扫描数据 */
int selective_encode_kept_dct(pipe_item_t *item);

/* 压缩 DCT 残差 (紧凑+ZSTD) */
int compress_dct_residuals(pipe_item_t *item,
                           uint8_t **yr_res_comp_out, size_t *yr_comp_len_out,
                           uint8_t **cbr_res_comp_out, size_t *cbr_comp_len_out,
                           uint8_t **crr_res_comp_out, size_t *crr_comp_len_out);

/* ============================================================
 *  恢复阶段共享函数
 * ============================================================ */

/* 初始化 cur 像素缓冲区 */
int init_cur_pixel_buf(const cmp_data_t *cmp, const int cur_bw[3], const int cur_bh[3],
                        cur_pixel_buf_t *buf);

/* pixel layout optimized 方法: base像素+DCT拟合+diff */
int apply_pixel_layout_optimized(const cmp_data_t *cmp,
                                 const image_t *base_img,
                                 const pixel_diff_t *diff,
                                 cur_pixel_buf_t *buf);

/* base + diff 直接相加方法 */
int apply_base_plus_diff(const cmp_data_t *cmp,
                         const image_t *base_img,
                         const pixel_diff_t *diff,
                         cur_pixel_buf_t *buf);

/* signed 版本 (diff 按 int8 符号扩展后相加, METHOD_DELTA_SIGNED_QUANT 用) */
int apply_pixel_layout_optimized_signed(const cmp_data_t *cmp,
                                        const image_t *base_img,
                                        const pixel_diff_t *diff,
                                        cur_pixel_buf_t *buf);

int apply_base_plus_diff_signed(const cmp_data_t *cmp,
                                const image_t *base_img,
                                const pixel_diff_t *diff,
                                cur_pixel_buf_t *buf);

/* 解码 kept_jpeg 为 DCT 和像素 */
int decode_kept_jpeg(const cmp_data_t *cmp, kept_data_t *kept);

/* 用 kept 像素填充保留区域 */
void fill_kept_pixels(const cmp_data_t *cmp,
                      const kept_data_t *kept,
                      cur_pixel_buf_t *buf);

/* 解压 DCT 残差 */
int decompress_dct_residuals(const cmp_data_t *cmp,
                              const int cur_bw[3], const int cur_bh[3],
                              const cur_pixel_buf_t *buf,
                              dct_residual_t *res);

/* 应用 DCT 残差 (XOR 无损恢复) */
void apply_dct_residuals(dct_coeff_t *cur_dct,
                         const dct_residual_t *res,
                         const int cur_bw[3], const int cur_bh[3]);

/* 用 kept_dct 覆盖保留区域 */
void apply_kept_dct(const cmp_data_t *cmp,
                    const kept_data_t *kept,
                    dct_coeff_t *cur_dct,
                    const cur_pixel_buf_t *buf,
                    const int cur_bw[3], const int cur_bh[3]);

#endif /* SELECTIVE_COMMON_H */
