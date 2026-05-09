/**
 * pipe_decode.c - Pipe 2: 解码 JPEG 图片 (纯计算, 无I/O)
 *
 * 从 item->raw_data 解码 JPEG:
 *   1. 读取量化后 DCT 系数 (jpeg_read_coefficients)
 *   2. 解码为 YCbCr 像素数据 (raw_data_out, 不上采样色度)
 *
 * 像素解码仅在当前方法需要时执行 (通过 method_get_current()->diff_need_pixel 判断)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"

/**
 * decode_pixels - 解码 YCbCr 像素 (raw_data_out, 不上采样色度)
 */
static int decode_pixels(struct jpeg_decompress_struct *cinfo,
                         image_t **image_out)
{
    cinfo->out_color_space     = JCS_YCbCr;
    cinfo->raw_data_out        = TRUE;
    cinfo->do_fancy_upsampling = FALSE;

    if (!jpeg_start_decompress(cinfo)) {
        fprintf(stderr, "[pipe_decode] 开始解压失败\n");
        return -1;
    }

    int width        = (int)cinfo->output_width;
    int height       = (int)cinfo->output_height;
    int chroma_width = (int)cinfo->comp_info[1].downsampled_width;
    int chroma_height= (int)cinfo->comp_info[1].downsampled_height;

    image_t *img = image_create(width, height, chroma_width, chroma_height);
    if (!img) return -1;

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;
    uint8_t *y_ptr  = img->data;
    uint8_t *cb_ptr = img->data + y_size;
    uint8_t *cr_ptr = img->data + y_size + cb_size;

    int max_v_samp = cinfo->max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;

    int y_row_stride  = cinfo->comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = cinfo->comp_info[1].width_in_blocks * DCTSIZE;

    int cb_samp = cinfo->comp_info[1].v_samp_factor;
    int cb_valid_lines = cb_samp * DCTSIZE;

    size_t y_buf_size  = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_size = (size_t)lines_per_mcu * cb_row_stride;
    size_t cr_buf_size = cb_buf_size;

    uint8_t *y_buf  = malloc(y_buf_size);
    uint8_t *cb_buf = malloc(cb_buf_size);
    uint8_t *cr_buf = malloc(cr_buf_size);
    if (!y_buf || !cb_buf || !cr_buf) {
        free(y_buf); free(cb_buf); free(cr_buf);
        image_destroy(img);
        return -1;
    }

    JSAMPROW *y_row_ptrs  = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_row_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_row_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    if (!y_row_ptrs || !cb_row_ptrs || !cr_row_ptrs) {
        free(y_buf); free(cb_buf); free(cr_buf);
        free(y_row_ptrs); free(cb_row_ptrs); free(cr_row_ptrs);
        image_destroy(img);
        return -1;
    }

    JSAMPARRAY scanlines[3] = { y_row_ptrs, cb_row_ptrs, cr_row_ptrs };
    int y_row = 0, cb_row = 0;

    while (cinfo->output_scanline < cinfo->output_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_row_ptrs[i]  = y_buf  + (size_t)i * y_row_stride;
            cb_row_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
            cr_row_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
        }

        jpeg_read_raw_data(cinfo, scanlines, lines_per_mcu);

        int y_lines = lines_per_mcu;
        if (y_row + y_lines > height) y_lines = height - y_row;
        for (int i = 0; i < y_lines; i++)
            memcpy(y_ptr + (size_t)(y_row + i) * width, y_row_ptrs[i], width);

        int cb_lines = cb_valid_lines;
        if (cb_row + cb_lines > chroma_height) cb_lines = chroma_height - cb_row;
        for (int i = 0; i < cb_lines; i++) {
            memcpy(cb_ptr + (size_t)(cb_row + i) * chroma_width, cb_row_ptrs[i], chroma_width);
            memcpy(cr_ptr + (size_t)(cb_row + i) * chroma_width, cr_row_ptrs[i], chroma_width);
        }

        y_row  += lines_per_mcu;
        cb_row += cb_valid_lines;
    }

    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_row_ptrs); free(cb_row_ptrs); free(cr_row_ptrs);

    jpeg_finish_decompress(cinfo);

    *image_out = img;
    return 0;
}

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

    /* ---- 第1步: 读取量化后 DCT 系数 ---- */
    if (jpeg_read_dct_coefficients(&cinfo, &item->dct) != 0) {
        fprintf(stderr, "[pipe_decode] DCT 系数读取失败: %s\n", item->filepath);
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    /* ---- 第2步: 解码 YCbCr 像素 (仅在需要时) ---- */
    int need_pixel = (m && (m->need_pixel_decode || m->diff_need_pixel));

    if (need_pixel) {
        struct jpeg_decompress_struct cinfo2;
        struct jpeg_error_mgr         jerr2;

        cinfo2.err = jpeg_std_error(&jerr2);
        jpeg_create_decompress(&cinfo2);
        jpeg_mem_src(&cinfo2, item->raw_data, item->raw_size);

        if (jpeg_read_header(&cinfo2, TRUE) != JPEG_HEADER_OK) {
            fprintf(stderr, "[pipe_decode] JPEG 头部读取失败 (2nd pass): %s\n", item->filepath);
            jpeg_destroy_decompress(&cinfo2);
            return -1;
        }

        if (decode_pixels(&cinfo2, &item->image) != 0) {
            fprintf(stderr, "[pipe_decode] 像素解码失败: %s\n", item->filepath);
            jpeg_destroy_decompress(&cinfo2);
            return -1;
        }

        jpeg_destroy_decompress(&cinfo2);
    }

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
