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

/**
 * selective_encode_kept_jls - kept 数据 JPEG-LS 产码 (KJLS 三流容器,
 * Near=DELTA_QUANT_DIV-1; diff 阶段 SQ 分支产码前移, compress 消费)
 *
 * 成功: 置 CMP_FLAG_KEPT_JLS, 位流缓存 item->diff.kept_jls
 * (g_malloc), 恢复像素**全尺寸 Y 视图** (w*h, g_malloc0, 调用方
 * g_free) 经 *strip_out 返回 —— kept 位置为解码端恢复像素, 供
 * selective_build_recon_y 作 kept 源 (与解码端逐位一致, 闭环)。
 * 失败: flag 保持清零, 返回 -1 —— 调用方 recon 回退原图 kept 源,
 * compress 走 selective_encode_kept_dct 的 JPEG 路径 (回退后像素
 * 无损, 闭环同样成立)。
 */
int selective_encode_kept_jls(pipe_item_t *item, uint8_t **strip_out,
                              int *strip_w_out, int *strip_h_out);

/**
 * selective_build_recon_y - 编码端回放解码端恢复流程, 生成本图的
 * "解码端一致" Y 重建 (闭环差量)
 *
 * 前提: item->diff 已定稿 (y_diff 量化流 / kept_bitmap / bmp 网格 /
 * offset, 即 diff_adaptive_signed_quant 的 selective_finalize_output
 * 之后)。回放序列与恢复端逐函数一致:
 *   拷贝 q 流 → dequantize_diff_signed → apply_base_plus_diff_signed
 *   (同一 base 参考 ref_img、同一 offset) → fill_kept_pixels。
 *
 * kept 源由 @kept_y_override 决定:
 *   - 非空 = KJLS 往返恢复像素全尺寸视图 (selective_encode_kept_jls
 *     产出, 近无损, 与解码端从同一码流恢复的像素逐位一致 —— 闭环);
 *   - NULL = cur 原图 Y (JPEG kept 回退路径 —— 依赖既有等式
 *     "kept_jpeg 解码像素 == cur 原图像素", bench_abs_delta 背书)。
 *
 * kept 像素填充复用 fill_kept_pixels: 位图按拷贝改写 (色度段清零,
 * 原始 diff.kept_bitmap 不动), 使其色度段循环天然跳过 (buf 色度平面
 * 为空)。malloc 分配 (与 image.c 同分配器, 供 write 阶段与原图交换),
 * 调用方 free / 交由 pipe_item_destroy 兜底。
 *
 * 返回: w*h 字节重建缓冲; 失败 (OOM/数据缺失) 返回 NULL, 调用方记
 * 错误告警并继续 (该图退化为原图参考, 不 fail diff)。
 */
uint8_t *selective_build_recon_y(const pipe_item_t *item, const image_t *ref_img,
                                 const uint8_t *kept_y_override);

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

/* 解码 kept 数据为像素 (CMP_FLAG_KEPT_JLS 置位 = KJLS 容器, 否则
 * 旧格式自包含 JPEG; KJLS 路径不产 kept->dct, SQ 恢复只消费像素) */
int decode_kept_jpeg(const cmp_data_t *cmp, kept_data_t *kept);

/* 用 kept 像素填充保留区域 */
void fill_kept_pixels(const cmp_data_t *cmp,
                      const kept_data_t *kept,
                      cur_pixel_buf_t *buf);

#endif /* SELECTIVE_COMMON_H */
