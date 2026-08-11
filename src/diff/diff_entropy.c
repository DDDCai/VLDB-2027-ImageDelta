/**
 * diff_entropy.c - 选择性像素域差量 (熵值判定)
 *
 * 与 diff_selective.c 共享辅助函数 (selective_init_check, selective_compute_pixel_diff,
 * selective_zero_kept_regions, selective_compute_dct_residual, selective_finalize_output),
 * 但使用熵值分类替代均值分类。
 */
#include "diff_common.h"

/* 声明在 diff_selective.c 中定义的共享函数 */
extern int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item);
extern int selective_compute_pixel_diff(pipe_item_t *item,
                                          const pipe_item_t *base_item,
                                          int16_t offset_x_px, int16_t offset_y_px,
                                          int *out_need_layout_opt);
extern void selective_zero_kept_regions(uint8_t *diff, int plane_w, int plane_h,
                                          int grid_size,
                                          const uint8_t *kept_bmp,
                                          int sg_cols, int sg_rows);
extern void selective_compute_dct_residual(pipe_item_t *item,
                                            const uint8_t *p_cur_y, const uint8_t *p_cur_cb, const uint8_t *p_cur_cr,
                                            int w, int h, int chr_w, int chr_h,
                                            const uint8_t *bmp_y, const uint8_t *bmp_cb, const uint8_t *bmp_cr,
                                            int sg_y_cols, int sg_y_rows,
                                            int sg_cb_cols, int sg_cb_rows,
                                            int sg_cr_cols, int sg_cr_rows,
                                            int grid);
extern void selective_finalize_output(pipe_item_t *item,
                                        uint8_t *kept_bmp, size_t total_bmp_len,
                                        int sg_y_cols, int sg_y_rows,
                                        int sg_cb_cols, int sg_cb_rows,
                                        int sg_cr_cols, int sg_cr_rows,
                                        int grid, int kept_count,
                                        size_t y_size, size_t cb_size);

/**
 * entropy_classify_subgrids - 使用熵值判定哪些子图需要保留
 *
 * @need_layout_opt: 是否使用了像素布局优化 (offset已归零，所有子图都在重叠区)
 * @offset_x_px, offset_y_px: cur 与 base 的像素偏移
 * @base_item: base 图像 (用于获取 base 尺寸)
 */
