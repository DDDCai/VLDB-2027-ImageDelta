/**
 * jpegls_codec.h - JPEG-LS 编解码工具 (--base-codec jpegls 的 base 图压缩)
 *
 * 容器格式与 recompress/method_jpegls.c 的 .jls 产物逐字节兼容
 * (29 字节小端 JPLS 头 + 原 JPEG head + Y/Cb/Cr 三段独立 1 分量
 * 8bit CharLS 码流), 使 bench 工具链可复用。
 *
 * 分配器约定 (与 jxl_codec.c / item 释放链路一致):
 *   - 位流/头部输出: g_malloc (调用方 g_free);
 *   - 像素平面输出: malloc (可直接替换 image->data, 与 image.c
 *     同分配器, free() 释放)。
 */
#ifndef JPEGLS_CODEC_H
#define JPEGLS_CODEC_H

#include <stddef.h>
#include <stdint.h>

/* "JPLS" LE (与 recompress/method_jpegls.c 一致) */
#define JPEGLS_CODEC_MAGIC       0x534C504A
#define JPEGLS_CODEC_HEADER_SIZE 29

/**
 * jpegls_encode_tri - 三平面 JPEG-LS 编码并组装 JPLS 容器
 *
 * @y/cb/cr:      平面数据 (不上采样色度, 保留原 JPEG 子采样率)
 * @w/h:          Y 平面尺寸; @cw/ch: 色度平面尺寸
 * @jpeg_head:    原 JPEG 头 (量化表+采样因子, 供恢复端重编码)
 * @near:         NEAR 误差界 (|delta| <= near; 0 = 无损),
 *                内部钳位到 JPEG-LS 合法范围 [0,127]
 * @jls_out:      [输出] 容器位流 (g_malloc, 调用方 g_free)
 * @jls_len_out:  [输出] 容器长度
 * 返回: 0 成功, -1 失败 (参数非法/平面编码失败/head 过长)
 */
int jpegls_encode_tri(const uint8_t *y, int w, int h,
                      const uint8_t *cb, const uint8_t *cr, int cw, int ch,
                      const uint8_t *jpeg_head, size_t head_len, int near,
                      uint8_t **jls_out, size_t *jls_len_out);

/**
 * jpegls_decode_tri - 解码 JPLS 容器为三平面连续缓冲 + JPEG head
 *
 * @planes_out: [输出] 连续像素缓冲 (malloc, 调用方 free):
 *              Y[w*h] + Cb[cw*ch] + Cr[cw*ch] (与 image_create 布局一致)
 * @head_out:   [输出] 原 JPEG head (g_malloc, 调用方 g_free)
 * 返回: 0 成功, -1 失败 (magic 不匹配/头部非法/平面解码失败)
 */
int jpegls_decode_tri(const uint8_t *jls, size_t jls_len,
                      uint8_t **planes_out, int *w, int *h, int *cw, int *ch,
                      uint8_t **head_out, size_t *head_len_out);

/**
 * jpegls_decode_y - 仅解码 JPLS 容器的 Y 平面 (reload 重建用)
 *
 * @y_out: [输出] Y 平面 (malloc, w*h 字节, 调用方 free;
 *         可直接替换 image->data)
 * 返回: 0 成功, -1 失败
 */
int jpegls_decode_y(const uint8_t *jls, size_t jls_len,
                    uint8_t **y_out, int *w, int *h);

/* ============================================================
 *  KJLS 容器 (SQ 路径 kept 数据专用)
 *
 *  布局 (小端): magic "KJLS" + u8 段数 + 每段头 {u16 w, u16 h,
 *  u8 near, u32 流长} + 各段独立单分量 8bit CharLS 码流。
 *  与 JPLS 的差异: 不内嵌 JPEG head (调用方 cmp 已有), 各段尺寸
 *  独立 (Y 段可以是 kept 块稠密平铺条带, 与色度平面尺寸无关)。
 *  位流输出 g_malloc (调用方 g_free); 段像素输出 malloc (free)。
 * ============================================================ */
#define JPEGLS_KJLS_MAGIC 0x534C4A4B   /* "KJLS" LE */

typedef struct {
    const uint8_t *data;   /* 采样数据 (w*h 字节, 行优先) */
    int            w, h;
    int            near;   /* 本段 NEAR 误差界 (内部钳位 [0,127]) */
} jpegls_kjls_sec_in_t;

typedef struct {
    uint8_t *data;         /* 解码采样数据 (malloc, w*h, 调用方 free) */
    int      w, h;
    int      near;
} jpegls_kjls_sec_out_t;

/**
 * jpegls_kjls_encode - 多段独立 CharLS 编码并组装 KJLS 容器
 * @secs/@nsec: 段数组 (1..255; 空数组返回 -1)
 * 返回: 0 成功, -1 失败 (任一段编码失败/参数非法)
 */
int jpegls_kjls_encode(const jpegls_kjls_sec_in_t *secs, int nsec,
                       uint8_t **out, size_t *out_len);

/**
 * jpegls_kjls_decode - 解析 KJLS 容器并解码全部段
 * @secs_out: [输出] 段数组 (malloc, nsec 个, 每段 data 为 malloc,
 *            调用方逐段 free(data) 后 free 数组)
 * 返回: 0 成功, -1 失败 (magic 不匹配/头部越界/任一段解码失败;
 *       失败时已分配段被清理)
 */
int jpegls_kjls_decode(const uint8_t *in, size_t in_len,
                       jpegls_kjls_sec_out_t **secs_out, int *nsec_out);

#endif /* JPEGLS_CODEC_H */
