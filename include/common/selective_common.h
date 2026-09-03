/**
 * selective_common.h - compass SIGNED_QUANT 路径共享数据结构与函数声明
 *
 * 压缩阶段: kept 块 DCT 编码; 恢复阶段: 像素差量还原, kept 区域填充。
 * 位图网格: 每 DCT 块 1 位 (8x8 像素), 三分量 (Y/Cb/Cr) 段依次拼接,
 * 网格尺寸 = ceil(分量像素宽/8) x ceil(分量像素高/8)。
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

/* ============================================================
 *  压缩阶段共享函数
 * ============================================================ */

/* 编码保留区域的 DCT 块为 JPEG 扫描数据 */
int selective_encode_kept_dct(pipe_item_t *item);

/* ============================================================
 *  恢复阶段共享函数
 * ============================================================ */

/* 初始化 cur 像素缓冲区 */
int init_cur_pixel_buf(const cmp_data_t *cmp, const int cur_bw[3], const int cur_bh[3],
                        cur_pixel_buf_t *buf);

/* signed 反量化 + 重心重建: (int8_t)q × DELTA_QUANT_DIV 后按截断残差
 * 区间质心 (Q-1)/2 加偏置, 消除向零截断"拉向 base"的系统性偏置
 * (MSE ≈ Q²/3 → ≈ Q²/12), 码流保持比特级不变。
 * adaptive/compass 的 SIGNED_QUANT 恢复路径共用 */
void dequantize_diff_signed(uint8_t *diff, size_t len);

/* signed 版本: base + diff 相加 (diff 按 int8 符号扩展后与 base 相加)
 * compass/adaptive 的 SIGNED_QUANT 恢复路径使用 */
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

#endif /* SELECTIVE_COMMON_H */
