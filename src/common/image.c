/**
 * image.c - 图像数据结构操作
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image_dedup.h"

image_t *image_create(int width, int height, int chroma_width, int chroma_height)
{
    image_t *img = calloc(1, sizeof(image_t));
    if (!img) return NULL;

    img->width         = width;
    img->height        = height;
    img->chroma_width  = chroma_width;
    img->chroma_height = chroma_height;

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;
    size_t cr_size = cb_size;
    size_t total   = y_size + cb_size + cr_size;

    if (total > 0) {
        img->data = malloc(total);
        if (!img->data) {
            free(img);
            return NULL;
        }
        memset(img->data, 0, total);
    } else {
        img->data = NULL;
    }

    return img;
}

image_t *image_create_y(int width, int height, int chroma_width, int chroma_height)
{
    image_t *img = calloc(1, sizeof(image_t));
    if (!img) return NULL;

    img->width         = width;
    img->height        = height;
    img->chroma_width  = chroma_width;
    img->chroma_height = chroma_height;
    img->y_only        = 1;   /* 色度不解码: 像素差量已废除色度处理 */

    size_t y_size = (size_t)width * height;
    if (y_size > 0) {
        img->data = malloc(y_size);
        if (!img->data) {
            free(img);
            return NULL;
        }
    }
    return img;
}

void image_destroy(image_t *img)
{
    if (!img) return;
    if (img->data) {
        free(img->data);
        img->data = NULL;
    }
    free(img);
}

/**
 * image_replace_y - 用新的 Y 平面替换图像亮度 (接管 new_y 所有权)
 *
 * 主管道图像通常为 y_only=1 (data 即整块 Y), 直接换缓冲;
 * METHOD_LOCALFEAT 为三平面 (y_only=0, 布局 Y|Cb|Cr), 只能就地拷贝 Y,
 * 色度保持原样 (差量不使用色度)。
 * 供 write 阶段的重建像素交换与 reload 的恢复像素替换共用。
 */
void image_replace_y(image_t *img, uint8_t *new_y)
{
    if (!img || !new_y) return;
    if (img->y_only) {
        free(img->data);
        img->data = new_y;
        return;
    }
    memcpy(img->data, new_y, (size_t)img->width * img->height);
    free(new_y);
}

dct_coeff_t *dct_coeff_create(const int blocks_w[3], const int blocks_h[3])
{
    dct_coeff_t *dct = calloc(1, sizeof(dct_coeff_t));
    if (!dct) return NULL;

    for (int c = 0; c < 3; c++) {
        dct->blocks_w[c] = blocks_w[c];
        dct->blocks_h[c] = blocks_h[c];
        size_t num_blocks = (size_t)blocks_w[c] * blocks_h[c];
        if (num_blocks > 0) {
            dct->coeffs[c] = malloc(num_blocks * 64 * sizeof(int16_t));
            if (!dct->coeffs[c]) {
                for (int j = 0; j < c; j++)
                    free(dct->coeffs[j]);
                free(dct);
                return NULL;
            }
            memset(dct->coeffs[c], 0, num_blocks * 64 * sizeof(int16_t));
        } else {
            dct->coeffs[c] = NULL;
        }
    }

    return dct;
}

void dct_coeff_destroy(dct_coeff_t *dct)
{
    if (!dct) return;
    for (int c = 0; c < 3; c++) {
        free(dct->coeffs[c]);
    }
    free(dct);
}
