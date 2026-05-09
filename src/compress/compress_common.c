/**
 * compress_common.c - 压缩模块公共函数 (始终编译)
 *
 * 提供 zstd / zlib / png_pred 三种压缩器的独立函数，
 * 以及解压和游程编解码函数。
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
 *  zlib 压缩/解压
 * ============================================================ */

uint8_t *compress_plane_zlib(const uint8_t *src, size_t src_len, size_t *dest_len)
{
    uLong bound = compressBound((uLong)src_len);
    uint8_t *buf = g_malloc(bound);
    if (!buf) return NULL;

    uLong out_len = bound;
    int ret = compress(buf, &out_len, (const Bytef *)src, (uLong)src_len);
    if (ret != Z_OK) {
        g_free(buf);
        return NULL;
    }

    *dest_len = (size_t)out_len;
    return buf;
}

uint8_t *decompress_plane_zlib(const uint8_t *src, size_t src_len, size_t expected_len, size_t *dest_len)
{
    uLong out_len = (uLong)expected_len;
    uint8_t *buf = g_malloc(out_len);
    if (!buf) return NULL;

    int ret = uncompress(buf, &out_len, (const Bytef *)src, (uLong)src_len);
    if (ret != Z_OK) {
        g_free(buf);
        return NULL;
    }

    *dest_len = (size_t)out_len;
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
        case 0: return "zlib";
        case 1: return "zstd";
        case 2: return "png_pred+zstd";
        default: return "unknown";
    }
}

/* 压缩单个平面 (根据当前方法选择) */
uint8_t *compress_plane(const uint8_t *src, size_t src_len, size_t *dest_len)
{
    const method_desc_t *m = method_get_current();
    if (!m) return NULL;
    switch (m->compress_method_id) {
        case 0: return compress_plane_zlib(src, src_len, dest_len);
        case 1: return compress_plane_zstd(src, src_len, dest_len);
        case 2: return compress_plane_zstd(src, src_len, dest_len);  /* PNG pred 内部处理 */
        default: return compress_plane_zstd(src, src_len, dest_len);
    }
}

uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len,
                               size_t expected_len, int method,
                               size_t *dest_len)
{
    if (method == 0) {
        return decompress_plane_zlib(src, src_len, expected_len, dest_len);
    } else {
        /* method 1 (zstd) 和 method 2 (PNG_pred+zstd) 都先用 zstd 解压
         * method 2 的调用者需要后续使用 png_pred_decompress_plane 进行逆向滤波 */
        return decompress_plane_zstd(src, src_len, expected_len, dest_len);
    }
}

/* ============================================================
 *  PNG 预测滤波 + zstd (用于像素域差量)
 * ============================================================ */

#define PNG_FILTER_NONE    0
#define PNG_FILTER_SUB     1
#define PNG_FILTER_UP      2
#define PNG_FILTER_AVERAGE 3
#define PNG_FILTER_PAETH   4
#define PNG_FILTER_COUNT   5

