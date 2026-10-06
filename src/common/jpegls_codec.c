/**
 * jpegls_codec.c - JPEG-LS 编解码工具 (--base-codec jpegls 的 base 图压缩)
 *
 * 编码参数与 recompress/method_jpegls.c 保持一致: Y/Cb/Cr 各平面独立
 * 1 分量 8bit CharLS 编码 (CharLS 不支持子采样扫描, 按原采样率独立
 * 编码色度), 容器为其 29 字节 JPLS 小端头格式。
 * NEAR 误差界由调用方传入 (compass 固定 Near = DELTA_QUANT_DIV - 1),
 * |解码像素 - 编码输入像素| <= NEAR (含等于)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <glib.h>

#include <charls/charls.h>

#include "common/jpegls_codec.h"

/* ---- 小端序读写助手 (KJLS 容器头) ---- */
static inline void kjls_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}
static inline void kjls_put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
}
static inline uint32_t kjls_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline uint16_t kjls_get_u16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

/* ---- 单平面 JPEG-LS 编码 (1 分量 8bit), 产出独立码流 (g_malloc) ---- */
static int jpegls_encode_plane(const uint8_t *plane, int w, int h, int near,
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
        err = charls_jpegls_encoder_set_near_lossless(enc, (uint32_t)near);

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

/* ---- 单平面 JPEG-LS 解码 (尺寸校验; 输出 malloc, 调用方 free) ---- */
static int jpegls_decode_plane(const uint8_t *stream, size_t len,
                               int expect_w, int expect_h,
                               uint8_t **out)
{
    charls_jpegls_decoder *dec = charls_jpegls_decoder_create();
    if (!dec)
        return -1;

    charls_jpegls_errc err =
        charls_jpegls_decoder_set_source_buffer(dec, stream, len);
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_read_header(dec);

    charls_frame_info fi = {0};
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_get_frame_info(dec, &fi);
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS &&
        (fi.width != (uint32_t)expect_w || fi.height != (uint32_t)expect_h ||
         fi.bits_per_sample != 8 || fi.component_count != 1))
        err = CHARLS_JPEGLS_ERRC_INVALID_PARAMETER_WIDTH;   /* 尺寸/格式不符 */

    size_t dst_size = 0;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_get_destination_size(dec, 0, &dst_size);

    uint8_t *buf = NULL;
    if (err == CHARLS_JPEGLS_ERRC_SUCCESS) {
        buf = malloc(dst_size);
        if (!buf)
            err = CHARLS_JPEGLS_ERRC_NOT_ENOUGH_MEMORY;
    }

    if (err == CHARLS_JPEGLS_ERRC_SUCCESS)
        err = charls_jpegls_decoder_decode_to_buffer(dec, buf, dst_size, 0);

    charls_jpegls_decoder_destroy(dec);

    if (err != CHARLS_JPEGLS_ERRC_SUCCESS) {
        fprintf(stderr, "[jpegls_codec] 平面解码失败 (%dx%d): %s\n",
                expect_w, expect_h, charls_get_error_message(err));
        free(buf);
        return -1;
    }

    *out = buf;
    return 0;
}

