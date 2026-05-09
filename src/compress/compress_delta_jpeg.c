/**
 * compress_delta_jpeg.c - METHOD_DELTA_JPEG: 选择性像素(熵值判定) + JPEG差量
 *
 * 与 METHOD_PIXEL_ENTROPY 的区别:
 *   - PIXEL_ENTROPY: RLE + zstd 压缩像素差量
 *   - DELTA_JPEG:    直接用 JPEG 压缩差量图 (差量作为像素直接编码)
 *
 * 共享部分: 保留区域DCT编码, DCT残差压缩, CMP文件格式 (来自 selective_common.c)
 */
#include "compress_common.h"
#include <jpeglib.h>
#include "common/image_utils.h"
#include "common/selective_common.h"

/* JPEG 差量编码质量 (1-100) */
#ifndef DELTA_JPEG_QUALITY
#define DELTA_JPEG_QUALITY 95
#endif

/**
 * jpeg_encode_delta - 将像素差量编码为 JPEG
 */
static uint8_t *jpeg_encode_delta(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                  int w, int h, int cw, int ch,
                                  size_t *jpeg_len_out)
{
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    uint8_t *outbuf = NULL;
    unsigned long outbuf_sz = 0;
    jpeg_mem_dest(&cinfo, &outbuf, &outbuf_sz);

    cinfo.image_width      = (JDIMENSION)w;
    cinfo.image_height     = (JDIMENSION)h;
    cinfo.input_components = 3;
    cinfo.in_color_space   = JCS_YCbCr;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, DELTA_JPEG_QUALITY, TRUE);

    int is_subsampled = (cw * 2 == w && ch * 2 == h);
    if (is_subsampled) {
        cinfo.comp_info[0].h_samp_factor = 2;
        cinfo.comp_info[0].v_samp_factor = 2;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
        cinfo.raw_data_in = TRUE;
    } else {
        cinfo.comp_info[0].h_samp_factor = 1;
        cinfo.comp_info[0].v_samp_factor = 1;
        cinfo.comp_info[1].h_samp_factor = 1;
        cinfo.comp_info[1].v_samp_factor = 1;
        cinfo.comp_info[2].h_samp_factor = 1;
        cinfo.comp_info[2].v_samp_factor = 1;
        cinfo.raw_data_in = FALSE;
    }

    jpeg_start_compress(&cinfo, TRUE);

    int max_v_samp = cinfo.max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;

    if (cinfo.raw_data_in) {
        int y_row_stride = cinfo.comp_info[0].width_in_blocks * DCTSIZE;
        int cb_row_stride = cinfo.comp_info[1].width_in_blocks * DCTSIZE;
        int cb_samp = cinfo.comp_info[1].v_samp_factor;

        size_t y_buf_sz = (size_t)lines_per_mcu * y_row_stride;
        size_t cb_buf_sz = (size_t)lines_per_mcu * cb_row_stride;
        uint8_t *y_buf = calloc(y_buf_sz, 1);
        uint8_t *cb_buf = calloc(cb_buf_sz, 1);
        uint8_t *cr_buf = calloc(cb_buf_sz, 1);
        JSAMPROW *y_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
        JSAMPROW *cb_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
        JSAMPROW *cr_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
        JSAMPARRAY scanlines[3] = { y_ptrs, cb_ptrs, cr_ptrs };

        int y_row = 0, cb_row = 0;
        while (cinfo.next_scanline < cinfo.image_height) {
            for (int i = 0; i < lines_per_mcu; i++) {
                y_ptrs[i] = y_buf + (size_t)i * y_row_stride;
                cb_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
                cr_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
            }
            for (int i = 0; i < lines_per_mcu && y_row + i < h; i++) {
                int row = y_row + i;
                int copy_w = y_row_stride < w ? y_row_stride : w;
                memcpy(y_ptrs[i], y + (size_t)row * w, copy_w);
                if (copy_w < y_row_stride)
                    memset(y_ptrs[i] + copy_w, 0, y_row_stride - copy_w);
            }
            int cb_lines = cb_samp * DCTSIZE;
            for (int i = 0; i < cb_lines && cb_row + i < ch; i++) {
                int row = cb_row + i;
                int copy_w = cb_row_stride < cw ? cb_row_stride : cw;
                memcpy(cb_ptrs[i], cb + (size_t)row * cw, copy_w);
                if (copy_w < cb_row_stride)
                    memset(cb_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
                memcpy(cr_ptrs[i], cr + (size_t)row * cw, copy_w);
                if (copy_w < cb_row_stride)
                    memset(cr_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
            }
            jpeg_write_raw_data(&cinfo, scanlines, lines_per_mcu);
            y_row += lines_per_mcu;
            cb_row += cb_samp * DCTSIZE;
        }
        free(y_buf); free(cb_buf); free(cr_buf);
        free(y_ptrs); free(cb_ptrs); free(cr_ptrs);
    } else {
        JSAMPROW row_ptrs[1];
        uint8_t *row_buf = g_malloc((size_t)w * 3);
        if (!row_buf) {
            jpeg_destroy_compress(&cinfo);
            g_free(outbuf);
            return NULL;
        }
        while (cinfo.next_scanline < cinfo.image_height) {
            int scanline = (int)cinfo.next_scanline;
            uint8_t *dst = row_buf;
            memcpy(dst, y + (size_t)scanline * w, w);
            dst += w;
            for (int x = 0; x < w; x++) {
                int chr_x = x * cw / w;
                int chr_line = scanline * ch / h;
                dst[x * 2]     = cb[(size_t)chr_line * cw + chr_x];
                dst[x * 2 + 1] = cr[(size_t)chr_line * cw + chr_x];
            }
            row_ptrs[0] = row_buf;
            jpeg_write_scanlines(&cinfo, row_ptrs, 1);
        }
        g_free(row_buf);
    }

    jpeg_finish_compress(&cinfo);
    jpeg_destroy_compress(&cinfo);

    *jpeg_len_out = (size_t)outbuf_sz;
    return outbuf;
}

int compress_delta_jpeg_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: delta_jpeg, 压缩器: JPEG delta)\n");
    return 0;
}

