/**
 * feature_common.c - 特征提取模块公共实现
 */
#include "feature_common.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* 线性变换参数: y = k * x + b (mod 2^64) */
const uint64_t g_lin_k[] = {
    0x76931fac9dab2b36, 0xc248b87d6ae33f9a, 0x62d7183a5d5789e4, 0xb2d6b441e2411dc7, 
    0x09e111c7e1e7acb6, 0xf8cac0bb2fc4c8bc, 0x2ae3baaab9165cc4, 0x58e199cb89f51b13, 
    0x5f7091a5abb0874d, 0xf3e8cb4543a5eb93, 0xb0441e9ca4c2b0fb, 0x3d30875cbf29abd5, 
    0xb1acf38984b35ae8, 0x82809dd4cfe7abc5, 0xc61baa52e053b4c3, 0x643f204ef259d2e9
};

const uint64_t g_lin_b[] = {
    0x38667b6ed2b2fcab, 0x04abae8676e318b4, 0x02a7d15b30d2d7dd, 0xb78650cc6af82bc3, 
    0xd7aa805b02dd9aa5, 0x23b7374a1323ee6b, 0x516d1b81e5f709c2, 0xc790edaf1c3fa9b0, 
    0xa1dbc6dabc2b5ed2, 0x67244c458752002b, 0x106d6381fad58a7e, 0x193657bde0fe0291, 
    0x20f8379316891f82, 0x8b8d24a049e5b86d, 0x855bcfed56765f9d, 0xa1ac54caeaf9257a
};

void select_features_by_linear_transform(const uint64_t *candidates,
                                         int num_candidates,
                                         feature_t features[NUM_FEATURES],
                                         int scan_w, int scan_h,
                                         int col_major,
                                         int16_t feat_x[NUM_FEATURES],
                                         int16_t feat_y[NUM_FEATURES])
{
    for (int f = 0; f < NUM_FEATURES; f++) {
        uint64_t k = g_lin_k[f];
        uint64_t b = g_lin_b[f];
        uint64_t max_tf = affine_transform(candidates[0], k, b);
        int max_idx = 0;
        for (int i = 1; i < num_candidates; i++) {
            if (candidates[i] == 0 || candidates[i] == UINT64_MAX)
                continue;
            uint64_t tf = affine_transform(candidates[i], k, b);
            if (tf > max_tf) {
                max_tf = tf;
                max_idx = i;
            }
        }
        uint64_to_feature(max_tf, &features[f]);
        if (feat_x && feat_y) {
            if (col_major) {
                feat_x[f] = (int16_t)(max_idx / scan_h);
                feat_y[f] = (int16_t)(max_idx % scan_h);
            } else {
                feat_x[f] = (int16_t)(max_idx % scan_w);
                feat_y[f] = (int16_t)(max_idx / scan_w);
            }
        }
    }
}