int jpegls_encode_tri(const uint8_t *y, int w, int h,
                      const uint8_t *cb, const uint8_t *cr, int cw, int ch,
                      const uint8_t *jpeg_head, size_t head_len, int near,
                      uint8_t **jls_out, size_t *jls_len_out)
{
    if (!jls_out || !jls_len_out)
        return -1;
    *jls_out = NULL;
    *jls_len_out = 0;

    if (!y || !cb || !cr || w <= 0 || h <= 0 || cw <= 0 || ch <= 0 ||
        !jpeg_head || head_len == 0 || head_len > UINT16_MAX)
        return -1;

    /* NEAR 合法范围 [0, floor(MAXVAL/2)], 8bit 即 [0,127] */
    if (near < 0)   near = 0;
    if (near > 127) near = 127;

    uint8_t *enc_y = NULL, *enc_cb = NULL, *enc_cr = NULL;
    size_t len_y = 0, len_cb = 0, len_cr = 0;

    if (jpegls_encode_plane(y, w, h, near, &enc_y, &len_y) != 0 ||
        jpegls_encode_plane(cb, cw, ch, near, &enc_cb, &len_cb) != 0 ||
        jpegls_encode_plane(cr, cw, ch, near, &enc_cr, &len_cr) != 0) {
        g_free(enc_y);
        g_free(enc_cb);
        g_free(enc_cr);
        return -1;
    }

    size_t total = JPEGLS_CODEC_HEADER_SIZE + head_len + len_y + len_cb + len_cr;
    uint8_t *jls = g_malloc(total);
    if (!jls) {
        g_free(enc_y);
        g_free(enc_cb);
        g_free(enc_cr);
        return -1;
    }

    /* 头部布局与 recompress/method_jpegls.c 逐字节一致 (小端)。
     * jpeg_q 字段 compass 端不使用 (恢复重编码直接用 head 量化表),
     * 恒写 0。 */
    uint32_t magic     = JPEGLS_CODEC_MAGIC;
    uint16_t w_le      = (uint16_t)w;
    uint16_t h_le      = (uint16_t)h;
    uint16_t cw_le     = (uint16_t)cw;
    uint16_t ch_le     = (uint16_t)ch;
    uint32_t len_y_le  = (uint32_t)len_y;
    uint32_t len_cb_le = (uint32_t)len_cb;
    uint32_t len_cr_le = (uint32_t)len_cr;
    uint16_t head_le   = (uint16_t)head_len;

    memcpy(jls,      &magic, 4);
    jls[4] = 0;                    /* jpeg_q: compass 不使用 */
    jls[5] = (uint8_t)near;
    jls[6] = 3;                    /* ncomp 恒 3 (灰度由调用方回退) */
    memcpy(jls +  7, &w_le, 2);
    memcpy(jls +  9, &h_le, 2);
    memcpy(jls + 11, &cw_le, 2);
    memcpy(jls + 13, &ch_le, 2);
    memcpy(jls + 15, &len_y_le, 4);
    memcpy(jls + 19, &len_cb_le, 4);
    memcpy(jls + 23, &len_cr_le, 4);
    memcpy(jls + 27, &head_le, 2);
    memcpy(jls + 29, jpeg_head, head_len);
    memcpy(jls + 29 + head_len, enc_y, len_y);
    memcpy(jls + 29 + head_len + len_y, enc_cb, len_cb);
    memcpy(jls + 29 + head_len + len_y + len_cb, enc_cr, len_cr);

    g_free(enc_y);
    g_free(enc_cb);
    g_free(enc_cr);

    *jls_out = jls;
    *jls_len_out = total;
    return 0;
}

/* ---- 解析 JPLS 容器头部 (校验 magic/尺寸/长度自洽) ---- */
static int jpegls_parse_header(const uint8_t *jls, size_t jls_len,
                               int *w, int *h, int *cw, int *ch,
                               const uint8_t **head, size_t *head_len,
                               const uint8_t **enc_y, size_t *len_y,
                               const uint8_t **enc_cb, size_t *len_cb,
                               const uint8_t **enc_cr, size_t *len_cr)
{
    if (!jls || jls_len < JPEGLS_CODEC_HEADER_SIZE)
        return -1;

    uint32_t magic;
    memcpy(&magic, jls, 4);
    if (magic != JPEGLS_CODEC_MAGIC)
        return -1;

    uint16_t w_le, h_le, cw_le, ch_le, head_le;
    uint32_t len_y_le, len_cb_le, len_cr_le;
    memcpy(&w_le,      jls +  7, 2);
    memcpy(&h_le,      jls +  9, 2);
    memcpy(&cw_le,     jls + 11, 2);
    memcpy(&ch_le,     jls + 13, 2);
    memcpy(&len_y_le,  jls + 15, 4);
    memcpy(&len_cb_le, jls + 19, 4);
    memcpy(&len_cr_le, jls + 23, 4);
    memcpy(&head_le,   jls + 27, 2);

    *w  = w_le;  *h  = h_le;
    *cw = cw_le; *ch = ch_le;
    if (*w <= 0 || *h <= 0 || *cw <= 0 || *ch <= 0)
        return -1;

    size_t off = JPEGLS_CODEC_HEADER_SIZE;
    *head = jls + off;
    *head_len = head_le;
    off += head_le;
    *enc_y = jls + off;
    *len_y = len_y_le;
    off += len_y_le;
    *enc_cb = jls + off;
    *len_cb = len_cb_le;
    off += len_cb_le;
    *enc_cr = jls + off;
    *len_cr = len_cr_le;
    off += len_cr_le;

    if (off > jls_len)
        return -1;
    return 0;
}