int entropy_classify_subgrids(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
                                       int need_layout_opt,
                                       int16_t offset_x_px, int16_t offset_y_px,
                                       const pipe_item_t *base_item,
                                       uint8_t **out_kept_bmp, int *out_sg_y_cols, int *out_sg_y_rows,
                                       int *out_sg_cb_cols, int *out_sg_cb_rows,
                                       int *out_sg_cr_cols, int *out_sg_cr_rows,
                                       size_t *out_bmp_y_len, size_t *out_bmp_cb_len, size_t *out_bmp_cr_len,
                                       int *out_kept_count)
{
    int grid = SELECTIVE_SUBGRID_SIZE;
    int sg_y_cols, sg_y_rows;
    int sg_cb_cols, sg_cb_rows;
    int sg_cr_cols, sg_cr_rows;

    size_t sg_y_count  = (size_t)((w + grid - 1) / grid) * ((h + grid - 1) / grid);
    size_t sg_cb_count = (size_t)((chr_w + grid - 1) / grid) * ((chr_h + grid - 1) / grid);
    size_t sg_cr_count = sg_cb_count;

    size_t bmp_y_len  = (sg_y_count + 7) / 8;
    size_t bmp_cb_len = (sg_cb_count + 7) / 8;
    size_t bmp_cr_len = (sg_cr_count + 7) / 8;
    size_t total_bmp_len = bmp_y_len + bmp_cb_len + bmp_cr_len;

    uint8_t *kept_bmp = g_malloc0(total_bmp_len);
    if (!kept_bmp) return -1;

    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    /* per-plane overlap offsets */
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

    /* 熵值判定 */
    size_t total_pixels = (size_t)w * h + 2 * (size_t)chr_w * chr_h;
    double threshold = (total_pixels > 0)
        ? (double)item->orig_jpg_size * 8.0 / (double)total_pixels * SELECTIVE_THRESHOLD_FACTOR
        : SELECTIVE_ENTROPY_THRESHOLD;

    uint32_t (*y_hist)[256] = g_malloc(sg_y_count  * sizeof(uint32_t[256]));
    int    *y_cnts  = g_malloc(sg_y_count  * sizeof(int));
    entropy_scan_plane(item->diff.y_diff, w, h, grid,
                        y_hist, y_cnts, &sg_y_cols, &sg_y_rows,
                        y_off_x, y_off_y, y_base_w, y_base_h);

    uint32_t (*cb_hist)[256] = g_malloc(sg_cb_count * sizeof(uint32_t[256]));
    int    *cb_cnts = g_malloc(sg_cb_count * sizeof(int));
    entropy_scan_plane(item->diff.cb_diff, chr_w, chr_h, grid,
                        cb_hist, cb_cnts, &sg_cb_cols, &sg_cb_rows,
                        c_off_x, c_off_y, c_base_w, c_base_h);

    uint32_t (*cr_hist)[256] = g_malloc(sg_cr_count * sizeof(uint32_t[256]));
    int    *cr_cnts = g_malloc(sg_cr_count * sizeof(int));
    entropy_scan_plane(item->diff.cr_diff, chr_w, chr_h, grid,
                        cr_hist, cr_cnts, &sg_cr_cols, &sg_cr_rows,
                        c_off_x, c_off_y, c_base_w, c_base_h);

    DPRINTF("[pipe_diff:entropy] 动态阈值=%.2f bits/symbol (jpg=%zu bytes, pixels=%zu)\n",
           threshold, item->orig_jpg_size, total_pixels);

    entropy_classify(y_hist, y_cnts, sg_y_cols, sg_y_rows, threshold, bmp_y,
                     y_off_x, y_off_y, y_base_w, y_base_h, grid);
    entropy_classify(cb_hist, cb_cnts, sg_cb_cols, sg_cb_rows, threshold*(-1), bmp_cb,
                     c_off_x, c_off_y, c_base_w, c_base_h, grid);
    entropy_classify(cr_hist, cr_cnts, sg_cr_cols, sg_cr_rows, threshold*(-1), bmp_cr,
                     c_off_x, c_off_y, c_base_w, c_base_h, grid);

    g_free(y_hist);  g_free(y_cnts);
    g_free(cb_hist); g_free(cb_cnts);
    g_free(cr_hist); g_free(cr_cnts);

    int kept_count = 0, total_sg = 0;
    for (size_t i = 0; i < bmp_y_len; i++)  kept_count += __builtin_popcount(bmp_y[i]);
    for (size_t i = 0; i < bmp_cb_len; i++) kept_count += __builtin_popcount(bmp_cb[i]);
    for (size_t i = 0; i < bmp_cr_len; i++) kept_count += __builtin_popcount(bmp_cr[i]);
    total_sg = (int)(sg_y_count + sg_cb_count + sg_cr_count);

    DPRINTF("[pipe_diff:entropy] 子图统计: Y %dx%d, Cb %dx%d, Cr %dx%d, 保留 %d/%d (%.1f%%)\n",
           sg_y_cols, sg_y_rows, sg_cb_cols, sg_cb_rows, sg_cr_cols, sg_cr_rows,
           kept_count, total_sg, total_sg > 0 ? 100.0 * kept_count / total_sg : 0);

    *out_kept_bmp = kept_bmp;
    *out_sg_y_cols = sg_y_cols; *out_sg_y_rows = sg_y_rows;
    *out_sg_cb_cols = sg_cb_cols; *out_sg_cb_rows = sg_cb_rows;
    *out_sg_cr_cols = sg_cr_cols; *out_sg_cr_rows = sg_cr_rows;
    *out_bmp_y_len = bmp_y_len; *out_bmp_cb_len = bmp_cb_len; *out_bmp_cr_len = bmp_cr_len;
    *out_kept_count = kept_count;

    return 0;
}

/**
 * entropy_classify_subgrids_merge - 熵值分类 OR-merge 变体
 *
 * 与 entropy_classify_subgrids 类似, 但接受已有 bitmap (如 signed_quant 的
 * overflow scan 结果), 对 item->diff 进行熵值分类后 OR 合并进去,
 * 不覆盖已有位。返回 kept_count。
 */
