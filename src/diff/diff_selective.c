/**
 * diff_selective.c - 选择性差量共享底层函数库
 *
 * 当前系统中不再有独立的"选择性像素"方法 (METHOD_PIXEL_ENTROPY 等),
 * 本文件的函数作为共享底层, 供 METHOD_COMPASS 的差量路径使用
 * (经 diff_adaptive.c 的 SIGNED_QUANT 路径间接调用):
 *
 *   - selective_init_check               差量初始化检查 / base 获取
 *   - selective_compute_pixel_diff_s16   int16 带符号像素差量计算
 *   - selective_zero_kept_regions        kept 子图区域差量清零
 *   - selective_finalize_output          组装输出 diff 结构与统计
 *   - entropy_scan_plane / entropy_classify   子图熵扫描与分类 (支持 skip_bmp
 *     跳过调用方已提前标记 kept 的子图, 如溢出扫描结果)
 *   - entropy_classify_subgrids_merge    熵分类 OR-merge 变体
 */
#include "diff_common.h"
#include <math.h>

/* ============================================================
 *  熵值判定函数 (ENTROPY)
 * ============================================================ */

/**
 * entropy_scan_plane - 扫描子图, 计算每个子图的256-bin直方图
 *
 * skip_bmp 非空时, 已被调用方提前标记 kept 的子图 (无论因 |diff|>127 溢出、
 * 完全在重叠区外还是其他原因置 1) 直接跳过像素扫描: 这些子图必然保留,
 * 熵值判定对其无意义。
 */
void entropy_scan_plane(const uint8_t *diff, int plane_w, int plane_h,
                                int grid_size,
                                uint32_t (*histograms)[256], int *sg_counts,
                                int *subgrid_cols, int *subgrid_rows,
                                int offset_x, int offset_y,
                                int base_w, int base_h,
                                const uint8_t *skip_bmp)
{
    int sg_cols = (plane_w + grid_size - 1) / grid_size;
    int sg_rows = (plane_h + grid_size - 1) / grid_size;
    *subgrid_cols = sg_cols;
    *subgrid_rows = sg_rows;

    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int x0 = sgx * grid_size;
            int y0 = sgy * grid_size;
            int x1 = x0 + grid_size; if (x1 > plane_w) x1 = plane_w;
            int y1 = y0 + grid_size; if (y1 > plane_h) y1 = plane_h;

            int idx = sgy * sg_cols + sgx;
            memset(histograms[idx], 0, 256 * sizeof(uint32_t));

            /* skip subgrids already marked kept by caller (overflow scan etc.) */
            if (skip_bmp && (skip_bmp[idx / 8] & (1 << (idx % 8)))) {
                sg_counts[idx] = 0;
                continue;
            }

            /* skip subgrids entirely outside the pixel overlap region */
            if (x1 + offset_x <= 0 || x0 + offset_x >= base_w ||
                y1 + offset_y <= 0 || y0 + offset_y >= base_h) {
                sg_counts[idx] = 0;
                continue;
            }

            int count = 0;
            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    histograms[idx][diff[y * plane_w + x]]++;
                    count++;
                }
            }
            sg_counts[idx] = count;
        }
    }
}

/**
 * entropy_classify - 根据子图 Shannon 熵和阈值设置位图
 *
 * 对每个子图从直方图计算 Shannon 熵 H = -Σ p(x)*log2(p(x))
 * 熵值 > threshold → 保留该子图的原始 DCT 块
 *
 * skip_bmp 非空时, 已被调用方提前标记 kept 的子图跳过熵计算
 * (不触碰 kept_bmp 对应位, 由调用方的 OR 合并保留其已有位)。
 */
