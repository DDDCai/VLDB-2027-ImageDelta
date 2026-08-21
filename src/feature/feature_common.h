/**
 * feature_common.h - 特征提取模块公共头文件
 */
#ifndef FEATURE_COMMON_H
#define FEATURE_COMMON_H

#include "image_dedup.h"

/* ============================================================
 *  共享工具函数 (所有特征方法共用)
 * ============================================================ */

/**
 * affine_transform - 对 uint64_t 做仿射变换 y = k*x + b (mod 2^64)
 */
static inline uint64_t affine_transform(uint64_t x, uint64_t k, uint64_t b)
{
    return k * x + b;
}

/**
 * uint64_to_feature - 将 uint64_t 转为 feature_t (小端序)
 */
static inline void uint64_to_feature(uint64_t val, feature_t *feat)
{
    for (int i = 0; i < FEATURE_DIM; i++)
        feat->vector[i] = (uint8_t)((val >> (i * 8)) & 0xFF);
}

/* 线性变换参数: y = k * x + b (mod 2^64)
 * 每个特征集合都有对应的 (k,b) */
extern const uint64_t g_lin_k[];
extern const uint64_t g_lin_b[];

/**
 * select_features_by_linear_transform - 对候选集做线性变换, 每个集合取最大值
 */
void select_features_by_linear_transform(const uint64_t *candidates,
                                         int num_candidates,
                                         feature_t features[NUM_FEATURES],
                                         int scan_w, int scan_h,
                                         int col_major,
                                         int16_t feat_x[NUM_FEATURES],
                                         int16_t feat_y[NUM_FEATURES]);

/* ============================================================
 *  统一滑动窗口哈希框架 (PIXEL_WINDOW / DCT_WINDOW)
 *
 *  计算在 feature_window.c 中实现为三层整数滚动:
 *    N (满密度子窗口和) → R (行子窗口和) → M (窗口总和),
 *   Compass-aHash 由 64-bit 比特矩阵 + 掩码/popcount 拼装。
 * ============================================================ */

/**
 * compute_pixel_window_feature - 像素量化 + 滑动窗口哈希 + 线性变换
 */
int compute_pixel_window_feature(const image_t *img,
                                 feature_t features[NUM_FEATURES],
                                 int win_w, int win_h,
                                 const char *method_name,
                                 int16_t feat_x[NUM_FEATURES],
                                 int16_t feat_y[NUM_FEATURES]);

/**
 * compute_dct_window_feature - DCT DC量化 + 滑动窗口哈希 + 线性变换
 */
int compute_dct_window_feature(const dct_coeff_t *dct,
                               feature_t features[NUM_FEATURES],
                               int win_w, int win_h,
                               const char *method_name,
                               int16_t feat_x[NUM_FEATURES],
                               int16_t feat_y[NUM_FEATURES]);

/**
 * compute_window_feature - 统一滑动窗口哈希 + 线性变换框架
 */
int compute_window_feature(const uint8_t *quant, int data_w, int data_h,
                          feature_t features[NUM_FEATURES],
                          int win_w, int win_h,
                          const char *method_name,
                          int16_t feat_x[NUM_FEATURES],
                          int16_t feat_y[NUM_FEATURES]);

/**
 * compute_window_feature_pipeline - 图像级 6 阶段软件流水线批量处理
 * (研究原型: R'→M / bits / 选起点 / 选方向 / 拼装 / 选择, 各一阶段线程)
 * 结果与逐张调用 compute_pixel_window_feature 逐位一致。
 */
int compute_window_feature_pipeline(const image_t *const *imgs, int n,
                                    feature_t feats_out[][NUM_FEATURES],
                                    int16_t fx_out[][NUM_FEATURES],
                                    int16_t fy_out[][NUM_FEATURES]);

/* ============================================================
 *  IMDEDUP 特征提取
 * ============================================================ */

/**
 * compute_imdedup_feature - 实现 IMDEDUP 特征提取
 */
int compute_imdedup_feature(const dct_coeff_t *dct, feature_t features[NUM_FEATURES]);

#endif /* FEATURE_COMMON_H */