int jpegls_decode_tri(const uint8_t *jls, size_t jls_len,
                      uint8_t **planes_out, int *w, int *h, int *cw, int *ch,
                      uint8_t **head_out, size_t *head_len_out)
{
    if (!planes_out || !w || !h || !cw || !ch || !head_out || !head_len_out)
        return -1;
    *planes_out = NULL;
    *head_out = NULL;
    *head_len_out = 0;

    const uint8_t *head, *enc_y, *enc_cb, *enc_cr;
    size_t head_len, len_y, len_cb, len_cr;
    if (jpegls_parse_header(jls, jls_len, w, h, cw, ch,
                            &head, &head_len,
                            &enc_y, &len_y, &enc_cb, &len_cb,
                            &enc_cr, &len_cr) != 0)
        return -1;

    size_t y_size  = (size_t)(*w) * (*h);
    size_t c_size  = (size_t)(*cw) * (*ch);
    uint8_t *planes = malloc(y_size + 2 * c_size);
    if (!planes)
        return -1;

    uint8_t *py = NULL, *pcb = NULL, *pcr = NULL;
    int fail = jpegls_decode_plane(enc_y, len_y, *w, *h, &py) != 0 ||
               jpegls_decode_plane(enc_cb, len_cb, *cw, *ch, &pcb) != 0 ||
               jpegls_decode_plane(enc_cr, len_cr, *cw, *ch, &pcr) != 0;
    if (!fail) {
        memcpy(planes, py, y_size);
        memcpy(planes + y_size, pcb, c_size);
        memcpy(planes + y_size + c_size, pcr, c_size);
    }
    free(py);
    free(pcb);
    free(pcr);
    if (fail) {
        free(planes);
        return -1;
    }

    uint8_t *head_copy = g_malloc(head_len);
    if (!head_copy) {
        free(planes);
        return -1;
    }
    memcpy(head_copy, head, head_len);

    *planes_out = planes;
    *head_out = head_copy;
    *head_len_out = head_len;
    return 0;
}

int jpegls_decode_y(const uint8_t *jls, size_t jls_len,
                    uint8_t **y_out, int *w, int *h)
{
    if (!y_out || !w || !h)
        return -1;
    *y_out = NULL;

    int cw, ch;
    const uint8_t *head, *enc_y, *enc_cb, *enc_cr;
    size_t head_len, len_y, len_cb, len_cr;
    if (jpegls_parse_header(jls, jls_len, w, h, &cw, &ch,
                            &head, &head_len,
                            &enc_y, &len_y, &enc_cb, &len_cb,
                            &enc_cr, &len_cr) != 0)
        return -1;

    return jpegls_decode_plane(enc_y, len_y, *w, *h, y_out);
}

/* ============================================================
 *  KJLS 容器 (SQ 路径 kept 数据)
 * ============================================================ */

