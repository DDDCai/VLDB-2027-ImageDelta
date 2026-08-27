/**
 * compress_common.c - 压缩模块公共函数 (始终编译)
 *
 * 提供 zstd 压缩器的独立函数，以及解压和游程编解码函数。
 */
#include "compress_common.h"

/* ============================================================
 *  zstd 压缩/解压
 * ============================================================ */

uint8_t *compress_plane_zstd(const uint8_t *src, size_t src_len, size_t *dest_len)
{
    size_t bound = ZSTD_compressBound(src_len);
    uint8_t *buf = g_malloc(bound);
    if (!buf) return NULL;

    size_t out_len = ZSTD_compress(buf, bound, src, src_len, ZSTD_COMPRESS_LEVEL);
    if (ZSTD_isError(out_len)) {
        g_free(buf);
        return NULL;
    }

    *dest_len = out_len;
    return buf;
}

uint8_t *decompress_plane_zstd(const uint8_t *src, size_t src_len, size_t expected_len, size_t *dest_len)
{
    uint8_t *buf = g_malloc(expected_len);
    if (!buf) return NULL;

    size_t out_len = ZSTD_decompress(buf, expected_len, src, src_len);
    if (ZSTD_isError(out_len)) {
        g_free(buf);
        return NULL;
    }

    *dest_len = out_len;
    return buf;
}

/* ============================================================
 *  通用分发: 根据 compress_method_id 选择压缩/解压算法
 * ============================================================ */

/* 当前压缩方法名称 */
const char *compress_name(void)
{
    const method_desc_t *m = method_get_current();
    if (!m) return "unknown";
    switch (m->compress_method_id) {
        case 1: return "zstd";
        default: return "unknown";
    }
}

/* 压缩单个平面 (根据当前方法选择) */
uint8_t *compress_plane(const uint8_t *src, size_t src_len, size_t *dest_len)
{
    return compress_plane_zstd(src, src_len, dest_len);
}

uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                               size_t expected_len, int method,
                               size_t *dest_len)
{
    (void)method;
    /* method 1 (zstd); 解压统一走 zstd */
    return decompress_plane_zstd(src, src_len, expected_len, dest_len);
}

/* ============================================================
 *  游程编码/解码
 * ============================================================ */

uint8_t *rle_encode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len)
{
    if (!src || src_len == 0) {
        *dest_len = 0;
        return g_malloc0(1);
    }

    size_t max_len = src_len * 2;
    uint8_t *dest = g_malloc(max_len);
    if (!dest) return NULL;

    size_t dest_idx = 0;
    size_t i = 0;

    while (i < src_len) {
        if (src[i] != 0) {
            dest[dest_idx++] = src[i++];
        } else {
            size_t zero_start = i;
            while (i < src_len && src[i] == 0) {
                i++;
            }
            size_t zero_len = i - zero_start;

            dest[dest_idx++] = 0;

            while (zero_len > 0) {
                uint8_t len_byte = (zero_len > 255) ? 255 : (uint8_t)zero_len;
                dest[dest_idx++] = len_byte;
                zero_len -= len_byte;
                /* 若 len_byte==255 且 zero_len 归零, 写 [0] 终止标记,
                 * 防止解码器误把后续非零数据字节当计数 */
                if (len_byte == 255 && zero_len == 0)
                    dest[dest_idx++] = 0;
            }
        }
    }

    uint8_t *result = g_realloc(dest, dest_idx);
    *dest_len = dest_idx;
    return result ? result : dest;
}

uint8_t *rle_decode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len)
{
    if (!src || src_len == 0) {
        *dest_len = 0;
        return g_malloc0(1);
    }

    size_t max_len = src_len * 255;
    uint8_t *dest = g_malloc(max_len);
    if (!dest) return NULL;

    size_t dest_idx = 0;
    size_t i = 0;

    while (i < src_len) {
        if (src[i] != 0) {
            if (dest_idx >= max_len) {
                max_len *= 2;
                uint8_t *new_dest = g_realloc(dest, max_len);
                if (!new_dest) { g_free(dest); return NULL; }
                dest = new_dest;
            }
            dest[dest_idx++] = src[i++];
        } else {
            i++;
            size_t zero_len = 0;
            while (i < src_len) {
                zero_len += src[i];
                i++;
                if (src[i-1] < 255) break;
                /* count==255: 检查下一字节是否为 [0] 终止标记 */
                if (i < src_len && src[i] == 0) { i++; break; }
            }

            if (dest_idx + zero_len > max_len) {
                max_len = (dest_idx + zero_len) * 2;
                uint8_t *new_dest = g_realloc(dest, max_len);
                if (!new_dest) { g_free(dest); return NULL; }
                dest = new_dest;
            }
            memset(dest + dest_idx, 0, zero_len);
            dest_idx += zero_len;
        }
    }

    uint8_t *result = g_realloc(dest, dest_idx);
    *dest_len = dest_idx;
    return result ? result : dest;
}

/* ============================================================
 *  对三个平面进行游程编码 (公共函数)
 * ============================================================ */

int rle_encode_all_planes(pipe_item_t *item,
                          uint8_t **y_rle_out, size_t *y_rle_len_out,
                          uint8_t **cb_rle_out, size_t *cb_rle_len_out,
                          uint8_t **cr_rle_out, size_t *cr_rle_len_out,
                          const char *filename)
{
    *y_rle_out = rle_encode_zeros((const uint8_t *)item->diff.y_diff, item->diff.y_diff_len, y_rle_len_out);
    *cb_rle_out = rle_encode_zeros((const uint8_t *)item->diff.cb_diff, item->diff.cb_diff_len, cb_rle_len_out);
    *cr_rle_out = rle_encode_zeros((const uint8_t *)item->diff.cr_diff, item->diff.cr_diff_len, cr_rle_len_out);

    if (!*y_rle_out || !*cb_rle_out || !*cr_rle_out) {
        fprintf(stderr, "[pipe_compress] 游程编码失败: %s\n", filename);
        g_free(*y_rle_out); g_free(*cb_rle_out); g_free(*cr_rle_out);
        return -1;
    }

    DPRINTF("[pipe_compress] 游程编码完成: Y %zu->%zu (%.1f%%), Cb %zu->%zu (%.1f%%), Cr %zu->%zu (%.1f%%)\n",
           item->diff.y_diff_len, *y_rle_len_out, 100.0 * *y_rle_len_out / item->diff.y_diff_len,
           item->diff.cb_diff_len, *cb_rle_len_out, 100.0 * *cb_rle_len_out / item->diff.cb_diff_len,
           item->diff.cr_diff_len, *cr_rle_len_out, 100.0 * *cr_rle_len_out / item->diff.cr_diff_len);

    return 0;
}
