/**
 * diff_adaptive.c - 自适应差量计算 (METHOD_ADAPTIVE)
 *
 * 根据 cur 与 base 的 DCT 块对齐情况, 自动选择最优差量方法:
 *
 *   1. DCT 块对齐 (offset_x % 8 == 0 && offset_y % 8 == 0):
 *      使用改进版 DCT_SUB: 按 feature 坐标对齐, 重叠区域 requant 后算差量,
 *      非重叠区域保留 cur 原始 DCT, 拼成完整 DCT 图。
 *      优势: 字节级精确无损压缩和恢复。
 *
 *   2. DCT 块不对齐:
 *      退化到 DELTA_SIGNED_QUANT: 像素域带符号有损量化差量。
 *
 * 通过 diff.flags 的 CMP_FLAG_ADAPTIVE_DCT_SUB 位区分两种路径。
 */
#include "diff_common.h"
#include "common/image_utils.h"
#include <stdint.h>

/* DCT_SUB 差量系数的最大安全绝对值。
 * libjpeg 熵编码限制 (jchuff.c): AC 系数 nbits>10 (|v|>=1024), DC 差值 nbits>11
 * (|v|>=2048) 会触发 JERR_BAD_DCT_COEF。此处取 1023 为统一安全上限:
 *   - AC: 差量 |v|<=1023 保证不触发
 *   - DC: 差量 |v|<=1023 时相邻块 DC 差值至多 ~2046, 仍在安全边界内
 * 差量超过此限值的块改存原始 cur 系数, 恢复时不与 base 相加。 */
#define DCT_SUB_COEF_LIMIT  1023

/* 复用 signed_quant 的共享函数 */
extern int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item);
extern int selective_compute_pixel_diff_s16(pipe_item_t *item,
    const pipe_item_t *base_item,
    int16_t offset_x_px, int16_t offset_y_px,
    int *out_need_layout_opt,
    int16_t **out_y_diff, size_t *out_y_size,
    int16_t **out_cb_diff, size_t *out_cb_size,
    int16_t **out_cr_diff, size_t *out_cr_size);
extern void selective_zero_kept_regions(uint8_t *diff, int plane_w, int plane_h,
    int grid_size, const uint8_t *kept_bmp, int sg_cols, int sg_rows);
extern void selective_finalize_output(pipe_item_t *item,
    uint8_t *kept_bmp, size_t total_bmp_len,
    int sg_y_cols, int sg_y_rows,
    int sg_cb_cols, int sg_cb_rows,
    int sg_cr_cols, int sg_cr_rows,
    int grid, int kept_count,
    size_t y_size, size_t cb_size);
