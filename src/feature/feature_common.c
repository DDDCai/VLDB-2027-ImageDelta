/**
 * feature_common.c - 特征提取模块公共实现
 */
#include "feature_common.h"

/* #pragma 参数不做宏展开, 用 _Pragma + 两层宏实现 "先展开 NUM_FEATURES 再字符串化"。
 * 展开结果: _Pragma("GCC unroll 8"), 使展开份数自动跟随 NUM_FEATURES。 */
#define COMPASS_PRAGMA_HELPER(x) _Pragma(#x)
#define COMPASS_PRAGMA(x)        COMPASS_PRAGMA_HELPER(x)
#define COMPASS_UNROLL_FEATURES  COMPASS_PRAGMA(GCC unroll NUM_FEATURES)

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
    /* 循环融合: 单遍扫描 candidates, 同时维护 8 个特征的 min/min_idx。
     * 相比原 8 遍独立扫描, candidates 内存流量降 8 倍 (cache 友好),
     * 无效候选 (hash==0) 只判一次; 结果与原实现逐位一致。 */
    uint64_t min_tf[NUM_FEATURES];
    int      min_idx[NUM_FEATURES];
    for (int f = 0; f < NUM_FEATURES; f++) {
        min_tf[f]  = 0;
        min_idx[f] = -1;
    }

    for (int i = 0; i < num_candidates; i++) {
        uint64_t c = candidates[i];
        if (c == 0)
            continue;   /* hash==0 表示无效候选 (compass 放弃窗口), 跳过 */
        /* NUM_FEATURES 是编译期宏常量 (include/image_dedup.h, 当前=8):
         * 强制完全展开, 各特征 min 状态寄存器化, 64-bit 乘法可 ILP 并行。
         * 展开份数经 COMPASS_UNROLL_FEATURES 自动跟随 NUM_FEATURES。 */
#if defined(__GNUC__) && (__GNUC__ * 100 + __GNUC_MINOR__) >= 800
        COMPASS_UNROLL_FEATURES
#endif
        for (int f = 0; f < NUM_FEATURES; f++) {
            uint64_t tf = affine_transform(c, g_lin_k[f], g_lin_b[f]);
            if (min_idx[f] < 0 || tf < min_tf[f]) {
                min_tf[f]  = tf;
                min_idx[f] = i;
            }
        }
    }

    for (int f = 0; f < NUM_FEATURES; f++) {
        if (min_idx[f] < 0) {
            /* 全部候选无效: 该特征置零, 坐标置 -1 */
            memset(&features[f], 0, sizeof(feature_t));
            if (feat_x && feat_y) {
                feat_x[f] = -1;
                feat_y[f] = -1;
            }
            continue;
        }
        uint64_to_feature(min_tf[f], &features[f]);
        if (feat_x && feat_y) {
            if (col_major) {
                feat_x[f] = (int16_t)(min_idx[f] / scan_h);
                feat_y[f] = (int16_t)(min_idx[f] % scan_h);
            } else {
                feat_x[f] = (int16_t)(min_idx[f] % scan_w);
                feat_y[f] = (int16_t)(min_idx[f] / scan_w);
            }
        }
    }
}

#undef COMPASS_UNROLL_FEATURES
#undef COMPASS_PRAGMA
#undef COMPASS_PRAGMA_HELPER
