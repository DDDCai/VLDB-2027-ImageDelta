/**
 * diff_compass.c - 旋转/翻转自适应差量计算 (METHOD_COMPASS)
 *
 * 核心思想: 不旋转 cur, 而是旋转 base。
 *
 *   1. 对 base 的特征坐标做 12 种 (rot, flip) 变换,
 *      与 cur 特征坐标做差并投票, 选出最优变换与偏移。
 *   2. 路径选择:
 *        - rot=0, flip=0, 且 offset 为 8 的倍数 (DCT 块对齐)
 *            → DCT_SUB (字节级无损, 复用 diff_adaptive_dct_sub)
 *        - 否则 → SIGNED_QUANT (复用 diff_adaptive_signed_quant;
 *          非恒等时传入局部 base_copy, 其 image 指向旋转/翻转后的 base_t)
 *   3. 好处: cur 图像保持原样, kept 子图直接用 cur 的原始 DCT
 *      (selective_encode_kept_dct), 恢复时 decode_kept_jpeg +
 *      fill_kept_pixels 即可, 与 adaptive 的 compress/restore 完全兼容。
 *
 * 旋转/翻转编码写入 item->diff.flags 的 CMP_FLAG_COMPASS_* 位。
 */
#include <stdio.h>
#include <string.h>
#include "diff_common.h"

/* 复用 adaptive 的共享路径 */
extern int diff_adaptive_dct_sub(pipe_item_t *item, pipe_item_t *base_item,
                                 int16_t offset_x_px, int16_t offset_y_px);
extern int diff_adaptive_signed_quant(pipe_item_t *item, pipe_item_t *base_item,
                                      int16_t offset_x_px, int16_t offset_y_px);

/* 复用 signed_quant 的共享辅助 (diff_signed_quant.c) */
extern int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item);

/* ============================================================
 *  几何变换
 *
 * 两种坐标语义:
 *   - 特征坐标 (compass_transform_feature_point): 特征窗口左上角,
 *     窗口边长 win (FEATURE_WIN_SIZE)。翻转后窗口左上角为
 *     (w - win - x), 旋转同理 (窗口整体是一个 win×win 正方形)。
 *   - 像素坐标 (compass_transform_point): 单个像素点, 翻转后为
 *     (w - 1 - x)。
 * ============================================================ */

/**
 * compass_transform_point - 像素点 (x,y) 在 w×h 图像中的旋转/翻转
 * rot: 0/1/2/3 = 顺时针 0°/90°/180°/270°
 * flip: 0=无, 1=水平翻转, 2=垂直翻转
 * 输出变换后坐标 (nx,ny) 及变换后图像尺寸 (nw,nh)。
 */
static void compass_transform_point(int x, int y, int w, int h,
                                    int rot, int flip,
                                    int *nx, int *ny, int *nw, int *nh)
{
    int tx = x, ty = y, tw = w, th = h;
    switch (rot) {
        case 1: /* 顺时针90° */
            tx = h - 1 - y; ty = x; tw = h; th = w;
            break;
        case 2: /* 180° */
            tx = w - 1 - x; ty = h - 1 - y;
            break;
        case 3: /* 270° */
            tx = y; ty = w - 1 - x; tw = h; th = w;
            break;
        default:
            break;
    }
    switch (flip) {
        case 1: /* 水平翻转 (左右镜像) */
            tx = tw - 1 - tx;
            break;
        case 2: /* 垂直翻转 (上下镜像) */
            ty = th - 1 - ty;
            break;
        default:
            break;
    }
    *nx = tx; *ny = ty; *nw = tw; *nh = th;
}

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
 * compass_transform_image - 将 image 按 (rot, flip) 变换生成新图
 * 调用者负责 image_destroy 释放输出。
 */
static int compass_transform_image(const image_t *src, int rot, int flip,
                                   image_t **out)
{
    if (!src || !out) return -1;

    int w = src->width, h = src->height;
    int cw = src->chroma_width, ch = src->chroma_height;
    int nw, nh, ncw, nch, tmp;

    compass_transform_point(0, 0, w, h, rot, flip, &tmp, &tmp, &nw, &nh);
    compass_transform_point(0, 0, cw, ch, rot, flip, &tmp, &tmp, &ncw, &nch);

    image_t *dst = image_create(nw, nh, ncw, nch);
    if (!dst) return -1;

    size_t y_sz = (size_t)w * h;
    size_t cb_sz = (size_t)cw * ch;
    const uint8_t *sy = src->data;
    const uint8_t *scb = src->data + y_sz;
    const uint8_t *scr = src->data + y_sz + cb_sz;

    uint8_t *dy = dst->data;
    uint8_t *dcb = dst->data + (size_t)nw * nh;
    uint8_t *dcr = dst->data + (size_t)nw * nh + (size_t)ncw * nch;

    /* Y 平面 */
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int nx, ny, nw2, nh2;
            compass_transform_point(x, y, w, h, rot, flip, &nx, &ny, &nw2, &nh2);
            dy[ny * nw + nx] = sy[y * w + x];
        }
    }
    /* Cb/Cr 平面 */
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            int nx, ny, nw2, nh2;
            compass_transform_point(x, y, cw, ch, rot, flip, &nx, &ny, &nw2, &nh2);
            dcb[ny * ncw + nx] = scb[y * cw + x];
            dcr[ny * ncw + nx] = scr[y * cw + x];
        }
    }

    *out = dst;
    return 0;
}

