/**
 * compress_adaptive.c - 自适应压缩 (METHOD_ADAPTIVE)
 *
 * 根据 diff 阶段设置的标志, 动态选择压缩方式:
 *
 *   CMP_FLAG_ADAPTIVE_DCT_SUB 已设置:
 *      diff 数据是 int16_t DCT 系数数组 (完整的 DCT 图),
 *      用 zstd 直接压缩三个分量 (同 compress_dct_xor)。
 *     （JPEG 熵编码方案已尝试：
 *       jpeg_encode_dct_to_mem 的 jvirt_barray_control hack 在
 *       非正规 decode 路径创建的系数数组上存在 MCU 边界缺陷，
 *       部分 DCT 系数会被污染。zstd 在此场景更可靠且压缩效果相当。）
 *
 *   CMP_FLAG_ADAPTIVE_DCT_SUB 未设置:
 *      diff 数据是 uint8_t 像素差量 (SIGNED_QUANT 路径),
 *      用 zstd + RLE 压缩 (同 compress_pixel_entropy)。
 */
#include "compress_common.h"
#include "common/selective_common.h"

int compress_adaptive_init(void)
{
    DPRINTF("[compress] 初始化完成 (方法: adaptive)\n");
    return 0;
}

void compress_adaptive_cleanup(void) { }

static int compress_adaptive_dct_sub(pipe_item_t *item, const char *filename)
{
    if (!item->diff.y_diff || item->diff.y_diff_len == 0) {
        item->diff.compressed = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0] = '\0';
        DPRINTF("[pipe_compress] (adaptive/dct_sub) 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    /* 直接 zstd 压缩 int16_t 数组 (同 compress_dct_xor) */
    size_t y_comp_len = 0, cb_comp_len = 0, cr_comp_len = 0;
    uint8_t *y_comp = NULL, *cb_comp = NULL, *cr_comp = NULL;
    y_comp = compress_plane((uint8_t *)item->diff.y_diff, item->diff.y_diff_len, &y_comp_len);
    cb_comp = compress_plane((uint8_t *)item->diff.cb_diff, item->diff.cb_diff_len, &cb_comp_len);
    cr_comp = compress_plane((uint8_t *)item->diff.cr_diff, item->diff.cr_diff_len, &cr_comp_len);

    if (!y_comp || !cb_comp || !cr_comp) {
        g_free(y_comp); g_free(cb_comp); g_free(cr_comp);
        return -1;
    }

    uint32_t base_path_len = (uint32_t)strlen(item->match_filepath);
    uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);

    size_t header_size = CMP_MAGIC_LEN + 2 + 2 + 2;
    size_t total_len = header_size
                     + 4 + base_path_len + 4 + jhead_len + 12 + 4 + 2
                     + 4 + y_comp_len + 4 + cb_comp_len + 4 + cr_comp_len
                     + 4 + 4 + 4 + 4 + 4; /* kept/kept_jpeg/dct_residuals 全为 0 */

    uint8_t *combined = g_malloc(total_len);
    if (!combined) { g_free(y_comp); g_free(cb_comp); g_free(cr_comp); return -1; }

    size_t offset = 0;
    write_cmp_header(combined, item, base_path_len, jhead_len, &offset);
    write_cmp_diff_data(combined, y_comp, y_comp_len, cb_comp, cb_comp_len,
                        cr_comp, cr_comp_len, &offset);
    write_cmp_selective_data(combined, item, 0, 0,
                            NULL, 0, NULL, 0, NULL, 0, &offset);

    g_free(y_comp); g_free(cb_comp); g_free(cr_comp);

    finalize_compress(item, combined, total_len, filename,
                     base_path_len, jhead_len,
                     y_comp_len,
                     cb_comp_len, cr_comp_len,
                     0, 0, 0, 0, 0);
    return 0;
}

static int compress_adaptive_signed_quant(pipe_item_t *item, const char *filename)
{
    if (!item->diff.y_diff || item->diff.y_diff_len == 0) {
        item->diff.compressed = NULL;
        item->diff.compressed_len = 0;
        item->output_path[0] = '\0';
        DPRINTF("[pipe_compress] (adaptive/sq) 新图片, 无需压缩: %s\n", filename);
        return 0;
    }

    if (selective_encode_kept_dct(item) != 0) return -1;

    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    uint8_t *y_rle = NULL, *cb_rle = NULL, *cr_rle = NULL;
    if (rle_encode_all_planes(item, &y_rle, &y_rle_len, &cb_rle, &cb_rle_len,
                              &cr_rle, &cr_rle_len, filename) != 0) return -1;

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

    uint32_t base_path_len = (uint32_t)strlen(item->match_filepath);
    uint32_t jhead_len = (uint32_t)(item->jpeg_head ? item->jpeg_head_len : 0);
    size_t header_size = CMP_MAGIC_LEN + 2 + 2 + 2;
    size_t total_len = header_size
        + 4 + base_path_len + 4 + jhead_len + 12 + 4 + 2
        + 4 + y_comp_len + 4 + cb_comp_len + 4 + cr_comp_len;
    uint32_t kbmp_len = (uint32_t)item->diff.kept_bitmap_len;
    uint32_t kjpeg_len = (uint32_t)item->diff.kept_jpeg_len;
    total_len += 4 + kbmp_len + 4 + kjpeg_len + 4 + 0 + 4 + 0 + 4 + 0;

    uint8_t *combined = g_malloc(total_len);
    if (!combined) { g_free(y_comp); g_free(cb_comp); g_free(cr_comp); return -1; }

    size_t offset = 0;
    write_cmp_header(combined, item, base_path_len, jhead_len, &offset);
    write_cmp_diff_data(combined, y_comp, y_comp_len, cb_comp, cb_comp_len,
                        cr_comp, cr_comp_len, &offset);
    write_cmp_selective_data(combined, item, kbmp_len, kjpeg_len,
                            NULL, 0, NULL, 0, NULL, 0, &offset);
    g_free(y_comp); g_free(cb_comp); g_free(cr_comp);

    finalize_compress(item, combined, total_len, filename,
                     base_path_len, jhead_len,
                     y_comp_len, cb_comp_len, cr_comp_len,
                     kbmp_len, kjpeg_len, 0, 0, 0);
    return 0;
}

int compress_adaptive_process(pipe_item_t *item)
{
    const char *filename = get_filename_from_path(item->filepath);
    if (!filename) { fprintf(stderr, "[pipe_compress] 无法提取文件名\n"); return -1; }
    if (item->diff.flags & CMP_FLAG_ADAPTIVE_DCT_SUB)
        return compress_adaptive_dct_sub(item, filename);
    else
        return compress_adaptive_signed_quant(item, filename);
}
