/**
 * diff_adaptive.c - 自适应双路径差量计算 (compass 共享路径)
 *
 * METHOD_ADAPTIVE 作为独立方法已删除; 本文件的 DCT_SUB / SIGNED_QUANT
 * 双路径现供 METHOD_COMPASS 使用 (入口见 diff_compass.c):
 *
 *   1. state=LOSSLESS (search 预判: 恒等变换 + DCT 块对齐 + base 非有损链):
 *      使用改进版 DCT_SUB: 按 feature 坐标对齐, 重叠区域 requant 后算差量,
 *      非重叠区域保留 cur 原始 DCT, 拼成完整 DCT 图。
 *      优势: 字节级精确无损压缩和恢复。
 *
 *   2. state=LOSSY (旋转/翻转、DCT 块不对齐、或 base 有损 — 宽松链降级):
 *      退化到像素域带符号有损量化差量 (SIGNED_QUANT)。
 *
 * 通过 diff.flags 的 CMP_FLAG_ADAPTIVE_DCT_SUB 位区分两种路径。
 */
#include "diff_common.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include <stdint.h>

/* DCT_SUB 差量系数的最大安全绝对值。
 * libjpeg 熵编码限制 (jchuff.c): AC 系数 nbits>10 (|v|>=1024), DC 差值 nbits>11
 * (|v|>=2048) 会触发 JERR_BAD_DCT_COEF。此处取 1023 为统一安全上限:
 *   - AC: 差量 |v|<=1023 保证不触发
 *   - DC: 差量 |v|<=1023 时相邻块 DC 差值至多 ~2046, 仍在安全边界内
 * 差量超过此限值的块改存原始 cur 系数, 恢复时不与 base 相加。 */
#define DCT_SUB_COEF_LIMIT  1023

/* ============================================================
 *  DCT_SUB 路径: 按 feature 坐标对齐的改进版 DCT 域差量
 * ============================================================ */

/**
 * requant_aligned_plane - 按 feature 坐标对齐计算 DCT 域差量
 *
 * 与原 requant_base_to_cur_plane 的不同:
 *   - 使用 offset_blocks 进行对齐 (而非默认左上角对齐)
 *   - 处理不同尺寸: 非重叠区域保留 cur 原始值
 *
 * 超范围保护: 若某重叠块的差量系数绝对值超过 DCT_SUB_COEF_LIMIT
 * (即超过 libjpeg 熵编码可表示的范围, 会导致 JERR_BAD_DCT_COEF),
 * 则将该块替换为 cur 原始 DCT 系数, 并在 kept_bmp 中置位。
 * 恢复时对该块不再加 base_uni (直接用原始 cur 系数)。
 *
 * @cur_coeffs:  cur 的量化 DCT 系数
 * @base_coeffs: base 的量化 DCT 系数
 * @base_Q:      base 量化表 (64 uint16_t)
 * @cur_Q:       cur 量化表 (64 uint16_t)
 * @cur_bw:      cur 块宽
 * @cur_bh:      cur 块高
 * @base_bw:     base 块宽
 * @base_bh:     base 块高
 * @offset_bx:   base 相对于 cur 的 X 方向块偏移 (base_bx = cur_bx + offset_bx)
 * @offset_by:   base 相对于 cur 的 Y 方向块偏移
 * @kept_bmp:    可选, 超范围块的位图 (bit=1 表示该块存原始 cur, 不加 base)。
 *               若为 NULL 则不检测超范围。
 * @bmp_bytes:   kept_bmp 的字节数 (用于位索引越界保护)
 * @out:         输出差量 (重叠: cur - base_uni; 非重叠/超范围: cur)
 */
