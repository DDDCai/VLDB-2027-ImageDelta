#include "diff_common.h"
#include <math.h>

/* ============================================================
 *  选择性像素域差量 (DIFF_METHOD_PIXEL_SELECTIVE / PIXEL_ENTROPY)
 * ============================================================ */

/* ---- 像素域减法辅助函数 (与 DIFF_METHOD_PIXEL 相同) ---- */

/**
 * compute_dct_residual - 计算 DCT 残差: 原始DCT XOR 模拟DCT
 *
 * 对非保留区域的块, 计算原始DCT系数与模拟DCT系数的XOR;
 * 保留区域的块填0 (这些块已经有原始DCT了)
 *
 * @orig_dct: 原始 DCT 系数
 * @sim_dct:  模拟 DCT 系数 (从像素重新编码得到)
 * @kept_bmp: kept_bitmap (1=保留原始DCT, 0=像素差量区域)
 * @sg_cols/sg_rows: 子图网格尺寸
 * @grid_size: 子图边长 (像素)
 * @comp: 分量索引
 * @out: 输出 DCT 残差数组 (与 orig_dct 相同尺寸, 调用者分配)
 */
static void compute_dct_residual(const dct_coeff_t *orig_dct,
                                   const dct_coeff_t *sim_dct,
                                   const uint8_t *kept_bmp,
                                   int sg_cols, int sg_rows,
                                   int grid_size, int comp,
                                   int16_t *out)
{
    int bw = orig_dct->blocks_w[comp];
    int bh = orig_dct->blocks_h[comp];
    int blocks_per_sg = grid_size / DCTSIZE;

    /* 先全部填0 */
    size_t total = (size_t)bw * bh * 64;
    memset(out, 0, total * sizeof(int16_t));

    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int sg_idx = sgy * sg_cols + sgx;
            int byte_idx = sg_idx / 8;
            int bit_idx = sg_idx % 8;

            /* 保留区域: 不需要DCT残差 (填0) */
            if (kept_bmp[byte_idx] & (1 << bit_idx))
                continue;

            /* 非保留区域: 计算 orig - sim */
            int bx0 = sgx * blocks_per_sg;
            int by0 = sgy * blocks_per_sg;
            int bx1 = bx0 + blocks_per_sg;
            int by1 = by0 + blocks_per_sg;
            if (bx1 > bw) bx1 = bw;
            if (by1 > bh) by1 = bh;

            for (int by = by0; by < by1; by++) {
                for (int bx = bx0; bx < bx1; bx++) {
                    const int16_t *orig_blk = &orig_dct->coeffs[comp][((size_t)by * bw + bx) * 64];
                    const int16_t *sim_blk = &sim_dct->coeffs[comp][((size_t)by * bw + bx) * 64];
                    int16_t *out_blk = &out[((size_t)by * bw + bx) * 64];
                    for (int i = 0; i < 64; i++) {
                        out_blk[i] = orig_blk[i] ^ sim_blk[i];
                    }
                }
            }
        }
    }
}

/* ============================================================
 *  均值判定函数 (SELECTIVE)
 * ============================================================ */

/**
 * selective_scan_plane - 单次扫描子图, 计算每个子图的差量总和与像素数
 * 同时累加全局总和与像素数, 用于后续计算 AVE
 */
static void selective_scan_plane(const uint8_t *diff, int plane_w, int plane_h,
                                   int grid_size,
                                   double *sg_sums, int *sg_counts,
                                   int *subgrid_cols, int *subgrid_rows,
                                   double *global_sum, size_t *global_count)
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

            double sum = 0;
            int count = 0;
            for (int y = y0; y < y1; y++) {
                for (int x = x0; x < x1; x++) {
                    sum += (double)diff[y * plane_w + x];
                    count++;
                }
            }

            int idx = sgy * sg_cols + sgx;
            sg_sums[idx] = sum;
            sg_counts[idx] = count;
            *global_sum += sum;
            *global_count += (size_t)count;
        }
    }
}

/**
 * selective_classify_from_sums - 根据子图均值和阈值设置位图
 * 从已存储的子图 sum/count 计算 avg, 与 threshold 比较, 设置 bitmap
 */