void entropy_classify(const uint32_t (*histograms)[256], const int *sg_counts,
                              int sg_cols, int sg_rows,
                              double threshold,
                              uint8_t *kept_bmp,
                              int offset_x, int offset_y,
                              int base_w, int base_h,
                              int grid_size,
                              const uint8_t *skip_bmp)
{
    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int idx = sgy * sg_cols + sgx;
            int byte_idx = idx / 8;
            int bit_idx  = idx % 8;

            /* already marked kept by caller → OR-merge keeps the bit */
            if (skip_bmp && (skip_bmp[byte_idx] & (1 << bit_idx)))
                continue;

            /* subgrid entirely outside pixel overlap → must keep original DCT */
            {
                int x0 = sgx * grid_size;
                int y0 = sgy * grid_size;
                int x1 = x0 + grid_size;
                int y1 = y0 + grid_size;
                if (x1 + offset_x <= 0 || x0 + offset_x >= base_w ||
                    y1 + offset_y <= 0 || y0 + offset_y >= base_h) {
                    kept_bmp[byte_idx] |= (uint8_t)(1 << bit_idx);
                    continue;
                }
            }

            double entropy = 0;
            int count = sg_counts[idx];
            if (count > 0) {
                for (int v = 0; v < 256; v++) {
                    uint32_t freq = histograms[idx][v];
                    if (freq > 0) {
                        double p = (double)freq / count;
                        entropy -= p * log2(p);
                    }
                }
            }

            if (entropy > threshold)
                kept_bmp[byte_idx] |= (uint8_t)(1 << bit_idx);
            else
                kept_bmp[byte_idx] &= (uint8_t)~(1 << bit_idx);
        }
    }
}

/**
 * entropy_classify_subgrids_merge - 熵值分类 OR-merge 变体 (仅 Y 平面)
 *
 * 接受已有 bitmap (如 signed_quant 的 overflow scan 结果),
 * 对 Y 平面差量做熵值分类后 OR 合并进去, 不覆盖已有位。
 * 已被提前标记 kept 的子图 (无论因 |diff|>127 溢出、完全在重叠区外还是
 * 其他原因置 1) 跳过直方图扫描与熵计算——它们必然保留, 判定无意义。
 * 色度已废除差量压缩: 调用方需事先将 Cb/Cr 位图段置全 1 (整分量 kept),
 * 本函数不再扫描色度平面。返回 kept_count (含色度全 kept 子图)。
 */
int entropy_classify_subgrids_merge(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
                                     int16_t offset_x_px, int16_t offset_y_px,
                                     const pipe_item_t *base_item,
                                     uint8_t *kept_bmp,
                                     int sg_y_cols, int sg_y_rows,
                                     size_t bmp_y_len, size_t bmp_cb_len, size_t bmp_cr_len)
{
    int grid = SELECTIVE_SUBGRID_SIZE;

    size_t sg_y_count  = (size_t)sg_y_cols * sg_y_rows;

    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    /* overlap offsets */
    const image_t *base_img = base_item->image;
    int y_off_x = (int)offset_x_px;
    int y_off_y = (int)offset_y_px;
    int y_base_w = base_img->width;
    int y_base_h = base_img->height;

    /* 动态阈值 */
    size_t total_pixels = (size_t)w * h + 2 * (size_t)chr_w * chr_h;
    double threshold = (total_pixels > 0)
        ? (double)item->orig_jpg_size * 8.0 / (double)total_pixels * SELECTIVE_THRESHOLD_FACTOR
        : SELECTIVE_ENTROPY_THRESHOLD;

    DPRINTF("[pipe_diff:signed_quant] 动态阈值=%.2f bits/symbol\n", threshold);

#if DEBUG_PRINTF
    /* 提前被标记 kept 的 Y 子图数 (溢出扫描 / 重叠区外等, 在熵判定前统计) */
    int y_pre_kept = 0;
    for (size_t i = 0; i < bmp_y_len; i++)
        y_pre_kept += __builtin_popcount(bmp_y[i]);
#endif

    /* Y plane: 熵分类 + OR-merge (色度平面无差量, 不扫描)
     * bmp_y 即 skip_bmp: 提前被标记 kept 的子图不再进入熵判定 */
    {
        size_t bmp_bytes = (sg_y_count + 7) / 8;
        uint8_t *tmp_bmp = g_malloc0(bmp_bytes);
        uint32_t (*y_hist)[256] = g_malloc(sg_y_count * sizeof(uint32_t[256]));
        int *y_cnts = g_malloc(sg_y_count * sizeof(int));

        entropy_scan_plane(item->diff.y_diff, w, h, grid,
                            y_hist, y_cnts, &sg_y_cols, &sg_y_rows,
                            y_off_x, y_off_y, y_base_w, y_base_h,
                            bmp_y);
        entropy_classify(y_hist, y_cnts, sg_y_cols, sg_y_rows, threshold,
                          tmp_bmp, y_off_x, y_off_y, y_base_w, y_base_h, grid,
                          bmp_y);

        for (size_t i = 0; i < bmp_bytes; i++)
            bmp_y[i] |= tmp_bmp[i];

        g_free(y_hist); g_free(y_cnts); g_free(tmp_bmp);
    }

    /* popcount (色度段为调用方置的全 1, 计入 kept_count) */
    int kept_count = 0;
    for (size_t i = 0; i < bmp_y_len; i++)  kept_count += __builtin_popcount(bmp_y[i]);
    for (size_t i = 0; i < bmp_cb_len; i++) kept_count += __builtin_popcount(bmp_cb[i]);
    for (size_t i = 0; i < bmp_cr_len; i++) kept_count += __builtin_popcount(bmp_cr[i]);

#if DEBUG_PRINTF
    /* 色度段为调用方置的全 1 (整分量 kept), 子图数即位图段位数 */
    size_t sg_cb_count = (size_t)bmp_cb_len * 8;
    size_t sg_cr_count = (size_t)bmp_cr_len * 8;
    int total_sg = (int)(sg_y_count + sg_cb_count + sg_cr_count);
    int y_kept = 0;
    for (size_t i = 0; i < bmp_y_len; i++)
        y_kept += __builtin_popcount(bmp_y[i]);
    DPRINTF("[pipe_diff:signed_quant] 子图统计: 保留 %d/%d (%.1f%%), Y提前kept %d + 熵值新增 %d\n",
           kept_count, total_sg, total_sg > 0 ? 100.0 * kept_count / total_sg : 0,
           y_pre_kept, y_kept - y_pre_kept);
#endif

    return kept_count;
}

