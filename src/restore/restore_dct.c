/**
 * restore_dct.c - DIFF_METHOD_DCT 恢复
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

int restore_by_dct(const char *output_path, const cmp_data_t *cmp,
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

    DPRINTF("[restore] 差量解压完成: Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           y_decomp_len, cb_decomp_len, cr_decomp_len);

    /* 2. 创建 restored DCT */
    dct_coeff_t *restored_dct = dct_coeff_create(cur_bw, cur_bh);
    if (!restored_dct) {
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    /* 3. XOR 恢复 */
    restore_dct_xor(base_dct, (const int16_t *)y_decomp, y_decomp_len, 0, restored_dct);
    restore_dct_xor(base_dct, (const int16_t *)cb_decomp, cb_decomp_len, 1, restored_dct);
    restore_dct_xor(base_dct, (const int16_t *)cr_decomp, cr_decomp_len, 2, restored_dct);

    /* 4. 编码为 JPG */
    ret = encode_jpeg_from_dct(output_path, restored_dct,
                                cmp->jpeg_head, cmp->jpeg_head_len,
                                cmp->base_path);

    g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
    dct_coeff_destroy(restored_dct);

    return ret;
}