int jpegls_kjls_encode(const jpegls_kjls_sec_in_t *secs, int nsec,
                       uint8_t **out, size_t *out_len)
{
    if (!secs || nsec <= 0 || nsec > 255 || !out || !out_len)
        return -1;
    for (int i = 0; i < nsec; i++) {
        if (!secs[i].data || secs[i].w <= 0 || secs[i].h <= 0 ||
            secs[i].w > 65535 || secs[i].h > 65535)
            return -1;
    }
    *out = NULL;
    *out_len = 0;

    /* 先逐段编码 (任一失败整体失败, 不留半成品容器) */
    uint8_t **streams = g_malloc0((size_t)nsec * sizeof(uint8_t *));
    size_t *lens = g_malloc0((size_t)nsec * sizeof(size_t));
    size_t total = 4 + 1 + (size_t)nsec * 9;   /* magic + nsec + 段头(9B) */
    int fail = 0;
    for (int i = 0; i < nsec && !fail; i++) {
        if (jpegls_encode_plane(secs[i].data, secs[i].w, secs[i].h,
                                secs[i].near, &streams[i], &lens[i]) != 0)
            fail = 1;
        else
            total += lens[i];
    }
    if (fail) {
        for (int i = 0; i < nsec; i++) g_free(streams[i]);
        g_free(streams);
        g_free(lens);
        return -1;
    }

    uint8_t *buf = g_malloc(total);
    if (!buf) {
        for (int i = 0; i < nsec; i++) g_free(streams[i]);
        g_free(streams);
        g_free(lens);
        return -1;
    }

    size_t off = 0;
    kjls_put_u32(buf + off, JPEGLS_KJLS_MAGIC);          off += 4;
    buf[off] = (uint8_t)nsec;                            off += 1;
    for (int i = 0; i < nsec; i++) {
        kjls_put_u16(buf + off, (uint16_t)secs[i].w);    off += 2;
        kjls_put_u16(buf + off, (uint16_t)secs[i].h);    off += 2;
        int near = secs[i].near;
        if (near < 0)   near = 0;
        if (near > 127) near = 127;
        buf[off] = (uint8_t)near;                        off += 1;
        kjls_put_u32(buf + off, (uint32_t)lens[i]);      off += 4;
    }
    for (int i = 0; i < nsec; i++) {
        memcpy(buf + off, streams[i], lens[i]);
        off += lens[i];
        g_free(streams[i]);
    }
    g_free(streams);
    g_free(lens);

    *out = buf;
    *out_len = total;
    return 0;
}

int jpegls_kjls_decode(const uint8_t *in, size_t in_len,
                       jpegls_kjls_sec_out_t **secs_out, int *nsec_out)
{
    if (!in || in_len < 4 + 1 || !secs_out || !nsec_out)
        return -1;
    *secs_out = NULL;
    *nsec_out = 0;

    if (kjls_get_u32(in) != JPEGLS_KJLS_MAGIC)
        return -1;
    int nsec = in[4];
    if (nsec <= 0)
        return -1;

    size_t off = 5;
    jpegls_kjls_sec_out_t *secs = g_malloc0((size_t)nsec * sizeof(*secs));
    if (!secs)
        return -1;

    /* 布局与编码端一致: [magic][nsec][段头 × nsec (各 9B)][码流 × nsec 顺序拼接]。
     * 先解析全部段头, 再自段头区末尾按序解码各码流 */
    size_t hdr_end = off + (size_t)nsec * 9;
    if (hdr_end > in_len)
        goto fail;

    for (int i = 0; i < nsec; i++) {
        secs[i].w    = kjls_get_u16(in + off);         off += 2;
        secs[i].h    = kjls_get_u16(in + off);         off += 2;
        secs[i].near = in[off];                        off += 1;
        off += 4;   /* 流长字段 (解码码流时使用) */
        if (secs[i].w <= 0 || secs[i].h <= 0)
            goto fail;
    }

    size_t soff = hdr_end;
    for (int i = 0; i < nsec; i++) {
        size_t len = kjls_get_u32(in + 5 + (size_t)i * 9 + 5);
        if (soff + len > in_len)
            goto fail;
        if (jpegls_decode_plane(in + soff, len,
                                secs[i].w, secs[i].h, &secs[i].data) != 0)
            goto fail;
        soff += len;
    }

    *secs_out = secs;
    *nsec_out = nsec;
    return 0;

fail:
    for (int i = 0; i < nsec; i++)
        free(secs[i].data);
    g_free(secs);
    return -1;
}
