/**
 * jxl_codec.c - JPEG-XL 编解码工具 (--jxl-base 模式)
 *
 * 编码参数与 recompress/method_jxl.c 的 jxl 方法保持一致:
 * effort 7, JxlEncoderAddJPEGFrame 直通原始 JPEG 字节 (DCT 域重压缩),
 * JxlEncoderStoreJPEGMetadata 保存重建信息 → 解码端逐字节还原原图。
 * 产物缓冲统一 g_malloc 分配, 调用方 g_free 释放 (与 item->diff
 * /restore 链路的释放器一致, 避免 glib/libc 分配器混用)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>

#include <jxl/encode.h>
#include <jxl/thread_parallel_runner.h>
#include <jxl/decode.h>

#include "common/jxl_codec.h"

/* 编码 effort (1-9, 越大压缩率越高但越慢; libjxl 默认 7) */
#define JXL_CODEC_EFFORT 7

int jxl_encode_jpeg(const uint8_t *jpeg, size_t jpeg_len,
                    uint8_t **jxl_out, size_t *jxl_len_out)
{
    if (!jpeg || jpeg_len == 0 || !jxl_out || !jxl_len_out) return -1;
    *jxl_out = NULL;
    *jxl_len_out = 0;

    JxlEncoder *enc = JxlEncoderCreate(NULL);
    if (!enc) {
        fprintf(stderr, "[jxl_codec] 创建 JxlEncoder 失败\n");
        return -1;
    }

    /* 多线程并行编码 */
    void *runner = JxlThreadParallelRunnerCreate(NULL,
            JxlThreadParallelRunnerDefaultNumWorkerThreads());
    if (runner)
        JxlEncoderSetParallelRunner(enc, JxlThreadParallelRunner, runner);

    /* 保存 JPEG 重建元数据: 解码端可逐字节还原原始 JPEG */
    JxlEncoderStoreJPEGMetadata(enc, JXL_TRUE);
    JxlEncoderFrameSettings *fs = JxlEncoderFrameSettingsCreate(enc, NULL);
    JxlEncoderFrameSettingsSetOption(fs, JXL_ENC_FRAME_SETTING_EFFORT,
                                     JXL_CODEC_EFFORT);

    if (JxlEncoderAddJPEGFrame(fs, jpeg, jpeg_len) != JXL_ENC_SUCCESS) {
        fprintf(stderr, "[jxl_codec] 添加 JPEG 帧失败\n");
        if (runner) JxlThreadParallelRunnerDestroy(runner);
        JxlEncoderDestroy(enc);
        return -1;
    }
    JxlEncoderCloseInput(enc);

    /* 流式收集编码输出 (NEED_MORE_OUTPUT 时倍增扩容) */
    size_t cap = 4096;
    size_t len = 0;
    uint8_t *buf = g_malloc(cap);
    JxlEncoderStatus st;
    for (;;) {
        uint8_t *next_out = buf + len;
        size_t avail_out = cap - len;
        st = JxlEncoderProcessOutput(enc, &next_out, &avail_out);
        if (st == JXL_ENC_ERROR) {
            fprintf(stderr, "[jxl_codec] JXL 编码输出失败\n");
            g_free(buf);
            buf = NULL;
            len = 0;
            break;
        }
        len = (size_t)(next_out - buf);
        if (st == JXL_ENC_SUCCESS) break;
        cap *= 2;
        uint8_t *nb = g_realloc(buf, cap);
        if (!nb) {
            fprintf(stderr, "[jxl_codec] 编码输出缓冲扩容失败\n");
            g_free(buf);
            buf = NULL;
            len = 0;
            break;
        }
        buf = nb;
    }

    JxlEncoderDestroy(enc);
    if (runner) JxlThreadParallelRunnerDestroy(runner);

    if (!buf || len == 0) return -1;

    /* 缩容到实际大小 (无收益时 g_realloc 返回原块, 不失败) */
    if (len < cap) {
        uint8_t *nb = g_realloc(buf, len);
        if (nb) buf = nb;
    }

    *jxl_out = buf;
    *jxl_len_out = len;
    return 0;
}

