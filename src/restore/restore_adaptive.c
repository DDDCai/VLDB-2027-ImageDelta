/**
 * restore_adaptive.c - 自适应双路径恢复 (compass 共享)
 *
 * METHOD_ADAPTIVE 作为独立方法已删除; 本文件由 restore_by_compass 调用,
 * 根据 cmp->flags 的 CMP_FLAG_ADAPTIVE_DCT_SUB 位选择恢复路径:
 *
 *   DCT_SUB 路径:
 *     1. zstd 解压 y_comp/cb_comp/cr_comp → DCT 差量 (int16_t 数组)
 *     2. 计算 base_uni (在 cur 量化空间, feature 坐标对齐)
 *     3. cur = diff + base_uni (重叠区域), cur = diff (非重叠区域)
 *     4. 编码 cur DCT 为 JPEG 输出
 *
 *   SIGNED_QUANT 路径:
 *     标准 signed_quant 恢复 (zstd+RLE → 反量化 → base+diff → fill kept → JPEG)
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include "restore_common.h"
#include "restore_methods.h"

extern uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                                      size_t expected_len, int method,
                                      size_t *dest_len);

/* ============================================================
 *  DCT_SUB 路径恢复
 * ============================================================ */

/**
 * compute_base_uni_plane_aligned - 按 feature 坐标对齐计算 base_uni
 *
 * 与 diff 阶段的 requant_aligned_plane 对应, 输出 base_uni 而非 diff。
 * 非重叠区域填 0。
 */
static void compute_base_uni_plane_aligned(const int16_t *base_coeffs,
                                            const uint16_t *base_Q,
                                            const uint16_t *cur_Q,
                                            int cur_bw, int cur_bh,
                                            int base_bw, int base_bh,
                                            int offset_bx, int offset_by,
                                            int16_t *out)
{
    size_t total_cur = (size_t)cur_bh * cur_bw * 64;

    /* 非重叠区域填 0 (diff 阶段: diff = cur, 恢复: cur = diff + 0) */
    memset(out, 0, total_cur * sizeof(int16_t));

    /* 重叠区域: base → base_uni */
    for (int cy = 0; cy < cur_bh; cy++) {
        int by = cy + offset_by;
        if (by < 0 || by >= base_bh) continue;

        for (int cx = 0; cx < cur_bw; cx++) {
            int bx = cx + offset_bx;
            if (bx < 0 || bx >= base_bw) continue;

            const int16_t *base_block = base_coeffs + ((size_t)by * base_bw + bx) * 64;
            int16_t *out_block = out + ((size_t)cy * cur_bw + cx) * 64;

            for (int i = 0; i < 64; i++) {
                int32_t raw = (int32_t)base_block[i] * base_Q[i];
                /* 防御: cur_Q[i]==0 (异常 head 的未定义量化表漏网) 不可整除,
                 * 直接用反量化值 (量化损失已无法重建, 避免除零 SIGFPE) */
                if (cur_Q[i] == 0) {
                    out_block[i] = (int16_t)raw;
                    continue;
                }
                if (raw >= 0)
                    out_block[i] = (int16_t)((raw + (int32_t)cur_Q[i] / 2) / cur_Q[i]);
                else
                    out_block[i] = (int16_t)((raw - (int32_t)cur_Q[i] / 2) / cur_Q[i]);
            }
        }
    }
}

/**
 * restore_adaptive_dct_sub - DCT_SUB 路径恢复 (JPEG 解码 + base_uni 加法)
 *
 * y_comp 是完整 JPEG, 直接解码得到 DCT 差量。
 */
