/**
 * feature_imdedup.c - IMDEDUP 特征提取实现
 */
#include "feature_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int compute_imdedup_feature(const dct_coeff_t *dct, feature_t features[NUM_FEATURES])
{
    const int16_t *y_coeffs = dct->coeffs[0];
    int blocks_w = dct->blocks_w[0];
    int blocks_h = dct->blocks_h[0];

    if (blocks_w < 8 || blocks_h < 8) {
        fprintf(stderr, "[pipe_feature] IMDEDUP: bitmap 太小 (%dx%d < 8x8), 跳过\n",
                blocks_w, blocks_h);
        for (int i = 0; i < NUM_FEATURES; i++)
            memset(&features[i], 0, sizeof(feature_t));
        return -1;
    }

    /* 构建 feature_bitmap (DC 奇→1, 偶→0) */
    int bitmap_size = blocks_w * blocks_h;
    int bitmap_bytes = (bitmap_size + 7) / 8;
    uint8_t *bitmap = (uint8_t *)calloc(bitmap_bytes, 1);
    if (!bitmap) return -1;

    for (int by = 0; by < blocks_h; by++) {
        for (int bx = 0; bx < blocks_w; bx++) {
            int16_t dc = y_coeffs[(by * blocks_w + bx) * 64];
            if (dc & 1) {
                int bit_idx = by * blocks_w + bx;
                bitmap[bit_idx / 8] |= (1 << (bit_idx % 8));
            }
        }
    }

    /* 8x8 滑动窗口扫描 */
    int scan_w = blocks_w - 7;
    int scan_h = blocks_h - 7;
    int num_candidates = scan_w * scan_h;

    uint64_t *candidates = (uint64_t *)malloc((size_t)num_candidates * sizeof(uint64_t));
    if (!candidates) {
        free(bitmap);
        return -1;
    }

    int idx = 0;
    for (int sy = 0; sy < scan_h; sy++) {
        for (int sx = 0; sx < scan_w; sx++) {
            uint64_t val = 0;
            int bit_pos = 0;
            for (int dy = 0; dy < 8; dy++) {
                for (int dx = 0; dx < 8; dx++) {
                    int bit_idx = (sy + dy) * blocks_w + (sx + dx);
                    if (bitmap[bit_idx / 8] & (1 << (bit_idx % 8))) {
                        val |= (1ULL << bit_pos);
                    }
                    bit_pos++;
                }
            }
            candidates[idx++] = val;
        }
    }

    free(bitmap);

    /* 线性变换选特征 */
    select_features_by_linear_transform(candidates, num_candidates, features,
                                         scan_w, scan_h, 0 /* row_major */,
                                         NULL, NULL);

    free(candidates);
    return 0;
}

/* ============================================================
 *  Feature init/cleanup/process (注册到方法表)
 * ============================================================ */

int feature_imdedup_init(void)
{
    DPRINTF("[feature] 初始化完成 (方法: IMDEDUP, DC奇偶位图+滑动窗口+线性变换, NUM_FEATURES=%d)\n",
           NUM_FEATURES);
    return 0;
}
void feature_imdedup_cleanup(void) { }

int feature_imdedup_process(pipe_item_t *item)
{
    if (!item || !item->dct) return -1;
    return compute_imdedup_feature(item->dct, item->features);
}
