/**
 * compress_dct_xor.c - METHOD_DCT_XOR: DCT域XOR + zstd (无RLE)
 */
#include "compress_common.h"
#include <jpeglib.h>
#include "common/image_utils.h"

int compress_dct_xor_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: dct_xor, 压缩器: zstd)\n");
    return 0;
}

void compress_dct_xor_cleanup(void) { }

/**
 * compress_dct_xor_process - METHOD_DCT_XOR: zstd only (no RLE)
 */
int compress_dct_xor_process(pipe_item_t *item)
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

    /* 直接压缩，不使用RLE */
    size_t y_comp_len = 0, cb_comp_len = 0, cr_comp_len = 0;
    uint8_t *y_comp = NULL, *cb_comp = NULL, *cr_comp = NULL;
    y_comp = compress_plane((uint8_t *)item->diff.y_diff, item->diff.y_diff_len, &y_comp_len);
    cb_comp = compress_plane((uint8_t *)item->diff.cb_diff, item->diff.cb_diff_len, &cb_comp_len);
    cr_comp = compress_plane((uint8_t *)item->diff.cr_diff, item->diff.cr_diff_len, &cr_comp_len);

    if (!y_comp || !cb_comp || !cr_comp) {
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
    uint32_t yr_comp_len = 0, cbr_comp_len = 0, crr_comp_len = 0;

    total_len += 4 + kbmp_len + 4 + kjpeg_len
               + 4 + yr_comp_len + 4 + cbr_comp_len + 4 + crr_comp_len;

    uint8_t *combined = g_malloc(total_len);
    if (!combined) {
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        return -1;
    }

    size_t offset = 0;
    write_cmp_header(combined, item, base_path_len, jhead_len, &offset);
    write_cmp_diff_data(combined, y_comp, y_comp_len, cb_comp, cb_comp_len,
                        cr_comp, cr_comp_len, &offset);
    write_cmp_selective_data(combined, item, kbmp_len, kjpeg_len,
                            NULL, yr_comp_len, NULL, cbr_comp_len, NULL, crr_comp_len, &offset);

    g_free(y_comp); g_free(cb_comp); g_free(cr_comp);

    finalize_compress(item, combined, total_len, filename,
                     base_path_len, jhead_len,
                     y_comp_len, cb_comp_len, cr_comp_len,
                     kbmp_len, kjpeg_len,
                     yr_comp_len, cbr_comp_len, crr_comp_len);
    return 0;
}
