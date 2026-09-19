/**
 * selective_common.c - compass SIGNED_QUANT 路径共享函数实现
 *
 *   - 压缩阶段: kept 块 DCT 编码 (kept_jpeg)
 *   - 恢复阶段: 像素差量还原, kept 块像素回填
 *
 * 位图网格: 每 DCT 块 1 位 (8x8 像素), 三分量 (Y/Cb/Cr) 段依次拼接,
 * 网格尺寸 = ceil(分量像素宽/8) x ceil(分量像素高/8)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "../include/common/image_utils.h"
#include "../include/common/selective_common.h"
#include "../restore/restore_common.h"

/* ============================================================
 *  压缩阶段共享函数
 * ============================================================ */

int selective_encode_kept_dct(pipe_item_t *item)
{
    if (item->diff.kept_count > 0 && item->dct && item->jpeg_head) {
        size_t bmp_y_len  = ((size_t)item->diff.bmp_cols[0] * item->diff.bmp_rows[0] + 7) / 8;
        size_t bmp_cb_len = ((size_t)item->diff.bmp_cols[1] * item->diff.bmp_rows[1] + 7) / 8;

        uint8_t *bmp_y  = item->diff.kept_bitmap;
        uint8_t *bmp_cb = bmp_y + bmp_y_len;
        uint8_t *bmp_cr = bmp_cb + bmp_cb_len;

        const uint8_t *kept_bmps[3] = { bmp_y, bmp_cb, bmp_cr };

        uint8_t *kept_jpeg = NULL;
        size_t kept_jpeg_len = 0;
        if (jpeg_encode_dct_to_mem(item->dct, item->jpeg_head, item->jpeg_head_len,
                                  kept_bmps, item->diff.bmp_cols, item->diff.bmp_rows,
                                  1, /* include_header = 1: 自包含完整 JPEG */
                                  1, /* optimize_coding = TRUE: 表按本图符号生成
                                      * (非 kept 块清零改变 DC 差分链, 原 head 的
                                      * 窄优化表可能缺符号, libjpeg 会静默丢码字) */
                                  &kept_jpeg, &kept_jpeg_len) != 0) {
            fprintf(stderr, "[pipe_compress] 保留DCT块JPEG编码失败: %s\n",
                    get_filename_from_path(item->filepath));
            return -1;
        }
        item->diff.kept_jpeg     = kept_jpeg;
        item->diff.kept_jpeg_len = kept_jpeg_len;
        DPRINTF("[pipe_compress] 保留DCT块JPEG编码完成: %s (%zu bytes)\n",
                get_filename_from_path(item->filepath), kept_jpeg_len);
    }
    return 0;
}

