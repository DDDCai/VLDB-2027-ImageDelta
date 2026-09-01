/**
 * restore_compass.c - METHOD_COMPASS 恢复
 *
 * 按 cmp->flags 的 CMP_FLAG_COMPASS_* 位判断变换:
 *
 *   恒等 (rot=0, flip=0):
 *     复用 restore_by_adaptive (按 ADAPTIVE_DCT_SUB flag 自动分派
 *     DCT_SUB 或 SIGNED_QUANT 恢复)。
 *
 *   旋转/翻转场景:
 *     1. 解码 base 像素, 按 (rot, flip) 变换为 base_t。
 *     2. 按 cur 尺寸解压像素差量 (zstd+RLE), signed 反量化。
 *     3. base_t + diff 恢复 cur 像素 (cur 保持原方向)。
 *     4. kept 像素解码 (cur 原生 DCT 编码的 kept_jpeg) 并填充。
 *     5. 用 cur 的 jpeg_head 编码为 JPEG。
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include "restore_common.h"
#include "restore_methods.h"

extern int restore_by_adaptive(const char *output_path, const cmp_data_t *cmp,
                               const restore_product_t *base,
                               const int cur_bw[3], const int cur_bh[3],
                               dct_coeff_t **out_dct, image_t **out_img);

/* ============================================================
 *  base 像素变换 (与 diff 阶段 compass_transform_point 一致)
 * ============================================================ */

static void compass_forward_point(int x, int y, int w, int h,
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
    /* flip: 0=无, 1=水平翻转 (垂直翻转 = rot=2 + flip=1, 不单独枚举) */
    switch (flip) {
        case 1: tx = tw - 1 - tx; break;
        default: break;
    }
    *nx = tx; *ny = ty; *nw = tw; *nh = th;
}

/* 仅变换 Y 平面: 色度差量已废除, 恢复时色度全部从 kept_jpeg 原样填充,
 * 变换后的 base 色度不再需要 */
static image_t *compass_transform_base(const image_t *src, int rot, int flip)
{
    if (!src) return NULL;

    int w = src->width, h = src->height;
    int cw = src->chroma_width, ch = src->chroma_height;
    int nw, nh, tmp;

    compass_forward_point(0, 0, w, h, rot, flip, &tmp, &tmp, &nw, &nh);

    image_t *dst = image_create_y(nw, nh, cw, ch);
    if (!dst) return NULL;

    const uint8_t *sy = src->data;
    uint8_t *dy = dst->data;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int nx, ny, nw2, nh2;
            compass_forward_point(x, y, w, h, rot, flip, &nx, &ny, &nw2, &nh2);
            dy[ny * nw + nx] = sy[y * w + x];
        }
    }
    return dst;
}

/* ============================================================
 *  旋转/翻转场景恢复
 * ============================================================ */

