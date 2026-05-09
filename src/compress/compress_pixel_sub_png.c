/**
 * compress_pixel_sub_png.c - METHOD_PIXEL_SUB_PNG: 像素减法 + PNG_pred + zstd (无RLE)
 */
#include "compress_common.h"
#include <jpeglib.h>
#include "common/image_utils.h"

int compress_pixel_sub_png_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: pixel_sub_png, 压缩器: PNG_pred+zstd)\n");
    return 0;
}

void compress_pixel_sub_png_cleanup(void) { }

/**
 * compress_pixel_sub_png_process - METHOD_PIXEL_SUB_PNG: PNG_pred+zstd (no RLE)
 */
int compress_pixel_sub_png_process(pipe_item_t *item)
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

    /* 获取2D尺寸信息 */
    int y_w = 0, y_h = 0, c_w = 0, c_h = 0;
    if (item->image) {
        y_w = item->image->width;
        y_h = item->image->height;
        c_w = item->image->chroma_width;
        c_h = item->image->chroma_height;

        if (y_w > 0 && y_h > 0 && (size_t)y_w * y_h != item->diff.y_diff_len) {
            y_w = (int)item->diff.y_diff_len;
            y_h = 1;
        }
        if (c_w > 0 && c_h > 0 && (size_t)c_w * c_h != item->diff.cb_diff_len) {
            c_w = (int)item->diff.cb_diff_len;
            c_h = 1;
        }
    }

    /* PNG_pred+zstd压缩（无RLE） */
    size_t y_comp_len = 0, cb_comp_len = 0, cr_comp_len = 0;
    uint8_t *y_comp = NULL, *cb_comp = NULL, *cr_comp = NULL;
    y_comp = png_pred_compress_plane((uint8_t *)item->diff.y_diff,
                                     item->diff.y_diff_len, y_w, y_h, &y_comp_len);
    cb_comp = png_pred_compress_plane((uint8_t *)item->diff.cb_diff,
                                      item->diff.cb_diff_len, c_w, c_h, &cb_comp_len);
    cr_comp = png_pred_compress_plane((uint8_t *)item->diff.cr_diff,
                                      item->diff.cr_diff_len, c_w, c_h, &cr_comp_len);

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