uint8_t *selective_build_recon_y(const pipe_item_t *item, const image_t *ref_img)
{
    if (!item || !item->image || !item->diff.y_diff ||
        !item->diff.kept_bitmap || !ref_img || !ref_img->data)
        return NULL;

    const int w = item->image->width;
    const int h = item->image->height;
    const size_t y_sz = (size_t)w * h;
    if (y_sz == 0) return NULL;

    /* 位图拷贝: Y 段照抄, 色度段清零 (原始 diff.kept_bitmap 不动)。
     * 清零使 fill_kept_pixels 的色度段循环按位测试天然跳过, 本函数
     * 无需色度平面 (buf.cw/ch = 0)。 */
    const int bmp_y_cols = item->diff.bmp_cols[0];
    const int bmp_y_rows = item->diff.bmp_rows[0];
    size_t bmp_y_len = ((size_t)bmp_y_cols * bmp_y_rows + 7) / 8;
    if (bmp_y_len > item->diff.kept_bitmap_len)
        bmp_y_len = item->diff.kept_bitmap_len;

    uint8_t *bmp_copy = g_malloc(item->diff.kept_bitmap_len);
    if (!bmp_copy) return NULL;
    memcpy(bmp_copy, item->diff.kept_bitmap, item->diff.kept_bitmap_len);
    if (item->diff.kept_bitmap_len > bmp_y_len)
        memset(bmp_copy + bmp_y_len, 0, item->diff.kept_bitmap_len - bmp_y_len);

    /* 差量拷贝 → signed 反量化 + 重心重建 (恢复端同函数, 码流副本不动) */
    uint8_t *dq = g_malloc(y_sz);
    if (!dq) { g_free(bmp_copy); return NULL; }
    memcpy(dq, item->diff.y_diff, y_sz);
    dequantize_diff_signed(dq, y_sz);

    /* 栈上视图: cmp_data_t (offset + 改写位图) / pixel_diff_t / cur_pixel_buf_t */
    cmp_data_t cmp_view;
    memset(&cmp_view, 0, sizeof(cmp_view));
    cmp_view.offset_x = item->diff.offset_x;
    cmp_view.offset_y = item->diff.offset_y;
    cmp_view.kept_bitmap = bmp_copy;
    cmp_view.kept_bitmap_len = item->diff.kept_bitmap_len;

    pixel_diff_t diff_view;
    memset(&diff_view, 0, sizeof(diff_view));
    diff_view.y = dq;
    diff_view.y_len = y_sz;

    cur_pixel_buf_t buf;
    memset(&buf, 0, sizeof(buf));
    buf.w = w; buf.h = h; buf.cw = 0; buf.ch = 0;
    buf.y = calloc(y_sz, 1);   /* malloc 系分配器 (与 image.c 一致, 供交换) */
    if (!buf.y) { g_free(dq); g_free(bmp_copy); return NULL; }

    /* base 参考 + 反量化差量 → 重建 (与恢复端 apply 完全同函数) */
    apply_base_plus_diff_signed(&cmp_view, ref_img, &diff_view, &buf);

    /* kept 块填充: 恢复端同函数 (kept 源 = cur 原图 Y, 位图色度段已清零)。
     * kept_data_t 视图直接引用 cur 原图 (只读, 无拷贝) */
    kept_data_t kept_view;
    memset(&kept_view, 0, sizeof(kept_view));
    kept_view.w = w; kept_view.h = h;
    kept_view.cw = 0; kept_view.ch = 0;
    kept_view.y = (uint8_t *)item->image->data;
    fill_kept_pixels(&cmp_view, &kept_view, &buf);

    g_free(dq);
    g_free(bmp_copy);
    return buf.y;
}

/* ============================================================
 *  恢复阶段共享函数
 * ============================================================ */

int init_cur_pixel_buf(const cmp_data_t *cmp, const int cur_bw[3], const int cur_bh[3],
                        cur_pixel_buf_t *buf)
{
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    buf->w = cur_w;
    buf->h = cur_h;
    buf->cw = cur_cw;
    buf->ch = cur_ch;

    size_t cur_y_sz = (size_t)cur_w * cur_h;
    size_t cur_cb_sz = (size_t)cur_cw * cur_ch;
    buf->y = g_malloc0(cur_y_sz);
    /* 灰度图 (head 1 分量): 色度尺寸为 0, 缓冲置 NULL (g_malloc0(0) 返回
     * NULL 是正常语义而非分配失败, 不可与失败判据混淆) */
    buf->cb = (cur_cb_sz > 0) ? g_malloc0(cur_cb_sz) : NULL;
    buf->cr = (cur_cb_sz > 0) ? g_malloc0(cur_cb_sz) : NULL;

    if (!buf->y || (cur_cb_sz > 0 && (!buf->cb || !buf->cr))) {
        g_free(buf->y); g_free(buf->cb); g_free(buf->cr);
        buf->y = buf->cb = buf->cr = NULL;
        return -1;
    }

    return 0;
}

