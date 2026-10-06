/**
 * compress_common.c - 压缩模块公共函数 (始终编译)
 *
 * 提供 zstd 压缩器的独立函数，以及解压和游程编解码函数。
 * 另提供 --jxl-base 模式的 base 图 JPEG-XL 压缩 (compress_base_jxl)。
 */
#include <stdio.h>
#include <string.h>
#include "compress_common.h"
#include "common/jxl_codec.h"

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
 *  base 图 JPEG-XL 压缩 (--jxl-base, 见 compress_common.h)
 * ============================================================ */

int compress_base_jxl(pipe_item_t *item, const char *filename)
{
    /* 默认输出形态: 与"base 不处理"一致 (compressed=NULL), 任一环节
     * 失败即保持该状态, write 阶段按原图保留 */
    item->diff.compressed = NULL;
    item->diff.compressed_len = 0;
    item->output_path[0] = '\0';

    /* compress 阶段原始字节已释放 (dct_decode 后 raw_data 置空),
     * 从输入目录重读原图。必须用原始文件字节: JXL 的 JPEG 重建信息
     * 只对送入的字节流逐字节成立, 差量恢复与 base_path 链都依赖它 */
    size_t jpg_len = 0;
    uint8_t *jpg = jxl_read_file(item->filepath, &jpg_len);
    if (!jpg) {
        fprintf(stderr, "[pipe_compress] base 原图读取失败, 回退原图保留: %s\n",
                filename);
        return 0;
    }

    uint8_t *jxl = NULL;
    size_t jxl_len = 0;
    int rc = jxl_encode_jpeg(jpg, jpg_len, &jxl, &jxl_len);
    g_free(jpg);
    if (rc != 0) {
        fprintf(stderr, "[pipe_compress] base JXL 编码失败, 回退原图保留: %s\n",
                filename);
        return 0;
    }

    item->diff.compressed     = jxl;
    item->diff.compressed_len = jxl_len;
    item->base_jxl            = 1;

    /* 输出路径: rel_path 扩展名 → .jxl (保留子目录结构, 同 .cmp 规则) */
    {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path : filename;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(item->output_path, base, blen);
        memcpy(item->output_path + blen, ".jxl", 5);  /* 含 '\0' */
    }

    DPRINTF("[pipe_compress] base JXL 压缩完成: %s (原图 %zu → jxl %zu bytes)\n",
            filename, item->orig_jpg_size, jxl_len);
    return 0;
}

/**
 * compress_base_jpegls - base 图 (无差量) 的 JPEG-LS 压缩 (--base-codec jpegls)
 *
 * 与 jxl 不同, .jls 位流在 search 阶段的 base 往返中已经产出 (item->
 * jls_bitstream, 保证产物与 item_table 中的恢复像素逐位对应), 此处仅
 * 转移所有权并置标记, 不做任何二次编码。往返失败 (缓存为空) 时保持
 * compressed=NULL, write 按原图保留 (与 compress_base_jxl 失败路径同
 * 口径)。
 */
int compress_base_jpegls(pipe_item_t *item, const char *filename)
{
    /* 默认输出形态: 与"base 不处理"一致 (compressed=NULL), 任一环节
     * 失败即保持该状态, write 阶段按原图保留 */
    item->diff.compressed = NULL;
    item->diff.compressed_len = 0;
    item->output_path[0] = '\0';

    if (!item->jls_bitstream || item->jls_bitstream_len == 0) {
        DPRINTF("[pipe_compress] base jpegls 位流缺失 (往返失败), 原图保留: %s\n",
                filename);
        return 0;
    }

    /* 所有权转移: 位流缓存 → diff.compressed (pipe_item_destroy 的
     * jls_bitstream 兜底释放因此不再触发) */
    item->diff.compressed     = item->jls_bitstream;
    item->diff.compressed_len = item->jls_bitstream_len;
    item->jls_bitstream       = NULL;
    item->jls_bitstream_len   = 0;
    item->base_jpegls         = 1;

    /* 输出路径: rel_path 扩展名 → .jls (保留子目录结构, 同 .jxl 规则) */
    {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path : filename;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(item->output_path, base, blen);
        memcpy(item->output_path + blen, ".jls", 5);  /* 含 '\0' */
    }

    DPRINTF("[pipe_compress] base JPEG-LS 压缩完成 (复用往返位流): %s (原图 %zu → jls %zu bytes)\n",
            filename, item->orig_jpg_size, item->diff.compressed_len);
    return 0;
}
