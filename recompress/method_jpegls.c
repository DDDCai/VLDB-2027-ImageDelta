/**
 * method_jpegls.c - JPEG-LS (ISO/IEC 14495-1 / ITU-T T.87) 再压缩方法
 *
 * 流程: JPEG → 解码 raw YCbCr 三平面 (保留色度采样率) → Y/Cb/Cr 各平面
 * 分别 JPEG-LS 无损/近无损编码 → .jls
 *
 * 在 YCbCr 域压缩 (而非 RGB) 的理由:
 *   1. 保留原 JPEG 的色度下采样, 色度平面尺寸小, 无需上采样即可无损
 *      表示, 且 CharLS 不支持子采样扫描, 无法按原采样率直接编码;
 *   2. Cb/Cr 平面平滑, JPEG-LS 压缩率显著高于 RGB;
 *   3. 恢复时用原 JPEG head (量化表 + 采样因子) 重编码, 与原 JPEG
 *      保持一致的编码参数。
 *
 * .jls 文件格式 (小端):
 *   [magic:4 "JPLS"][jpeg_q:1][near:1][ncomp:1][w:2][h:2][cw:2][ch:2]
 *   [lenY:4][lenCb:4][lenCr:4][head_len:2]
 *   [jpeg_head (head_len)][encY (lenY)][encCb (lenCb)][encCr (lenCr)]
 *   每个平面为独立的 1 分量 8bit JPEG-LS 码流。
 *
 * -q 参数映射为 JPEG-LS NEAR 参数 (允许的最大绝对误差上界, 恢复像素
 *   与编码输入像素满足 |delta| <= NEAR, 含等于):
 *   0 = 完全无损; 1-127 = 近无损容差 (8bit 标准上界 floor(MAXVAL/2))。
 *
 * needs_decode=0 (jxl 风格): 框架的 RGB 解码对本方法无用, 解码在
 * process 内以 raw 模式完成, 避免无效的 DCT→RGB 重建。
 *
 * 灰度图 (单分量) 直接回退: 恢复端 jpeg_encode_pixels_with_quality
 * 固定 3 分量输入, 且灰度 JPEG 本就紧凑。
 *
 * 依赖: CharLS 2.x (../charls-2.4.4/install), 使用其纯 C API。
 * 并发安全: 每次调用独立创建/销毁 encoder 实例, 无共享状态。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <charls/charls.h>
#include "recompress.h"

#define JPEGLS_MAGIC       0x534C504A  /* "JPLS" LE */
#define JPEGLS_HEADER_SIZE 29          /* magic(4)+jpeg_q(1)+near(1)+ncomp(1)+w(2)+h(2)+cw(2)+ch(2)+lenY(4)+lenCb(4)+lenCr(4)+head_len(2) */

static int g_jpegls_near = 6;

int method_jpegls_init(int quality)
{
    /* NEAR = 允许的最大绝对误差上界 (|delta| <= NEAR, 含等于);
     * 合法范围 [0, floor(MAXVAL/2)] (JPEG-LS 标准), 8bit 即 [0,127] */
    if (quality < 0) quality = 0;
    if (quality > 127) quality = 127;
    g_jpegls_near = quality;
    DPRINTF("[jpegls] near=%d (%s)\n", g_jpegls_near,
            g_jpegls_near == 0 ? "lossless" : "near-lossless");
    return 0;
}

void method_jpegls_fini(void)
{
    g_jpegls_near = 6;
}

/* ---- 单平面 JPEG-LS 编码 (1 分量 8bit), 产出独立码流 ---- */
static int jpegls_encode_plane(const uint8_t *plane, int w, int h,
                               uint8_t **out, size_t *out_len)
{
    charls_jpegls_encoder *enc = charls_jpegls_encoder_create();
    if (!enc)
        return -1;

    charls_frame_info fi = {0};
    fi.width           = (uint32_t)w;
    fi.height          = (uint32_t)h;
    fi.bits_per_sample = 8;
    fi.component_count = 1;

    charls_jpegls_errc err = charls_jpegls_encoder_set_frame_info(enc, &fi);
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_encoder_set_near_lossless(enc, g_jpegls_near);

    size_t est = 0;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_encoder_get_estimated_destination_size(enc, &est);

    uint8_t *buf = NULL;
    size_t written = 0;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS) {
        buf = g_malloc(est);
        if (!buf)
            err = CHARLS_JPEGLS_ERRC_NOT_ENOUGH_MEMORY;
    }

    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_encoder_set_destination_buffer(enc, buf, est);

    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_encoder_encode_from_buffer(enc, plane,
                                                       (size_t)w * h, 0);

    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_encoder_get_bytes_written(enc, &written);

    charls_jpegls_encoder_destroy(enc);

    if (err != CHARLS_JPEGLS_ERRC_SUCCESS) {
        g_free(buf);
        return -1;
    }

    *out     = buf;
    *out_len = written;
    return 0;
}

