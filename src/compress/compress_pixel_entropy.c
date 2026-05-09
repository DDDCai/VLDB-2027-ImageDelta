/**
 * compress_pixel_entropy.c - METHOD_PIXEL_ENTROPY: 选择性像素(熵值判定) + RLE + zstd
 */
#include "compress_common.h"
#include <jpeglib.h>
#include "common/image_utils.h"
#include "common/selective_common.h"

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
