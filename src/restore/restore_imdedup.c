/**
 * restore_imdedup.c - DIFF_METHOD_IMDEDUP 恢复
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

int restore_by_imdedup(const char *output_path, const cmp_data_t *cmp,
                       const restore_product_t *base,
                       const int cur_bw[3], const int cur_bh[3],
                       dct_coeff_t **out_dct)
{
    /* 1. 解压指令流 */
    if (!cmp->cmds_comp || cmp->cmds_comp_len == 0) {
        fprintf(stderr, "[restore:imdedup] 无指令流数据\n");
        return -1;
    }

    size_t cmds_decomp_len = 0;
    size_t max_cmds_len = cmp->cmds_comp_len * 4 + (size_t)cur_bw[0] * cur_bh[0] * 10;
    uint8_t *cmds = cmp_decompress_plane(cmp->cmds_comp, cmp->cmds_comp_len,
                                          max_cmds_len, cmp->compress_method,
                                          &cmds_decomp_len);
    if (!cmds) {
        fprintf(stderr, "[restore:imdedup] 指令流解压失败\n");
        return -1;
    }

    DPRINTF("[restore:imdedup] 指令流解压完成: %zu -> %zu bytes\n",
           cmp->cmds_comp_len, cmds_decomp_len);

    /* 2. 解码 unique_jpeg 获取非重复DCT块 */
    dct_coeff_t *unique_dct = NULL;
    if (cmp->unique_jpeg_data && cmp->unique_jpeg_len > 0) {
        if (jpeg_decode_dct_from_mem(cmp->unique_jpeg_data, cmp->unique_jpeg_len, &unique_dct) != 0) {
            fprintf(stderr, "[restore] 解码 unique_jpeg 失败\n");
        }
    }

    DPRINTF("[restore:imdedup] unique_jpeg 解码完成%s\n",
           unique_dct ? "" : " (失败或无数据)");

    /* 3. 遍历指令, 组装 cur DCT */
    dct_coeff_t *cur_dct = dct_coeff_create(cur_bw, cur_bh);
    if (!cur_dct) {
        g_free(cmds);
        if (unique_dct) dct_coeff_destroy(unique_dct);
        return -1;
    }

    /* cur 的分量偏移 */
    int cur_comp_offsets[3];
    cur_comp_offsets[0] = 0;
    cur_comp_offsets[1] = cur_bw[0] * cur_bh[0];
    cur_comp_offsets[2] = cur_comp_offsets[1] + cur_bw[1] * cur_bh[1];

    /* base 的分量偏移 */
    int base_comp_offsets[3];
    base_comp_offsets[0] = 0;
    base_comp_offsets[1] = base->dct->blocks_w[0] * base->dct->blocks_h[0];
    base_comp_offsets[2] = base_comp_offsets[1] + base->dct->blocks_w[1] * base->dct->blocks_h[1];

    int total_blocks_cur = cur_comp_offsets[2] + cur_bw[2] * cur_bh[2];

    int cur_pos = 0;
    int cmds_pos = 0;
    int copy_count = 0, unique_count = 0;

    while (cmds_pos < (int)cmds_decomp_len && cur_pos < total_blocks_cur) {
        uint8_t cmd_type = cmds[cmds_pos++];

        if (cmd_type == 0) {
            /* COPY: type(1) + length(2) + offset(4) */
            if (cmds_pos + 6 > (int)cmds_decomp_len) {
                fprintf(stderr, "[restore:imdedup] 指令流损坏: COPY指令不完整\n");
                break;
            }
            int length = (int)cmds[cmds_pos] | ((int)cmds[cmds_pos + 1] << 8);
            cmds_pos += 2;
            uint32_t base_offset = (uint32_t)cmds[cmds_pos]
                                 | ((uint32_t)cmds[cmds_pos + 1] << 8)
                                 | ((uint32_t)cmds[cmds_pos + 2] << 16)
                                 | ((uint32_t)cmds[cmds_pos + 3] << 24);
            cmds_pos +=4;

            /* 从 base_dct 复制 length 个块到 cur_dct */
            for (int i = 0; i < length && cur_pos < total_blocks_cur; i++) {
                /* cur_pos: 用 cur 的 comp_offsets 确定分量 */
                int c = 0, cur_in_comp = cur_pos;
                if (cur_pos >= cur_comp_offsets[2]) {
                    c = 2; cur_in_comp = cur_pos - cur_comp_offsets[2];
                } else if (cur_pos >= cur_comp_offsets[1]) {
                    c = 1; cur_in_comp = cur_pos - cur_comp_offsets[1];
                }
                int cur_row = cur_in_comp / cur_bw[c];
                int cur_col = cur_in_comp % cur_bw[c];

                /* base_offset: 用 base 的 comp_offsets 确定分量 */
                int bc = 0, base_in_comp = (int)base_offset;
                if ((int)base_offset >= base_comp_offsets[2]) {
                    bc = 2; base_in_comp = (int)base_offset - base_comp_offsets[2];
                } else if ((int)base_offset >= base_comp_offsets[1]) {
                    bc = 1; base_in_comp = (int)base_offset - base_comp_offsets[1];
                }
                int base_row = base_in_comp / base->dct->blocks_w[bc];
                int base_col = base_in_comp % base->dct->blocks_w[bc];

                /* 复制 (匹配保证 c == bc) */
                if (cur_row < cur_bh[c] && cur_col < cur_bw[c] &&
                    base_row < base->dct->blocks_h[bc] && base_col < base->dct->blocks_w[bc]) {
                    int16_t *src = &base->dct->coeffs[c][((size_t)base_row * base->dct->blocks_w[c] + base_col) * 64];
                    int16_t *dst = &cur_dct->coeffs[c][((size_t)cur_row * cur_bw[c] + cur_col) * 64];
                    memcpy(dst, src, 64 * sizeof(int16_t));
                }

                cur_pos++;
                base_offset++;
                copy_count++;
            }
        } else if (cmd_type == 1) {
            /* UNIQUE: type(1) + length(2) */
            if (cmds_pos + 2 > (int)cmds_decomp_len) {
                fprintf(stderr, "[restore:imdedup] 指令流损坏: UNIQUE指令不完整\n");
                break;
            }
            int length = (int)cmds[cmds_pos] | ((int)cmds[cmds_pos + 1] << 8);
            cmds_pos += 2;

            /* 从 unique_dct 取块 */
            for (int i = 0; i < length && cur_pos < total_blocks_cur; i++) {
                int c = 0, cur_in_comp = cur_pos;
                if (cur_pos >= cur_comp_offsets[2]) {
                    c = 2; cur_in_comp = cur_pos - cur_comp_offsets[2];
                } else if (cur_pos >= cur_comp_offsets[1]) {
                    c = 1; cur_in_comp = cur_pos - cur_comp_offsets[1];
                }
                int cur_row = cur_in_comp / cur_bw[c];
                int cur_col = cur_in_comp % cur_bw[c];

                if (unique_dct && cur_row < cur_bh[c] && cur_col < cur_bw[c] &&
                    cur_row < unique_dct->blocks_h[c] && cur_col < unique_dct->blocks_w[c]) {
                    int16_t *src = &unique_dct->coeffs[c][((size_t)cur_row * unique_dct->blocks_w[c] + cur_col) * 64];
                    int16_t *dst = &cur_dct->coeffs[c][((size_t)cur_row * cur_bw[c] + cur_col) * 64];
                    memcpy(dst, src, 64 * sizeof(int16_t));
                }

                cur_pos++;
                unique_count++;
            }
        } else {
            fprintf(stderr, "[restore:imdedup] 未知指令类型: %u\n", cmd_type);
            break;
        }
    }

    DPRINTF("[restore:imdedup] 指令执行完成: copy=%d, unique=%d, total=%d\n",
           copy_count, unique_count, cur_pos);

    /* 4. 编码为 JPG (中间图不落盘时 output_path 为 NULL, 仅产出内存产物) */
    int ret = 0;
    if (output_path)
        ret = encode_jpeg_from_dct(output_path, cur_dct,
                                   cmp->jpeg_head, cmp->jpeg_head_len);

    /* 产物外传: DCT 所有权移交父层, 免去落盘后重解码 */
    if (ret == 0 && out_dct) {
        *out_dct = cur_dct;
        cur_dct = NULL;
    }

    /* 清理资源 */
    if (cur_dct) dct_coeff_destroy(cur_dct);
    if (unique_dct) dct_coeff_destroy(unique_dct);
    g_free(cmds);

    return ret;
}