static void requant_aligned_plane(const int16_t *cur_coeffs,
                                   const int16_t *base_coeffs,
                                   const uint16_t *base_Q,
                                   const uint16_t *cur_Q,
                                   int cur_bw, int cur_bh,
                                   int base_bw, int base_bh,
                                   int offset_bx, int offset_by,
                                   uint8_t *kept_bmp, size_t bmp_bytes,
                                   int16_t *out)
{
    size_t total_cur = (size_t)cur_bh * cur_bw * 64;

    /* 先复制全部 cur 系数 (非重叠块: diff = cur) */
    memcpy(out, cur_coeffs, total_cur * sizeof(int16_t));

    /* 重叠区域: base → base_uni → diff = cur - base_uni */
    for (int cy = 0; cy < cur_bh; cy++) {
        int by = cy + offset_by;
        if (by < 0 || by >= base_bh) continue;

        for (int cx = 0; cx < cur_bw; cx++) {
            int bx = cx + offset_bx;
            if (bx < 0 || bx >= base_bw) continue;

            const int16_t *cur_block  = cur_coeffs  + ((size_t)cy * cur_bw  + cx) * 64;
            const int16_t *base_block = base_coeffs + ((size_t)by * base_bw + bx) * 64;
            int16_t *out_block = out + ((size_t)cy * cur_bw + cx) * 64;

            /* 单遍计算差量并检查是否超范围 (base_uni 只算一次) */
            int overflow = 0;
            for (int i = 0; i < 64; i++) {
                /* base 反量化 */
                int32_t raw = (int32_t)base_block[i] * base_Q[i];

                /* 用 cur_Q 重新量化 (四舍五入)。
                 * 防御: cur_Q[i]==0 (异常 head 的未定义量化表漏网) 不可整除,
                 * 该块按超范围处理 (kept 存 cur 原始系数), 避免除零 SIGFPE */
                if (cur_Q[i] == 0) {
                    overflow = 1;
                    break;
                }
                int16_t base_uni;
                if (raw >= 0)
                    base_uni = (int16_t)((raw + (int32_t)cur_Q[i] / 2) / cur_Q[i]);
                else
                    base_uni = (int16_t)((raw - (int32_t)cur_Q[i] / 2) / cur_Q[i]);

                /* 差分: cur - base_uni (cur 的量化空间, 可无损恢复) */
                out_block[i] = (int16_t)((int32_t)cur_block[i] - (int32_t)base_uni);

                if (out_block[i] > DCT_SUB_COEF_LIMIT || out_block[i] < -DCT_SUB_COEF_LIMIT) {
                    overflow = 1;
                    break;  /* 已确定超范围, 剩余系数无需再算 (该块将整体改为原始 cur) */
                }
            }

            if (overflow && kept_bmp) {
                /* 差量超范围: 该块存原始 cur 系数, 恢复时不加 base */
                memcpy(out_block, cur_block, 64 * sizeof(int16_t));
                size_t block_idx = (size_t)cy * cur_bw + cx;
                if (block_idx / 8 < bmp_bytes)
                    kept_bmp[block_idx / 8] |= (uint8_t)(1u << (block_idx % 8));
            }
        }
    }
}

/**
 * diff_adaptive_dct_sub - DCT_SUB 路径: 按 feature 坐标对齐的 DCT 域差量
 *
 * 输出: item->diff.y_diff/cb_diff/cr_diff 为 int16_t 数组 (DCT 系数),
 *       按 cur 的块结构组织。重叠区域: cur - base_uni; 非重叠区域: cur。
 */