/**
 * dequantize_diff_signed - signed 反量化 + 重心重建 (centroid reconstruction)
 *
 * 编码端量化为向零截断, 残差恒与量化值 q 同号:
 *   q > 0: 残差 ∈ [0, Q-1];  q < 0: 残差 ∈ [-(Q-1), 0]
 * 恢复时加减区间质心 (Q-1)/2, 消除"恢复 diff 被拉向 base"的系统性偏置:
 * 非零级 MSE ≈ Q²/3 → ≈ (Q-1)²/12 (与编码端就近取整基本等价),
 * 而码流保持比特级不变——零压缩率代价, 旧 cmp 文件同样受益。
 * q = 0 区间 d ∈ [-(Q-1), Q-1] 对称, 质心为 0, 不加偏置。
 *
 * 范围安全: |q| ≤ 12 → |q·Q| ≤ 120, 加偏置后 ≤ 124 ≤ 127,
 * (uint8_t)↔(int8_t) 载体往返无损 (消费方 apply_base_plus_diff_signed)。
 */
void dequantize_diff_signed(uint8_t *diff, size_t len)
{
    const int bias = (DELTA_QUANT_DIV - 1) / 2;

    for (size_t i = 0; i < len; i++) {
        int q = (int8_t)diff[i];
        diff[i] = (uint8_t)(q * DELTA_QUANT_DIV +
                            (q > 0 ? bias : (q < 0 ? -bias : 0)));
    }
}

/**
 * clamp_u8 - 饱和到 uint8 范围 [0, 255]
 *
 * 修复"白点"缺陷: base + diff 的和可能越界 (如 base=12, 反量化 diff=-14
 * → -2)。原实现直接 (uint8_t) 截断, 负数被环绕到 254~255 —— 一个本应
 * 接近全黑 (原值 0~3) 的像素被恢复成全白, 肉眼可见为孤立白点。
 *
 * 触发条件 (实测 test/input-11, Q=10): base ≈ +10 而 cur ≈ 0 的像素,
 * diff ≈ -10 量化 q=-1, 反量化偏置 -4 → -14, 12-14=-2 环绕成 254。
 * 该像素在 kept 判定中不构成溢出 (|diff| ≤ 127 且非零率低), 故未被
 * 保留原 DCT, 直接受此缺陷影响。
 *
 * 语义: 越界即饱和 —— 与 JPEG 系编解码器对像素越界的标准处理一致
 * (编码端 base/diff 均取自合法像素, 越界只源于 Q=10 量化误差 ±5,
 *  饱和后的误差上界仍由量化步长约束, 不引入新的失真来源)。
 */
static inline uint8_t clamp_u8(int v)
{
    if (v < 0) return 0;
    if (v > 255) return 255;
    return (uint8_t)v;
}

/**
 * apply_base_plus_diff_signed - signed 版本: base + diff (diff 为 int8 存于 uint8)
 *
 * diff 按 (int8_t) 符号扩展后与 base 相加, 结果饱和到 [0,255] (clamp_u8):
 *   buf = clamp_u8((int16_t)base + (int16_t)(int8_t)diff)
 * 保证 int8 符号位正确解释, 且负和不会环绕到 255 附近形成"白点"。
 */
int apply_base_plus_diff_signed(const cmp_data_t *cmp,
                                const image_t *base_img,
                                const pixel_diff_t *diff,
                                cur_pixel_buf_t *buf)
{
    int off_x_px = (int)cmp->offset_x;
    int off_y_px = (int)cmp->offset_y;
    int cur_w = buf->w, cur_h = buf->h;
    int bw = base_img->width, bh = base_img->height;
    const uint8_t *by_ptr = base_img->data;   /* 仅使用 Y 平面 (色度差量已废除) */

    /* Y 分量 */
    if (off_x_px != 0 || off_y_px != 0) {
        for (int y = 0; y < cur_h; y++)
            memcpy(buf->y + y * cur_w, diff->y + y * cur_w, cur_w);
        for (int cy = 0; cy < cur_h; cy++) {
            int by = cy + off_y_px;
            if (by < 0 || by >= bh) continue;
            for (int cx = 0; cx < cur_w; cx++) {
                int bx = cx + off_x_px;
                if (bx < 0 || bx >= bw) continue;
                int v = (int)(uint16_t)by_ptr[by * bw + bx] +
                        (int)(int8_t)diff->y[cy * cur_w + cx];
                buf->y[cy * cur_w + cx] = clamp_u8(v);
            }
        }
    } else {
        int overlap_w = cur_w < bw ? cur_w : bw;
        int overlap_h = cur_h < bh ? cur_h : bh;
        for (int y = 0; y < cur_h; y++) {
            for (int x = 0; x < cur_w; x++) {
                if (y < overlap_h && x < overlap_w) {
                    int v = (int)(uint16_t)by_ptr[y * bw + x] +
                            (int)(int8_t)diff->y[y * cur_w + x];
                    buf->y[y * cur_w + x] = clamp_u8(v);
                } else {
                    buf->y[y * cur_w + x] = diff->y[y * cur_w + x];
                }
            }
        }
    }

    /* Cb/Cr 分量: 色度差量已彻底废除 (signed_quant 不再产出色度差量,
     * diff->cb/cr 为空), 色度像素全部由 fill_kept_pixels 从 cur 原生
     * DCT (kept_jpeg) 原样填充, 此处不做任何色度加法。 */

    return 0;
}

