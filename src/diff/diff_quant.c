/**
 * diff_quant.c - 量化差量的选择性像素域差量 (熵值判定)
 *
 * 与 diff_entropy.c 几乎相同，区别在于：计算像素差量后，
 * 先对差量进行量化 (diff /= DELTA_QUANT_DIV)，再进行熵值分类。
 * 目的是降低差量精度从而提高压缩率（更多子图判为可丢弃）。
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
extern void selective_finalize_output(pipe_item_t *item,
                                        uint8_t *kept_bmp, size_t total_bmp_len,
                                        int sg_y_cols, int sg_y_rows,
                                        int sg_cb_cols, int sg_cb_rows,
                                        int sg_cr_cols, int sg_cr_rows,
                                        int grid, int kept_count,
                                        size_t y_size, size_t cb_size);

/* entropy_scan_plane / entropy_classify / entropy_classify_subgrids 声明在 diff_common.h */

#if DEBUG_DIFF_VISUALIZE
/**
 * dump_y_diff - 将 Y 分量像素差量写入文本文件供分析
 * 格式: 空格分隔的二维网格，每个值是 uint8_t 差量
 * 文件路径: <output_dir>/diffdumps/<basename>.y_diff.txt
 */
static void dump_y_diff(const uint8_t *diff, int w, int h,
                        const char *filepath, const char *output_dir)
{
    if (!diff || !filepath || !output_dir || w <= 0 || h <= 0)
        return;

    const char *bname = get_filename_from_path(filepath);
    if (!bname) bname = "unknown";

    char dirpath[MAX_PATH_LEN * 2];
    snprintf(dirpath, sizeof(dirpath), "%s/diffdumps", output_dir);
    g_mkdir_with_parents(dirpath, 0755);

    char path[MAX_PATH_LEN * 2];
    snprintf(path, sizeof(path), "%s/%s.y_diff.txt", dirpath, bname);

    FILE *fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "[diff:quant] 无法创建差量dump文件: %s\n", path);
        return;
    }

    fprintf(fp, "# %s  w=%d h=%d\n", bname, w, h);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            fprintf(fp, "%3u%s", diff[y * w + x],
                    (x == w - 1) ? "\n" : " ");
        }
    }
    fclose(fp);
    DPRINTF("[diff:quant] Y差量dump: %s (%dx%d)\n", path, w, h);
}
#endif  /* DEBUG_DIFF_VISUALIZE */

/**
 * quantize_diff - 对像素差量进行量化 (lossy)
 * 每个像素差量除以 DELTA_QUANT_DIV，降低精度以减少熵值，
 * 使更多子图被判为可丢弃。
 */
static void quantize_diff(uint8_t *diff, size_t len)
{
    for (size_t i = 0; i < len; i++)
        diff[i] /= DELTA_QUANT_DIV;
}

/**
 * diff_quant_process - 量化差量的选择性像素域差量 (熵值判定)
 *
 * 与 diff_entropy_process 的区别：
 *   第 2.5 步: 对像素差量进行量化 (diff /= DELTA_QUANT_DIV)
 */
int diff_quant_process(pipe_item_t *item)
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

    int need_layout_opt = 0;
    ret = selective_compute_pixel_diff(item, base_item, offset_x_px, offset_y_px, &need_layout_opt);
    if (ret < 0) {
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        pipe_search_put_item(base_item);
        return -1;
    }

    #if DEBUG_DIFF_VISUALIZE
    /* 量化前 dump Y 差量到文件，供分析差量分布规律 */
    dump_y_diff(item->diff.y_diff, w, h,
                item->filepath,
                item->output_dir ? item->output_dir : ".");
    #endif  /* DEBUG_DIFF_VISUALIZE */

    /* 量化像素差量 (与 diff_entropy_process 的关键区别) */
    quantize_diff(item->diff.y_diff, y_size);
    quantize_diff(item->diff.cb_diff, cb_size);
    quantize_diff(item->diff.cr_diff, cb_size);
    DPRINTF("[pipe_diff:quant] 像素差量已量化 (div=%d)\n", DELTA_QUANT_DIV);

    /* 熵值分类 (基于量化后的差量) */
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

    /* DELTA_QUANT 是有损方法，不计算 DCT 残差 */

    selective_finalize_output(item, kept_bmp, total_bmp_len,
                                sg_y_cols, sg_y_rows,
                                sg_cb_cols, sg_cb_rows,
                                sg_cr_cols, sg_cr_rows,
                                SELECTIVE_SUBGRID_SIZE, kept_count,
                                y_size, cb_size);

    pipe_search_put_item(base_item);
    return 0;
}

int diff_quant_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: 量化差量-熵值判定, grid=%d, div=%d)\n",
           SELECTIVE_SUBGRID_SIZE, DELTA_QUANT_DIV);
    return 0;
}
void diff_quant_cleanup(void) {}