static int restore_adaptive_dct_sub(const char *output_path, const cmp_data_t *cmp,
                                     const restore_product_t *base,
                                     const int cur_bw[3], const int cur_bh[3],
                                     dct_coeff_t **out_dct)
{
    int ret = -1;
    dct_coeff_t *delta_dct = NULL;
    dct_coeff_t *restored_dct = NULL;

    /* 1. JPEG 解码 DCT 差量 (y_comp 是完整 JPEG) */
    if (!cmp->y_comp || cmp->y_comp_len == 0) {
        fprintf(stderr, "[restore:adaptive] 无 DCT 差量 JPEG 数据\n");
        return -1;
    }
    if (jpeg_decode_dct_from_mem(cmp->y_comp, cmp->y_comp_len, &delta_dct) != 0) {
        fprintf(stderr, "[restore:adaptive] JPEG解码DCT差量失败\n");
        return -1;
    }

    /* 2. 提取 cur 量化表 (分量数用解析时采集的 ncomp; 少分量图的缺失
     *    分量槽位以分量 0 占位——其块数为 0, 不会被差量叠加消费) */
    int head_ncomp = cmp->ncomp;
    int base_ncomp = base->ncomp;
    if (head_ncomp < 1 || base_ncomp < 1) {
        fprintf(stderr, "[restore:adaptive] 分量数未采集 (ncomp=%d/%d)\n",
                head_ncomp, base_ncomp);
        return -1;
    }
    uint16_t cur_Q[3][64];
    for (int c = 0; c < 3; c++) {
        if (c < head_ncomp) {
            if (jpeg_get_component_quant_table(cmp->jpeg_head, cmp->jpeg_head_len,
                                                c, cur_Q[c]) != 0) {
                fprintf(stderr, "[restore:adaptive] 提取 cur 量化表失败 (comp=%d)\n", c);
                dct_coeff_destroy(delta_dct);
                return -1;
            }
        } else {
            memcpy(cur_Q[c], cur_Q[0], sizeof(cur_Q[0]));
        }
    }

    /* 3. 提取 base 量化表 (链上内存产物自带 head, 免重读 base jpg 文件) */
    uint16_t base_Q[3][64];
    for (int c = 0; c < 3; c++) {
        if (c < base_ncomp) {
            if (jpeg_get_component_quant_table(base->head, base->head_len,
                                                c, base_Q[c]) != 0) {
                fprintf(stderr, "[restore:adaptive] 提取 base 量化表失败 (comp=%d)\n", c);
                dct_coeff_destroy(delta_dct);
                return -1;
            }
        } else {
            memcpy(base_Q[c], base_Q[0], sizeof(base_Q[0]));
        }
    }

    /* 4. 计算块级偏移 */
    int offset_bx = cmp->offset_x / 8;
    int offset_by = cmp->offset_y / 8;

    /* 5. 创建 restored DCT */
    restored_dct = dct_coeff_create(cur_bw, cur_bh);
    if (!restored_dct) {
        dct_coeff_destroy(delta_dct);
        return -1;
    }

    /* 6. 对每个分量: cur = delta_dct + base_uni (kept 块直接用 delta_dct) */
    for (int c = 0; c < 3; c++) {
        if (c >= 1) {
            int chroma_same_size = (cur_bw[c] == base->dct->blocks_w[c] &&
                                    cur_bh[c] == base->dct->blocks_h[c]);
            int chroma_no_offset = (offset_bx == 0 && offset_by == 0);
            if (!chroma_same_size || !chroma_no_offset) {
                /* 色度保留原始值: 全部块直接用 delta_dct (含原始 cur 系数) */
                size_t total = (size_t)cur_bw[c] * cur_bh[c] * 64;
                memcpy(restored_dct->coeffs[c], delta_dct->coeffs[c], total * sizeof(int16_t));
                continue;
            }
        }

        compute_base_uni_plane_aligned(base->dct->coeffs[c],
                                        base_Q[c], cur_Q[c],
                                        cur_bw[c], cur_bh[c],
                                        base->dct->blocks_w[c], base->dct->blocks_h[c],
                                        offset_bx, offset_by,
                                        restored_dct->coeffs[c]);

        size_t blocks = (size_t)cur_bw[c] * cur_bh[c];

        /* 定位该分量在 kept_bitmap 中的位图 */
        size_t bmp_y_len  = ((size_t)cur_bw[0] * cur_bh[0] + 7) / 8;
        size_t bmp_cb_len = ((size_t)cur_bw[1] * cur_bh[1] + 7) / 8;
        size_t bmp_off = (c == 0) ? 0 :
                         (c == 1) ? bmp_y_len : (bmp_y_len + bmp_cb_len);
        const uint8_t *bmp = (cmp->kept_bitmap && cmp->kept_bitmap_len > bmp_off)
                             ? cmp->kept_bitmap + bmp_off : NULL;

        for (size_t b = 0; b < blocks; b++) {
            int16_t *dst_block = restored_dct->coeffs[c] + b * 64;
            const int16_t *delta_block = delta_dct->coeffs[c] + b * 64;
            if (bmp && (bmp[b / 8] & (1u << (b % 8)))) {
                /* kept 块: 存的是原始 cur 系数, 不叠加 base_uni */
                memcpy(dst_block, delta_block, 64 * sizeof(int16_t));
            } else {
                for (int i = 0; i < 64; i++)
                    dst_block[i] = (int16_t)(dst_block[i] + delta_block[i]);
            }
        }
    }

    dct_coeff_destroy(delta_dct);

    /* 7. 编码为 JPG (中间图不落盘时 output_path 为 NULL, 仅产出内存产物) */
    if (output_path)
        ret = encode_jpeg_from_dct(output_path, restored_dct,
                                   cmp->jpeg_head, cmp->jpeg_head_len);
    else
        ret = 0;

    /* 产物外传: DCT 所有权移交父层, 免去落盘后重解码 */
    if (ret == 0 && out_dct) {
        *out_dct = restored_dct;
        restored_dct = NULL;
    }

    if (restored_dct) dct_coeff_destroy(restored_dct);
    return ret;
}