int diff_adaptive_dct_sub(pipe_item_t *item, pipe_item_t *base_item,
                                  int16_t offset_x_px, int16_t offset_y_px)
{
    if (!item->dct || !base_item->dct || !item->jpeg_head || !base_item->jpeg_head) {
        fprintf(stderr, "[diff:adaptive] DCT_SUB 路径缺少 DCT 或 JPEG 头部\n");
        return -1;
    }

    const dct_coeff_t *cur_dct  = item->dct;
    const dct_coeff_t *base_dct = base_item->dct;

    /* 提取 cur 和 base 各分量的量化表。分量数用解码时采集的 item->ncomp
     * (§7.3 预计算同款: 信息在最早时点闭合, 不重复解析 head);
     * 缺失分量的槽位以分量 0 的表占位——其块数为 0, 差量计算不会消费。 */
    int cur_ncomp = item->ncomp;
    int base_ncomp = base_item->ncomp;
    if (cur_ncomp < 1 || base_ncomp < 1) {
        fprintf(stderr, "[diff:adaptive] 分量数未采集 (ncomp=%d/%d)\n",
                cur_ncomp, base_ncomp);
        return -1;
    }
    uint16_t cur_Q[3][64], base_Q[3][64];
    for (int c = 0; c < 3; c++) {
        if (c < cur_ncomp) {
            if (jpeg_get_component_quant_table(item->jpeg_head, item->jpeg_head_len,
                                                c, cur_Q[c]) != 0) {
                fprintf(stderr, "[diff:adaptive] 提取 cur 量化表失败 (comp=%d)\n", c);
                return -1;
            }
        } else {
            memcpy(cur_Q[c], cur_Q[0], sizeof(cur_Q[0]));
        }
        if (c < base_ncomp) {
            if (jpeg_get_component_quant_table(base_item->jpeg_head,
                                                base_item->jpeg_head_len,
                                                c, base_Q[c]) != 0) {
                fprintf(stderr, "[diff:adaptive] 提取 base 量化表失败 (comp=%d)\n", c);
                return -1;
            }
        } else {
            memcpy(base_Q[c], base_Q[0], sizeof(base_Q[0]));
        }
    }

    /* 计算块级偏移 */
    int offset_bx = offset_x_px / 8;
    int offset_by = offset_y_px / 8;

    /* 分配差量缓冲区 (每个分量 = cur 块数 * 64 个 int16_t) */
    size_t y_count  = (size_t)cur_dct->blocks_w[0] * cur_dct->blocks_h[0] * 64;
    size_t cb_count = (size_t)cur_dct->blocks_w[1] * cur_dct->blocks_h[1] * 64;
    size_t cr_count = (size_t)cur_dct->blocks_w[2] * cur_dct->blocks_h[2] * 64;
    size_t y_bytes  = y_count  * sizeof(int16_t);
    size_t cb_bytes = cb_count * sizeof(int16_t);
    size_t cr_bytes = cr_count * sizeof(int16_t);

    item->diff.y_diff  = g_malloc(y_bytes);
    item->diff.cb_diff = (cb_bytes > 0) ? g_malloc(cb_bytes) : NULL;   /* 灰度: 0 块 */
    item->diff.cr_diff = (cr_bytes > 0) ? g_malloc(cr_bytes) : NULL;
    if (!item->diff.y_diff || (cb_bytes > 0 && !item->diff.cb_diff) ||
        (cr_bytes > 0 && !item->diff.cr_diff)) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        return -1;
    }

    item->diff.y_diff_len  = y_bytes;
    item->diff.cb_diff_len = cb_bytes;
    item->diff.cr_diff_len = cr_bytes;

    /* 分配超范围块位图 (每个分量每块 1 bit, 拼接存储)。
     * bit=1: 该块存原始 cur 系数, 恢复时不加 base_uni。 */
    size_t y_blocks  = (size_t)cur_dct->blocks_w[0] * cur_dct->blocks_h[0];
    size_t cb_blocks = (size_t)cur_dct->blocks_w[1] * cur_dct->blocks_h[1];
    size_t cr_blocks = (size_t)cur_dct->blocks_w[2] * cur_dct->blocks_h[2];
    size_t bmp_y_len  = (y_blocks  + 7) / 8;
    size_t bmp_cb_len = (cb_blocks + 7) / 8;
    size_t bmp_cr_len = (cr_blocks + 7) / 8;
    size_t bmp_total  = bmp_y_len + bmp_cb_len + bmp_cr_len;

    item->diff.kept_bitmap = g_malloc0(bmp_total);
    if (!item->diff.kept_bitmap) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        return -1;
    }
    item->diff.kept_bitmap_len = bmp_total;

    /* 每个分量单独处理 */
    for (int c = 0; c < 3; c++) {
        /* 少分量图 (灰度) 的空槽位: 无块无数据, 直接跳过 */
        if (item->dct->blocks_w[c] == 0 || item->dct->blocks_h[c] == 0)
            continue;

        int16_t *dst = (c == 0) ? (int16_t *)item->diff.y_diff :
                       (c == 1) ? (int16_t *)item->diff.cb_diff :
                                  (int16_t *)item->diff.cr_diff;

        /* 各分量位图的起始偏移 */
        size_t bmp_off = (c == 0) ? 0 :
                         (c == 1) ? bmp_y_len : (bmp_y_len + bmp_cb_len);
        uint8_t *bmp = item->diff.kept_bitmap + bmp_off;
        size_t bmp_len = (c == 0) ? bmp_y_len :
                         (c == 1) ? bmp_cb_len : bmp_cr_len;

        /* 色度分量: 仅当 cur/base 尺寸相等且无偏移时才计算 DCT 差量,
         * 否则保留 cur 原始值 (因为色度偏移量化关系复杂, 强做差量不会产生压缩效果) */
        if (c >= 1) {
            int chroma_same_size = (cur_dct->blocks_w[c] == base_dct->blocks_w[c] &&
                                    cur_dct->blocks_h[c] == base_dct->blocks_h[c]);
            int chroma_no_offset = (offset_bx == 0 && offset_by == 0);

            if (!chroma_same_size || !chroma_no_offset) {
                /* 色度不满足计算条件, 保留 cur 原始值, 所有块标记为 kept */
                size_t total = (size_t)cur_dct->blocks_w[c] * cur_dct->blocks_h[c] * 64;
                memcpy(dst, cur_dct->coeffs[c], total * sizeof(int16_t));
                memset(bmp, 0xFF, bmp_len);  /* 全部块存原始 cur */
                DPRINTF("[diff:adaptive] 色度分量%d 尺寸不等或有偏移, 保留原值 (cur:%dx%d base:%dx%d offset:%d,%d)\n",
                       c, cur_dct->blocks_w[c], cur_dct->blocks_h[c],
                       base_dct->blocks_w[c], base_dct->blocks_h[c],
                       offset_bx, offset_by);
                continue;
            }
        }

        requant_aligned_plane(cur_dct->coeffs[c], base_dct->coeffs[c],
                               base_Q[c], cur_Q[c],
                               cur_dct->blocks_w[c], cur_dct->blocks_h[c],
                               base_dct->blocks_w[c], base_dct->blocks_h[c],
                               offset_bx, offset_by,
                               bmp, bmp_len,
                               dst);
    }

    /* 清空其余选择性差量相关字段 (kept_bitmap 已在上方分配并填充) */
    item->diff.kept_jpeg  = NULL;  item->diff.kept_jpeg_len  = 0;
    item->diff.y_dct_res  = NULL;  item->diff.y_dct_res_len  = 0;
    item->diff.cb_dct_res = NULL;  item->diff.cb_dct_res_len = 0;
    item->diff.cr_dct_res = NULL;  item->diff.cr_dct_res_len = 0;
    item->diff.compressed  = NULL; item->diff.compressed_len  = 0;

    /* 记录偏移, 设置标志 */
    item->diff.offset_x = offset_x_px;
    item->diff.offset_y = offset_y_px;
    item->diff.flags |= CMP_FLAG_ADAPTIVE_DCT_SUB;

    DPRINTF("[diff:adaptive] DCT_SUB路径 (offset=%d,%d, block_offset=%d,%d) Y:%zu Cb:%zu Cr:%zu coeffs\n",
           offset_x_px, offset_y_px, offset_bx, offset_by, y_count, cb_count, cr_count);

    return 0;
}

