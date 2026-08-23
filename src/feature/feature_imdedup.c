/**
 * feature_imdedup.c - IMDEDUP 特征提取实现
 *
 * 与 window 系列一致: feature 阶段只产出候选集 (candidates),
 * 线性变换 + 特征选择由外部 select pipe 统一完成。
 */
#include "feature_common.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * compute_imdedup_candidates - 构建 IMDEDUP 候选集 (DC奇偶位图 + 8x8 滑动窗口)
 *
 * 输出 candidates (行主序) 及其网格尺寸, 不做线性变换。
 * 小图/失败时返回 -1, *out_cand 置 NULL (由调用方置零 features)。
 */
int compute_imdedup_candidates(const dct_coeff_t *dct,
                               uint64_t **out_cand, int *out_scan_w, int *out_scan_h)
{
    const int16_t *y_coeffs = dct->coeffs[0];
    int blocks_w = dct->blocks_w[0];
    int blocks_h = dct->blocks_h[0];

    if (blocks_w < 8 || blocks_h < 8) {
        fprintf(stderr, "[pipe_feature] IMDEDUP: bitmap 太小 (%dx%d < 8x8), 跳过\n",
                blocks_w, blocks_h);
        *out_cand = NULL;
        *out_scan_w = *out_scan_h = 0;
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

    *out_cand = candidates;
    *out_scan_w = scan_w;
    *out_scan_h = scan_h;
    return 0;
}

/* ============================================================
 *  Feature init/cleanup/process (注册到方法表)
 * ============================================================ */

int feature_imdedup_init(void)
{
    DPRINTF("[feature] 初始化完成 (方法: IMDEDUP, DC奇偶位图+滑动窗口, NUM_FEATURES=%d)\n",
           NUM_FEATURES);
    return 0;
}
void feature_imdedup_cleanup(void) { }

int feature_imdedup_process(pipe_item_t *item)
{
    if (!item || !item->dct) return -1;

    if (compute_imdedup_candidates(item->dct, &item->candidates,
                                   &item->cand_scan_w, &item->cand_scan_h) < 0) {
        /* 小图/失败: features 置零, 坐标 -1 (select pipe 会跳过) */
        item->candidates = NULL;
        item->cand_count = 0;
        for (int i = 0; i < NUM_FEATURES; i++) {
            memset(&item->features[i], 0, sizeof(feature_t));
            item->feat_x[i] = -1;
            item->feat_y[i] = -1;
        }
        return -1;
    }
    item->cand_count     = item->cand_scan_w * item->cand_scan_h;
    item->cand_col_major = 0;   /* IMDEDUP: 行主序 */
    return 0;
}