int decode_kept_jpeg(const cmp_data_t *cmp, kept_data_t *kept)
{
    if (!cmp->kept_jpeg || cmp->kept_jpeg_len <= 0) {
        memset(kept, 0, sizeof(*kept));
        return 0;
    }

    /* kept_jpeg 为自包含完整 JPEG (SOI 起头, 含 optimize_coding 生成的
     * DHT), 直接解码。不再与 jpeg_head 拼接: 旧格式 (纯扫描数据) 复用
     * head 的 Huffman 表, 而 kept 块清零改变 DC 差分链后符号可能超出
     * head 窄优化表的覆盖, libjpeg 对缺码符号 (ehufsi=0) 静默丢码字,
     * 熵流错位导致解码端 Corrupt JPEG data 警告与系数损坏。 */
    if (jpeg_decode_dct_from_mem(cmp->kept_jpeg, cmp->kept_jpeg_len, &kept->dct) != 0) {
        fprintf(stderr, "[restore] kept DCT 解码失败\n");
        return -1;
    }

    image_t *kept_img = NULL;
    /* 像素解码失败必须整体失败 (返回 -1): kept->y/cb/cr 是
     * fill_kept_pixels 的必需品, 静默忽略会产出色度缺失的错误图。
     * 典型失败源: kept_jpeg 为 Cb/Cr 采样不同的非常规 JPEG
     * (jpeg_decode_to_pixels 拒绝, 见其注释)。 */
    if (jpeg_decode_to_pixels(cmp->kept_jpeg, cmp->kept_jpeg_len, &kept_img) != 0) {
        fprintf(stderr, "[restore] kept 像素解码失败\n");
        return -1;
    }
    {
        kept->w = kept_img->width;
        kept->h = kept_img->height;
        kept->cw = kept_img->chroma_width;
        kept->ch = kept_img->chroma_height;
        size_t ky_sz = (size_t)kept->w * kept->h;
        size_t kcb_sz = (size_t)kept->cw * kept->ch;
        kept->y = g_malloc(ky_sz);
        /* 灰度 kept_jpeg: 色度尺寸 0, cb/cr 允许 NULL (fill_kept_pixels
         * 的色度段按 cur_cw/cur_ch==0 天然跳过, 只填 Y) */
        kept->cb = (kcb_sz > 0) ? g_malloc(kcb_sz) : NULL;
        kept->cr = (kcb_sz > 0) ? g_malloc(kcb_sz) : NULL;
        if (kept->y && (kcb_sz == 0 || (kept->cb && kept->cr))) {
            memcpy(kept->y, kept_img->data, ky_sz);
            if (kcb_sz > 0) {
                memcpy(kept->cb, kept_img->data + ky_sz, kcb_sz);
                memcpy(kept->cr, kept_img->data + ky_sz + kcb_sz, kcb_sz);
            }
        }
        image_destroy(kept_img);
    }

    DPRINTF("[restore] kept_jpeg 解码完成: DCT %s, 像素 %s (%dx%d, CbCr %dx%d)\n",
           kept->dct ? "OK" : "FAIL",
           kept->y ? "OK" : "FAIL",
           kept->w, kept->h, kept->cw, kept->ch);

    return 0;
}