/* ============================================================
 *  变换检测: 变换 base 特征坐标, 遍历 12 种情况投票
 * ============================================================ */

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

/**
 * compass_detect_transform - 遍历 12 种情况, 变换 base 特征坐标,
 * 与 cur 特征坐标做差投票, 选出最优 (rot, flip, offset)。
 *
 * 返回得票数 (0 表示无匹配)。
 */
static int compass_detect_transform(const pipe_item_t *cur, const pipe_item_t *base,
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

/* ============================================================
 *  diff_compass_process - 主入口
 * ============================================================ */

int diff_compass_process(pipe_item_t *item)
{
    pipe_item_t *base_item = NULL;

    int ret = selective_init_check(item, &base_item);
    if (ret < 0) return -1;
    if (!base_item) return 0;

    if (!item->image || !item->dct || !item->jpeg_head) {
        fprintf(stderr, "[diff:compass] 缺少 image/DCT/jpeg_head: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        return -1;
    }
    if (!base_item->image) {
        fprintf(stderr, "[diff:compass] base 缺少 image: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 1. 变换检测: 变换 base 特征坐标, 12 种情况投票 */
    int rot = 0, flip = 0;
    int16_t offset_x_px = 0, offset_y_px = 0;
    int votes = compass_detect_transform(item, base_item,
                                         &rot, &flip,
                                         &offset_x_px, &offset_y_px);

    if (votes < 2) {
        diff_skip_as_base(item);
        DPRINTF("[diff:compass] 变换检测不可靠 (票数=%d), 不做差量压缩, 按 base 保留\n", votes);
        pipe_search_put_item(base_item);
        return 0;
    }

    DPRINTF("[diff:compass] 变换检测: rot=%d flip=%d offset=(%d,%d), 票数=%d\n",
           rot, flip, offset_x_px, offset_y_px, votes);

    /* 2. 恒等变换 → 复用 adaptive 双路径 */
    if (rot == 0 && flip == 0) {
        int dct_aligned = (offset_x_px % 8 == 0) && (offset_y_px % 8 == 0);
        if (dct_aligned) {
            ret = diff_adaptive_dct_sub(item, base_item, offset_x_px, offset_y_px);
        } else {
            ret = diff_adaptive_signed_quant(item, base_item, offset_x_px, offset_y_px);
        }
        pipe_search_put_item(base_item);
        return ret;
    }

    /* 3. 旋转/翻转场景: 变换 base 像素 → base_t, 复用 signed_quant */
    image_t *base_t = NULL;
    if (compass_transform_image(base_item->image, rot, flip, &base_t) != 0) {
        fprintf(stderr, "[diff:compass] base 像素变换失败\n");
        pipe_search_put_item(base_item);
        return -1;
    }

    /* 局部 base_copy: 仅替换 image 指针为 base_t, 不修改共享的 base_item */
    pipe_item_t base_copy;
    memcpy(&base_copy, base_item, sizeof(pipe_item_t));
    base_copy.image = base_t;

    ret = diff_adaptive_signed_quant(item, &base_copy, offset_x_px, offset_y_px);

    /* signed_quant 会将 flags 置 0, 补上 compass 旋转/翻转标志 */
    item->diff.flags |= ((uint16_t)rot << CMP_FLAG_COMPASS_ROT_SHIFT);
    item->diff.flags |= ((uint16_t)flip << CMP_FLAG_COMPASS_FLIP_SHIFT);

    image_destroy(base_t);
    pipe_search_put_item(base_item);
    return ret;
}

int diff_compass_init(void)
{
    DPRINTF("[diff] 初始化完成 (方法: compass, 旋转/翻转自适应, grid=%d)\n",
           SELECTIVE_SUBGRID_SIZE);
    return 0;
}

void diff_compass_cleanup(void) {}
