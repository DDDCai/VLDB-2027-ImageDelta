/**
 * restore_imdedup.c - DIFF_METHOD_IMDEDUP 恢复
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zstd.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

/* ============================================================
 *  尾部修复 (文件级字节一致)
 * ============================================================ */
/* 指令流末尾的 CMD_TAIL_FIX (0x02) 记录布局:
 *   type(1) + orig_size(8, LE) + tail4(4)  共 13 字节。
 * 背景: 恢复端 libjpeg 重编码的熵流与原图位级一致, 但部分来源编码器
 * 会在 EOI 前多写 2 字节 (全 1 填充字节按规范 stuffing 为 FF 00, 或
 * 重启边界对齐时的尾部 RSTn), 或末字节 1 填充位取值不同, 导致恢复
 * 文件与原图尾部不一致 (像素无损, 仅字节不同)。记录原图大小与末
 * 4 字节后, 在此精确还原。
 * 兼容性: 旧 cmp 无该记录 (has_tail=0, 行为不变); 旧恢复程序在块
 * 填满后退出指令循环, 自动忽略该记录。 */

/**
 * imdedup_apply_tail_fix - 按原图尾部信息修正恢复输出文件
 * @path:      恢复输出文件 (已写好, 以 EOI 结尾)
 * @orig_size: 原图文件字节数
 * @tail4:     原图文件末 4 字节
 *
 * 仅处理两类可精确还原的差异, 其余 (如渐进式整体重编码) 保持原样:
 *   1) orig_size == sz + 2 且重建文件以 EOI 结尾, 原图末 4 字节以 EOI
 *      结尾 → 原图 = 重建前缀 + EOI 前 2 字节: 截去重建的 EOI, 拼回
 *      原图末 4 字节 (覆盖 FF 00 填充与尾部 RSTn 两种情形);
 *   2) orig_size == sz 且末 4 字节不同 (末字节填充位取值差异) →
 *      覆写末 4 字节。
 */
static void imdedup_apply_tail_fix(const char *path, uint64_t orig_size,
                                   const uint8_t *tail4)
{
    if (!path || !tail4) return;

    /* 原图必须以 EOI (FF D9) 结尾, 尾部信息才可用 */
    if (tail4[2] != 0xFF || tail4[3] != 0xD9) return;

    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return; }
    long sz = ftell(fp);
    if (sz < 6) { fclose(fp); return; }

    /* 校验重建文件以 EOI 结尾 */
    uint8_t eoi[2];
    if (fseek(fp, -2, SEEK_END) != 0 ||
        fread(eoi, 1, 2, fp) != 2) { fclose(fp); return; }
    if (eoi[0] != 0xFF || eoi[1] != 0xD9) { fclose(fp); return; }

    /* 读入整个文件 */
    uint8_t *buf = (uint8_t *)g_malloc((size_t)sz);
    if (!buf) { fclose(fp); return; }
    rewind(fp);
    if (fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        g_free(buf);
        fclose(fp);
        return;
    }
    fclose(fp);

    long new_sz = 0;
    if ((uint64_t)sz == orig_size) {
        /* 等长: 仅当末 4 字节不同 (填充位取值差异) 才覆写 */
        if (memcmp(buf + sz - 4, tail4, 4) == 0) {
            g_free(buf);
            return;
        }
        memcpy(buf + sz - 4, tail4, 4);
        new_sz = sz;
    } else if ((uint64_t)sz + 2 == orig_size) {
        /* EOI 前差 2 字节: 重建前缀 + 原图末 4 字节 == 原图 */
        new_sz = sz - 2 + 4;
        if (new_sz > sz) {
            uint8_t *nb = (uint8_t *)g_realloc(buf, (size_t)new_sz);
            if (!nb) { g_free(buf); return; }
            buf = nb;
        }
        memcpy(buf + sz - 2, tail4, 4);
    } else {
        g_free(buf);
        return;
    }

    FILE *out = fopen(path, "wb");
    if (!out) {
        g_free(buf);
        return;
    }
    fwrite(buf, 1, (size_t)new_sz, out);
    fclose(out);
    g_free(buf);
    DPRINTF("[restore:imdedup] 尾部修复完成: %s (%ld -> %ld bytes)\n",
           path, sz, new_sz);
}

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
    /* 指令流解压缓冲大小, 双保险:
     * 1) 优先用 zstd frame header 携带的精确 content size (压缩端
     *    ZSTD_compress 默认写 contentSizeFlag), 该路径不存在超界;
     * 2) 读不出精确值 (UNKNOWN/ERROR) 时回退严格上界 7*total_blocks:
     *    每条指令至少覆盖 1 块, COPY 头 7 字节 / UNIQUE 头 3 字节 →
     *    指令流 <= 7*total_blocks (生成端两路径均满足该不变量).
     * 历史教训: 旧式 cmds_comp_len*4 + 10*Y_blocks 低估 4:4:4 短 COPY
     * 密集型指令流 (COPY 运行平均 <2 块, 每 Y 块折合约 21 字节),
     * zstd 以 dstSize_tooSmall 报错, 被误判为 "指令流解压失败" */
    unsigned long long cmds_fcs = ZSTD_getFrameContentSize(
        cmp->cmds_comp, cmp->cmds_comp_len);
    size_t total_blocks_max = (size_t)cur_bw[0] * cur_bh[0]
                            + (size_t)cur_bw[1] * cur_bh[1]
                            + (size_t)cur_bw[2] * cur_bh[2];
    size_t max_cmds_len = total_blocks_max * 7 + 32;  /* +32: 余量, 含尾部修复记录 */
    if (cmds_fcs != ZSTD_CONTENTSIZE_UNKNOWN &&
        cmds_fcs != ZSTD_CONTENTSIZE_ERROR) {
        max_cmds_len = (size_t)cmds_fcs + 16;  /* +16: 对齐/头部余量 */
    }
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

    /* 3.5 解析尾部修复记录 (可选, 旧 cmp 无此记录) */
    uint64_t orig_size = 0;
    uint8_t tail4[4] = {0, 0, 0, 0};
    int has_tail = 0;
    if (cmds_pos + 13 <= (int)cmds_decomp_len && cmds[cmds_pos] == 0x02) {
        for (int i = 0; i < 8; i++)
            orig_size |= ((uint64_t)cmds[cmds_pos + 1 + i]) << (8 * i);
        memcpy(tail4, cmds + cmds_pos + 9, 4);
        has_tail = 1;
        cmds_pos += 13;
    }

    /* 4. 编码为 JPG (中间图不落盘时 output_path 为 NULL, 仅产出内存产物) */
    int ret = 0;
    if (output_path)
        ret = encode_jpeg_from_dct(output_path, cur_dct,
                                   cmp->jpeg_head, cmp->jpeg_head_len);
    if (ret == 0 && output_path && has_tail)
        imdedup_apply_tail_fix(output_path, orig_size, tail4);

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