void fill_kept_pixels(const cmp_data_t *cmp,
                      const kept_data_t *kept,
                      cur_pixel_buf_t *buf)
{
    /* kept->cb/cr 允许 NULL (灰度 kept_jpeg 无色度平面): 只要求 Y 有效,
     * 色度段循环按 cur_cw/cur_ch==0 天然跳过 */
    if (!kept->y || !cmp->kept_bitmap) return;

    int cur_w = buf->w, cur_h = buf->h;
    int cur_cw = buf->cw, cur_ch = buf->ch;

    /* Y 分量: 位图按块网格 (每块 8x8 像素) */
    int bmp_y_cols = (cur_w + DCTSIZE - 1) / DCTSIZE;
    int bmp_y_rows = (cur_h + DCTSIZE - 1) / DCTSIZE;
    size_t bmp_y_len = ((size_t)bmp_y_cols * bmp_y_rows + 7) / 8;

    for (int by = 0; by < bmp_y_rows; by++) {
        for (int bx = 0; bx < bmp_y_cols; bx++) {
            int idx = by * bmp_y_cols + bx;
            if (idx / 8 >= (int)bmp_y_len) continue;
            if (!(cmp->kept_bitmap[idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = bx * DCTSIZE, py0 = by * DCTSIZE;
            int px1 = px0 + DCTSIZE, py1 = py0 + DCTSIZE;
            if (px1 > cur_w) px1 = cur_w;
            if (py1 > cur_h) py1 = cur_h;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->w && y < kept->h)
                        buf->y[y * cur_w + x] = kept->y[y * kept->w + x];
                }
            }
        }
    }

    /* Cb 分量 */
    int bmp_cb_cols = (cur_cw + DCTSIZE - 1) / DCTSIZE;
    int bmp_cb_rows = (cur_ch + DCTSIZE - 1) / DCTSIZE;
    size_t bmp_cb_len = ((size_t)bmp_cb_cols * bmp_cb_rows + 7) / 8;

    for (int by = 0; by < bmp_cb_rows; by++) {
        for (int bx = 0; bx < bmp_cb_cols; bx++) {
            int idx = by * bmp_cb_cols + bx;
            if (bmp_y_len + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_y_len + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = bx * DCTSIZE, py0 = by * DCTSIZE;
            int px1 = px0 + DCTSIZE, py1 = py0 + DCTSIZE;
            if (px1 > cur_cw) px1 = cur_cw;
            if (py1 > cur_ch) py1 = cur_ch;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->cw && y < kept->ch)
                        buf->cb[y * cur_cw + x] = kept->cb[y * kept->cw + x];
                }
            }
        }
    }

    /* Cr 分量 */
    size_t bmp_cr_off = bmp_y_len + bmp_cb_len;

    for (int by = 0; by < bmp_cb_rows; by++) {
        for (int bx = 0; bx < bmp_cb_cols; bx++) {
            int idx = by * bmp_cb_cols + bx;
            if (bmp_cr_off + idx / 8 >= cmp->kept_bitmap_len) continue;
            if (!(cmp->kept_bitmap[bmp_cr_off + idx / 8] & (1 << (idx % 8)))) continue;

            int px0 = bx * DCTSIZE, py0 = by * DCTSIZE;
            int px1 = px0 + DCTSIZE, py1 = py0 + DCTSIZE;
            if (px1 > cur_cw) px1 = cur_cw;
            if (py1 > cur_ch) py1 = cur_ch;

            for (int y = py0; y < py1; y++) {
                for (int x = px0; x < px1; x++) {
                    if (x < kept->cw && y < kept->ch)
                        buf->cr[y * cur_cw + x] = kept->cr[y * kept->cw + x];
                }
            }
        }
    }

    DPRINTF("[restore] 保留区域像素已填充到 cur 像素\n");
}