/* ============================================================
 *  SIGNED_QUANT 路径: 退化到像素域带符号量化差量
 * ============================================================ */

/* 前向声明 signed_quant 内部函数 */
static void scan_block_overflow(const int16_t *diff_s16,
                                 int w, int h,
                                 int offset_x, int offset_y,
                                 int base_w, int base_h,
                                 uint8_t *kept_bmp,
                                 int bmp_cols, int bmp_rows);

static void convert_non_kept_to_uint8_classify(const int16_t *diff_s16,
                                                uint8_t *diff_u8,
                                                int w, int h,
                                                uint8_t *kept_bmp,
                                                int bmp_cols, int bmp_rows,
                                                double threshold,
                                                int *new_kept_out);

int diff_adaptive_signed_quant(pipe_item_t *item, pipe_item_t *base_item,
                               int16_t offset_x_px, int16_t offset_y_px)
{
    int w     = item->image->width;
    int h     = item->image->height;
    int chr_w = item->image->chroma_width;
    int chr_h = item->image->chroma_height;

    size_t y_size = (size_t)w * h;

    item->diff.offset_x = offset_x_px;
    item->diff.offset_y = offset_y_px;
    item->diff.flags = 0;  /* CMP_FLAG_ADAPTIVE_DCT_SUB 未设置, 表示 SIGNED_QUANT 路径 */

    /* 1. 计算 int16 像素差量 (共享函数, 仅 Y 平面; 色度差量已废除) */
    int16_t *y_s16 = NULL;
    size_t y_s16_size;

    int ret = selective_compute_pixel_diff_s16(item, base_item,
                                                offset_x_px, offset_y_px,
                                                &y_s16, &y_s16_size);
    if (ret < 0) return -1;

    /* 2. 构建块网格 (每 DCT 块 8x8 像素) + 分配 kept_bitmap
     * 色度段网格保留 (kept_jpeg/fill_kept 需按其定位色度块), 内容恒全 1 */
    int bmp_y_cols  = (w + DCTSIZE - 1) / DCTSIZE;
    int bmp_y_rows  = (h + DCTSIZE - 1) / DCTSIZE;
    int bmp_cb_cols = (chr_w + DCTSIZE - 1) / DCTSIZE;
    int bmp_cb_rows = (chr_h + DCTSIZE - 1) / DCTSIZE;
    int bmp_cr_cols = bmp_cb_cols;
    int bmp_cr_rows = bmp_cb_rows;

    size_t bmp_y_count  = (size_t)bmp_y_cols * bmp_y_rows;
    size_t bmp_cb_count = (size_t)bmp_cb_cols * bmp_cb_rows;

    size_t bmp_y_len  = (bmp_y_count + 7) / 8;
    size_t bmp_cb_len = (bmp_cb_count + 7) / 8;
    size_t bmp_cr_len = (bmp_cb_count + 7) / 8;
    size_t total_bmp_len = bmp_y_len + bmp_cb_len + bmp_cr_len;

    uint8_t *kept_bmp = g_malloc0(total_bmp_len);
    if (!kept_bmp) {
        g_free(y_s16);
        return -1;
    }

    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    /* 3. 确定 overlap 偏移参数 */
    const image_t *base_img = base_item->image;
    int y_off_x = (int)offset_x_px;
    int y_off_y = (int)offset_y_px;
    int y_base_w = base_img->width;
    int y_base_h = base_img->height;

    /* 4. 扫描溢出块 (|diff| > 127 → kept, 仅 Y)
     * 色度整分量标记 kept (恢复时全部从 cur 原生 DCT 原样恢复) */
    scan_block_overflow(y_s16, w, h,
                        y_off_x, y_off_y, y_base_w, y_base_h,
                        bmp_y, bmp_y_cols, bmp_y_rows);
    memset(bmp_cb, 0xFF, bmp_cb_len);
    memset(bmp_cr, 0xFF, bmp_cr_len);

    /* 5. 分配 uint8 差量缓冲区 (仅 Y) */
    item->diff.y_diff = g_malloc0(y_size);
    if (!item->diff.y_diff) {
        g_free(y_s16);
        g_free(kept_bmp);
        return -1;
    }

    /* 6. 动态阈值 (原 B6): 原图每像素位数 */
    size_t total_pixels = (size_t)w * h + 2 * (size_t)chr_w * chr_h;
    double threshold = (total_pixels > 0)
        ? (double)item->orig_jpg_size * 8.0 / (double)total_pixels * SELECTIVE_THRESHOLD_FACTOR
        : SELECTIVE_ENTROPY_THRESHOLD;
    DPRINTF("[pipe_diff:signed_quant] 动态阈值=%.2f bits/symbol\n", threshold);

#if DEBUG_PRINTF
    /* 提前被标记 kept 的 Y 块数 (溢出 / 重叠区外, 在判定前统计) */
    int y_pre_kept = 0;
    for (size_t i = 0; i < bmp_y_len; i++)
        y_pre_kept += __builtin_popcount(bmp_y[i]);
#endif

    /* 7. 量化 + 非零率分类 + kept 清零融合 (原 B5+B6+B7, 单遍, 仅 Y):
     * 量化时顺手统计非零值个数, 块收尾 O(1) 判定, kept 块即时清零。
     * 已提前标记 kept 的块 (溢出/重叠区外) 跳过量化和判定,
     * OR-merge 语义天然保持; 色度段已置全 1, 不进入融合循环 */
    int new_kept = 0;
    convert_non_kept_to_uint8_classify(y_s16, item->diff.y_diff, w, h,
                                        bmp_y, bmp_y_cols, bmp_y_rows,
                                        threshold, &new_kept);

    g_free(y_s16);

    /* kept_count: Y 段 + 色度段 popcount (色度全 1 含 padding, 口径与原版一致) */
    int kept_count = 0;
    for (size_t i = 0; i < bmp_y_len; i++)  kept_count += __builtin_popcount(bmp_y[i]);
    for (size_t i = 0; i < bmp_cb_len; i++) kept_count += __builtin_popcount(bmp_cb[i]);
    for (size_t i = 0; i < bmp_cr_len; i++) kept_count += __builtin_popcount(bmp_cr[i]);

#if DEBUG_PRINTF
    {
        size_t bmp_cb_count_p = (size_t)bmp_cb_len * 8;
        size_t bmp_cr_count_p = (size_t)bmp_cr_len * 8;
        int total_blocks = (int)(bmp_y_count + bmp_cb_count_p + bmp_cr_count_p);
        DPRINTF("[pipe_diff:signed_quant] 块统计: 保留 %d/%d (%.1f%%), Y提前kept %d + 判定新增 %d\n",
               kept_count, total_blocks, total_blocks > 0 ? 100.0 * kept_count / total_blocks : 0,
               y_pre_kept, new_kept);
    }
#endif

    /* 8. 最终输出 (色度差量流置空) */
    selective_finalize_output(item, kept_bmp, total_bmp_len,
                               bmp_y_cols, bmp_y_rows,
                               bmp_cb_cols, bmp_cb_rows,
                               bmp_cr_cols, bmp_cr_rows,
                               kept_count,
                               y_size);

    /* 8.5 kept JPEG-LS 产码 (KJLS 容器, Near=DELTA_QUANT_DIV-1):
     * 编码→解码往返, 恢复像素视图作 recon 的 kept 源 (闭环: 解码端
     * 从同一码流恢复, 逐位一致)。失败 (flag 保持清零) → recon 回退
     * 原图 kept 源, compress 走 JPEG kept 产码路径 (像素无损,
     * 闭环同样成立)。位流缓存于 item->diff.kept_jls, compress 消费。
     * 仅 --base-codec jpegls 时执行: kept 与 base 的近无损口径一致;
     * 默认 (none/jxl) 跳过 —— kept 保持 JPEG 无损产码 (旧行为),
     * kept_view 恒 NULL, recon 的 kept 源即原图 Y (无损等式成立)。 */
    uint8_t *kept_view = NULL;
    int kept_view_w = 0, kept_view_h = 0;
    if (g_base_codec == BASE_CODEC_JPEGLS)
        selective_encode_kept_jls(item, &kept_view, &kept_view_w, &kept_view_h);

    /* 9. 编码端闭环: 回放解码端恢复流程生成本图"解码端一致" Y 重建。
     * 参考即本函数用的 base 视图 (调用方已替换为解码端一致像素)。
     * 失败不 fail diff (会丢图): 记错误告警, 该图退化为原图参考
     * (其子代的开环误差至多叠加本图单层量化误差, OOM 级罕见路径)。 */
    item->recon_y = selective_build_recon_y(item, base_item->image, kept_view);
    g_free(kept_view);
    if (!item->recon_y)
        fprintf(stderr, "[diff:adaptive] 解码端一致重建生成失败, 本图退化为原图参考: %s\n",
                item->filepath);

    DPRINTF("[diff:adaptive] SIGNED_QUANT路径 (offset=%d,%d) Y:%zu 色度整分量kept kept:%d\n",
           offset_x_px, offset_y_px, y_size, kept_count);

    return 0;
}

