#ifndef DIFF_COMMON_H
#define DIFF_COMMON_H

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <jpeglib.h>
#include "image_dedup.h"

/* signed_quant / adaptive 共享: int16 差量溢出阈值 (|diff| > 127 无法存为 int8)。
 * 量化为向零截断, 反量化值 |q·Q| ≤ |d| ≤ 127; 恢复端重心重建
 * (dequantize_diff_signed) 再加区间质心 (Q-1)/2, 上界 12·10+4 = 124,
 * 仍在 int8 载体表达范围, 往返无损。 */
#define OVERFLOW_THRESHOLD 127

/* 注: search 阶段的变换检测预计算 (search_transform_detect, 原
 * compass_detect_transform) 已移入 src/search/search_transform.c,
 * 由 pipe_search 调用, diff 端只消费 item->trans_* 预计算结果。 */

/**
 * detect_crop_offset - 通过匹配特征的位置差检测裁剪偏移
 * 遍历 cur 的每个特征, 在 base 的特征中找 hash 相同的,
 * 计算 offset = base_feat_pos - cur_feat_pos (像素),
 * 转换为 8 像素块单位, 投票取众数。
 * 若投票分散 (无一致偏移), 使用第一个匹配产生的偏移。
 * 若无匹配, 偏移为 (0,0) 即左上角对齐 (当前行为)。
 *
 * 返回: 最佳偏移的得票数 (0 = 无任何特征匹配, 1 = 仅一个特征匹配,
 *       可能不可靠)。调用方可据此决定是否值得做差量压缩。
 */
int detect_crop_offset(const pipe_item_t *cur, const pipe_item_t *base,
                       int16_t *offset_x, int16_t *offset_y);

/**
 * diff_skip_as_base - 清理 diff 字段, 将当前图片按 base 保留
 * (不做差量压缩)。与 selective_init_check 的"无相似图片"分支一致:
 * compress 阶段因 y_diff 为空而跳过, write 阶段按 base 处理。
 * 调用方需自行释放 base_item 引用。
 */
void diff_skip_as_base(pipe_item_t *item);

/**
 * compute_plane_sub_offset - 计算差量, base 平面按裁剪偏移对齐
 *
 * offset_x_px, offset_y_px: cur 的 (cx,cy) 对应 base 的 (cx+ox, cy+oy)
 * 若 base 对应坐标越界, diff = cur (减 0)
 */
void compute_plane_sub_offset(const uint8_t *cur, int cur_w, int cur_h,
                              const uint8_t *base, int base_w, int base_h,
                              int offset_x_px, int offset_y_px,
                              uint8_t *diff_out);

void compute_plane_sub_s16(const uint8_t *cur, int cur_w, int cur_h,
                           const uint8_t *base, int base_w, int base_h,
                           int offset_x_px, int offset_y_px,
                           int16_t *diff_out);

/* 选择性差量共享函数 (diff_selective.c 中定义)
 * 当前作为 compass (SIGNED_QUANT 路径) 的共享底层 */

/**
 * selective_init_check - 差量初始化检查 / base_item 获取
 */
int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item);

/**
 * selective_zero_kept_regions - 将差量图中被保留的子图区域填0
 */
void selective_zero_kept_regions(uint8_t *diff, int plane_w, int plane_h,
                                  int grid_size,
                                  const uint8_t *kept_bmp,
                                  int sg_cols, int sg_rows);

/* 熵值判定共享函数 (diff_selective.c 中定义, 供 compass 的 SIGNED_QUANT 路径使用)
 * skip_bmp: 调用方已提前标记 kept 的子图位图 (如溢出扫描结果), 命中的子图
 *           跳过直方图/熵值计算 (必然保留, 判定无意义); 传 NULL 表示不跳过 */
void entropy_scan_plane(const uint8_t *diff, int plane_w, int plane_h,
                        int grid_size,
                        uint32_t (*histograms)[256], int *sg_counts,
                        int *subgrid_cols, int *subgrid_rows,
                        int offset_x, int offset_y,
                        int base_w, int base_h,
                        const uint8_t *skip_bmp);

void entropy_classify(const uint32_t (*histograms)[256], const int *sg_counts,
                      int sg_cols, int sg_rows,
                      double threshold,
                      uint8_t *kept_bmp,
                      int offset_x, int offset_y,
                      int base_w, int base_h,
                      int grid_size,
                      const uint8_t *skip_bmp);

/* entropy_classify_subgrids_merge - OR-merge 变体，供 compass SIGNED_QUANT 路径
 * 仅做 Y 平面熵分类; 色度位图段 (全 1, 整分量 kept) 由调用方事先置位 */
int entropy_classify_subgrids_merge(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
                                     int16_t offset_x_px, int16_t offset_y_px,
                                     const pipe_item_t *base_item,
                                     uint8_t *kept_bmp,
                                     int sg_y_cols, int sg_y_rows,
                                     size_t bmp_y_len, size_t bmp_cb_len, size_t bmp_cr_len);

/* selective_compute_pixel_diff_s16 - int16 版像素差量计算 (仅 Y 平面)
 * 色度差量已废除: 调用方需将色度所有子图标记为 kept (位图全 1) */
int selective_compute_pixel_diff_s16(pipe_item_t *item,
                                      const pipe_item_t *base_item,
                                      int16_t offset_x_px, int16_t offset_y_px,
                                      int16_t **out_y_diff, size_t *out_y_size);

/**
 * selective_finalize_output - 设置差量输出结构与统计 (仅 Y 差量, 色度已废除)
 */
void selective_finalize_output(pipe_item_t *item,
                                uint8_t *kept_bmp, size_t total_bmp_len,
                                int sg_y_cols, int sg_y_rows,
                                int sg_cb_cols, int sg_cb_rows,
                                int sg_cr_cols, int sg_cr_rows,
                                int grid, int kept_count,
                                size_t y_size);

#endif /* DIFF_COMMON_H */
