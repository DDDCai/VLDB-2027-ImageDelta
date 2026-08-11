#include "diff_common.h"
#include "common/image_utils.h"

/* ============================================================
 *  裁剪偏移检测 (用于所有 DIFF_METHOD)
 * ============================================================ */

int detect_crop_offset(const pipe_item_t *cur, const pipe_item_t *base,
                       int16_t *offset_x, int16_t *offset_y)
{
    /* 每个 feature index 对应特定的线性变换, cur[i] 只与 base[i] 匹配 */
    int16_t votes_x[NUM_FEATURES];
    int16_t votes_y[NUM_FEATURES];
    int num_votes = 0;

    for (int i = 0; i < NUM_FEATURES; i++) {
        /* 跳过无位置信息的特征 */
        if (cur->feat_x[i] < 0 || cur->feat_y[i] < 0) continue;
        if (base->feat_x[i] < 0 || base->feat_y[i] < 0) continue;
        if (feature_equal(&cur->features[i], &base->features[i])) {
            /* 匹配! 偏移 = base位置 - cur位置 (像素) */
            int px = (int)base->feat_x[i] - (int)cur->feat_x[i];
            int py = (int)base->feat_y[i] - (int)cur->feat_y[i];
            votes_x[num_votes] = (int16_t)px;
            votes_y[num_votes] = (int16_t)py;
            num_votes++;
        }
    }

    if (num_votes == 0) {
        *offset_x = 0;
        *offset_y = 0;
        DPRINTF("[pipe_diff] 裁剪偏移检测: 无特征匹配, offset=(0, 0)\n");
        return 0;
    }

    /* 投票: 找出现次数最多的 (offset_x, offset_y) 对 */
    int best_idx = 0;
    int best_count = 0;
    for (int i = 0; i < num_votes; i++) {
        int count = 0;
        for (int j = 0; j < num_votes; j++) {
            if (votes_x[i] == votes_x[j] && votes_y[i] == votes_y[j])
                count++;
        }
        if (count > best_count) {
            best_count = count;
            best_idx = i;
        }
    }

    *offset_x = votes_x[best_idx];
    *offset_y = votes_y[best_idx];
    DPRINTF("[pipe_diff] 裁剪偏移检测: %d/%d 票, offset=(%d, %d) px\n",
           best_count, num_votes, *offset_x, *offset_y);
    return best_count;
}

void diff_skip_as_base(pipe_item_t *item)
{
    if (!item) return;
    item->diff.y_diff      = NULL;  item->diff.y_diff_len    = 0;
    item->diff.cb_diff     = NULL;  item->diff.cb_diff_len   = 0;
    item->diff.cr_diff     = NULL;  item->diff.cr_diff_len   = 0;
    item->diff.kept_bitmap = NULL;  item->diff.kept_bitmap_len = 0;
    item->diff.kept_jpeg   = NULL;  item->diff.kept_jpeg_len = 0;
    item->diff.y_dct_res   = NULL;  item->diff.y_dct_res_len = 0;
    item->diff.cb_dct_res  = NULL;  item->diff.cb_dct_res_len = 0;
    item->diff.cr_dct_res  = NULL;  item->diff.cr_dct_res_len = 0;
    item->diff.offset_x    = 0;
    item->diff.offset_y    = 0;
    item->diff.flags       = 0;
    item->diff.compressed  = NULL;  item->diff.compressed_len = 0;
    DPRINTF("[pipe_diff] 偏移检测不可靠, 不做差量压缩, 按 base 保留: %s\n",
           item->filepath);
}

/* ============================================================
 *  公共函数: 像素域偏移对齐减法差量计算
 *  (PIXEL 和 PIXEL_SELECTIVE/ENTROPY 都使用)
 * ============================================================ */

void compute_plane_sub_offset(const uint8_t *cur, int cur_w, int cur_h,
                              const uint8_t *base, int base_w, int base_h,
                              int offset_x_px, int offset_y_px,
                              uint8_t *diff_out)
{
    /* 先复制全部 cur (未重叠区域: diff = cur - 0 = cur) */
    for (int y = 0; y < cur_h; y++)
        memcpy(diff_out + y * cur_w, cur + y * cur_w, cur_w);

    /* 对齐区域: 减法 */
    for (int cy = 0; cy < cur_h; cy++) {
        int by = cy + offset_y_px;
        if (by < 0 || by >= base_h) continue;
        for (int cx = 0; cx < cur_w; cx++) {
            int bx = cx + offset_x_px;
            if (bx < 0 || bx >= base_w) continue;
            diff_out[cy * cur_w + cx] = cur[cy * cur_w + cx] - base[by * base_w + bx];
        }
    }
}

/**
 * compute_plane_sub_s16 - 计算 int16 像素差量 (与 compute_plane_sub_offset 同逻辑, 保留符号)
 * 供 signed_quant 等需要带符号差量的方法使用。
 */
void compute_plane_sub_s16(const uint8_t *cur, int cur_w, int cur_h,
                           const uint8_t *base, int base_w, int base_h,
                           int offset_x_px, int offset_y_px,
                           int16_t *diff_out)
{
    /* 非重叠区域: diff = cur - 0 = cur */
    for (int y = 0; y < cur_h; y++)
        for (int x = 0; x < cur_w; x++)
            diff_out[y * cur_w + x] = (int16_t)cur[y * cur_w + x];

    /* 重叠区域: diff = cur - base */
    for (int cy = 0; cy < cur_h; cy++) {
        int by = cy + offset_y_px;
        if (by < 0 || by >= base_h) continue;
        for (int cx = 0; cx < cur_w; cx++) {
            int bx = cx + offset_x_px;
            if (bx < 0 || bx >= base_w) continue;
            diff_out[cy * cur_w + cx] =
                (int16_t)cur[cy * cur_w + cx] - (int16_t)base[by * base_w + bx];
        }
    }
}

