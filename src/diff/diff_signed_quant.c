/**
 * diff_signed_quant.c - 带符号的有损量化像素差量 (DELTA_SIGNED_QUANT)
 *
 * 与 diff_quant.c 的区别:
 *   - 使用 int16 保存初步差量, 保留负数值的符号信息
 *   - 扫描子图: |diff| > 127 的子图保留 DCT (int8 无法表示)
 *   - 剩余子图差量均在 [-127, 127], 自然适合 int8 存储
 *   - 按 int8 类型量化差量后, 用熵值判定进一步筛选
 *   - 恢复时: 差量按 int8 解释, 恢复 signed 减法
 *
 * 优势: 单字节即可保留差量符号, 避免负数精度损失
 *
 * 共享函数 (diff_selective.c / diff_entropy.c):
 *   - selective_init_check
 *   - selective_compute_pixel_diff_s16 (int16 版差量计算)
 *   - selective_zero_kept_regions
 *   - entropy_classify_subgrids_merge (OR-merge 熵分类)
 *   - selective_finalize_output
 *   - detect_crop_offset (diff_common.c)
 */
#include "diff_common.h"
#include <stdint.h>

extern int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item);
extern void selective_zero_kept_regions(uint8_t *diff, int plane_w, int plane_h,
                                         int grid_size,
                                         const uint8_t *kept_bmp,
                                         int sg_cols, int sg_rows);
extern void selective_finalize_output(pipe_item_t *item,
                                       uint8_t *kept_bmp, size_t total_bmp_len,
                                       int sg_y_cols, int sg_y_rows,
                                       int sg_cb_cols, int sg_cb_rows,
                                       int sg_cr_cols, int sg_cr_rows,
                                       int grid, int kept_count,
                                       size_t y_size, size_t cb_size);

/* ============================================================
 *  signed_quant 特有函数
 * ============================================================ */

/**
 * scan_subgrid_overflow - 扫描 int16 差量, 标记包含 |diff| > 127 的子图
 *
 * 遍历所有子图, 检查是否有像素差量的绝对值 > 127。
 * 这些子图无法用 int8 存储, 标记为 KEPT (后面用 DCT 恢复)。
 */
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

/**
 * convert_non_kept_to_uint8 - 量化并转换非保留子图 int16→uint8
 *
 * 量化: d /= DELTA_QUANT_DIV (有符号除法向零舍入)
 * 转为 int8: (int8_t) 截断, 保留符号
 * 存储为 uint8: 低位不变 (恢复时 (int8_t) 解释)
 * 保留子图区域填 0 (后续用 DCT 恢复)。
 */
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
 *  diff_signed_quant_process - 主入口
 * ============================================================ */