/* ============================================================
 *  signed_quant 内部辅助函数
 * ============================================================ */

static void scan_block_overflow(const int16_t *diff_s16,
                                 int w, int h,
                                 int offset_x, int offset_y,
                                 int base_w, int base_h,
                                 uint8_t *kept_bmp,
                                 int bmp_cols, int bmp_rows)
{
    for (int by = 0; by < bmp_rows; by++) {
        for (int bx = 0; bx < bmp_cols; bx++) {
            int x0 = bx * DCTSIZE;
            int y0 = by * DCTSIZE;
            int x1 = x0 + DCTSIZE; if (x1 > w)  x1 = w;
            int y1 = y0 + DCTSIZE; if (y1 > h) y1 = h;

            int idx = by * bmp_cols + bx;
            int byte_idx = idx / 8;
            int bit_idx  = idx % 8;

            /* block entirely outside overlap → must keep DCT */
            if (x1 + offset_x <= 0 || x0 + offset_x >= base_w ||
                y1 + offset_y <= 0 || y0 + offset_y >= base_h) {
                kept_bmp[byte_idx] |= (uint8_t)(1 << bit_idx);
                continue;
            }

            int overflow = 0;
            for (int y = y0; y < y1 && !overflow; y++) {
                for (int x = x0; x < x1; x++) {
                    int16_t d = diff_s16[y * w + x];
                    if (d > OVERFLOW_THRESHOLD || d < -OVERFLOW_THRESHOLD) {
                        overflow = 1;
                        break;
                    }
                }
            }

            if (overflow)
                kept_bmp[byte_idx] |= (uint8_t)(1 << bit_idx);
            else
                kept_bmp[byte_idx] &= (uint8_t)~(1 << bit_idx);
        }
    }
}

