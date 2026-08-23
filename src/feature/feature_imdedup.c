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

    /* 行位图: row_bits[y*row_words + w] 的 bit (bx&63) = 1 ⟺ (bx, y) 处 DC 为奇。
     * 相比逐 bit 字节位图, 滑窗时一次右移+掩码即可取出窗口一行的 8 位,
     * 消除每 bit 的除/模寻址与索引乘法。每行多 word 支持 blocks_w > 64。 */
    const int row_words = (blocks_w + 63) / 64;
    uint64_t *row_bits = (uint64_t *)calloc((size_t)blocks_h * row_words, sizeof(uint64_t));
    if (!row_bits) return -1;

    for (int by = 0; by < blocks_h; by++) {
        const int16_t *yrow = y_coeffs + (size_t)by * blocks_w * 64;
        for (int bx = 0; bx < blocks_w; bx++) {
            if (yrow[bx * 64] & 1)   /* DC 奇→1 */
                row_bits[(size_t)by * row_words + (bx >> 6)] |= 1ULL << (bx & 63);
        }
    }

    /* 8x8 滑动窗口扫描 */
    int scan_w = blocks_w - 7;
    int scan_h = blocks_h - 7;
    int num_candidates = scan_w * scan_h;

    uint64_t *candidates = (uint64_t *)malloc((size_t)num_candidates * sizeof(uint64_t));
    if (!candidates) {
        free(row_bits);
        return -1;
    }

    int idx = 0;
    for (int sy = 0; sy < scan_h; sy++) {
        for (int sx = 0; sx < scan_w; sx++) {
            /* 窗口 8 行, 每行取 8 位拼成 64-bit (行主序, 低位=行 0 的 dx=0..7) */
            uint64_t val = 0;
            for (int dy = 0; dy < 8; dy++) {
                const uint64_t *row = row_bits + (size_t)(sy + dy) * row_words;
                int wi = sx >> 6;
                int sh = sx & 63;
                uint64_t bits = row[wi] >> sh;
                if (sh > 56)   /* 8 位跨 word, 从下一 word 补高位 */
                    bits |= row[wi + 1] << (64 - sh);
                val |= (bits & 0xFFull) << (dy * 8);
            }
            candidates[idx++] = val;
        }
    }

    free(row_bits);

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