int entropy_classify_subgrids_merge(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
                                     int need_layout_opt,
                                     int16_t offset_x_px, int16_t offset_y_px,
                                     const pipe_item_t *base_item,
                                     uint8_t *kept_bmp,
                                     int sg_y_cols, int sg_y_rows,
                                     int sg_cb_cols, int sg_cb_rows,
                                     int sg_cr_cols, int sg_cr_rows,
                                     size_t bmp_y_len, size_t bmp_cb_len, size_t bmp_cr_len)
{
    int grid = SELECTIVE_SUBGRID_SIZE;

    size_t sg_y_count  = (size_t)sg_y_cols * sg_y_rows;
    size_t sg_cb_count = (size_t)sg_cb_cols * sg_cb_rows;
    size_t sg_cr_count = (size_t)sg_cr_cols * sg_cr_rows;

    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    /* overlap offsets */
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

    /* 动态阈值 */
    size_t total_pixels = (size_t)w * h + 2 * (size_t)chr_w * chr_h;
    double threshold = (total_pixels > 0)
        ? (double)item->orig_jpg_size * 8.0 / (double)total_pixels * SELECTIVE_THRESHOLD_FACTOR
        : SELECTIVE_ENTROPY_THRESHOLD;

    DPRINTF("[pipe_diff:signed_quant] 动态阈值=%.2f bits/symbol\n", threshold);

    /* 对每个平面: 分配临时 bmp, 做熵分类, OR-merge */
    /* Y plane */
    {
        size_t bmp_bytes = (sg_y_count + 7) / 8;
        uint8_t *tmp_bmp = g_malloc0(bmp_bytes);
        uint32_t (*y_hist)[256] = g_malloc(sg_y_count * sizeof(uint32_t[256]));
        int *y_cnts = g_malloc(sg_y_count * sizeof(int));

        entropy_scan_plane(item->diff.y_diff, w, h, grid,
                            y_hist, y_cnts, &sg_y_cols, &sg_y_rows,
                            y_off_x, y_off_y, y_base_w, y_base_h);
        entropy_classify(y_hist, y_cnts, sg_y_cols, sg_y_rows, threshold,
                          tmp_bmp, y_off_x, y_off_y, y_base_w, y_base_h, grid);

        for (size_t i = 0; i < bmp_bytes; i++)
            bmp_y[i] |= tmp_bmp[i];

        g_free(y_hist); g_free(y_cnts); g_free(tmp_bmp);
    }

    /* Cb plane */
    {
        size_t bmp_bytes = (sg_cb_count + 7) / 8;
        uint8_t *tmp_bmp = g_malloc0(bmp_bytes);
        uint32_t (*cb_hist)[256] = g_malloc(sg_cb_count * sizeof(uint32_t[256]));
        int *cb_cnts = g_malloc(sg_cb_count * sizeof(int));

        entropy_scan_plane(item->diff.cb_diff, chr_w, chr_h, grid,
                            cb_hist, cb_cnts, &sg_cb_cols, &sg_cb_rows,
                            c_off_x, c_off_y, c_base_w, c_base_h);
        entropy_classify(cb_hist, cb_cnts, sg_cb_cols, sg_cb_rows, threshold * (-1),
                          tmp_bmp, c_off_x, c_off_y, c_base_w, c_base_h, grid);

        for (size_t i = 0; i < bmp_bytes; i++)
            bmp_cb[i] |= tmp_bmp[i];

        g_free(cb_hist); g_free(cb_cnts); g_free(tmp_bmp);
    }

    /* Cr plane */
    {
        size_t bmp_bytes = (sg_cr_count + 7) / 8;
        uint8_t *tmp_bmp = g_malloc0(bmp_bytes);
        uint32_t (*cr_hist)[256] = g_malloc(sg_cr_count * sizeof(uint32_t[256]));
        int *cr_cnts = g_malloc(sg_cr_count * sizeof(int));

        entropy_scan_plane(item->diff.cr_diff, chr_w, chr_h, grid,
                            cr_hist, cr_cnts, &sg_cr_cols, &sg_cr_rows,
                            c_off_x, c_off_y, c_base_w, c_base_h);
        entropy_classify(cr_hist, cr_cnts, sg_cr_cols, sg_cr_rows, threshold * (-1),
                          tmp_bmp, c_off_x, c_off_y, c_base_w, c_base_h, grid);

        for (size_t i = 0; i < bmp_bytes; i++)
            bmp_cr[i] |= tmp_bmp[i];

        g_free(cr_hist); g_free(cr_cnts); g_free(tmp_bmp);
    }

    /* popcount */
    int kept_count = 0;
    for (size_t i = 0; i < bmp_y_len; i++)  kept_count += __builtin_popcount(bmp_y[i]);
    for (size_t i = 0; i < bmp_cb_len; i++) kept_count += __builtin_popcount(bmp_cb[i]);
    for (size_t i = 0; i < bmp_cr_len; i++) kept_count += __builtin_popcount(bmp_cr[i]);

    int total_sg = (int)(sg_y_count + sg_cb_count + sg_cr_count);
    DPRINTF("[pipe_diff:signed_quant] 子图统计: 保留 %d/%d (%.1f%%)\n",
           kept_count, total_sg, total_sg > 0 ? 100.0 * kept_count / total_sg : 0);

    return kept_count;
}