extern int entropy_classify_subgrids_merge(pipe_item_t *item, int w, int h,
    int chr_w, int chr_h, int need_layout_opt,
    int16_t offset_x_px, int16_t offset_y_px,
    const pipe_item_t *base_item,
    uint8_t *kept_bmp,
    int sg_y_cols, int sg_y_rows,
    int sg_cb_cols, int sg_cb_rows,
    int sg_cr_cols, int sg_cr_rows,
    size_t bmp_y_len, size_t bmp_cb_len, size_t bmp_cr_len);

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

                /* 用 cur_Q 重新量化 (四舍五入) */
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

    /* 提取 cur 和 base 各分量的量化表 */
    uint16_t cur_Q[3][64], base_Q[3][64];
    for (int c = 0; c < 3; c++) {
        if (jpeg_get_component_quant_table(item->jpeg_head, item->jpeg_head_len,
                                            c, cur_Q[c]) != 0) {
            fprintf(stderr, "[diff:adaptive] 提取 cur 量化表失败 (comp=%d)\n", c);
            return -1;
        }
        if (jpeg_get_component_quant_table(base_item->jpeg_head,
                                            base_item->jpeg_head_len,
                                            c, base_Q[c]) != 0) {
            fprintf(stderr, "[diff:adaptive] 提取 base 量化表失败 (comp=%d)\n", c);
            return -1;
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
    item->diff.cb_diff = g_malloc(cb_bytes);
    item->diff.cr_diff = g_malloc(cr_bytes);
    if (!item->diff.y_diff || !item->diff.cb_diff || !item->diff.cr_diff) {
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
static void scan_subgrid_overflow(const int16_t *diff_s16,
                                   int w, int h, int grid,
                                   int offset_x, int offset_y,
                                   int base_w, int base_h,
                                   uint8_t *kept_bmp,
                                   int sg_cols, int sg_rows);

static void convert_non_kept_to_uint8(const int16_t *diff_s16,
                                       uint8_t *diff_u8,
                                       int w, int h, int grid,
                                       const uint8_t *kept_bmp,
                                       int sg_cols, int sg_rows);

int diff_adaptive_signed_quant(pipe_item_t *item, pipe_item_t *base_item,
                               int16_t offset_x_px, int16_t offset_y_px)
{
    int w     = item->image->width;
    int h     = item->image->height;
    int chr_w = item->image->chroma_width;
    int chr_h = item->image->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)chr_w * chr_h;

    item->diff.offset_x = offset_x_px;
    item->diff.offset_y = offset_y_px;
    item->diff.flags = 0;  /* CMP_FLAG_ADAPTIVE_DCT_SUB 未设置, 表示 SIGNED_QUANT 路径 */

    /* 1. 计算 int16 像素差量 (共享函数) */
    int need_layout_opt = 0;
    int16_t *y_s16 = NULL, *cb_s16 = NULL, *cr_s16 = NULL;
    size_t y_s16_size, cb_s16_size, cr_s16_size;

    int ret = selective_compute_pixel_diff_s16(item, base_item,
                                                offset_x_px, offset_y_px,
                                                &need_layout_opt,
                                                &y_s16, &y_s16_size,
                                                &cb_s16, &cb_s16_size,
                                                &cr_s16, &cr_s16_size);
    if (ret < 0) return -1;

    /* 2. 构建子图网格 + 分配 kept_bitmap */
    int grid = SELECTIVE_SUBGRID_SIZE;
    int sg_y_cols  = (w + grid - 1) / grid;
    int sg_y_rows  = (h + grid - 1) / grid;
    int sg_cb_cols = (chr_w + grid - 1) / grid;
    int sg_cb_rows = (chr_h + grid - 1) / grid;
    int sg_cr_cols = sg_cb_cols;
    int sg_cr_rows = sg_cb_rows;

    size_t sg_y_count  = (size_t)sg_y_cols * sg_y_rows;
    size_t sg_cb_count = (size_t)sg_cb_cols * sg_cb_rows;

    size_t bmp_y_len  = (sg_y_count + 7) / 8;
    size_t bmp_cb_len = (sg_cb_count + 7) / 8;
    size_t bmp_cr_len = (sg_cb_count + 7) / 8;
    size_t total_bmp_len = bmp_y_len + bmp_cb_len + bmp_cr_len;

    uint8_t *kept_bmp = g_malloc0(total_bmp_len);
    if (!kept_bmp) {
        g_free(y_s16); g_free(cb_s16); g_free(cr_s16);
        return -1;
    }

    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    /* 3. 确定 overlap 偏移参数 */
    const image_t *base_img = base_item->image;
    int y_off_x, y_off_y, y_base_w, y_base_h;
    int c_off_x, c_off_y, c_base_w, c_base_h;

    if (need_layout_opt) {
        y_off_x = 0; y_off_y = 0;
        y_base_w = w; y_base_h = h;
        c_off_x = 0; c_off_y = 0;
        c_base_w = chr_w; c_base_h = chr_h;
    } else {
        y_off_x = (int)offset_x_px;
        y_off_y = (int)offset_y_px;
        y_base_w = base_img->width;
        y_base_h = base_img->height;
        c_off_x = (w > 0) ? (int)offset_x_px * chr_w / w : 0;
        c_off_y = (h > 0) ? (int)offset_y_px * chr_h / h : 0;
        c_base_w = base_img->chroma_width;
        c_base_h = base_img->chroma_height;
    }

    /* 4. 扫描溢出子图 (|diff| > 127 → kept) */
    scan_subgrid_overflow(y_s16, w, h, grid,
                          y_off_x, y_off_y, y_base_w, y_base_h,
                          bmp_y, sg_y_cols, sg_y_rows);
    scan_subgrid_overflow(cb_s16, chr_w, chr_h, grid,
                          c_off_x, c_off_y, c_base_w, c_base_h,
                          bmp_cb, sg_cb_cols, sg_cb_rows);
    scan_subgrid_overflow(cr_s16, chr_w, chr_h, grid,
                          c_off_x, c_off_y, c_base_w, c_base_h,
                          bmp_cr, sg_cr_cols, sg_cr_rows);

    /* 5. 分配 uint8 差量缓冲区 + 转换非 overflow 子图 （在此量化） */
    item->diff.y_diff  = g_malloc0(y_size);
    item->diff.cb_diff = g_malloc0(cb_size);
    item->diff.cr_diff = g_malloc0(cb_size);
    if (!item->diff.y_diff || !item->diff.cb_diff || !item->diff.cr_diff) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        g_free(y_s16); g_free(cb_s16); g_free(cr_s16);
        g_free(kept_bmp);
        return -1;
    }

    convert_non_kept_to_uint8(y_s16, item->diff.y_diff, w, h, grid,
                               bmp_y, sg_y_cols, sg_y_rows);
    convert_non_kept_to_uint8(cb_s16, item->diff.cb_diff, chr_w, chr_h, grid,
                               bmp_cb, sg_cb_cols, sg_cb_rows);
    convert_non_kept_to_uint8(cr_s16, item->diff.cr_diff, chr_w, chr_h, grid,
                               bmp_cr, sg_cr_cols, sg_cr_rows);

    g_free(y_s16); g_free(cb_s16); g_free(cr_s16);

    /* 6. 熵值分类 OR-merge */
    int kept_count = entropy_classify_subgrids_merge(item, w, h, chr_w, chr_h,
                                                      need_layout_opt,
                                                      offset_x_px, offset_y_px,
                                                      base_item,
                                                      kept_bmp,
                                                      sg_y_cols, sg_y_rows,
                                                      sg_cb_cols, sg_cb_rows,
                                                      sg_cr_cols, sg_cr_rows,
                                                      bmp_y_len, bmp_cb_len, bmp_cr_len);

    /* 7. 清零 kept 子图区域 */
    selective_zero_kept_regions(item->diff.y_diff, w, h, grid,
                                bmp_y, sg_y_cols, sg_y_rows);
    selective_zero_kept_regions(item->diff.cb_diff, chr_w, chr_h, grid,
                                bmp_cb, sg_cb_cols, sg_cb_rows);
    selective_zero_kept_regions(item->diff.cr_diff, chr_w, chr_h, grid,
                                bmp_cr, sg_cr_cols, sg_cr_rows);

    /* 8. 最终输出 */
    selective_finalize_output(item, kept_bmp, total_bmp_len,
                               sg_y_cols, sg_y_rows,
                               sg_cb_cols, sg_cb_rows,
                               sg_cr_cols, sg_cr_rows,
                               grid, kept_count,
                               y_size, cb_size);

    DPRINTF("[diff:adaptive] SIGNED_QUANT路径 (offset=%d,%d) Y:%zu Cb:%zu Cr:%zu kept:%d\n",
           offset_x_px, offset_y_px, y_size, cb_size, cb_size, kept_count);

    return 0;
}

/* ============================================================
 *  signed_quant 内部辅助函数 (从 diff_signed_quant.c 复制)
 * ============================================================ */

static void scan_subgrid_overflow(const int16_t *diff_s16,
                                   int w, int h, int grid,
                                   int offset_x, int offset_y,
                                   int base_w, int base_h,
                                   uint8_t *kept_bmp,
                                   int sg_cols, int sg_rows)
{
    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int x0 = sgx * grid;
            int y0 = sgy * grid;
            int x1 = x0 + grid; if (x1 > w)  x1 = w;
            int y1 = y0 + grid; if (y1 > h) y1 = h;

            int idx = sgy * sg_cols + sgx;
            int byte_idx = idx / 8;
            int bit_idx  = idx % 8;

            /* subgrid entirely outside overlap → must keep DCT */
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

static void convert_non_kept_to_uint8(const int16_t *diff_s16,
                                       uint8_t *diff_u8,
                                       int w, int h, int grid,
                                       const uint8_t *kept_bmp,
                                       int sg_cols, int sg_rows)
{
    memset(diff_u8, 0, (size_t)w * h);

    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int idx = sgy * sg_cols + sgx;
            if (kept_bmp[idx / 8] & (1 << (idx % 8)))
                continue;

            int x0 = sgx * grid;
            int y0 = sgy * grid;
            int x1 = x0 + grid; if (x1 > w)  x1 = w;
            int y1 = y0 + grid; if (y1 > h) y1 = h;

            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    int16_t d = diff_s16[y * w + x];
                    diff_u8[y * w + x] = (uint8_t)(int8_t)(d / DELTA_QUANT_DIV);
                }
            }
        }
    }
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

    /* 判断 DCT 块是否对齐 */
    int dct_aligned = (offset_x_px % 8 == 0) && (offset_y_px % 8 == 0);

    DPRINTF("[diff:adaptive] offset=(%d,%d), DCT块%s对齐\n",
           offset_x_px, offset_y_px, dct_aligned ? "" : "不");

    if (dct_aligned) {
        /* 路径1: DCT 块对齐 → 使用 DCT_SUB (字节级精确无损) */
        ret = diff_adaptive_dct_sub(item, base_item, offset_x_px, offset_y_px);
    } else {
        /* 路径2: DCT 块不对齐 → 退化到 DELTA_SIGNED_QUANT */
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
