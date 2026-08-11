#include "diff_common.h"
#include "common/image_utils.h"

/* ============================================================
 *  像素域减法差量计算 (DIFF_METHOD_PIXEL)
 * ============================================================ */

int diff_pixel_process(pipe_item_t *item)
{
    if (!item) return -1;

    if (item->match_filepath[0] == '\0') {
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.offset_x   = 0;
        item->diff.offset_y   = 0;
        item->diff.flags      = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        DPRINTF("[pipe_diff] 无相似图片, 跳过差量计算\n");
        return 0;
    }

    pipe_item_t *base_item = pipe_search_get_item(item->match_filepath);
    if (!base_item || !base_item->image) {
        fprintf(stderr, "[pipe_diff] 无法获取 base 图像: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.offset_x   = 0;
        item->diff.offset_y   = 0;
        item->diff.flags      = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        return -1;
    }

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

    item->diff.y_diff  = g_malloc_n(y_size, sizeof(uint8_t));
    item->diff.cb_diff = g_malloc_n(cb_size, sizeof(uint8_t));
    item->diff.cr_diff = g_malloc_n(cb_size, sizeof(uint8_t));
    if (!item->diff.y_diff || !item->diff.cb_diff || !item->diff.cr_diff) {
        fprintf(stderr, "[pipe_diff] 差量缓冲区分配失败\n");
        g_free(item->diff.y_diff);
        g_free(item->diff.cb_diff);
        g_free(item->diff.cr_diff);
        pipe_search_put_item(base_item);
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

    /* ---- 裁剪偏移检测 ---- */
    int16_t offset_x_px = 0, offset_y_px = 0;
    int offset_votes = detect_crop_offset(item, base_item, &offset_x_px, &offset_y_px);
    if (offset_votes < 2) {
        /* 偏移检测不可靠 (无匹配或仅 1 票), 不做差量压缩, 按 base 保留 */
        g_free(item->diff.y_diff); g_free(item->diff.cb_diff); g_free(item->diff.cr_diff);
        item->diff.y_diff = item->diff.cb_diff = item->diff.cr_diff = NULL;
        diff_skip_as_base(item);
        pipe_search_put_item(base_item);
        return 0;
    }
    item->diff.offset_x = offset_x_px;
    item->diff.offset_y = offset_y_px;
    item->diff.flags = 0;

    /* ---- 判断是否需要像素布局优化 ---- */
    int need_layout_opt = OPTIMIZE_PIXEL_LAYOUT &&
        (offset_x_px % 8 != 0 || offset_y_px % 8 != 0) &&
        item->jpeg_head && item->jpeg_head_len > 0;

    /* 判断cur和base是否对色度进行了下采样 */
    int cur_subsampled  = (chr_w < w || chr_h < h);
    int base_subsampled = (base_chr_w < base_w || base_chr_h < base_h);
    int same_subsampling = (cur_subsampled == base_subsampled);

    if (need_layout_opt) {
        /* ---- 像素布局优化路径: 用 DCT 拟合像素计算差量 ---- */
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

            /* Y 分量差量: cur - fitted */
            compute_plane_sub_offset(p_cur_y, w, h, fit_y, fitted_img->width, fitted_img->height,
                                      0, 0, item->diff.y_diff);

            if (optimize_chroma) {
                /* 色度差量: cur - fitted */
                compute_plane_sub_offset(p_cur_cb, chr_w, chr_h, fit_cb,
                                          fitted_img->chroma_width, fitted_img->chroma_height,
                                          0, 0, item->diff.cb_diff);
                compute_plane_sub_offset(p_cur_cr, chr_w, chr_h, fit_cr,
                                          fitted_img->chroma_width, fitted_img->chroma_height,
                                          0, 0, item->diff.cr_diff);
            } else {
                /* 色度不下采样方案不同: 用旧方法 (resample base + subtract) */
                int chr_offset_x = (w > 0) ? (int)offset_x_px * chr_w / w : 0;
                int chr_offset_y = (h > 0) ? (int)offset_y_px * chr_h / h : 0;

                const uint8_t *use_base_cb = p_base_cb;
                const uint8_t *use_base_cr = p_base_cr;
                int use_base_chr_w = base_chr_w;
                int use_base_chr_h = base_chr_h;
                uint8_t *tmp_cb_buf = NULL;
                uint8_t *tmp_cr_buf = NULL;

                if (cur_subsampled && !base_subsampled) {
                    int ds_w, ds_h;
                    tmp_cb_buf = downsample_plane_2x(p_base_cb, base_chr_w, base_chr_h, &ds_w, &ds_h);
                    tmp_cr_buf = downsample_plane_2x(p_base_cr, base_chr_w, base_chr_h, &ds_w, &ds_h);
                    if (tmp_cb_buf && tmp_cr_buf) {
                        use_base_cb = tmp_cb_buf; use_base_cr = tmp_cr_buf;
                        use_base_chr_w = ds_w; use_base_chr_h = ds_h;
                    }
                } else if (!cur_subsampled && base_subsampled) {
                    int us_w, us_h;
                    tmp_cb_buf = upsample_plane_2x(p_base_cb, base_chr_w, base_chr_h, &us_w, &us_h);
                    tmp_cr_buf = upsample_plane_2x(p_base_cr, base_chr_w, base_chr_h, &us_w, &us_h);
                    if (tmp_cb_buf && tmp_cr_buf) {
                        use_base_cb = tmp_cb_buf; use_base_cr = tmp_cr_buf;
                        use_base_chr_w = us_w; use_base_chr_h = us_h;
                    }
                }

                compute_plane_sub_offset(p_cur_cb, chr_w, chr_h, use_base_cb, use_base_chr_w, use_base_chr_h,
                                          chr_offset_x, chr_offset_y, item->diff.cb_diff);
                compute_plane_sub_offset(p_cur_cr, chr_w, chr_h, use_base_cr, use_base_chr_w, use_base_chr_h,
                                          chr_offset_x, chr_offset_y, item->diff.cr_diff);
                g_free(tmp_cb_buf); g_free(tmp_cr_buf);
            }
            image_destroy(fitted_img);
            DPRINTF("[pipe_diff] 像素布局优化已启用 (offset=%d,%d, chroma_opt=%d)\n",
                   offset_x_px, offset_y_px, optimize_chroma);
        } else {
            /* 拟合失败, 回退到旧方法 */
            need_layout_opt = 0;
            fprintf(stderr, "[pipe_diff] 像素布局优化失败, 回退到旧方法\n");
        }
    }

    if (!need_layout_opt) {
        /* ---- 旧方法: 直接减法 ---- */
        /* Y 分量差量 */
        compute_plane_sub_offset(p_cur_y, w, h, p_base_y, base_w, base_h,
                                  offset_x_px, offset_y_px,
                                  item->diff.y_diff);

        /* 色度分量差量 */
        int chr_offset_x = (w > 0) ? (int)offset_x_px * chr_w / w : 0;
        int chr_offset_y = (h > 0) ? (int)offset_y_px * chr_h / h : 0;

        const uint8_t *use_base_cb = p_base_cb;
        const uint8_t *use_base_cr = p_base_cr;
        int use_base_chr_w = base_chr_w;
        int use_base_chr_h = base_chr_h;
        uint8_t *tmp_cb_buf = NULL;
        uint8_t *tmp_cr_buf = NULL;

        if (cur_subsampled && !base_subsampled) {
            int ds_w, ds_h;
            tmp_cb_buf = downsample_plane_2x(p_base_cb, base_chr_w, base_chr_h, &ds_w, &ds_h);
            tmp_cr_buf = downsample_plane_2x(p_base_cr, base_chr_w, base_chr_h, &ds_w, &ds_h);
            if (tmp_cb_buf && tmp_cr_buf) {
                use_base_cb = tmp_cb_buf; use_base_cr = tmp_cr_buf;
                use_base_chr_w = ds_w; use_base_chr_h = ds_h;
            }
        } else if (!cur_subsampled && base_subsampled) {
            int us_w, us_h;
            tmp_cb_buf = upsample_plane_2x(p_base_cb, base_chr_w, base_chr_h, &us_w, &us_h);
            tmp_cr_buf = upsample_plane_2x(p_base_cr, base_chr_w, base_chr_h, &us_w, &us_h);
            if (tmp_cb_buf && tmp_cr_buf) {
                use_base_cb = tmp_cb_buf; use_base_cr = tmp_cr_buf;
                use_base_chr_w = us_w; use_base_chr_h = us_h;
            }
        }

        compute_plane_sub_offset(p_cur_cb, chr_w, chr_h, use_base_cb, use_base_chr_w, use_base_chr_h,
                                  chr_offset_x, chr_offset_y,
                                  item->diff.cb_diff);
        compute_plane_sub_offset(p_cur_cr, chr_w, chr_h, use_base_cr, use_base_chr_w, use_base_chr_h,
                                  chr_offset_x, chr_offset_y,
                                  item->diff.cr_diff);
        g_free(tmp_cb_buf); g_free(tmp_cr_buf);
    }

    item->diff.y_diff_len  = y_size;
    item->diff.cb_diff_len = cb_size;
    item->diff.cr_diff_len = cb_size;
    item->diff.compressed  = NULL;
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
        visualize_pixel_diff(base_name, "Y", item->diff.y_diff, y_size, w, h, odir);
        visualize_pixel_diff(base_name, "Cb", item->diff.cb_diff, cb_size, chr_w, chr_h, odir);
        visualize_pixel_diff(base_name, "Cr", item->diff.cr_diff, cb_size, chr_w, chr_h, odir);
    }
#endif

    DPRINTF("[pipe_diff] 像素域减法差量计算完成 (match=%s, Y:%zdx8b, Cb:%zdx8b, Cr:%zdx8b)\n",
           item->match_filepath, y_size, cb_size, cb_size);
    pipe_search_put_item(base_item);
    return 0;
}

int diff_pixel_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: 像素域减法)\n");
    return 0;
}
void diff_pixel_cleanup(void) {}