/**
 * diff_entropy_process - 熵值判定的选择性像素域差量
 */
int diff_entropy_process(pipe_item_t *item)
{
    pipe_item_t *base_item = NULL;

    int ret = selective_init_check(item, &base_item);
    if (ret < 0) return -1;
    if (!base_item) return 0;

    const image_t *cur_img  = item->image;

    int w     = cur_img->width;
    int h     = cur_img->height;
    int chr_w = cur_img->chroma_width;
    int chr_h = cur_img->chroma_height;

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

    int need_layout_opt = 0;
    ret = selective_compute_pixel_diff(item, base_item, offset_x_px, offset_y_px, &need_layout_opt);
    if (ret < 0) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 熵值分类 */
    uint8_t *kept_bmp = NULL;
    int sg_y_cols, sg_y_rows;
    int sg_cb_cols, sg_cb_rows;
    int sg_cr_cols, sg_cr_rows;
    size_t bmp_y_len, bmp_cb_len, bmp_cr_len;
    int kept_count = 0;
    ret = entropy_classify_subgrids(item, w, h, chr_w, chr_h,
                                      need_layout_opt,
                                      offset_x_px, offset_y_px,
                                      base_item,
                                      &kept_bmp,
                                      &sg_y_cols, &sg_y_rows,
                                      &sg_cb_cols, &sg_cb_rows,
                                      &sg_cr_cols, &sg_cr_rows,
                                      &bmp_y_len, &bmp_cb_len, &bmp_cr_len,
                                      &kept_count);
    if (ret < 0) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        pipe_search_put_item(base_item);
        return -1;
    }

    size_t total_bmp_len = bmp_y_len + bmp_cb_len + bmp_cr_len;
    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    selective_zero_kept_regions(item->diff.y_diff, w, h, SELECTIVE_SUBGRID_SIZE,
                                bmp_y, sg_y_cols, sg_y_rows);
    selective_zero_kept_regions(item->diff.cb_diff, chr_w, chr_h, SELECTIVE_SUBGRID_SIZE,
                                bmp_cb, sg_cb_cols, sg_cb_rows);
    selective_zero_kept_regions(item->diff.cr_diff, chr_w, chr_h, SELECTIVE_SUBGRID_SIZE,
                                bmp_cr, sg_cr_cols, sg_cr_rows);

    size_t cur_y_size  = (size_t)cur_img->width * cur_img->height;
    size_t cur_cb_size = (size_t)cur_img->chroma_width * cur_img->chroma_height;
    const uint8_t *p_cur_y  = cur_img->data;
    const uint8_t *p_cur_cb = cur_img->data + cur_y_size;
    const uint8_t *p_cur_cr = cur_img->data + cur_y_size + cur_cb_size;

    selective_compute_dct_residual(item, p_cur_y, p_cur_cb, p_cur_cr,
                                    w, h, chr_w, chr_h,
                                    bmp_y, bmp_cb, bmp_cr,
                                    sg_y_cols, sg_y_rows,
                                    sg_cb_cols, sg_cb_rows,
                                    sg_cr_cols, sg_cr_rows,
                                    SELECTIVE_SUBGRID_SIZE);

    selective_finalize_output(item, kept_bmp, total_bmp_len,
                                sg_y_cols, sg_y_rows,
                                sg_cb_cols, sg_cb_rows,
                                sg_cr_cols, sg_cr_rows,
                                SELECTIVE_SUBGRID_SIZE, kept_count,
                                y_size, cb_size);

    pipe_search_put_item(base_item);
    return 0;
}

int diff_entropy_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: 选择性像素-熵值判定, grid=%d, threshold=%.2f)\n",
           SELECTIVE_SUBGRID_SIZE, SELECTIVE_ENTROPY_THRESHOLD);
    return 0;
}
void diff_entropy_cleanup(void) {}
