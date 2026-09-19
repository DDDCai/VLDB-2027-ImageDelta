/**
 * diff_compass.c - 旋转/翻转自适应差量计算 (METHOD_COMPASS)
 *
 * 核心思想: 不旋转 cur, 而是旋转 base。
 *
 *   1. 变换检测 (search_transform_detect, 定义于 search/search_transform.c)
 *      已在 search 阶段预计算并存于 item->trans_* (检测仅依赖双方特征
 *      字段, 输入在 search/diff 两时刻相同且只读), 本阶段直接消费。
 *   2. 路径选择: 以 search 预判的 item->state 为准 (§7.4)
 *        - state=LOSSLESS (rot=0, flip=0, offset 为 8 的倍数, base 非有损链)
 *            → DCT_SUB (字节级无损, 复用 diff_adaptive_dct_sub)
 *        - state=LOSSY (旋转/翻转、非对齐、或 base 有损 — 宽松链降级)
 *          → SIGNED_QUANT (复用 diff_adaptive_signed_quant;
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
 * flip: 0=无, 1=水平翻转 (垂直翻转 = 顺时针 180° + 水平翻转, 不单独枚举)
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
        default:
            break;
    }
    *nx = tx; *ny = ty; *nw = tw; *nh = th;
}

/**
 * compass_transform_image - 将 image 按 (rot, flip) 变换生成新图
 * 仅处理 Y 平面: 像素差量已废除色度, 色度恢复时直接从 cur 原生
 * DCT (kept_jpeg) 取得, 变换后的 base 色度不再需要。
 * 调用者负责 image_destroy 释放输出。
 */
static int compass_transform_image(const image_t *src, int rot, int flip,
                                   image_t **out)
{
    if (!src || !out) return -1;

    int w = src->width, h = src->height;
    int cw = src->chroma_width, ch = src->chroma_height;
    int nw, nh, tmp;

    compass_transform_point(0, 0, w, h, rot, flip, &tmp, &tmp, &nw, &nh);

    image_t *dst = image_create_y(nw, nh, cw, ch);
    if (!dst) return -1;

    const uint8_t *sy = src->data;
    uint8_t *dy = dst->data;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int nx, ny, nw2, nh2;
            compass_transform_point(x, y, w, h, rot, flip, &nx, &ny, &nw2, &nh2);
            dy[ny * nw + nx] = sy[y * w + x];
        }
    }

    *out = dst;
    return 0;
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

    /* 0. 差量参考 (闭环): probe 锁内捕获的 base 解码端一致 Y (base 自己
     * 的重建, 或 base 无损/重建缺失时的原图)。缺失 (异常路径) 回退
     * base 原图像素 —— 开环行为, 与重建生成失败时的退化一致。 */
    const image_t *ref;
    image_t ref_view;
    if (item->base_ref_y) {
        ref_view = *base_item->image;          /* 结构体视图: 宽高/色度字段照抄 */
        ref_view.data = (uint8_t *)item->base_ref_y;   /* Y 平面替换为参考 */
        ref = &ref_view;
    } else {
        ref = base_item->image;
    }

    /* 1. 变换检测: search 阶段已预计算 (item->trans_*), 此处直接消费。
     * votes 不足的 cur 在 search 已按未匹配处理 (match 清空),
     * 走 selective_init_check 的跳过分支, 不会到达这里。 */
    int rot = item->trans_rot;
    int flip = item->trans_flip;
    int16_t offset_x_px = item->trans_ox;
    int16_t offset_y_px = item->trans_oy;

    DPRINTF("[diff:compass] 变换检测 (search 预判): rot=%d flip=%d offset=(%d,%d)\n",
           rot, flip, offset_x_px, offset_y_px);

    /* 2. 恒等变换 → 复用 adaptive 双路径。路径分派以 search 预判的
     * item->state 为准 (§7.4): LOSSLESS (恒等 + DCT 对齐 + base 非有损链)
     * → DCT_SUB (字节级无损); LOSSY (非对齐, 或 base 有损 — 宽松链降级)
     * → SIGNED_QUANT。state 与落盘 flags 一一对应, 链纯度可静态判定 */
    if (rot == 0 && flip == 0) {
        pipe_item_t base_view;
        memcpy(&base_view, base_item, sizeof(pipe_item_t));
        base_view.image = (image_t *)ref;      /* 像素差量经视图取参考 */
        if (item->state == ITEM_LOSSLESS) {
            ret = diff_adaptive_dct_sub(item, &base_view, offset_x_px, offset_y_px);
        } else {
            ret = diff_adaptive_signed_quant(item, &base_view, offset_x_px, offset_y_px);
        }
        pipe_search_put_item(base_item);
        return ret;
    }

    /* 3. 旋转/翻转场景: 变换参考像素 → base_t, 复用 signed_quant */
    image_t *base_t = NULL;
    if (compass_transform_image(ref, rot, flip, &base_t) != 0) {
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
    DPRINTF("[diff] 初始化完成 (方法: compass, 旋转/翻转自适应, 块级位图 %dx%d)\n",
           DCTSIZE, DCTSIZE);
    return 0;
}

void diff_compass_cleanup(void) {}
