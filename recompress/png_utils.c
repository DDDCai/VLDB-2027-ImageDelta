/**
 * png_utils.c - PNG 解码工具 (libpng)
 *
 * PNG 模式 (recompress --png) 用: 把 .png 文件解码为 8-bit RGB 像素
 * (w*h*3 连续存储), 供 DLPR/MLIC 等以 RGB 为输入的模型直接压缩。
 *
 * 输入兼容所有常见 PNG 变体 (经 libpng 内置变换归一化):
 *   - 颜色类型: 灰度 / 真彩 / 调色板 / 带 alpha (tRNS 透明色展开后去除)
 *   - 位深: 16-bit 截断为高 8 位 (8-bit 以下经 EXPAND 扩展为 8-bit)
 *   - interlace (Adam7): png_read_png 自动处理
 *
 * 语义对齐 PIL Image.convert('RGB'): 丢弃 alpha 通道, 灰度复制到三通道。
 */
#include <stdlib.h>
#include <string.h>
#include <png.h>
#include "recompress.h"

/* 内存数据源 */
typedef struct {
    const uint8_t *data;
    size_t         len;
    size_t         pos;
} png_mem_reader_t;

static void png_mem_read(png_structp png, png_bytep out, png_size_t n)
{
    png_mem_reader_t *r = (png_mem_reader_t *)png_get_io_ptr(png);
    if (!r || r->pos + n > r->len) {
        png_error(png, "PNG data truncated");
        return;
    }
    memcpy(out, r->data + r->pos, n);
    r->pos += n;
}

int png_decode_to_rgb(const uint8_t *data, size_t data_len,
                      uint8_t **rgb_out, int *w_out, int *h_out)
{
    if (!data || data_len < 8 || !rgb_out || !w_out || !h_out)
        return -1;
    if (!is_png_bytes(data, data_len))
        return -1;

    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING,
                                             NULL, NULL, NULL);
    if (!png) return -1;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, NULL, NULL);
        return -1;
    }

    uint8_t *rgb = NULL;

    /* libpng 错误处理: 任一致命错误 longjmp 到此, 清理后按失败返回 */
    if (setjmp(png_jmpbuf(png))) {
        free(rgb);
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }

    png_mem_reader_t rd = { data, data_len, 8 /* 签名已校验, 跳过 */ };
    png_set_read_fn(png, &rd, png_mem_read);
    png_set_sig_bytes(png, 8);

    /* 归一化变换: 调色板/低位深/tRNS 展开 -> 16-bit 截 8-bit -> 去 alpha
     * (png_read_png 内部自动处理 interlace) */
    png_read_png(png, info,
                 PNG_TRANSFORM_EXPAND | PNG_TRANSFORM_STRIP_16 |
                 PNG_TRANSFORM_STRIP_ALPHA,
                 NULL);

    png_uint_32 w = png_get_image_width(png, info);
    png_uint_32 h = png_get_image_height(png, info);
    int channels = png_get_channels(png, info);
    int depth    = png_get_bit_depth(png, info);

    if (w == 0 || h == 0 || (channels != 1 && channels != 3) || depth != 8) {
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }

    png_bytep *rows = png_get_rows(png, info);
    if (!rows) {
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }

    rgb = malloc((size_t)w * h * 3);
    if (!rgb) {
        png_destroy_read_struct(&png, &info, NULL);
        return -1;
    }

    for (png_uint_32 y = 0; y < h; y++) {
        const uint8_t *src = rows[y];
        uint8_t *dst = rgb + (size_t)y * w * 3;
        if (channels == 3) {
            memcpy(dst, src, (size_t)w * 3);
        } else {
            /* 灰度 -> RGB 三通道复制 (与 libjpeg 灰度->RGB 同语义) */
            for (png_uint_32 x = 0; x < w; x++) {
                dst[x * 3 + 0] = src[x];
                dst[x * 3 + 1] = src[x];
                dst[x * 3 + 2] = src[x];
            }
        }
    }

    png_destroy_read_struct(&png, &info, NULL);

    *rgb_out = rgb;
    *w_out   = (int)w;
    *h_out   = (int)h;
    return 0;
}
