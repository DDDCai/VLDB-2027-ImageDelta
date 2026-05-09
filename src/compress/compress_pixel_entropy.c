/**
 * compress_pixel_entropy.c - METHOD_PIXEL_ENTROPY: 选择性像素(熵值判定) + RLE + zstd
 */
#include "compress_common.h"
#include <jpeglib.h>
#include "common/image_utils.h"

/**
 * selective_encode_kept_dct - 编码保留区域的 DCT 块为 JPEG
 * (仅当 kept_count > 0 时执行, 否则无操作)
 */
static int selective_encode_kept_dct(pipe_item_t *item)
{
    if (item->diff.kept_count > 0 && item->dct && item->jpeg_head) {
        int grid = item->diff.grid_size;
        int sg_y_cols  = item->diff.sg_cols[0], sg_y_rows  = item->diff.sg_rows[0];
        int sg_cb_cols = item->diff.sg_cols[1], sg_cb_rows = item->diff.sg_rows[1];

        size_t bmp_y_len  = ((size_t)sg_y_cols * sg_y_rows + 7) / 8;
        size_t bmp_cb_len = ((size_t)sg_cb_cols * sg_cb_rows + 7) / 8;

        uint8_t *bmp_y  = item->diff.kept_bitmap;
        uint8_t *bmp_cb = bmp_y + bmp_y_len;
        uint8_t *bmp_cr = bmp_cb + bmp_cb_len;

        const uint8_t *kept_bmps[3] = { bmp_y, bmp_cb, bmp_cr };

        uint8_t *kept_jpeg = NULL;
        size_t kept_jpeg_len = 0;
        if (jpeg_encode_dct_to_mem(item->dct, item->jpeg_head, item->jpeg_head_len,
                                  kept_bmps, item->diff.sg_cols, item->diff.sg_rows, grid,
                                  0, /* include_header = 0 */
                                  &kept_jpeg, &kept_jpeg_len) != 0) {
            fprintf(stderr, "[pipe_compress:sel] 保留DCT块JPEG编码失败: %s\n",
                    get_filename_from_path(item->filepath));
            return -1;
        }
        item->diff.kept_jpeg     = kept_jpeg;
        item->diff.kept_jpeg_len = kept_jpeg_len;
        DPRINTF("[pipe_compress:sel] 保留DCT块JPEG扫描数据编码完成: %s (%zu bytes)\n",
                get_filename_from_path(item->filepath), kept_jpeg_len);
    }
    return 0;
}

/**
 * compress_dct_residuals - 压缩 DCT 残差
 * (仅 selective/entropy 方法有残差数据, 其他方法长度为 0)
 */
static int compress_dct_residuals(pipe_item_t *item,
                                  uint8_t **yr_res_comp_out, size_t *yr_comp_len_out,
                                  uint8_t **cbr_res_comp_out, size_t *cbr_comp_len_out,
                                  uint8_t **crr_res_comp_out, size_t *crr_comp_len_out)
{
    *yr_res_comp_out = NULL;
    *cbr_res_comp_out = NULL;
    *crr_res_comp_out = NULL;
    *yr_comp_len_out = 0;
    *cbr_comp_len_out = 0;
    *crr_comp_len_out = 0;

    /* Y 分量: 紧凑存储, 只保留非 kept 块 */
    if (item->diff.y_dct_res && item->diff.y_dct_res_len > 0 && item->diff.kept_bitmap) {
        int bw = item->dct->blocks_w[0], bh = item->dct->blocks_h[0];
        int grid = item->diff.grid_size;
        int sg_cols = item->diff.sg_cols[0], sg_rows = item->diff.sg_rows[0];
        int blocks_per_sg = grid / DCTSIZE;
        size_t bmp_y_len = ((size_t)sg_cols * sg_rows + 7) / 8;
        uint8_t *bmp_y = item->diff.kept_bitmap;

        int non_kept_blocks = 0;
        for (int by = 0; by < bh; by++) {
            for (int bx = 0; bx < bw; bx++) {
                int sgx = bx / blocks_per_sg, sgy = by / blocks_per_sg;
                int sg_idx = sgy * sg_cols + sgx;
                if (sg_idx / 8 < (int)bmp_y_len &&
                    !(bmp_y[sg_idx / 8] & (1 << (sg_idx % 8))))
                    non_kept_blocks++;
            }
        }

        size_t y_compact_count = (size_t)non_kept_blocks * 64;
        if (y_compact_count > 0) {
            int16_t *y_compact = g_malloc(y_compact_count * sizeof(int16_t));
            if (y_compact) {
                int16_t *dst = y_compact;
                for (int by = 0; by < bh; by++) {
                    for (int bx = 0; bx < bw; bx++) {
                        int sgx = bx / blocks_per_sg, sgy = by / blocks_per_sg;
                        int sg_idx = sgy * sg_cols + sgx;
                        if (sg_idx / 8 < (int)bmp_y_len &&
                            !(bmp_y[sg_idx / 8] & (1 << (sg_idx % 8)))) {
                            int16_t *src = &item->diff.y_dct_res[((size_t)by * bw + bx) * 64];
                            memcpy(dst, src, 64 * sizeof(int16_t));
                            dst += 64;
                        }
                    }
                }
                *yr_res_comp_out = compress_plane((const uint8_t *)y_compact,
                                                   y_compact_count * sizeof(int16_t), yr_comp_len_out);
                g_free(y_compact);
            } else {
                *yr_res_comp_out = compress_plane((const uint8_t *)item->diff.y_dct_res,
                                                   item->diff.y_dct_res_len, yr_comp_len_out);
            }
        }
    } else if (item->diff.y_dct_res && item->diff.y_dct_res_len > 0) {
        *yr_res_comp_out = compress_plane((const uint8_t *)item->diff.y_dct_res,
                                           item->diff.y_dct_res_len, yr_comp_len_out);
    }

    if (item->diff.cb_dct_res && item->diff.cb_dct_res_len > 0) {
        *cbr_res_comp_out = compress_plane((const uint8_t *)item->diff.cb_dct_res,
                                           item->diff.cb_dct_res_len, cbr_comp_len_out);
    }
    if (item->diff.cr_dct_res && item->diff.cr_dct_res_len > 0) {
        *crr_res_comp_out = compress_plane((const uint8_t *)item->diff.cr_dct_res,
                                           item->diff.cr_dct_res_len, crr_comp_len_out);
    }
    return 0;
}

