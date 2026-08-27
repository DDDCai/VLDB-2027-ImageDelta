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