static int restore_compass_rotated(const char *output_path, const cmp_data_t *cmp,
                                   const restore_product_t *base,
                                   int rot, int flip, image_t **out_img)
{
    int ret = -1;
    image_t *base_img = NULL;
    image_t *base_t = NULL;
    pixel_diff_t diff = {NULL, NULL, NULL, 0, 0, 0};
    cur_pixel_buf_t cur_buf = {NULL, NULL, NULL, 0, 0, 0, 0};
    kept_data_t kept = {NULL, NULL, NULL, NULL, 0, 0, 0, 0};

    /* 1. base Y 像素 (链上内存产物直取/反演, 免重读 base jpg 文件) 并变换为 base_t */
    if (restore_base_y_pixels(base, &base_img) != 0) {
        fprintf(stderr, "[restore:compass] base 像素获取失败\n");
        goto cleanup;
    }
    base_t = compass_transform_base(base_img, rot, flip);
    if (!base_t) {
        fprintf(stderr, "[restore:compass] base 变换失败\n");
        goto cleanup;
    }

    /* 2. 解压像素差量 (cur 尺寸) */
    if (decompress_pixel_diff(cmp, (int[3]){0}, (int[3]){0}, &diff) != 0) {
        fprintf(stderr, "[restore:compass] 差量解压失败\n");
        goto cleanup;
    }

    /* 3. signed 反量化 */
    for (size_t i = 0; i < diff.y_len; i++)
        diff.y[i] = (uint8_t)((int8_t)diff.y[i] * DELTA_QUANT_DIV);
    for (size_t i = 0; i < diff.cb_len; i++)
        diff.cb[i] = (uint8_t)((int8_t)diff.cb[i] * DELTA_QUANT_DIV);
    for (size_t i = 0; i < diff.cr_len; i++)
        diff.cr[i] = (uint8_t)((int8_t)diff.cr[i] * DELTA_QUANT_DIV);

    /* 4. cur 像素缓冲 + base_t + diff 恢复 */
    if (init_cur_pixel_buf(cmp, (int[3]){0}, (int[3]){0}, &cur_buf) != 0) goto cleanup;

    if (apply_base_plus_diff_signed(cmp, base_t, &diff, &cur_buf) != 0) goto cleanup;

    /* 5. kept 像素填充 (cur 原生 DCT 编码) */
    if (decode_kept_jpeg(cmp, &kept) != 0) goto cleanup;
    fill_kept_pixels(cmp, &kept, &cur_buf);

    /* 6. 用 cur jpeg_head 编码 (中间图不落盘时跳过) */
    if (output_path) {
        ret = encode_jpeg_pixels_with_head_replace(output_path,
                                                   cur_buf.y, cur_buf.cb, cur_buf.cr,
                                                   cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch,
                                                   cmp->jpeg_head, cmp->jpeg_head_len);
    } else {
        ret = 0;
    }

    /* 产物外传: 重建像素移交父层 (拷贝整像避免 glib/libc 分配器混用;
     * 三平面完整保留, 供父层在有损链下反演 base DCT) */
    if (ret == 0 && out_img) {
        image_t *im = image_create(cur_buf.w, cur_buf.h, cur_buf.cw, cur_buf.ch);
        if (!im) {
            ret = -1;
        } else {
            size_t y_sz = (size_t)cur_buf.w * cur_buf.h;
            size_t c_sz = (size_t)cur_buf.cw * cur_buf.ch;
            memcpy(im->data, cur_buf.y, y_sz);
            memcpy(im->data + y_sz, cur_buf.cb, c_sz);
            memcpy(im->data + y_sz + c_sz, cur_buf.cr, c_sz);
            *out_img = im;
        }
    }

cleanup:
    if (kept.dct) dct_coeff_destroy(kept.dct);
    if (base_img) image_destroy(base_img);
    if (base_t) image_destroy(base_t);
    g_free(cur_buf.y); g_free(cur_buf.cb); g_free(cur_buf.cr);
    g_free(diff.y); g_free(diff.cb); g_free(diff.cr);
    g_free(kept.y); g_free(kept.cb); g_free(kept.cr);
    return ret;
}

/* ============================================================
 *  restore_by_compass - 主入口
 * ============================================================ */

int restore_by_compass(const char *output_path, const cmp_data_t *cmp,
                       const restore_product_t *base,
                       const int cur_bw[3], const int cur_bh[3],
                       dct_coeff_t **out_dct, image_t **out_img)
{
    int rot = (cmp->flags & CMP_FLAG_COMPASS_ROT_MASK) >> CMP_FLAG_COMPASS_ROT_SHIFT;
    int flip = (cmp->flags & CMP_FLAG_COMPASS_FLIP_MASK) >> CMP_FLAG_COMPASS_FLIP_SHIFT;

    DPRINTF("[restore:compass] rot=%d flip=%d\n", rot, flip);

    if (rot == 0 && flip == 0) {
        return restore_by_adaptive(output_path, cmp, base, cur_bw, cur_bh, out_dct, out_img);
    }
    return restore_compass_rotated(output_path, cmp, base, rot, flip, out_img);
}
