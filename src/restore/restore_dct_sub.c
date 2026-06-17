/**
 * restore_dct_sub.c - METHOD_DCT_SUB 恢复 (统一量化差量)
 *
 * 由于 diff = cur - base_uni 已在 cur 的量化空间中,
 * 恢复只需: base_uni = requant(dequant(base, base_Q), cur_Q), 然后 cur = diff + base_uni。
 * base_uni 的计算与 diff 阶段完全一致, cur 可无损恢复。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

/**
 * compute_base_uni_plane - 将 base 映射到 cur 的量化空间
 * 与 diff 阶段的 requant_base_to_cur_plane 逻辑一致,
 * 只是输出 base_uni 而非 diff。
 */
static void compute_base_uni_plane(const int16_t *base_coeffs,
                                    const uint16_t *base_Q,
                                    const uint16_t *cur_Q,
                                    int overlap_bw, int overlap_bh,
                                    int cur_bh,
                                    int cur_bpr, int base_bpr,
                                    int16_t *out)
{
    size_t total_cur = (size_t)cur_bh * cur_bpr * 64;

    /* 非重叠区域填0 (diff 阶段的对应区域: diff = cur, 恢复时 cur = diff + 0 = diff) */
    memset(out, 0, total_cur * sizeof(int16_t));

    /* 重叠区域: base → base_uni */
    for (int by = 0; by < overlap_bh; by++) {
        for (int bx = 0; bx < overlap_bw; bx++) {
            const int16_t *base_block = base_coeffs + ((size_t)by * base_bpr + bx) * 64;
            int16_t *out_block = out + ((size_t)by * cur_bpr + bx) * 64;

            for (int i = 0; i < 64; i++) {
                int32_t raw = (int32_t)base_block[i] * base_Q[i];
                if (raw >= 0)
                    out_block[i] = (int16_t)((raw + (int32_t)cur_Q[i] / 2) / cur_Q[i]);
                else
                    out_block[i] = (int16_t)((raw - (int32_t)cur_Q[i] / 2) / cur_Q[i]);
            }
        }
    }
}

int restore_by_dct_sub(const char *output_path, const cmp_data_t *cmp,
                       const dct_coeff_t *base_dct, const int cur_bw[3], const int cur_bh[3])
{
    int ret = -1;

    /* 1. 解压 DCT 差量 */
    size_t y_decomp_len = 0, cb_decomp_len = 0, cr_decomp_len = 0;
    size_t max_decomp = (size_t)cur_bw[0] * cur_bh[0] * 64 * sizeof(int16_t) * 4;

    uint8_t *y_decomp = cmp_decompress_plane(cmp->y_comp, cmp->y_comp_len,
                                              max_decomp, cmp->compress_method, &y_decomp_len);
    max_decomp = (size_t)cur_bw[1] * cur_bh[1] * 64 * sizeof(int16_t) * 4;
    uint8_t *cb_decomp = cmp_decompress_plane(cmp->cb_comp, cmp->cb_comp_len,
                                               max_decomp, cmp->compress_method, &cb_decomp_len);
    uint8_t *cr_decomp = cmp_decompress_plane(cmp->cr_comp, cmp->cr_comp_len,
                                               max_decomp, cmp->compress_method, &cr_decomp_len);

    if (!y_decomp || !cb_decomp || !cr_decomp) {
        fprintf(stderr, "[restore] 差量解压失败\n");
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    /* 2. 提取 cur 的量化表 (从 cmp->jpeg_head) */
    uint16_t cur_Q[3][64];
    for (int c = 0; c < 3; c++) {
        if (jpeg_get_component_quant_table(cmp->jpeg_head, cmp->jpeg_head_len,
                                            c, cur_Q[c]) != 0) {
            fprintf(stderr, "[restore] 提取 cur 量化表失败 (comp=%d)\n", c);
            g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
            return -1;
        }
    }

    /* 3. 提取 base 的量化表 (从 base 图片文件) */
    uint16_t base_Q[3][64];
    {
        uint8_t *base_head = NULL;
        size_t  base_head_len = 0;
        if (jpeg_extract_head_from_file(cmp->base_path, &base_head, &base_head_len) != 0) {
            fprintf(stderr, "[restore] 提取 base JPEG 头部失败: %s\n", cmp->base_path);
            g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
            return -1;
        }
        for (int c = 0; c < 3; c++) {
            if (jpeg_get_component_quant_table(base_head, base_head_len,
                                                c, base_Q[c]) != 0) {
                fprintf(stderr, "[restore] 提取 base 量化表失败 (comp=%d)\n", c);
                g_free(base_head);
                g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
                return -1;
            }
        }
        g_free(base_head);
    }

    /* 4. 创建 restored DCT 和 base_uni 缓冲区 */
    dct_coeff_t *restored_dct = dct_coeff_create(cur_bw, cur_bh);
    if (!restored_dct) {
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    /* 5. 对每个分量: base_uni = requant_base, 然后 cur = diff + base_uni */
    const int16_t *diffs[3] = {
        (const int16_t *)y_decomp,
        (const int16_t *)cb_decomp,
        (const int16_t *)cr_decomp
    };

    for (int c = 0; c < 3; c++) {
        int overlap_bw = cur_bw[c] < base_dct->blocks_w[c] ? cur_bw[c] : base_dct->blocks_w[c];
        int overlap_bh = cur_bh[c] < base_dct->blocks_h[c] ? cur_bh[c] : base_dct->blocks_h[c];

        /* 先计算 base_uni (在 cur 量化空间) */
        compute_base_uni_plane(base_dct->coeffs[c],
                                base_Q[c], cur_Q[c],
                                overlap_bw, overlap_bh,
                                cur_bh[c],
                                cur_bw[c], base_dct->blocks_w[c],
                                restored_dct->coeffs[c]);

        /* cur = diff + base_uni (简单加法, 无损) */
        size_t total = (size_t)cur_bw[c] * cur_bh[c] * 64;
        for (size_t i = 0; i < total; i++) {
            restored_dct->coeffs[c][i] += diffs[c][i];
        }
    }

    /* 6. 编码为 JPG (cur 在 cur 的量化空间, 与 cur 的 jpeg_head 完美匹配) */
    ret = encode_jpeg_from_dct(output_path, restored_dct,
                                cmp->jpeg_head, cmp->jpeg_head_len,
                                cmp->base_path);

    g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
    dct_coeff_destroy(restored_dct);

    return ret;
}