int method_jpegls_process(pipe_item_t *item)
{
    if (!item)
        return -1;

    /* ---- 解码 raw YCbCr 三平面 (保留色度采样率) ---- */
    image_t *img = NULL;
    uint8_t *head = NULL;
    size_t   head_len = 0;

    if (!item->raw_data || item->raw_size == 0 ||
        jpeg_extract_head(item->raw_data, item->raw_size, &head, &head_len) != 0 ||
        head == NULL || head_len == 0 || head_len > UINT16_MAX ||
        jpeg_decode_to_pixels(item->raw_data, item->raw_size, &img) != 0 ||
        img == NULL) {
        DPRINTF("[jpegls] 解码失败/灰度缺失 head, 回退: %s\n", item->filepath);
        g_free(head);
        if (img) image_destroy(img);
        item->cmp_data = NULL;
        item->cmp_len  = 0;
        goto set_output_path;
    }

    {
        /* 灰度图: 色度平面缺失, 直接回退 */
        int ncomp = (img->chroma_width > 0 && img->chroma_height > 0) ? 3 : 1;
        if (ncomp != 3) {
            DPRINTF("[jpegls] 灰度图, 回退: %s\n", item->filepath);
            image_destroy(img);
            g_free(head);
            item->cmp_data = NULL;
            item->cmp_len  = 0;
            goto set_output_path;
        }

        int w  = img->width;
        int h  = img->height;
        int cw = img->chroma_width;
        int ch = img->chroma_height;

        size_t y_size = (size_t)w * h;
        size_t c_size = (size_t)cw * ch;
        const uint8_t *y_plane  = img->data;
        const uint8_t *cb_plane = img->data + y_size;
        const uint8_t *cr_plane = img->data + y_size + c_size;

        DPRINTF("[jpegls] 编码: %s (%dx%d, 色度 %dx%d, near=%d)\n",
                item->filepath, w, h, cw, ch, g_jpegls_near);

        /* ---- 各平面分别 JPEG-LS 编码 ---- */
        uint8_t *enc_y = NULL, *enc_cb = NULL, *enc_cr = NULL;
        size_t len_y = 0, len_cb = 0, len_cr = 0;

        if (jpegls_encode_plane(y_plane, w, h, &enc_y, &len_y) != 0 ||
            jpegls_encode_plane(cb_plane, cw, ch, &enc_cb, &len_cb) != 0 ||
            jpegls_encode_plane(cr_plane, cw, ch, &enc_cr, &len_cr) != 0) {
            fprintf(stderr, "[jpegls] 平面编码失败: %s\n", item->filepath);
            g_free(enc_y); g_free(enc_cb); g_free(enc_cr);
            image_destroy(img);
            g_free(head);
            return -1;
        }

        DPRINTF("[jpegls] Y=%zu Cb=%zu Cr=%zu bytes (原始 %zu bytes)\n",
                len_y, len_cb, len_cr, item->orig_size);

        /* ---- 估计原 JPEG 质量 (存入头部, 供 restore 重编码) ---- */
        int jpeg_q = 75;
        estimate_jpeg_quality(item->raw_data, item->raw_size, &jpeg_q);
        if (jpeg_q < 0)   jpeg_q = 0;
        if (jpeg_q > 100) jpeg_q = 100;

        /* ---- 组装 .jls 文件: header + head + 三平面码流 ---- */
        size_t total = JPEGLS_HEADER_SIZE + head_len + len_y + len_cb + len_cr;
        uint8_t *jls_data = g_malloc(total);
        if (!jls_data) {
            g_free(enc_y); g_free(enc_cb); g_free(enc_cr);
            image_destroy(img);
            g_free(head);
            return -1;
        }

        uint32_t magic    = JPEGLS_MAGIC;
        uint16_t w_le     = (uint16_t)w;
        uint16_t h_le     = (uint16_t)h;
        uint16_t cw_le    = (uint16_t)cw;
        uint16_t ch_le    = (uint16_t)ch;
        uint32_t len_y_le = (uint32_t)len_y;
        uint32_t len_cb_le= (uint32_t)len_cb;
        uint32_t len_cr_le= (uint32_t)len_cr;
        uint16_t head_le  = (uint16_t)head_len;

        memcpy(jls_data,      &magic, 4);
        jls_data[4] = (uint8_t)jpeg_q;
        jls_data[5] = (uint8_t)g_jpegls_near;
        jls_data[6] = (uint8_t)ncomp;
        memcpy(jls_data +  7, &w_le, 2);
        memcpy(jls_data +  9, &h_le, 2);
        memcpy(jls_data + 11, &cw_le, 2);
        memcpy(jls_data + 13, &ch_le, 2);
        memcpy(jls_data + 15, &len_y_le, 4);
        memcpy(jls_data + 19, &len_cb_le, 4);
        memcpy(jls_data + 23, &len_cr_le, 4);
        memcpy(jls_data + 27, &head_le, 2);
        memcpy(jls_data + 29, head, head_len);
        memcpy(jls_data + 29 + head_len, enc_y, len_y);
        memcpy(jls_data + 29 + head_len + len_y, enc_cb, len_cb);
        memcpy(jls_data + 29 + head_len + len_y + len_cb, enc_cr, len_cr);

        g_free(enc_y); g_free(enc_cb); g_free(enc_cr);
        image_destroy(img);
        g_free(head);

        DPRINTF("[jpegls] JLS 编码: %zu bytes (原始 %zu bytes, %.1f%%)\n",
                total, item->orig_size,
                100.0 * (double)total / (double)item->orig_size);

        /* 比 JPEG 大或相同: 回退保留原文件 */
        if (total >= item->orig_size) {
            DPRINTF("[jpegls] %s: JLS 未减小, 回退原文件\n", item->filepath);
            g_free(jls_data);
            item->cmp_data = NULL;
            item->cmp_len  = 0;
        } else {
            item->cmp_data = jls_data;
            item->cmp_len  = total;
        }
    }

set_output_path:
    /* 输出文件名: <原名>.jls (保留子目录结构) */
    set_output_path_ext(item, ".jls");

    return 0;
}