int jxl_decode_to_jpeg(const uint8_t *jxl, size_t jxl_len,
                       uint8_t **jpeg_out, size_t *jpeg_len_out)
{
    if (!jxl || jxl_len == 0 || !jpeg_out || !jpeg_len_out) return -1;
    *jpeg_out = NULL;
    *jpeg_len_out = 0;

    /* 解码器订阅 JPEG 重建事件 (与 recompress/method_jxl_restore.c 一致) */
    JxlDecoder *dec = JxlDecoderCreate(NULL);
    if (!dec) {
        fprintf(stderr, "[jxl_codec] 创建 JxlDecoder 失败\n");
        return -1;
    }
    JxlDecoderSubscribeEvents(dec, JXL_DEC_BASIC_INFO |
                                    JXL_DEC_JPEG_RECONSTRUCTION |
                                    JXL_DEC_FULL_IMAGE);

    JxlDecoderSetInput(dec, jxl, jxl_len);
    JxlDecoderCloseInput(dec);

    size_t cap = jxl_len * 2 + 65536;   /* 通常足够 */
    uint8_t *buf = g_malloc(cap);
    JxlDecoderStatus st;
    while ((st = JxlDecoderProcessInput(dec)) != JXL_DEC_SUCCESS) {
        if (st == JXL_DEC_ERROR) {
            fprintf(stderr, "[jxl_codec] JXL 解码错误\n");
            g_free(buf);
            JxlDecoderDestroy(dec);
            return -1;
        }
        if (st == JXL_DEC_JPEG_RECONSTRUCTION) {
            /* JPEG 重建数据就绪, 提供输出缓冲 */
            if (JxlDecoderSetJPEGBuffer(dec, buf, cap) != JXL_DEC_SUCCESS) {
                fprintf(stderr, "[jxl_codec] SetJPEGBuffer 失败\n");
                g_free(buf);
                JxlDecoderDestroy(dec);
                return -1;
            }
        } else if (st == JXL_DEC_JPEG_NEED_MORE_OUTPUT) {
            /* 缓冲区不够, 扩容续写 */
            size_t remaining = JxlDecoderReleaseJPEGBuffer(dec);
            size_t used = cap - remaining;
            cap *= 2;
            uint8_t *nb = g_realloc(buf, cap);
            if (!nb) {
                fprintf(stderr, "[jxl_codec] 解码输出缓冲扩容失败\n");
                g_free(buf);
                JxlDecoderDestroy(dec);
                return -1;
            }
            buf = nb;
            if (JxlDecoderSetJPEGBuffer(dec, buf + used, cap - used)
                != JXL_DEC_SUCCESS) {
                fprintf(stderr, "[jxl_codec] 扩容后续写失败\n");
                g_free(buf);
                JxlDecoderDestroy(dec);
                return -1;
            }
        }
        /* 其他事件 (BASIC_INFO/FULL_IMAGE) 忽略, 继续循环 */
    }

    size_t len = cap - JxlDecoderReleaseJPEGBuffer(dec);
    JxlDecoderDestroy(dec);

    if (len == 0) {
        fprintf(stderr, "[jxl_codec] JPEG 重建输出为空\n");
        g_free(buf);
        return -1;
    }

    /* 缩容到实际大小 */
    if (len < cap) {
        uint8_t *nb = g_realloc(buf, len);
        if (nb) buf = nb;
    }

    *jpeg_out = buf;
    *jpeg_len_out = len;
    return 0;
}

uint8_t *jxl_read_file(const char *path, size_t *len_out)
{
    if (!path || !len_out) return NULL;
    *len_out = 0;

    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long fsz = ftell(fp);
    if (fsz <= 0) { fclose(fp); return NULL; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }

    uint8_t *buf = g_malloc((size_t)fsz);
    if (!buf) { fclose(fp); return NULL; }

    size_t nread = fread(buf, 1, (size_t)fsz, fp);
    fclose(fp);
    if ((long)nread != fsz) { g_free(buf); return NULL; }

    *len_out = (size_t)nread;
    return buf;
}
