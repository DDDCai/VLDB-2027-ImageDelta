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

/* ============================================================
 *  compass 变换检测 (自 diff_compass.c 移入, 供 search 预计算)
 * ============================================================ */

/**
 * compass_transform_feature_point - 特征窗口左上角 (x,y) 的旋转/翻转。
 *
 * 特征窗口是 win×win 的正方形, 变换时以窗口整体为单位:
 *   - rot90: 窗口 [x,x+win)×[y,y+win) → [h-win-y, h-y)×[x, x+win),
 *     新左上角 (h-win-y, x)
 *   - flipH: → (w-win-x, y)
 * 输出变换后坐标 (nx,ny) 及变换后图像尺寸 (nw,nh)。
 */
static void compass_transform_feature_point(int x, int y, int w, int h, int win,
                                            int rot, int flip,
                                            int *nx, int *ny, int *nw, int *nh)
{
    int tx = x, ty = y, tw = w, th = h;
    switch (rot) {
        case 1: /* 顺时针90° */
            tx = h - win - y; ty = x; tw = h; th = w;
            break;
        case 2: /* 180° */
            tx = w - win - x; ty = h - win - y;
            break;
        case 3: /* 270° */
            tx = y; ty = w - win - x; tw = h; th = w;
            break;
        default:
            break;
    }
    switch (flip) {
        case 1: /* 水平翻转 */
            tx = tw - win - tx;
            break;
        case 2: /* 垂直翻转 */
            ty = th - win - ty;
            break;
        default:
            break;
    }
    *nx = tx; *ny = ty; *nw = tw; *nh = th;
}

/**
 * best_vote - 从投票集中选出现次数最多的 (ox, oy)
 */
static int best_vote(int16_t *votes_x, int16_t *votes_y, int nv,
                     int16_t *out_ox, int16_t *out_oy)
{
    *out_ox = 0;
    *out_oy = 0;
    if (nv <= 0) return 0;
    int best_idx = 0, best_count = 0;
    for (int i = 0; i < nv && best_count < (nv+1)/2; i++) {
        int count = 0;
        for (int j = 0; j < nv; j++) {
            if (votes_x[i] == votes_x[j] && votes_y[i] == votes_y[j])
                count++;
        }
        if (count > best_count) {
            best_count = count;
            best_idx = i;
        }
    }
    *out_ox = votes_x[best_idx];
    *out_oy = votes_y[best_idx];
    return best_count;
}

int compass_detect_transform(const pipe_item_t *cur, const pipe_item_t *base,
                             int *out_rot, int *out_flip,
                             int16_t *out_ox, int16_t *out_oy)
{
    int base_w = base->image->width;
    int base_h = base->image->height;

    int best_votes = 0;
    int best_rot = 0, best_flip = 0;
    int16_t best_ox = 0, best_oy = 0;

    for (int rot = 0; rot < 4; rot++) {
        for (int flip = 0; flip < 3; flip++) {
            int16_t votes_x[NUM_FEATURES], votes_y[NUM_FEATURES];
            int nv = 0;

            for (int i = 0; i < NUM_FEATURES; i++) {
                if (cur->feat_x[i] < 0 || cur->feat_y[i] < 0) continue;
                if (base->feat_x[i] < 0 || base->feat_y[i] < 0) continue;
                if (!feature_equal(&cur->features[i], &base->features[i])) continue;

                /* 将 base 特征坐标按当前情况变换 (特征窗口左上角语义) */
                int nx, ny, nw, nh;
                compass_transform_feature_point(base->feat_x[i], base->feat_y[i],
                                                base_w, base_h, FEATURE_WIN_SIZE,
                                                rot, flip,
                                                &nx, &ny, &nw, &nh);
                /* offset 语义与 detect_crop_offset 一致:
                 * 特征点相同 → cur 坐标 + offset = base_t 坐标,
                 * 即 offset = base_t - cur = nx - cur_feat。 */
                int16_t ox = (int16_t)(nx - cur->feat_x[i]);
                int16_t oy = (int16_t)(ny - cur->feat_y[i]);
                votes_x[nv] = ox;
                votes_y[nv] = oy;
                nv++;
            }

            int16_t ox, oy;
            int cnt = best_vote(votes_x, votes_y, nv, &ox, &oy);
            if (cnt > best_votes) {
                best_votes = cnt;
                best_rot = rot;
                best_flip = flip;
                best_ox = ox;
                best_oy = oy;
            }
        }
    }

    *out_rot = best_rot;
    *out_flip = best_flip;
    *out_ox = best_ox;
    *out_oy = best_oy;
    return best_votes;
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