/**
 * convert_non_kept_to_uint8_classify - 量化 + 非零率分类 + kept 清零融合 (仅 Y)
 *
 * 原 convert_non_kept_to_uint8 (量化) 与熵分类 (独立扫描 + Shannon 熵 + OR-merge)
 * + selective_zero_kept_regions (kept 清零) 的融合: 三者处理的块集合完全
 * 一致 (均为非 kept 块), 合并为单遍流式:
 *
 *   - 已 kept 块 (溢出 / 重叠区外) 跳过: 差量恒 0 (入口 memset 保证),
 *     判定对其无意义 (必然保留), OR-merge 语义天然保持
 *   - 量化时顺手统计非零值个数, 块收尾 O(1) 判定:
 *     RLE 压零游程的差量流实际码率 ≈ 非零率 × 8 bit/px (每个非零字节占
 *     1B, 零游程摊薄近零), 非零率 × 8 > 动态阈值 (bpp) → kept。
 *     相比 Shannon 熵 (一阶理想码率代理): 免 256-bin 直方图与 log2, 每块
 *     固定开销 O(1); 且非零率与 RLE+zstd 的真实行为直接对应, 熵只是间接代理
 *   - 判 kept 的块立即清零刚写入的差量 (原 B7 内联)
 *
 * 注: 非零率 × 8 是 RLE 码率的上界估计 (zstd 对集中分布的非零值仍有二次
 * 压缩), 判定方向偏保守 (略多 kept), 只影响码率不影响正确性。
 */
