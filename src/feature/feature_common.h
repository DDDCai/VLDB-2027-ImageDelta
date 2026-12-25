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
 *  执行模型: 仅图像级 4 阶段软件流水线 (fp_*), 无单线程同步路径。
 *  feature 阶段只产出候选集, 线性变换选择由外部 select pipe 统一完成。
 * ============================================================ */

/**
 * compute_window_feature_pipeline - 图像级 4 阶段软件流水线批量处理
 * (研究原型: R'→M / bits / 选起点+方向 / 拼装, 各一阶段线程;
 *  线性变换在收集时就地完成, 与外部 select pipe 逻辑逐位一致)
 * 结果与常驻流水线 fp_feature_stage_thread 逐位一致。
 */
int compute_window_feature_pipeline(const image_t *const *imgs, int n,
                                    feature_t feats_out[][NUM_FEATURES],
                                    int16_t fx_out[][NUM_FEATURES],
                                    int16_t fy_out[][NUM_FEATURES]);

/* Compass tie-breaking 窗口级统计 (tie_break 实验用; 与特征提取同一套
 * bits / 4 角 popcount / 起点方向判定, 不改变主流程行为)。 */
typedef struct {
    uint64_t total_windows;      /* scan_w * scan_h (小图无窗口时为 0) */
    uint64_t kept_windows;       /* 起点、方向均可唯一确定, 正常拼装 hash */
    uint64_t start_tie_windows;  /* 4 角 popcount 最大值不唯一 → 丢弃 */
    uint64_t dir_tie_windows;    /* 起点相邻两角 popcount 相等 → 丢弃 */
} feature_tie_stats_t;

int compute_window_tie_stats(const image_t *img, feature_tie_stats_t *out);

/* ============================================================
 *  IMDEDUP 特征提取
 * ============================================================ */

/**
 * compute_imdedup_candidates - 构建 IMDEDUP 候选集 (DC奇偶位图 + 8x8 滑动窗口)
 * 只产出 candidates (行主序) 与网格尺寸, 线性变换由外部 select pipe 完成。
 * 小图/失败返回 -1, *out_cand 置 NULL。
 */
int compute_imdedup_candidates(const dct_coeff_t *dct,
                               uint64_t **out_cand, int *out_scan_w, int *out_scan_h);

#endif /* FEATURE_COMMON_H */