/* ============================================================
 *  SIGNED_QUANT 路径恢复 (与 restore_by_signed_quant 相同)
 * ============================================================ */

static int restore_adaptive_signed_quant(const char *output_path, const cmp_data_t *cmp,
                                          const restore_product_t *base,
                                          const int cur_bw[3], const int cur_bh[3],
                                          image_t **out_img)
{

    pixel_diff_t diff = {NULL, NULL, NULL, 0, 0, 0};
    cur_pixel_buf_t cur_buf = {NULL, NULL, NULL, 0, 0, 0, 0};
    kept_data_t kept = {NULL, NULL, NULL, NULL, 0, 0, 0, 0};
    image_t *base_img = NULL;
    int ret = -1;

    /* 1. 解压像素域差量 (zstd+RLE) */
    if (decompress_pixel_diff(cmp, cur_bw, cur_bh, &diff) != 0) {
        goto cleanup;
    }

    /* 2. signed 反量化 */
    dequantize_diff_signed(diff.y, diff.y_len);
    dequantize_diff_signed(diff.cb, diff.cb_len);
    dequantize_diff_signed(diff.cr, diff.cr_len);
    DPRINTF("[restore:adaptive/sq] signed反量化完成 (Q=%d)\n", DELTA_QUANT_DIV);

    /* 3. base Y 像素: 链上内存产物直取/反演, 免重读 base jpg 文件;
     *    base+diff 恢复像素 + fill kept 像素 */
    if (restore_base_y_pixels(base, &base_img) != 0) {
        fprintf(stderr, "[restore:adaptive/sq] base 像素获取失败\n");
        goto cleanup;
    }
    if (init_cur_pixel_buf(cmp, cur_bw, cur_bh, &cur_buf) != 0) goto cleanup;

    if (apply_base_plus_diff_signed(cmp, base_img, &diff, &cur_buf) != 0) goto cleanup;

    if (decode_kept_jpeg(cmp, &kept) != 0) goto cleanup;
    fill_kept_pixels(cmp, &kept, &cur_buf);

    /* 4. 用像素编码为 JPEG (中间图不落盘时跳过) */
    if (output_path) {
        ret = encode_jpeg_pixels_with_head_replace(output_path,
                                                    cur_buf.y, cur_buf.cb, cur_buf.cr,
                                                    cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch,
                                                    cmp->jpeg_head, cmp->jpeg_head_len);
    } else {
        ret = 0;
    }

    /* 产物外传: 重建像素移交父层 (拷贝整像避免 glib/libc 分配器混用;
     * 三平面完整保留, 供父层在有损链下反演 base DCT) */
    if (ret == 0 && out_img) {
        image_t *im = image_create(cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch);
        if (!im) {
            ret = -1;
        } else {
            size_t y_sz = (size_t)cur_buf.w * cur_buf.h;
            size_t c_sz = (size_t)cur_buf.cw * cur_buf.ch;
            memcpy(im->data, cur_buf.y, y_sz);
            if (c_sz > 0) {
                memcpy(im->data + y_sz, cur_buf.cb, c_sz);
                memcpy(im->data + y_sz + c_sz, cur_buf.cr, c_sz);
            }
            *out_img = im;
        }
    }

cleanup:
    if (kept.dct) dct_coeff_destroy(kept.dct);
    if (base_img) image_destroy(base_img);
    g_free(cur_buf.y); g_free(cur_buf.cb); g_free(cur_buf.cr);
    g_free(diff.y); g_free(diff.cb); g_free(diff.cr);
    g_free(kept.y); g_free(kept.cb); g_free(kept.cr);

    return ret;
}

/* ============================================================
 *  restore_by_adaptive - 主入口
 * ============================================================ */

int restore_by_adaptive(const char *output_path, const cmp_data_t *cmp,
                        const restore_product_t *base,
                        const int cur_bw[3], const int cur_bh[3],
                        dct_coeff_t **out_dct, image_t **out_img)
{
    /* 根据 flags 判断使用哪个恢复路径 */
    if (cmp->flags & CMP_FLAG_ADAPTIVE_DCT_SUB) {
        DPRINTF("[restore:adaptive] DCT_SUB恢复路径\n");
        return restore_adaptive_dct_sub(output_path, cmp, base, cur_bw, cur_bh, out_dct);
    } else {
        DPRINTF("[restore:adaptive] SIGNED_QUANT恢复路径\n");
        return restore_adaptive_signed_quant(output_path, cmp, base, cur_bw, cur_bh, out_img);
    }
}
