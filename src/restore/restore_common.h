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
/* ============================================================
 *  差量链内存产物
 * ============================================================ */

/* restore_single 重建一图后的内存产物: 父层沿链直接消费,
 * 免去 "编码 jpg → 父层重新解码" 往返; 单文件恢复模式下中间图
 * 不落盘, 本产物是 base 数据的唯一通道 */
typedef struct restore_product {
    dct_coeff_t *dct;      /* 重建 DCT (缺失时由 img 经 product_derive_dct 补齐) */
    image_t     *img;      /* 重建像素 (SQ/旋转路径节点三平面非 NULL; DCT 路径节点 NULL) */
    uint8_t     *head;     /* 该图 jpeg head 副本 (子层提取量化表用) */
    size_t       head_len;
    uint8_t      ncomp;    /* head 分量数 (1=灰度, 3=YCbCr), 供子层分量数感知 */
} restore_product_t;

/* 有损节点产物补齐 DCT: 由重建像素经 FDCT+量化 (head 量化表) 直接得到
 * 系数, 与旧流程 "像素编码 jpg → 解码 DCT" 逐系数一致 (仅跳过熵编码)。
 * 压缩端宽松链策略允许 DCT_SUB 子图挂有损 base, 此时必须反演 */
int product_derive_dct(restore_product_t *p);

/* 取 base 的 Y 平面像素 (恒返回新 image_t, 调用方 image_destroy):
 * 产物自带像素则拷贝; 否则由产物 DCT + head 反演
 * (jpeg_decode_pixels_from_dct_coeffs, 与压缩端像素管道同源逐位一致) */
int restore_base_y_pixels(const restore_product_t *base, image_t **img_out);

int encode_jpeg_from_dct(const char *output_path,
                         const dct_coeff_t *dct,
                         const uint8_t *jpeg_head, size_t jpeg_head_len);
int encode_jpeg_pixels_with_head_replace(const char *output_path,
                                        const uint8_t *cur_y, const uint8_t *cur_cb, const uint8_t *cur_cr,
                                        int cur_w, int cur_h, int cur_cw, int cur_ch,
                                        const uint8_t *jpeg_head, size_t jpeg_head_len);

/* 像素差量解压 (zstd+RLE) — selective / quant / signed_quant 共用 */
int decompress_pixel_diff(const cmp_data_t *cmp,
                          const int cur_bw[3], const int cur_bh[3],
                          pixel_diff_t *diff);

#endif /* RESTORE_COMMON_H */
