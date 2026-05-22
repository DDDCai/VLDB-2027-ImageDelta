/**
 * pipe_decode.c - Stage 2: 解码 JPEG 为 YCbCr 像素 + 估计质量系数 Q + 提取 jpeg_head
 *
 * 1. 从 raw_data 估计 JPEG 质量系数 Q → 推导 compress_q
 * 2. 解码为 YCbCr 像素 (raw_data_out 模式)
 * 3. 提取 JPEG 头部 (SOI~SOS)
 */
#include <stdio.h>
#include <jpeglib.h>
#include "pxdedup.h"

int pipe_decode_init(void)
{
    DPRINTF("[pipe_decode] 初始化完成\n");
    return 0;
}

int pipe_decode_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size == 0) {
        fprintf(stderr, "[pipe_decode] 无效的原始数据\n");
        return -1;
    }

    /* 第1步: 估计质量系数 Q */
    if (estimate_jpeg_quality(item->raw_data, item->raw_size, &item->quality_Q) != 0) {
        fprintf(stderr, "[pipe_decode] 质量估计失败: %s\n", item->filepath);
        item->quality_Q = 75;
    }
    item->compress_q = derive_compress_q(item->quality_Q);
    DPRINTF("[pipe_decode] %s: Q=%d, q=%d\n", item->filepath, item->quality_Q, item->compress_q);

    /* 第2步: 提取 JPEG 头部 */
    if (jpeg_extract_head(item->raw_data, item->raw_size,
                           &item->jpeg_head, &item->jpeg_head_len) != 0) {
        fprintf(stderr, "[pipe_decode] JPEG 头部提取失败: %s\n", item->filepath);
        item->jpeg_head     = NULL;
        item->jpeg_head_len = 0;
    }

    /* 第3步: 解码 YCbCr 像素 */
    if (jpeg_decode_to_pixels(item->raw_data, item->raw_size, &item->image) != 0) {
        fprintf(stderr, "[pipe_decode] 像素解码失败: %s\n", item->filepath);
        g_free(item->raw_data);
        item->raw_data = NULL;
        return -1;
    }

    /* 解码完成, 释放原始文件数据 */
    g_free(item->raw_data);
    item->raw_data = NULL;
    item->raw_size = 0;

    DPRINTF("[pipe_decode] 解码完成: %s (Y:%dx%d, Cb/Cr:%dx%d)\n",
           item->filepath,
           item->image->width, item->image->height,
           item->image->chroma_width, item->image->chroma_height);

    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