/**
 * selective_zero_kept_regions - 将差量图中被保留的子图区域填0
 *
 * 这样差量数据中只剩下非保留区域的有效差量, 便于压缩
 */
void selective_zero_kept_regions(uint8_t *diff, int plane_w, int plane_h,
                                          int grid_size,
                                          const uint8_t *kept_bmp,
                                          int sg_cols, int sg_rows)
{
    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int idx = sgy * sg_cols + sgx;
            int byte_idx = idx / 8;
            int bit_idx  = idx % 8;
            if (!(kept_bmp[byte_idx] & (1 << bit_idx)))
                continue;  /* 非保留区域, 保留差量 */

            /* 保留区域: 差量填0 */
            int x0 = sgx * grid_size;
            int y0 = sgy * grid_size;
            int x1 = x0 + grid_size; if (x1 > plane_w) x1 = plane_w;
            int y1 = y0 + grid_size; if (y1 > plane_h) y1 = plane_h;

            for (int y = y0; y < y1; y++)
                memset(diff + y * plane_w + x0, 0, (size_t)(x1 - x0));
        }
    }
}

/* ============================================================
 *  pipe_diff 辅助函数
 * ============================================================ */

/**
 * selective_init_check - 初始化检查和验证
 * 检查是否有匹配图片，获取 base_item，初始化差量结构
 */