int compress_pixel_entropy_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: pixel_entropy, 压缩器: zstd)\n");
    return 0;
}

void compress_pixel_entropy_cleanup(void) { }

/**
 * compress_pixel_entropy_process - METHOD_PIXEL_ENTROPY: RLE+zstd with DCT residuals
 */
int compress_pixel_entropy_process(pipe_item_t *item)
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

    /* 编码保留区域的DCT块 */
    if (selective_encode_kept_dct(item) != 0) {
        return -1;
    }

    /* RLE编码差量数据 */
    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    uint8_t *y_rle = NULL, *cb_rle = NULL, *cr_rle = NULL;
    if (rle_encode_all_planes(item, &y_rle, &y_rle_len, &cb_rle, &cb_rle_len,
                              &cr_rle, &cr_rle_len, filename) != 0) {
        return -1;
    }

    /* zstd压缩三个平面 */
    size_t y_comp_len = 0, cb_comp_len = 0, cr_comp_len = 0;
    uint8_t *y_comp = NULL, *cb_comp = NULL, *cr_comp = NULL;
    y_comp = compress_plane(y_rle, y_rle_len, &y_comp_len);
    cb_comp = compress_plane(cb_rle, cb_rle_len, &cb_comp_len);
    cr_comp = compress_plane(cr_rle, cr_rle_len, &cr_comp_len);
    g_free(y_rle); g_free(cb_rle); g_free(cr_rle);

    if (!y_comp || !cb_comp || !cr_comp) {
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        return -1;
    }

    /* 压缩DCT残差 */
    size_t yr_comp_len_s = 0, cbr_comp_len_s = 0, crr_comp_len_s = 0;
    uint8_t *yr_res_comp = NULL, *cbr_res_comp = NULL, *crr_res_comp = NULL;
    if (compress_dct_residuals(item, &yr_res_comp, &yr_comp_len_s,
                               &cbr_res_comp, &cbr_comp_len_s,
                               &crr_res_comp, &crr_comp_len_s) != 0) {
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        return -1;
    }

    /* 组装cmp文件 */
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
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        g_free(yr_res_comp); g_free(cbr_res_comp); g_free(crr_res_comp);
        return -1;
    }

    size_t offset = 0;
    write_cmp_header(combined, item, base_path_len, jhead_len, &offset);
    write_cmp_diff_data(combined, y_comp, y_comp_len, cb_comp, cb_comp_len,
                        cr_comp, cr_comp_len, &offset);
    write_cmp_selective_data(combined, item, kbmp_len, kjpeg_len,
                            yr_res_comp, yr_comp_len,
                            cbr_res_comp, cbr_comp_len,
                            crr_res_comp, crr_comp_len, &offset);

    g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
    g_free(yr_res_comp); g_free(cbr_res_comp); g_free(crr_res_comp);

    finalize_compress(item, combined, total_len, filename,
                     base_path_len, jhead_len,
                     y_comp_len, cb_comp_len, cr_comp_len,
                     kbmp_len, kjpeg_len,
                     yr_comp_len, cbr_comp_len, crr_comp_len);
    return 0;
}
