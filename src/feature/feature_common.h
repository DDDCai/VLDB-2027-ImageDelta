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
 * ============================================================ */

/**
 * hash_ctx_t - 滚动哈希上下文
 *
 * sub_sums[c][r] 存储第 c 列、第 r 物理行的子窗口像素总和 (8×8)。
 * row_offset: 循环偏移, 逻辑行 k = sub_sums[c][(row_offset + k) & 7]。
 * extra: ahash 存储 sub_sums 的总和, dhash/gear 保留为 0。
 */
typedef struct {
    uint64_t hash;
    uint64_t extra;
    uint64_t sub_sums[8][8];
    int      row_offset;
} hash_ctx_t;

/**
 * hash_init_fn  - 在窗口位置 (sx, sy) 完整计算哈希
 * hash_slide_fn - 窗口向下滑动 slide_step 行时更新哈希上下文 (滚动计算)
 */
typedef void (*hash_init_fn)(hash_ctx_t *ctx, const uint8_t *quant,
                              int data_w, int sx, int sy, int win_w, int win_h);
typedef void (*hash_slide_fn)(hash_ctx_t *ctx, const uint8_t *quant,
                               int data_w, int sx, int sy, int win_w, int win_h);

/* 统一的哈希函数声明 */
extern void dhash_init(hash_ctx_t *ctx, const uint8_t *quant,
                      int data_w, int sx, int sy, int win_w, int win_h);
extern void dhash_slide(hash_ctx_t *ctx, const uint8_t *quant,
                       int data_w, int sx, int sy, int win_w, int win_h);

extern void ahash_init(hash_ctx_t *ctx, const uint8_t *quant,
                       int data_w, int sx, int sy, int win_w, int win_h);
extern void ahash_slide(hash_ctx_t *ctx, const uint8_t *quant,
                        int data_w, int sx, int sy, int win_w, int win_h);

extern void gear_init(hash_ctx_t *ctx, const uint8_t *quant,
                      int data_w, int sx, int sy, int win_w, int win_h);
extern void gear_slide(hash_ctx_t *ctx, const uint8_t *quant,
                       int data_w, int sx, int sy, int win_w, int win_h);

extern void compass_ahash_init(hash_ctx_t *ctx, const uint8_t *quant,
                               int data_w, int sx, int sy, int win_w, int win_h);
extern void compass_ahash_slide(hash_ctx_t *ctx, const uint8_t *quant,
                                int data_w, int sx, int sy, int win_w, int win_h);

/**
 * compute_pixel_window_feature - 像素量化 + 滑动窗口哈希 + 线性变换
 */
int compute_pixel_window_feature(const image_t *img,
                                 feature_t features[NUM_FEATURES],
                                 int win_w, int win_h,
                                 hash_init_fn init_fn,
                                 hash_slide_fn slide_fn,
                                 const char *method_name,
                                 int16_t feat_x[NUM_FEATURES],
                                 int16_t feat_y[NUM_FEATURES]);

/**
 * compute_dct_window_feature - DCT DC量化 + 滑动窗口哈希 + 线性变换
 */
int compute_dct_window_feature(const dct_coeff_t *dct,
                               feature_t features[NUM_FEATURES],
                               int win_w, int win_h,
                               hash_init_fn init_fn,
                               hash_slide_fn slide_fn,
                               const char *method_name,
                               int16_t feat_x[NUM_FEATURES],
                               int16_t feat_y[NUM_FEATURES]);

/**
 * compute_window_feature - 统一滑动窗口哈希 + 线性变换框架
 */
int compute_window_feature(const uint8_t *quant, int data_w, int data_h,
                          feature_t features[NUM_FEATURES],
                          int win_w, int win_h,
                          hash_init_fn init_fn,
                          hash_slide_fn slide_fn,
                          const char *method_name,
                          int16_t feat_x[NUM_FEATURES],
                          int16_t feat_y[NUM_FEATURES]);

/* ============================================================
 *  IMDEDUP 特征提取
 * ============================================================ */

/**
 * compute_imdedup_feature - 实现 IMDEDUP 特征提取
 */
int compute_imdedup_feature(const dct_coeff_t *dct, feature_t features[NUM_FEATURES]);

#endif /* FEATURE_COMMON_H */
