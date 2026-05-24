/**
 * method_naive.c - naive 方法: Q 估计 + Q-5 重压缩
 *
 * 流程: 估计质量 Q → clamp(Q-5, 1, 95) → 解码为 YCbCr 像素 → 用新 Q 重新编码 → 输出 .jpg
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "recompress.h"

static int g_naive_quality_drop = 5;  /* 默认下降 5 */

int method_naive_init(int quality)
{
    if (quality < 1) quality = 1;
    g_naive_quality_drop = quality;
    DPRINTF("[naive] 质量下降=%d\n", g_naive_quality_drop);
    return 0;
}

void method_naive_fini(void)
{
    g_naive_quality_drop = 5;
}

int method_naive_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0)
        return -1;

    /* Step 1: 估计当前 JPEG 的质量系数 Q */
    int Q;
    if (estimate_jpeg_quality(item->raw_data, item->raw_size, &Q) != 0) {
        fprintf(stderr, "[naive] 质量估计失败: %s\n", item->filepath);
        return -1;
    }

    /* Step 2: 计算新质量 */
    int new_Q = Q - g_naive_quality_drop;
    if (new_Q < 1) new_Q = 1;
    if (new_Q > 100 - g_naive_quality_drop) new_Q = 100 - g_naive_quality_drop;

    DPRINTF("[naive] %s: Q=%d → Q'=%d (drop=%d)\n", item->filepath, Q, new_Q, g_naive_quality_drop);

    /* 如果 Q <= g_naive_quality_drop, 无法进一步降低, 回退原文件 */
    if (Q <= g_naive_quality_drop) {
        DPRINTF("[naive] %s: Q=%d 过低, 回退原文件\n", item->filepath, Q);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        goto set_output_path;
    }

    /* Step 3: 解码为 YCbCr 像素 */
    image_t *img = NULL;
    if (jpeg_decode_to_pixels(item->raw_data, item->raw_size, &img) != 0) {
        fprintf(stderr, "[naive] 解码失败: %s\n", item->filepath);
        return -1;
    }

    /* Step 4: 提取 JPEG 头部 (用于保留采样参数) */
    uint8_t *jpeg_head = NULL;
    size_t   head_len  = 0;
    /* 从 raw_data 中提取 head */
    {
        /* inline jpeg_extract_head */
        const uint8_t *data = item->raw_data;
        size_t data_len = item->raw_size;
        if (data_len >= 4 && data[0] == 0xFF && data[1] == 0xD8) {
            size_t pos = 2;
            while (pos + 1 < data_len) {
                if (data[pos] != 0xFF) { pos++; continue; }
                uint8_t marker = data[pos + 1];
                if (marker == 0xFF) { pos++; continue; }
                if (marker >= 0xD0 && marker <= 0xD7) { pos += 2; continue; }
                if (marker == 0xDA) {
                    if (pos + 3 < data_len) {
                        uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
                        size_t head_end = pos + 2 + seg_len;
                        if (head_end <= data_len) {
                            jpeg_head = g_malloc(head_end);
                            memcpy(jpeg_head, data, head_end);
                            head_len = head_end;
                        }
                    }
                    break;
                }
                if (pos + 3 >= data_len) break;
                uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
                if (seg_len < 2) break;
                pos += 2 + seg_len;
            }
        }
    }

    if (!jpeg_head || head_len == 0) {
        image_destroy(img);
        fprintf(stderr, "[naive] 提取 JPEG 头部失败: %s\n", item->filepath);
        return -1;
    }

    /* Step 5: 用新质量 Q' 重新编码 */
    {
        size_t y_size  = (size_t)img->width * img->height;
        size_t cb_size = (size_t)img->chroma_width * img->chroma_height;
        const uint8_t *y  = img->data;
        const uint8_t *cb = img->data + y_size;
        const uint8_t *cr = img->data + y_size + cb_size;

        uint8_t *out_data = NULL;
        size_t   out_len  = 0;

        int ret = jpeg_encode_pixels_with_quality(
            y, cb, cr,
            img->width, img->height,
            img->chroma_width, img->chroma_height,
            jpeg_head, head_len,
            new_Q, 0,
            &out_data, &out_len);

        g_free(jpeg_head);

        if (ret != 0 || !out_data || out_len == 0) {
            image_destroy(img);
            fprintf(stderr, "[naive] 编码失败: %s\n", item->filepath);
            return -1;
        }

        /* 如果重压缩后反而更大, 回退原文件 */
        if (out_len >= item->orig_size) {
            DPRINTF("[naive] %s: 重压缩未减小 (%zu >= %zu), 回退原文件\n",
                    item->filepath, out_len, item->orig_size);
            g_free(out_data);
            item->cmp_data = NULL;
            item->cmp_len  = 0;
        } else {
            item->cmp_data = out_data;
            item->cmp_len  = out_len;
        }
    }

    image_destroy(img);

set_output_path:
    /* 设置输出文件名: <原名>.jpg */
    {
        const char *filename = strrchr(item->filepath, '/');
        if (!filename) filename = item->filepath; else filename++;
        snprintf(item->output_path, MAX_PATH_LEN, "%s", filename);
        /* 确保扩展名是 .jpg */
        char *dot = strrchr(item->output_path, '.');
        if (dot) *dot = '\0';
        strncat(item->output_path, ".jpg", MAX_PATH_LEN - strlen(item->output_path) - 1);
    }

    return 0;
}