static inline uint8_t paeth_predictor(uint8_t a, uint8_t b, uint8_t c)
{
    int p = (int)a + (int)b - (int)c;
    int pa = abs(p - (int)a);
    int pb = abs(p - (int)b);
    int pc = abs(p - (int)c);
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static void png_filter_row(uint8_t *out, int filter,
                           const uint8_t *row, const uint8_t *prev_row,
                           size_t row_bytes)
{
    size_t i;
    switch (filter) {
    case PNG_FILTER_NONE:
        memcpy(out, row, row_bytes);
        break;
    case PNG_FILTER_SUB:
        out[0] = row[0];
        for (i = 1; i < row_bytes; i++)
            out[i] = row[i] - row[i - 1];
        break;
    case PNG_FILTER_UP:
        if (prev_row) {
            for (i = 0; i < row_bytes; i++)
                out[i] = row[i] - prev_row[i];
        } else {
            memcpy(out, row, row_bytes);
        }
        break;
    case PNG_FILTER_AVERAGE:
        for (i = 0; i < row_bytes; i++) {
            uint8_t a = (i > 0) ? row[i - 1] : 0;
            uint8_t b = prev_row ? prev_row[i] : 0;
            out[i] = row[i] - ((a + b) >> 1);
        }
        break;
    case PNG_FILTER_PAETH:
        for (i = 0; i < row_bytes; i++) {
            uint8_t a = (i > 0) ? row[i - 1] : 0;
            uint8_t b = prev_row ? prev_row[i] : 0;
            uint8_t c = (i > 0 && prev_row) ? prev_row[i - 1] : 0;
            out[i] = row[i] - paeth_predictor(a, b, c);
        }
        break;
    }
}

static uint64_t row_sum_abs(const uint8_t *row, size_t len)
{
    uint64_t sum = 0;
    for (size_t i = 0; i < len; i++)
        sum += (uint64_t)row[i];
    return sum;
}

uint8_t *png_pred_compress_plane(const uint8_t *src, size_t src_len,
                                int width, int height,
                                size_t *dest_len)
{
    if (width <= 0 || height <= 0 || src_len == 0) {
        *dest_len = 0;
        return NULL;
    }

    size_t row_bytes = (size_t)width;
    size_t filtered_len = (size_t)height * (1 + row_bytes);
    uint8_t *filtered = g_malloc(filtered_len);
    if (!filtered) return NULL;

    uint8_t *try_buf[PNG_FILTER_COUNT];
    for (int f = 0; f < PNG_FILTER_COUNT; f++) {
        try_buf[f] = g_malloc(row_bytes);
    }

    const uint8_t *prev_row = NULL;
    size_t out_offset = 0;

    for (int y = 0; y < height; y++) {
        const uint8_t *cur_row = src + (size_t)y * row_bytes;

        int best_filter = PNG_FILTER_NONE;
        uint64_t best_sav = UINT64_MAX;

        for (int f = 0; f < PNG_FILTER_COUNT; f++) {
            png_filter_row(try_buf[f], f, cur_row, prev_row, row_bytes);
            uint64_t sav = row_sum_abs(try_buf[f], row_bytes);
            if (sav < best_sav) {
                best_sav = sav;
                best_filter = f;
            }
        }

        filtered[out_offset++] = (uint8_t)best_filter;
        memcpy(filtered + out_offset, try_buf[best_filter], row_bytes);
        out_offset += row_bytes;

        prev_row = cur_row;
    }

    for (int f = 0; f < PNG_FILTER_COUNT; f++) {
        g_free(try_buf[f]);
    }

    size_t bound = ZSTD_compressBound(filtered_len);
    uint8_t *compressed = g_malloc(bound);
    if (!compressed) {
        g_free(filtered);
        return NULL;
    }

    size_t out_len = ZSTD_compress(compressed, bound, filtered, filtered_len, ZSTD_COMPRESS_LEVEL);
    g_free(filtered);

    if (ZSTD_isError(out_len)) {
        g_free(compressed);
        return NULL;
    }

    *dest_len = out_len;
    return compressed;
}

/* PNG 预测滤波的逆向操作 */
static void png_unfilter_row(uint8_t *out, int filter,
                            const uint8_t *row, const uint8_t *prev_row,
                            size_t row_bytes)
{
    size_t i;
    switch (filter) {
    case PNG_FILTER_NONE:
        memcpy(out, row, row_bytes);
        break;
    case PNG_FILTER_SUB:
        out[0] = row[0];
        for (i = 1; i < row_bytes; i++)
            out[i] = row[i] + out[i - 1];
        break;
    case PNG_FILTER_UP:
        if (prev_row) {
            for (i = 0; i < row_bytes; i++)
                out[i] = row[i] + prev_row[i];
        } else {
            memcpy(out, row, row_bytes);
        }
        break;
    case PNG_FILTER_AVERAGE:
        for (i = 0; i < row_bytes; i++) {
            uint8_t a = (i > 0) ? out[i - 1] : 0;
            uint8_t b = prev_row ? prev_row[i] : 0;
            out[i] = row[i] + ((a + b) >> 1);
        }
        break;
    case PNG_FILTER_PAETH:
        for (i = 0; i < row_bytes; i++) {
            uint8_t a = (i > 0) ? out[i - 1] : 0;
            uint8_t b = prev_row ? prev_row[i] : 0;
            uint8_t c = (i > 0 && prev_row) ? prev_row[i - 1] : 0;
            out[i] = row[i] + paeth_predictor(a, b, c);
        }
        break;
    }
}

uint8_t *png_pred_decompress_plane(const uint8_t *src, size_t src_len,
                                   int width, int height,
                                   size_t *dest_len)
{
    if (width <= 0 || height <= 0 || src_len == 0) {
        *dest_len = 0;
        return NULL;
    }

    /* 逆向 PNG 预测滤波：先计算预期的滤波后数据长度 */
    size_t row_bytes = (size_t)width;
    size_t expected_filtered_len = (size_t)height * (1 + row_bytes);

    /* 先用 zstd 解压 */
    uint8_t *filtered = g_malloc(expected_filtered_len);
    if (!filtered) return NULL;

    size_t actual_filtered_len = ZSTD_decompress(filtered, expected_filtered_len, src, src_len);
    if (ZSTD_isError(actual_filtered_len)) {
        g_free(filtered);
        return NULL;
    }

    if (actual_filtered_len != expected_filtered_len) {
        fprintf(stderr, "[png_pred_decompress] 滤波数据长度不匹配: 期望 %zu, 实际 %zu\n",
               expected_filtered_len, actual_filtered_len);
        g_free(filtered);
        return NULL;
    }

    uint8_t *out = g_malloc((size_t)width * height);
    if (!out) {
        g_free(filtered);
        return NULL;
    }

    const uint8_t *prev_row = NULL;
    size_t src_offset = 0;

    for (int y = 0; y < height; y++) {
        int filter = filtered[src_offset++];
        const uint8_t *filtered_row = filtered + src_offset;
        uint8_t *out_row = out + (size_t)y * row_bytes;

        png_unfilter_row(out_row, filter, filtered_row, prev_row, row_bytes);

        src_offset += row_bytes;
        prev_row = out_row;
    }

    g_free(filtered);
    *dest_len = (size_t)width * height;
    return out;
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