int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item)
{
    if (!item) return -1;

    if (item->match_filepath[0] == '\0') {
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.kept_bitmap = NULL; item->diff.kept_bitmap_len = 0;
        item->diff.kept_jpeg  = NULL;  item->diff.kept_jpeg_len = 0;
        item->diff.y_dct_res  = NULL;  item->diff.y_dct_res_len  = 0;
        item->diff.cb_dct_res = NULL;  item->diff.cb_dct_res_len = 0;
        item->diff.cr_dct_res = NULL;  item->diff.cr_dct_res_len = 0;
        item->diff.offset_x   = 0;
        item->diff.offset_y   = 0;
        item->diff.flags      = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        DPRINTF("[pipe_diff] 无相似图片, 跳过差量计算\n");
        *out_base_item = NULL;
        return 0;
    }

    pipe_item_t *base_item = pipe_search_take_held_base(item);
    if (!base_item || !base_item->image) {
        fprintf(stderr, "[pipe_diff] 无法获取 base 图像: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.kept_bitmap = NULL; item->diff.kept_bitmap_len = 0;
        item->diff.kept_jpeg  = NULL;  item->diff.kept_jpeg_len = 0;
        item->diff.y_dct_res  = NULL;  item->diff.y_dct_res_len  = 0;
        item->diff.cb_dct_res = NULL;  item->diff.cb_dct_res_len = 0;
        item->diff.cr_dct_res = NULL;  item->diff.cr_dct_res_len = 0;
        item->diff.offset_x   = 0;
        item->diff.offset_y   = 0;
        item->diff.flags      = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        *out_base_item = NULL;
        return -1;
    }

    if (!item->dct) {
        fprintf(stderr, "[pipe_diff] 当前图片无 DCT 系数: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        *out_base_item = NULL;
        return -1;
    }

    *out_base_item = base_item;
    return 0;
}

/**
 * selective_compute_pixel_diff_s16 - int16 版本像素域减法差量 (仅 Y 平面)
 *
 * 输出 int16_t* (保留符号), 供 compass 的 SIGNED_QUANT 路径使用。
 * 调用者负责释放返回的 int16_t 缓冲区。
 *
 * 色度策略 (已彻底废除色度差量): 像素差量只处理 Y 平面, 色度不参与
 * 差量压缩, 恢复时整分量从 cur 原生 DCT (kept_jpeg) 原样恢复。
 * 原因: 色度 DCT 码流占原图比例低 (4:2:0 + 粗量化), 而独立编码的
 * 量化抖动 + 块网格错位使色度差量场熵居高不下, 收益/成本比极差。
 */
int selective_compute_pixel_diff_s16(pipe_item_t *item,
                                      const pipe_item_t *base_item,
                                      int16_t offset_x_px, int16_t offset_y_px,
                                      int16_t **out_y_diff, size_t *out_y_size)
{
    const image_t *cur_img  = item->image;
    const image_t *base_img = base_item->image;

    int w      = cur_img->width;
    int h      = cur_img->height;
    int base_w = base_img->width;
    int base_h = base_img->height;

    size_t y_size = (size_t)w * h;

    int16_t *y_s16 = g_malloc_n(y_size, sizeof(int16_t));
    if (!y_s16)
        return -1;

    const uint8_t *p_cur_y  = cur_img->data;   /* y_only 图像: data 即 Y 平面 */
    const uint8_t *p_base_y = base_img->data;

    compute_plane_sub_s16(p_cur_y, w, h, p_base_y, base_w, base_h,
                          offset_x_px, offset_y_px, y_s16);

    *out_y_diff = y_s16;  *out_y_size = y_size;
    return 0;
}

/**
 * selective_finalize_output - 设置输出和统计
 * 设置差量结构体，输出可视化，累积统计信息
 */
void selective_finalize_output(pipe_item_t *item,
                                        uint8_t *kept_bmp, size_t total_bmp_len,
                                        int sg_y_cols, int sg_y_rows,
                                        int sg_cb_cols, int sg_cb_rows,
                                        int sg_cr_cols, int sg_cr_rows,
                                        int grid, int kept_count,
                                        size_t y_size)
{
    /* 设置输出 (色度差量已废除: cb/cr 差量流为空, 位图色度段为全 1) */
    item->diff.y_diff_len  = y_size;
    item->diff.cb_diff     = NULL;
    item->diff.cb_diff_len = 0;
    item->diff.cr_diff     = NULL;
    item->diff.cr_diff_len = 0;
    item->diff.kept_bitmap = kept_bmp;
    item->diff.kept_bitmap_len = total_bmp_len;
    item->diff.kept_jpeg  = NULL;
    item->diff.kept_jpeg_len = 0;
    item->diff.sg_cols[0] = sg_y_cols;  item->diff.sg_rows[0] = sg_y_rows;
    item->diff.sg_cols[1] = sg_cb_cols; item->diff.sg_rows[1] = sg_cb_rows;
    item->diff.sg_cols[2] = sg_cr_cols; item->diff.sg_rows[2] = sg_cr_rows;
    item->diff.grid_size  = grid;
    item->diff.kept_count = kept_count;
    /* DCT 残差已在第4步设置; 若第4步未执行, 确保为 NULL */
    if (!item->diff.y_dct_res) { item->diff.y_dct_res_len = 0; }
    if (!item->diff.cb_dct_res) { item->diff.cb_dct_res_len = 0; }
    if (!item->diff.cr_dct_res) { item->diff.cr_dct_res_len = 0; }
    item->diff.compressed = NULL;
    item->diff.compressed_len = 0;

    /* 累积差量直方图 (仅 Y) - 使用 exp_stats 模块 */
    exp_stats_diff_hist_add(item->diff.y_diff, y_size);
    g_exp_stats.diff_file_count++;

    DPRINTF("[pipe_diff] 选择性像素域差量计算完成 (match=%s, Y:%zu, 色度整分量 kept, kept_count:%d)\n",
           item->match_filepath, y_size, kept_count);
}
