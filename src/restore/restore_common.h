#ifndef RESTORE_COMMON_H
#define RESTORE_COMMON_H

#include "../include/image_dedup.h"
#include "common/selective_common.h"

/* cmp_data_t 已在 image_dedup.h 中定义 */

/* ============================================================
 *  公共函数声明
 * ============================================================ */

int cmp_parse(const char *cmp_path, cmp_data_t *cmp);
void cmp_data_free(cmp_data_t *cmp);
int get_pixel_dims_from_jpeg_head(const uint8_t *jpeg_head, size_t jpeg_head_len,
                                   int *width, int *height,
                                   int *chroma_width, int *chroma_height);
size_t check_jpeg_header(const uint8_t *jpeg_data, size_t jpeg_len, uint8_t marker);
void restore_dct_xor(const dct_coeff_t *base, const int16_t *diff,
                     size_t diff_len, int comp_idx, dct_coeff_t *out);
int encode_jpeg_from_dct(const char *output_path,
                         const dct_coeff_t *dct,
                         const uint8_t *jpeg_head, size_t jpeg_head_len,
                         const char *base_path);
int encode_jpeg_pixels_with_head_replace(const char *output_path,
                                        const uint8_t *cur_y, const uint8_t *cur_cb, const uint8_t *cur_cr,
                                        int cur_w, int cur_h, int cur_cw, int cur_ch,
                                        const uint8_t *jpeg_head, size_t jpeg_head_len);

/* 像素差量解压 (zstd+RLE) — selective / quant / signed_quant 共用 */
int decompress_pixel_diff(const cmp_data_t *cmp,
                          const int cur_bw[3], const int cur_bh[3],
                          pixel_diff_t *diff);

#endif /* RESTORE_COMMON_H */