static void selective_classify_from_sums(const double *sg_sums, const int *sg_counts,
                                          int sg_cols, int sg_rows,
                                          double threshold,
                                          uint8_t *kept_bmp)
{
    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int idx = sgy * sg_cols + sgx;
            int byte_idx = idx / 8;
            int bit_idx  = idx % 8;
            double avg = sg_counts[idx] > 0 ? sg_sums[idx] / sg_counts[idx] : 0;
            if (avg > threshold)
                kept_bmp[byte_idx] |= (uint8_t)(1 << bit_idx);
            else
                kept_bmp[byte_idx] &= (uint8_t)~(1 << bit_idx);
        }
    }
}

/* ============================================================
 *  熵值判定函数 (ENTROPY)
 * ============================================================ */

/**
 * entropy_scan_plane - 扫描子图, 计算每个子图的256-bin直方图
 */
void entropy_scan_plane(const uint8_t *diff, int plane_w, int plane_h,
                                int grid_size,
                                uint32_t (*histograms)[256], int *sg_counts,
                                int *subgrid_cols, int *subgrid_rows)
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
 */
void entropy_classify(const uint32_t (*histograms)[256], const int *sg_counts,
                              int sg_cols, int sg_rows,
                              double threshold,
                              uint8_t *kept_bmp)
{
    for (int sgy = 0; sgy < sg_rows; sgy++) {
        for (int sgx = 0; sgx < sg_cols; sgx++) {
            int idx = sgy * sg_cols + sgx;
            int byte_idx = idx / 8;
            int bit_idx  = idx % 8;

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
 *  pipe_diff_process_selective 辅助函数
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

    pipe_item_t *base_item = pipe_search_get_item(item->match_filepath);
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
 * selective_compute_pixel_diff - 计算像素域减法差量
 * 根据是否需要像素布局优化，选择不同的路径
 */
int selective_compute_pixel_diff(pipe_item_t *item,
                                          const pipe_item_t *base_item,
                                          int16_t offset_x_px, int16_t offset_y_px,
                                          int *out_need_layout_opt)
{
    const image_t *cur_img  = item->image;
    const image_t *base_img = base_item->image;

    int w          = cur_img->width;
    int h          = cur_img->height;
    int chr_w      = cur_img->chroma_width;
    int chr_h      = cur_img->chroma_height;
    int base_w     = base_img->width;
    int base_h     = base_img->height;
    int base_chr_w = base_img->chroma_width;
    int base_chr_h = base_img->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)chr_w * chr_h;

    /* 分配差量缓冲区 */
    item->diff.y_diff  = g_malloc_n(y_size, sizeof(uint8_t));
    item->diff.cb_diff = g_malloc_n(cb_size, sizeof(uint8_t));
    item->diff.cr_diff = g_malloc_n(cb_size, sizeof(uint8_t));
    if (!item->diff.y_diff || !item->diff.cb_diff || !item->diff.cr_diff) {
        fprintf(stderr, "[pipe_diff] 差量缓冲区分配失败\n");
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        return -1;
    }

    size_t cur_y_size  = (size_t)cur_img->width * cur_img->height;
    size_t cur_cb_size = (size_t)cur_img->chroma_width * cur_img->chroma_height;
    size_t base_y_size = (size_t)base_img->width * base_img->height;
    size_t base_cb_size = (size_t)base_img->chroma_width * base_img->chroma_height;

    const uint8_t *p_cur_y  = cur_img->data;
    const uint8_t *p_cur_cb = cur_img->data + cur_y_size;
    const uint8_t *p_cur_cr = cur_img->data + cur_y_size + cur_cb_size;
    const uint8_t *p_base_y  = base_img->data;
    const uint8_t *p_base_cb = base_img->data + base_y_size;
    const uint8_t *p_base_cr = base_img->data + base_y_size + base_cb_size;

    /* 判断是否需要像素布局优化 */
    int need_layout_opt = OPTIMIZE_PIXEL_LAYOUT &&
        (offset_x_px % 8 != 0 || offset_y_px % 8 != 0) &&
        item->jpeg_head && item->jpeg_head_len > 0;

    int cur_subsampled  = (chr_w < w || chr_h < h);
    int base_subsampled = (base_chr_w < base_w || base_chr_h < base_h);
    int same_subsampling = (cur_subsampled == base_subsampled);

    /* 像素布局优化路径 */
    if (need_layout_opt) {
        image_t *fitted_img = NULL;
        int optimize_chroma = same_subsampling;
        int ret = create_fitted_base_image(
            w, h, chr_w, chr_h,
            p_base_y, base_w, base_h, p_base_cb, p_base_cr, base_chr_w, base_chr_h,
            offset_x_px, offset_y_px,
            optimize_chroma,
            item->jpeg_head, item->jpeg_head_len,
            &fitted_img);

        if (ret == 0 && fitted_img) {
            item->diff.flags = CMP_FLAG_PIXEL_LAYOUT_OPTIMIZED;
            size_t fit_y_sz = (size_t)fitted_img->width * fitted_img->height;
            size_t fit_cb_sz = (size_t)fitted_img->chroma_width * fitted_img->chroma_height;
            const uint8_t *fit_y = fitted_img->data;
            const uint8_t *fit_cb = fitted_img->data + fit_y_sz;
            const uint8_t *fit_cr = fitted_img->data + fit_y_sz + fit_cb_sz;

            compute_plane_sub_offset(p_cur_y, w, h, fit_y, fitted_img->width, fitted_img->height,
                                      0, 0, item->diff.y_diff);

            if (optimize_chroma) {
                compute_plane_sub_offset(p_cur_cb, chr_w, chr_h, fit_cb,
                                          fitted_img->chroma_width, fitted_img->chroma_height,
                                          0, 0, item->diff.cb_diff);
                compute_plane_sub_offset(p_cur_cr, chr_w, chr_h, fit_cr,
                                          fitted_img->chroma_width, fitted_img->chroma_height,
                                          0, 0, item->diff.cr_diff);
            } else {
                /* 色度不用旧方法, 也用拟合 (色度填128作占位, diff中非重叠区差量=cur-128) */
                compute_plane_sub_offset(p_cur_cb, chr_w, chr_h, fit_cb,
                                          fitted_img->chroma_width, fitted_img->chroma_height,
                                          0, 0, item->diff.cb_diff);
                compute_plane_sub_offset(p_cur_cr, chr_w, chr_h, fit_cr,
                                          fitted_img->chroma_width, fitted_img->chroma_height,
                                          0, 0, item->diff.cr_diff);
            }
            image_destroy(fitted_img);
            *out_need_layout_opt = 1;
            return 0;
        } else {
            need_layout_opt = 0;
            fprintf(stderr, "[pipe_diff] 像素布局优化失败, 回退到旧方法\n");
        }
    }

    /* 旧方法: 直接减法 */
    *out_need_layout_opt = 0;
    compute_plane_sub_offset(p_cur_y, w, h, p_base_y, base_w, base_h,
                              offset_x_px, offset_y_px,
                              item->diff.y_diff);

    int chr_offset_x = (w > 0) ? (int)offset_x_px * chr_w / w : 0;
    int chr_offset_y = (h > 0) ? (int)offset_y_px * chr_h / h : 0;

    const uint8_t *use_base_cb = p_base_cb;
    const uint8_t *use_base_cr = p_base_cr;
    int use_base_chr_w = base_chr_w;
    int use_base_chr_h = base_chr_h;
    uint8_t *tmp_cb_buf2 = NULL;
    uint8_t *tmp_cr_buf2 = NULL;

    if (cur_subsampled && !base_subsampled) {
        int ds_w, ds_h;
        tmp_cb_buf2 = downsample_plane_2x(p_base_cb, base_chr_w, base_chr_h, &ds_w, &ds_h);
        tmp_cr_buf2 = downsample_plane_2x(p_base_cr, base_chr_w, base_chr_h, &ds_w, &ds_h);
        if (tmp_cb_buf2 && tmp_cr_buf2) {
            use_base_cb = tmp_cb_buf2; use_base_cr = tmp_cr_buf2;
            use_base_chr_w = ds_w; use_base_chr_h = ds_h;
        }
    } else if (!cur_subsampled && base_subsampled) {
        int us_w, us_h;
        tmp_cb_buf2 = upsample_plane_2x(p_base_cb, base_chr_w, base_chr_h, &us_w, &us_h);
        tmp_cr_buf2 = upsample_plane_2x(p_base_cr, base_chr_w, base_chr_h, &us_w, &us_h);
        if (tmp_cb_buf2 && tmp_cr_buf2) {
            use_base_cb = tmp_cb_buf2; use_base_cr = tmp_cr_buf2;
            use_base_chr_w = us_w; use_base_chr_h = us_h;
        }
    }

    compute_plane_sub_offset(p_cur_cb, chr_w, chr_h, use_base_cb, use_base_chr_w, use_base_chr_h,
                              chr_offset_x, chr_offset_y,
                              item->diff.cb_diff);
    compute_plane_sub_offset(p_cur_cr, chr_w, chr_h, use_base_cr, use_base_chr_w, use_base_chr_h,
                              chr_offset_x, chr_offset_y,
                              item->diff.cr_diff);
    g_free(tmp_cb_buf2);
    g_free(tmp_cr_buf2);

    return 0;
}

/**
 * selective_classify_subgrids - 子图扫描和分类
 * 根据均值或熵值判定哪些子图需要保留
 */
static int selective_classify_subgrids(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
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
    if (!kept_bmp) {
        return -1;
    }

    uint8_t *bmp_y  = kept_bmp;
    uint8_t *bmp_cb = kept_bmp + bmp_y_len;
    uint8_t *bmp_cr = kept_bmp + bmp_y_len + bmp_cb_len;

    /* ---- 均值判定 (SELECTIVE 方法) ---- */
    {
    double total_sum = 0;
    size_t total_count = 0;

    double *y_sums  = g_malloc(sg_y_count  * sizeof(double));
    int    *y_cnts  = g_malloc(sg_y_count  * sizeof(int));
    selective_scan_plane(item->diff.y_diff, w, h, grid,
                          y_sums, y_cnts, &sg_y_cols, &sg_y_rows,
                          &total_sum, &total_count);

    double *cb_sums = g_malloc(sg_cb_count * sizeof(double));
    int    *cb_cnts = g_malloc(sg_cb_count * sizeof(int));
    selective_scan_plane(item->diff.cb_diff, chr_w, chr_h, grid,
                          cb_sums, cb_cnts, &sg_cb_cols, &sg_cb_rows,
                          &total_sum, &total_count);

    double *cr_sums = g_malloc(sg_cr_count * sizeof(double));
    int    *cr_cnts = g_malloc(sg_cr_count * sizeof(int));
    selective_scan_plane(item->diff.cr_diff, chr_w, chr_h, grid,
                          cr_sums, cr_cnts, &sg_cr_cols, &sg_cr_rows,
                          &total_sum, &total_count);

    double ave = (total_count > 0) ? total_sum / total_count : 0;
    double threshold = ave * SELECTIVE_THRESHOLD_FACTOR;

    DPRINTF("[pipe_diff:sel] 全图差量均值 AVE=%.2f, 阈值=%.2f (AVE*%.1f)\n",
           ave, threshold, (double)SELECTIVE_THRESHOLD_FACTOR);

    selective_classify_from_sums(y_sums, y_cnts, sg_y_cols, sg_y_rows, threshold, bmp_y);
    selective_classify_from_sums(cb_sums, cb_cnts, sg_cb_cols, sg_cb_rows, threshold, bmp_cb);
    selective_classify_from_sums(cr_sums, cr_cnts, sg_cr_cols, sg_cr_rows, threshold, bmp_cr);

    g_free(y_sums);  g_free(y_cnts);
    g_free(cb_sums); g_free(cb_cnts);
    g_free(cr_sums); g_free(cr_cnts);
    }

    /* 统计保留子图数 */
    int kept_count = 0, total_sg = 0;
    for (size_t i = 0; i < bmp_y_len; i++)  kept_count += __builtin_popcount(bmp_y[i]);
    for (size_t i = 0; i < bmp_cb_len; i++) kept_count += __builtin_popcount(bmp_cb[i]);
    for (size_t i = 0; i < bmp_cr_len; i++) kept_count += __builtin_popcount(bmp_cr[i]);
    total_sg = (int)(sg_y_count + sg_cb_count + sg_cr_count);

    DPRINTF("[pipe_diff:sel] 子图统计: Y %dx%d, Cb %dx%d, Cr %dx%d, 保留 %d/%d (%.1f%%)\n",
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
 * selective_compute_dct_residual - 计算 DCT 残差
 * 对非保留区域，计算原始DCT与模拟DCT的XOR
 */
void selective_compute_dct_residual(pipe_item_t *item,
                                            const uint8_t *p_cur_y, const uint8_t *p_cur_cb, const uint8_t *p_cur_cr,
                                            int w, int h, int chr_w, int chr_h,
                                            const uint8_t *bmp_y, const uint8_t *bmp_cb, const uint8_t *bmp_cr,
                                            int sg_y_cols, int sg_y_rows,
                                            int sg_cb_cols, int sg_cb_rows,
                                            int sg_cr_cols, int sg_cr_rows,
                                            int grid)
{
    dct_coeff_t *sim_dct = NULL;
    if (item->dct && item->jpeg_head && item->jpeg_head_len > 0) {
        int ret = jpeg_encode_pixels_to_dct_direct(
            p_cur_y, p_cur_cb, p_cur_cr,
            w, h, chr_w, chr_h,
            item->jpeg_head, item->jpeg_head_len,
            &sim_dct);
        if (ret == 0 && sim_dct) {
            /* 分配 DCT 残差数组 */
            size_t y_res_count = (size_t)item->dct->blocks_w[0] * item->dct->blocks_h[0] * 64;
            size_t cb_res_count = (size_t)item->dct->blocks_w[1] * item->dct->blocks_h[1] * 64;
            size_t cr_res_count = (size_t)item->dct->blocks_w[2] * item->dct->blocks_h[2] * 64;

            item->diff.y_dct_res = g_malloc0(y_res_count * sizeof(int16_t));
            item->diff.cb_dct_res = g_malloc0(cb_res_count * sizeof(int16_t));
            item->diff.cr_dct_res = g_malloc0(cr_res_count * sizeof(int16_t));

            if (item->diff.y_dct_res && item->diff.cb_dct_res && item->diff.cr_dct_res) {
                compute_dct_residual(item->dct, sim_dct, bmp_y,
                                     sg_y_cols, sg_y_rows, grid, 0,
                                     item->diff.y_dct_res);
                compute_dct_residual(item->dct, sim_dct, bmp_cb,
                                     sg_cb_cols, sg_cb_rows, grid, 1,
                                     item->diff.cb_dct_res);
                compute_dct_residual(item->dct, sim_dct, bmp_cr,
                                     sg_cr_cols, sg_cr_rows, grid, 2,
                                     item->diff.cr_dct_res);

                item->diff.y_dct_res_len = y_res_count * sizeof(int16_t);
                item->diff.cb_dct_res_len = cb_res_count * sizeof(int16_t);
                item->diff.cr_dct_res_len = cr_res_count * sizeof(int16_t);
            } else {
                fprintf(stderr, "[pipe_diff:sel] DCT残差分配失败, 将无法无损恢复\n");
                g_free(item->diff.y_dct_res); item->diff.y_dct_res = NULL;
                g_free(item->diff.cb_dct_res); item->diff.cb_dct_res = NULL;
                g_free(item->diff.cr_dct_res); item->diff.cr_dct_res = NULL;
            }
            dct_coeff_destroy(sim_dct);
        } else {
            fprintf(stderr, "[pipe_diff:sel] 像素→DCT编码失败, 将无法无损恢复\n");
        }
    }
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
                                        size_t y_size, size_t cb_size)
{
    size_t bmp_y_len = (sg_y_cols * sg_y_rows + 7) / 8;
    size_t bmp_cb_len = (sg_cb_cols * sg_cb_rows + 7) / 8;
    size_t bmp_cr_len = (sg_cr_cols * sg_cr_rows + 7) / 8;

    /* 设置输出 */
    item->diff.y_diff_len  = y_size;
    item->diff.cb_diff_len = cb_size;
    item->diff.cr_diff_len = cb_size;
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

#if DEBUG_DIFF_VISUALIZE
    {
        const char *bname = get_filename_from_path(item->filepath);
        char base_name[MAX_PATH_LEN];
        strncpy(base_name, bname ? bname : "unknown", MAX_PATH_LEN - 1);
        base_name[MAX_PATH_LEN - 1] = '\0';
        char *dot = strrchr(base_name, '.');
        if (dot) *dot = '\0';
        const char *odir = item->output_dir ? item->output_dir : ".";
        visualize_pixel_diff(base_name, "Y", item->diff.y_diff, y_size, 
                             item->image->width, item->image->height, odir);
        visualize_pixel_diff(base_name, "Cb", item->diff.cb_diff, cb_size,
                             item->image->chroma_width, item->image->chroma_height, odir);
        visualize_pixel_diff(base_name, "Cr", item->diff.cr_diff, cb_size,
                             item->image->chroma_width, item->image->chroma_height, odir);
    }
#endif

    /* 累积差量直方图 (Y+Cb+Cr) - 使用 exp_stats 模块 */
    exp_stats_diff_hist_add(item->diff.y_diff, y_size);
    exp_stats_diff_hist_add(item->diff.cb_diff, cb_size);
    exp_stats_diff_hist_add(item->diff.cr_diff, cb_size);
    g_exp_stats.diff_file_count++;

    DPRINTF("[pipe_diff] 选择性像素域差量计算完成 (match=%s, Y:%zdx8b, Cb:%zdx8b, Cr:%zdx8b, kept_count:%d)\n",
           item->match_filepath, y_size, cb_size, cb_size, kept_count);
}

/* ============================================================
 *  pipe_diff_process_selective 主函数
 * ============================================================ */

int pipe_diff_process_selective(pipe_item_t *item)
{
    pipe_item_t *base_item = NULL;
    
    /* 第1步: 初始化检查和验证 */
    int ret = selective_init_check(item, &base_item);
    if (ret < 0) return -1;
    if (!base_item) return 0; /* 无匹配图片，跳过 */

    const image_t *cur_img  = item->image;
    const image_t *base_img = base_item->image;

    int w          = cur_img->width;
    int h          = cur_img->height;
    int chr_w      = cur_img->chroma_width;
    int chr_h      = cur_img->chroma_height;

    size_t y_size  = (size_t)w * h;
    size_t cb_size = (size_t)chr_w * chr_h;

    /* 裁剪偏移检测 */
    int16_t offset_x_px = 0, offset_y_px = 0;
    detect_crop_offset(item, base_item, &offset_x_px, &offset_y_px);
    item->diff.offset_x = offset_x_px;
    item->diff.offset_y = offset_y_px;
    item->diff.flags = 0;

    /* 第2步: 计算像素域减法差量 */
    int need_layout_opt = 0;
    ret = selective_compute_pixel_diff(item, base_item, offset_x_px, offset_y_px, &need_layout_opt);
    if (ret < 0) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 第3步: 子图扫描和分类 */
    uint8_t *kept_bmp = NULL;
    int sg_y_cols, sg_y_rows;
    int sg_cb_cols, sg_cb_rows;
    int sg_cr_cols, sg_cr_rows;
    size_t bmp_y_len, bmp_cb_len, bmp_cr_len;
    int kept_count = 0;
    ret = selective_classify_subgrids(item, w, h, chr_w, chr_h,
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

    /* 第4步: 差量图中保留区域填0 + 第5步: 计算 DCT 残差 */
    selective_zero_kept_regions(item->diff.y_diff, w, h, SELECTIVE_SUBGRID_SIZE,
                                bmp_y, sg_y_cols, sg_y_rows);
    selective_zero_kept_regions(item->diff.cb_diff, chr_w, chr_h, SELECTIVE_SUBGRID_SIZE,
                                bmp_cb, sg_cb_cols, sg_cb_rows);
    selective_zero_kept_regions(item->diff.cr_diff, chr_w, chr_h, SELECTIVE_SUBGRID_SIZE,
                                bmp_cr, sg_cr_cols, sg_cr_rows);

    /* 第5步: 计算 DCT 残差 */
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

    /* 第6步: 设置输出和统计 */
    selective_finalize_output(item, kept_bmp, total_bmp_len,
                                sg_y_cols, sg_y_rows,
                                sg_cb_cols, sg_cb_rows,
                                sg_cr_cols, sg_cr_rows,
                                SELECTIVE_SUBGRID_SIZE, kept_count,
                                y_size, cb_size);

    pipe_search_put_item(base_item);
    return 0;
}

/* diff_selective_process: 均值判定方法 */
int diff_selective_process(pipe_item_t *item)
{
    return pipe_diff_process_selective(item);
}

int diff_selective_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: 选择性像素-均值判定, grid=%d, threshold=%.2f)\n",
           SELECTIVE_SUBGRID_SIZE, SELECTIVE_THRESHOLD_FACTOR);
    return 0;
}
void diff_selective_cleanup(void) {}