/* ============================================================
 *  像素布局优化: DCT 拟合像素 (OPTIMIZE_PIXEL_LAYOUT)
 * ============================================================ */

int create_fitted_base_image(
    int cur_w, int cur_h,
    int cur_cw, int cur_ch,
    const uint8_t *base_y, int base_w, int base_h,
    const uint8_t *base_cb, const uint8_t *base_cr, int base_cw, int base_ch,
    int offset_x_px, int offset_y_px,
    int optimize_chroma,
    const uint8_t *jpeg_head, size_t jpeg_head_len,
    image_t **fitted_img_out)
{
    /* 分配临时像素缓冲区 (cur 大小), 初始化为 128 */
    size_t y_sz = (size_t)cur_w * cur_h;
    size_t cb_sz = (size_t)cur_cw * cur_ch;
    uint8_t *tmp_y = g_malloc(y_sz);
    uint8_t *tmp_cb = g_malloc(cb_sz);
    uint8_t *tmp_cr = g_malloc(cb_sz);
    if (!tmp_y || !tmp_cb || !tmp_cr) {
        g_free(tmp_y); g_free(tmp_cb); g_free(tmp_cr);
        return -1;
    }
    memset(tmp_y, 128, y_sz);
    memset(tmp_cb, 128, cb_sz);
    memset(tmp_cr, 128, cb_sz);

    /* Y 分量: 重叠区域填 base 像素 */
    for (int cy = 0; cy < cur_h; cy++) {
        int by = cy + offset_y_px;
        if (by < 0 || by >= base_h) continue;
        for (int cx = 0; cx < cur_w; cx++) {
            int bx = cx + offset_x_px;
            if (bx < 0 || bx >= base_w) continue;
            tmp_y[cy * cur_w + cx] = base_y[by * base_w + bx];
        }
    }

    /* 色度分量: 重叠区域填 base 像素 (仅当 optimize_chroma 时) */
    if (optimize_chroma) {
        int chr_ox = (cur_w > 0) ? offset_x_px * cur_cw / cur_w : 0;
        int chr_oy = (cur_h > 0) ? offset_y_px * cur_ch / cur_h : 0;
        for (int cy = 0; cy < cur_ch; cy++) {
            int by = cy + chr_oy;
            if (by < 0 || by >= base_ch) continue;
            for (int cx = 0; cx < cur_cw; cx++) {
                int bx = cx + chr_ox;
                if (bx < 0 || bx >= base_cw) continue;
                tmp_cb[cy * cur_cw + cx] = base_cb[by * base_cw + bx];
                tmp_cr[cy * cur_cw + cx] = base_cr[by * base_cw + bx];
            }
        }
    }

    /* DCT 量化往返变换 */
    int ret = jpeg_pixels_roundtrip(tmp_y, tmp_cb, tmp_cr,
                                     cur_w, cur_h, cur_cw, cur_ch,
                                     jpeg_head, jpeg_head_len,
                                     fitted_img_out);
    g_free(tmp_y); g_free(tmp_cb); g_free(tmp_cr);
    return ret;
}

#if DEBUG_DIFF_VISUALIZE

void visualize_dct_diff(const char *base_name,
                        const char *comp_name,
                        const int16_t *diff, size_t diff_len,
                        int blocks_w, int blocks_h,
                        const char *output_dir)
{
    if (!diff || diff_len == 0 || blocks_w <= 0 || blocks_h <= 0)
        return;

    int img_w = blocks_w * 8;
    int img_h = blocks_h * 8;
    size_t total_coeffs = (size_t)blocks_w * blocks_h * 64;
    size_t coeff_count = diff_len / sizeof(int16_t);
    if (coeff_count > total_coeffs) coeff_count = total_coeffs;

    uint8_t *img = (uint8_t *)g_malloc0((size_t)img_w * img_h);
    if (!img) return;

    /* 每个 int16_t XOR 差量映射为一个像素:
     * 视为 uint16_t, 范围 [0,65535], 映射到 [0,255]
     * 映射公式: pixel = (uint16_t)value * 255 / 65535
     * 即 pixel = value >> 8 (近似, 精度足够) */
    for (size_t i = 0; i < coeff_count; i++) {
        uint16_t val = (uint16_t)diff[i];
        img[i] = (uint8_t)(val >> 8);
    }

    char path[MAX_PATH_LEN * 2];
    snprintf(path, sizeof(path), "%s/%s.%s.diff.jpg",
             output_dir, base_name, comp_name);
    if (write_gray_jpeg(path, img, img_w, img_h) == 0)
        DPRINTF("[pipe_diff:vis] 差量可视化已写入: %s (%dx%d)\n",
               path, img_w, img_h);

    g_free(img);
}

void visualize_pixel_diff(const char *base_name,
                          const char *comp_name,
                          const uint8_t *diff, size_t diff_len,
                          int width, int height,
                          const char *output_dir)
{
    if (!diff || diff_len == 0 || width <= 0 || height <= 0)
        return;

    char path[MAX_PATH_LEN * 2];
    snprintf(path, sizeof(path), "%s/%s.%s.diff.jpg",
             output_dir, base_name, comp_name);
    if (write_gray_jpeg(path, diff, width, height) == 0)
        DPRINTF("[pipe_diff:vis] 差量可视化已写入: %s (%dx%d)\n",
               path, width, height);
}

#endif /* DEBUG_DIFF_VISUALIZE */