int diff_signed_quant_process(pipe_item_t *item)
{
    pipe_item_t *base_item = NULL;

    int ret = selective_init_check(item, &base_item);
    if (ret < 0) return -1;
    if (!base_item) return 0;

    int w     = item->image->width;
    int h     = item->image->height;
    int chr_w = item->image->chroma_width;
    int chr_h = item->image->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)chr_w * chr_h;

    int16_t offset_x_px = 0, offset_y_px = 0;
    int offset_votes = detect_crop_offset(item, base_item, &offset_x_px, &offset_y_px);
    if (offset_votes < 2) {
        diff_skip_as_base(item);
        pipe_search_put_item(base_item);
        return 0;
    }
    item->diff.offset_x = offset_x_px;
    item->diff.offset_y = offset_y_px;
    item->diff.flags = 0;

    /* 1. 计算 int16 像素差量 (共享函数) */
    int need_layout_opt = 0;
    int16_t *y_s16 = NULL, *cb_s16 = NULL, *cr_s16 = NULL;
    size_t y_s16_size, cb_s16_size, cr_s16_size;

    ret = selective_compute_pixel_diff_s16(item, base_item,
                                            offset_x_px, offset_y_px,
                                            &need_layout_opt,
                                            &y_s16, &y_s16_size,
                                            &cb_s16, &cb_s16_size,
                                            &cr_s16, &cr_s16_size);
    if (ret < 0) { pipe_search_put_item(base_item); return -1; }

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
        pipe_search_put_item(base_item);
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

    /* 4. signed_quant 特有: 扫描溢出子图 (|diff| > 127 → kept) */
    scan_subgrid_overflow(y_s16, w, h, grid,
                          y_off_x, y_off_y, y_base_w, y_base_h,
                          bmp_y, sg_y_cols, sg_y_rows);
    scan_subgrid_overflow(cb_s16, chr_w, chr_h, grid,
                          c_off_x, c_off_y, c_base_w, c_base_h,
                          bmp_cb, sg_cb_cols, sg_cb_rows);
    scan_subgrid_overflow(cr_s16, chr_w, chr_h, grid,
                          c_off_x, c_off_y, c_base_w, c_base_h,
                          bmp_cr, sg_cr_cols, sg_cr_rows);

    /* 5. 分配 uint8 差量缓冲区 + 转换非 overflow 子图 */
    item->diff.y_diff  = g_malloc0(y_size);
    item->diff.cb_diff = g_malloc0(cb_size);
    item->diff.cr_diff = g_malloc0(cb_size);
    if (!item->diff.y_diff || !item->diff.cb_diff || !item->diff.cr_diff) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        g_free(y_s16); g_free(cb_s16); g_free(cr_s16);
        g_free(kept_bmp);
        pipe_search_put_item(base_item);
        return -1;
    }

    convert_non_kept_to_uint8(y_s16, item->diff.y_diff, w, h, grid,
                               bmp_y, sg_y_cols, sg_y_rows);
    convert_non_kept_to_uint8(cb_s16, item->diff.cb_diff, chr_w, chr_h, grid,
                               bmp_cb, sg_cb_cols, sg_cb_rows);
    convert_non_kept_to_uint8(cr_s16, item->diff.cr_diff, chr_w, chr_h, grid,
                               bmp_cr, sg_cr_cols, sg_cr_rows);

    g_free(y_s16); g_free(cb_s16); g_free(cr_s16);

    /* 6. 熵值分类 OR-merge (共享函数: 自动算阈值、扫描、分类、OR合并、popcount) */
    int kept_count = entropy_classify_subgrids_merge(item, w, h, chr_w, chr_h,
                                                      need_layout_opt,
                                                      offset_x_px, offset_y_px,
                                                      base_item,
                                                      kept_bmp,
                                                      sg_y_cols, sg_y_rows,
                                                      sg_cb_cols, sg_cb_rows,
                                                      sg_cr_cols, sg_cr_rows,
                                                      bmp_y_len, bmp_cb_len, bmp_cr_len);

    /* 7. 清零 kept 子图区域 (共享函数) */
    selective_zero_kept_regions(item->diff.y_diff, w, h, grid,
                                bmp_y, sg_y_cols, sg_y_rows);
    selective_zero_kept_regions(item->diff.cb_diff, chr_w, chr_h, grid,
                                bmp_cb, sg_cb_cols, sg_cb_rows);
    selective_zero_kept_regions(item->diff.cr_diff, chr_w, chr_h, grid,
                                bmp_cr, sg_cr_cols, sg_cr_rows);

    /* 8. 最终输出 (共享函数) */
    selective_finalize_output(item, kept_bmp, total_bmp_len,
                               sg_y_cols, sg_y_rows,
                               sg_cb_cols, sg_cb_rows,
                               sg_cr_cols, sg_cr_rows,
                               grid, kept_count,
                               y_size, cb_size);

    pipe_search_put_item(base_item);
    return 0;
}

int diff_signed_quant_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: 带符号量化差量-熵值判定, grid=%d)\n",
           SELECTIVE_SUBGRID_SIZE);
    return 0;
}
void diff_signed_quant_cleanup(void) {}
