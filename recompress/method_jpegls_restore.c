/**
 * method_jpegls_restore.c - .jls 文件恢复为 JPEG
 *
 * 流程: 解析 .jls 头 → 三平面码流分别 JPEG-LS 解码为 Y/Cb/Cr →
 * 用保存的原 JPEG head (量化表 + 采样因子) 重编码 → 输出 .jpg。
 *
 * 回退文件 (压缩时 JPEG-LS 未减小, 内容为原 JPEG 字节, magic 不匹配)
 * 直接透传为 .jpg, 保证 压缩→恢复 端到端正确。
 *
 * .jls 格式 (小端):
 *   [magic:4 "JPLS"][jpeg_q:1][near:1][ncomp:1][w:2][h:2][cw:2][ch:2]
 *   [lenY:4][lenCb:4][lenCr:4][head_len:2]
 *   [jpeg_head (head_len)][encY (lenY)][encCb (lenCb)][encCr (lenCr)]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <charls/charls.h>
#include "recompress.h"

#define JPEGLS_MAGIC       0x534C504A  /* "JPLS" LE */
#define JPEGLS_HEADER_SIZE 29

/* ---- 单平面 JPEG-LS 解码, 校验尺寸/位深/分量数 ---- */
static int jpegls_decode_plane(const uint8_t *stream, size_t len,
                               int expect_w, int expect_h,
                               uint8_t **out)
{
    charls_jpegls_decoder *dec = charls_jpegls_decoder_create();
    if (!dec)
        return -1;

    charls_jpegls_errc err = charls_jpegls_decoder_set_source_buffer(dec, stream, len);
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_read_header(dec);

    charls_frame_info fi = {0};
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_get_frame_info(dec, &fi);

    size_t dst_size = 0;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_get_destination_size(dec, 0, &dst_size);

    uint8_t *buf = NULL;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS) {
        buf = g_malloc(dst_size);
        if (!buf)
            err = CHARLS_JPEGLS_ERRC_NOT_ENOUGH_MEMORY;
    }

    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_decode_to_buffer(dec, buf, dst_size, 0);

    charls_jpegls_decoder_destroy(dec);

    if (err != CHARLS_JPEGLS_ERRC_SUCCESS) {
        g_free(buf);
        return -1;
    }

    if ((int)fi.width != expect_w || (int)fi.height != expect_h ||
        fi.bits_per_sample != 8 || fi.component_count != 1) {
        fprintf(stderr, "[jpegls_restore] 平面帧信息不匹配 (%ux%u, %d comp, %d bps)\n",
                fi.width, fi.height, fi.component_count, fi.bits_per_sample);
        g_free(buf);
        return -1;
    }

    *out = buf;
    return 0;
}

int method_jpegls_restore_process(pipe_item_t *item)
{
    if (!item || !item->raw_data || item->raw_size < JPEGLS_HEADER_SIZE) {
        fprintf(stderr, "[jpegls_restore] 无效数据: %s\n",
                item ? item->filepath : "(null)");
        return -1;
    }

    const uint8_t *data = item->raw_data;
    size_t         size = item->raw_size;

    /* ---- 回退文件: 内容是原始 JPEG, 直接透传输出 .jpg ---- */
    uint32_t magic;
    memcpy(&magic, data, 4);
    if (magic != JPEGLS_MAGIC) {
        DPRINTF("[jpegls_restore] 非 .jls (回退文件), 透传: %s\n", item->filepath);
        uint8_t *copy = g_malloc(size);
        if (!copy)
            return -1;
        memcpy(copy, data, size);
        item->cmp_data = copy;
        item->cmp_len  = size;
        set_output_path_ext(item, ".jpg");
        return 0;
    }

    uint8_t  jpeg_q   = data[4];
    uint8_t  near     = data[5];
    (void)near;  /* 仅诊断用 */
    uint8_t  ncomp    = data[6];
    uint16_t w, h, cw, ch, head_len;
    uint32_t len_y, len_cb, len_cr;
    memcpy(&w,  data +  7, 2);
    memcpy(&h,  data +  9, 2);
    memcpy(&cw, data + 11, 2);
    memcpy(&ch, data + 13, 2);
    memcpy(&len_y,  data + 15, 4);
    memcpy(&len_cb, data + 19, 4);
    memcpy(&len_cr, data + 23, 4);
    memcpy(&head_len, data + 27, 2);

    if (w == 0 || h == 0 || ncomp != 3 ||
        (size_t)JPEGLS_HEADER_SIZE + head_len + (size_t)len_y + len_cb + len_cr > size) {
        fprintf(stderr, "[jpegls_restore] 数据无效: %s\n", item->filepath);
        return -1;
    }

    const uint8_t *head  = data + JPEGLS_HEADER_SIZE;
    const uint8_t *enc_y = head + head_len;
    const uint8_t *enc_cb = enc_y + len_y;
    const uint8_t *enc_cr = enc_cb + len_cb;

    DPRINTF("[jpegls_restore] 解码: %s (%dx%d, 色度 %dx%d, jpeg_q=%d, payload Y/Cb/Cr=%u/%u/%u)\n",
            item->filepath, w, h, cw, ch, jpeg_q, len_y, len_cb, len_cr);

    /* ---- 三平面分别 JPEG-LS 解码 ---- */
    uint8_t *y_plane = NULL, *cb_plane = NULL, *cr_plane = NULL;

    if (jpegls_decode_plane(enc_y, len_y, w, h, &y_plane) != 0 ||
        jpegls_decode_plane(enc_cb, len_cb, cw, ch, &cb_plane) != 0 ||
        jpegls_decode_plane(enc_cr, len_cr, cw, ch, &cr_plane) != 0) {
        fprintf(stderr, "[jpegls_restore] 平面解码失败: %s\n", item->filepath);
        g_free(y_plane); g_free(cb_plane); g_free(cr_plane);
        return -1;
    }

    /* ---- 用原 JPEG head (量化表 + 采样因子) 重编码 ---- */
    uint8_t *jpg_out = NULL;
    size_t   jpg_len = 0;

    int ret = jpeg_encode_pixels_with_quality(y_plane, cb_plane, cr_plane,
                                              w, h, cw, ch,
                                              head, head_len,
                                              (int)jpeg_q, 0,
                                              &jpg_out, &jpg_len);
    g_free(y_plane); g_free(cb_plane); g_free(cr_plane);

    if (ret != 0 || !jpg_out || jpg_len == 0) {
        fprintf(stderr, "[jpegls_restore] JPEG 编码失败: %s\n", item->filepath);
        return -1;
    }

    item->cmp_data = jpg_out;
    item->cmp_len  = jpg_len;

    DPRINTF("[jpegls_restore] 恢复完成: %s (%zu bytes)\n", item->filepath, jpg_len);

    /* 输出文件名: <原名>.jpg (保留子目录结构) */
    set_output_path_ext(item, ".jpg");

    return 0;
}