static void convert_non_kept_to_uint8_classify(const int16_t *diff_s16,
                                                uint8_t *diff_u8,
                                                int w, int h,
                                                uint8_t *kept_bmp,
                                                int bmp_cols, int bmp_rows,
                                                double threshold,
                                                int *new_kept_out)
{
    memset(diff_u8, 0, (size_t)w * h);

    int new_kept = 0;

    for (int by = 0; by < bmp_rows; by++) {
        for (int bx = 0; bx < bmp_cols; bx++) {
            int idx = by * bmp_cols + bx;

            /* already marked kept by caller (overflow / outside overlap):
             * 差量恒 0 (入口 memset 保证), 判定无意义 → 跳过
             * (OR-merge 语义: 保留其已有位, 不触碰) */
            if (kept_bmp[idx / 8] & (1 << (idx % 8)))
                continue;

            int x0 = bx * DCTSIZE;
            int y0 = by * DCTSIZE;
            int x1 = x0 + DCTSIZE; if (x1 > w)  x1 = w;
            int y1 = y0 + DCTSIZE; if (y1 > h) y1 = h;

            /* 量化 + 非零计数: 单遍完成, 无直方图 */
            int count = 0, nz = 0;
            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    int16_t d = diff_s16[y * w + x];
                    /* 向零截断: 残差恒与 d 同号。系统性偏置不由编码端修正——
                     * 就近取整实验证实零游程碎化 + 分类雪崩使压缩率大幅
                     * 退化; 偏置由恢复端重心重建修正 (dequantize_diff_signed),
                     * 码流保持比特级不变。 */
                    uint8_t q = (uint8_t)(int8_t)(d / DELTA_QUANT_DIV);
                    diff_u8[y * w + x] = q;
                    if (q != 0) nz++;
                    count++;
                }
            }

            /* 非零率判定: 实际码率 (nz/count × 8 bpp) 超过动态阈值 → kept。
             * 块收尾 O(1), 无 256-bin 扫描与 log2 */
            if ((double)nz * 8.0 > (double)count * threshold) {
                /* kept: 置位 + 立即清零刚写入的差量 (原 B7 内联) */
                kept_bmp[idx / 8] |= (uint8_t)(1 << (idx % 8));
                for (int y = y0; y < y1; y++)
                    memset(diff_u8 + (size_t)y * w + x0, 0, (size_t)(x1 - x0));
                new_kept++;
            }
        }
    }

    *new_kept_out = new_kept;
}

