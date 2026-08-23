/**
 * pipe_decode.c - Pipe 2: 解码 JPEG 图片 (纯计算, 无I/O)
 *
 * 从 item->raw_data 解码 JPEG (单次熵解码, 同时得到两种数据):
 *   1. 读取量化后 DCT 系数 (jpeg_read_coefficients)
 *   2. 从同一份系数重建 YCbCr 像素 (手动 IDCT, 不上采样色度)
 *
 * 像素解码仅在当前方法需要时执行 (通过 method_get_current()->diff_need_pixel 判断)
 */
#include <stdio.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"

int pipe_decode_init(void)
{
    DPRINTF("[pipe_decode] 初始化完成\n");
    return 0;
}

int pipe_decode_process(pipe_item_t *item)
{
    const method_desc_t *m = method_get_current();

    if (!item || !item->raw_data || item->raw_size == 0) {
        fprintf(stderr, "[pipe_decode] 无效的原始数据\n");
        return -1;
    }

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, item->raw_data, item->raw_size);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[pipe_decode] JPEG 头部读取失败: %s\n", item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    /* ---- 第0步: 提取 JPEG 头部 (用于恢复模式重编码) ---- */
    if (jpeg_extract_head(item->raw_data, item->raw_size,
                          &item->jpeg_head, &item->jpeg_head_len) != 0) {
        fprintf(stderr, "[pipe_decode] JPEG 头部提取失败: %s\n", item->filepath);
        item->jpeg_head = NULL;
        item->jpeg_head_len = 0;
    }

    /* ---- 第1步: 单次熵解码, 同时得到 DCT 系数与像素 ---- */
    int need_pixel = (m && (m->need_pixel_decode || m->diff_need_pixel));

    if (jpeg_decode_dct_and_pixels(&cinfo, &item->dct,
                                   need_pixel ? &item->image : NULL) != 0) {
        fprintf(stderr, "[pipe_decode] 解码失败: %s\n", item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    /* 解码完成, 释放原始文件数据 */
    g_free(item->raw_data);
    item->raw_data = NULL;
    item->raw_size = 0;

    if (need_pixel) {
        DPRINTF("[pipe_decode] 解码完成: %s (Y:%dx%d, Cb/Cr:%dx%d, DCT blocks: Y[%dx%d] Cb[%dx%d] Cr[%dx%d])\n",
               item->filepath,
               item->image->width, item->image->height,
               item->image->chroma_width, item->image->chroma_height,
               item->dct->blocks_w[0], item->dct->blocks_h[0],
               item->dct->blocks_w[1], item->dct->blocks_h[1],
               item->dct->blocks_w[2], item->dct->blocks_h[2]);
    } else {
        DPRINTF("[pipe_decode] 解码完成 (仅DCT): %s (DCT blocks: Y[%dx%d] Cb[%dx%d] Cr[%dx%d])\n",
               item->filepath,
               item->dct->blocks_w[0], item->dct->blocks_h[0],
               item->dct->blocks_w[1], item->dct->blocks_h[1],
               item->dct->blocks_w[2], item->dct->blocks_h[2]);
    }

    return 0;
}

void pipe_decode_cleanup(void)
{
    DPRINTF("[pipe_decode] 资源已释放\n");
}