void compress_delta_jpeg_cleanup(void) { }

int compress_delta_jpeg_process(pipe_item_t *item)
{
    const char *filename = get_filename_from_path(item->filepath);
    if (!filename) {
        fprintf(stderr, "[pipe_compress] 无法提取文件名\n");
        return -1;
    }

    if (!item->diff.y_diff || item->diff.y_diff_len == 0) {
        item->diff.compressed = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0] = '\0';
        DPRINTF("[pipe_compress] 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    if (selective_encode_kept_dct(item) != 0) {
        return -1;
    }

    int w = item->image->width;
    int h = item->image->height;
    int cw = item->image->chroma_width;
    int ch = item->image->chroma_height;

    size_t delta_jpeg_len = 0;
    uint8_t *delta_jpeg = jpeg_encode_delta(
        item->diff.y_diff, item->diff.cb_diff, item->diff.cr_diff,
        w, h, cw, ch, &delta_jpeg_len);

    if (!delta_jpeg) {
        fprintf(stderr, "[pipe_compress:dj] JPEG差量编码失败: %s\n", filename);
        return -1;
    }
    DPRINTF("[pipe_compress:dj] JPEG差量编码: %s (%zu bytes)\n", filename, delta_jpeg_len);

    size_t cb_comp_len = 0, cr_comp_len = 0;

    size_t yr_comp_len_s = 0, cbr_comp_len_s = 0, crr_comp_len_s = 0;
    uint8_t *yr_res_comp = NULL, *cbr_res_comp = NULL, *crr_res_comp = NULL;
    if (compress_dct_residuals(item, &yr_res_comp, &yr_comp_len_s,
                               &cbr_res_comp, &cbr_comp_len_s,
                               &crr_res_comp, &crr_comp_len_s) != 0) {
        g_free(delta_jpeg);
        return -1;
    }

    size_t y_comp_len = delta_jpeg_len;
    uint8_t *y_comp = delta_jpeg;
    uint32_t base_path_len = (uint32_t)strlen(item->match_filepath);
    uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);

    size_t header_size = CMP_MAGIC_LEN + 2 + 2 + 2;
    size_t total_len = header_size
                     + 4 + base_path_len
                     + 4 + jhead_len
                     + 12 + 4 + 2
                     + 4 + y_comp_len
                     + 4 + cb_comp_len
                     + 4 + cr_comp_len;

    uint32_t kbmp_len = (uint32_t)item->diff.kept_bitmap_len;
    uint32_t kjpeg_len = (uint32_t)item->diff.kept_jpeg_len;
    uint32_t yr_comp_len = yr_res_comp ? (uint32_t)yr_comp_len_s : 0;
    uint32_t cbr_comp_len = cbr_res_comp ? (uint32_t)cbr_comp_len_s : 0;
    uint32_t crr_comp_len = crr_res_comp ? (uint32_t)crr_comp_len_s : 0;

    total_len += 4 + kbmp_len + 4 + kjpeg_len
               + 4 + yr_comp_len + 4 + cbr_comp_len + 4 + crr_comp_len;

    uint8_t *combined = g_malloc(total_len);
    if (!combined) {
        g_free(delta_jpeg);
        g_free(yr_res_comp); g_free(cbr_res_comp); g_free(crr_res_comp);
        return -1;
    }

    size_t offset = 0;
    write_cmp_header(combined, item, base_path_len, jhead_len, &offset);
    write_cmp_diff_data(combined, y_comp, y_comp_len,
                        NULL, cb_comp_len,
                        NULL, cr_comp_len, &offset);
    write_cmp_selective_data(combined, item, kbmp_len, kjpeg_len,
                            yr_res_comp, yr_comp_len,
                            cbr_res_comp, cbr_comp_len,
                            crr_res_comp, crr_comp_len, &offset);

    g_free(delta_jpeg);
    g_free(yr_res_comp); g_free(cbr_res_comp); g_free(crr_res_comp);

    finalize_compress(item, combined, total_len, filename,
                     base_path_len, jhead_len,
                     y_comp_len, cb_comp_len, cr_comp_len,
                     kbmp_len, kjpeg_len,
                     yr_comp_len, cbr_comp_len, crr_comp_len);
    return 0;
}