/* ============================================================
 *  diff_adaptive_process - 主入口
 * ============================================================ */

int diff_adaptive_process(pipe_item_t *item)
{
    pipe_item_t *base_item = NULL;

    /* 初始化检查 (复用 selective_init_check, 它同时需要 image) */
    int ret = selective_init_check(item, &base_item);
    if (ret < 0) return -1;
    if (!base_item) return 0;  /* 无匹配图片 */

    /* 确保有 DCT 系数 */
    if (!item->dct) {
        fprintf(stderr, "[diff:adaptive] 当前图片无 DCT 系数: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 也需要确保 base 有 image (signed_quant 路径需要) */
    if (!base_item->image) {
        fprintf(stderr, "[diff:adaptive] base 无像素数据: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 也需要 base DCT (DCT_SUB 路径需要) */
    if (!base_item->dct) {
        fprintf(stderr, "[diff:adaptive] base 无 DCT 数据: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    if (!item->jpeg_head || !base_item->jpeg_head) {
        fprintf(stderr, "[diff:adaptive] 缺少 JPEG 头部: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 检测裁剪偏移 (使用 feature 坐标) */
    int16_t offset_x_px = 0, offset_y_px = 0;
    int offset_votes = detect_crop_offset(item, base_item, &offset_x_px, &offset_y_px);
    if (offset_votes < 2) {
        /* 偏移检测不可靠 (无匹配或仅 1 票), 不做差量压缩, 按 base 保留 */
        diff_skip_as_base(item);
        pipe_search_put_item(base_item);
        return 0;
    }

    /* 路径分派以 search 预判的 item->state 为准 (§7.4):
     * LOSSLESS (恒等 + DCT 对齐 + base 非有损链) → DCT_SUB (字节级无损);
     * LOSSY (非对齐, 或 base 有损 — 宽松链降级) → SIGNED_QUANT */
    DPRINTF("[diff:adaptive] offset=(%d,%d), state=%d\n",
           offset_x_px, offset_y_px, item->state);

    if (item->state == ITEM_LOSSLESS) {
        /* 路径1: 无损链 → DCT_SUB (字节级精确无损) */
        ret = diff_adaptive_dct_sub(item, base_item, offset_x_px, offset_y_px);
    } else {
        /* 路径2: 有损链 → 退化到 DELTA_SIGNED_QUANT */
        ret = diff_adaptive_signed_quant(item, base_item, offset_x_px, offset_y_px);
    }

    pipe_search_put_item(base_item);
    return ret;
}

int diff_adaptive_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: adaptive, 自适应 DCT_SUB/DELTA_SIGNED_QUANT)\n");
    return 0;
}

void diff_adaptive_cleanup(void) {}
