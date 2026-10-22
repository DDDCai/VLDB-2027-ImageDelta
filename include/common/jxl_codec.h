/**
 * jxl_codec.h - JPEG-XL 编解码工具 (--jxl-base 模式)
 *
 * base 图的无损重压缩通道:
 *   编码: JxlEncoderAddJPEGFrame 直接传入原始 JPEG 字节流, 在 DCT 域
 *         无损重压缩为 JXL; JxlEncoderStoreJPEGMetadata 保存 JPEG 重建
 *         信息, 解码端可逐字节还原原始 JPEG。
 *   解码: JxlDecoder 订阅 JPEG 重建事件, 还原原始 JPEG 字节流。
 *
 * 所有产物缓冲 g_malloc 分配, 调用方以 g_free 释放。
 */
#ifndef JXL_CODEC_H
#define JXL_CODEC_H

#include <stddef.h>
#include <stdint.h>

/**
 * jxl_encode_jpeg - 原始 JPEG 字节流 → JXL (DCT 域无损重压缩)
 * @jpeg:        JPEG 数据
 * @jpeg_len:    JPEG 数据长度
 * @jxl_out:     [输出] JXL 数据 (g_malloc, 调用方 g_free)
 * @jxl_len_out: [输出] JXL 数据长度
 * 返回:          0 成功, -1 失败
 */
int jxl_encode_jpeg(const uint8_t *jpeg, size_t jpeg_len,
                    uint8_t **jxl_out, size_t *jxl_len_out);

/**
 * jxl_decode_to_jpeg - JXL → 原始 JPEG 字节流重建
 *                      (要求编码端 JxlEncoderStoreJPEGMetadata)
 * @jxl:         JXL 数据
 * @jxl_len:     JXL 数据长度
 * @jpeg_out:    [输出] 重建的 JPEG 数据 (g_malloc, 调用方 g_free)
 * @jpeg_len_out: [输出] JPEG 数据长度
 * 返回:          0 成功, -1 失败
 */
int jxl_decode_to_jpeg(const uint8_t *jxl, size_t jxl_len,
                       uint8_t **jpeg_out, size_t *jpeg_len_out);

/**
 * jxl_decode_to_pixels - JXL → 整张图的像素 (RGB8 交织, 全分辨率)
 *
 * 与 jxl_decode_to_jpeg 的 JPEG 重建通道不同, 走 JxlDecoder 的普通像素
 * 输出: 不重建 JPEG 字节流、不做 JPEG 重编码, 解码器返回 JXL_DEC_FULL_IMAGE
 * 时整幅像素已写入缓冲。恢复时延口径 "解码出像素" 即止于此。
 *
 * @jxl:          JXL 数据
 * @jxl_len:      JXL 数据长度
 * @pixels_out:   [输出] 像素缓冲 (g_malloc, 调用方 g_free; 布局 RGBRGB...)
 * @width_out:    [输出] 宽度 (可 NULL)
 * @height_out:   [输出] 高度 (可 NULL)
 * @channels_out: [输出] 通道数 (=3, 可 NULL)
 * 返回:           0 成功, -1 失败
 */
int jxl_decode_to_pixels(const uint8_t *jxl, size_t jxl_len,
                         uint8_t **pixels_out, int *width_out,
                         int *height_out, int *channels_out);

/**
 * jxl_read_file - 读取文件全部字节 (compress/restore 的 JXL 通道共用)
 * @path:    文件路径
 * @len_out: [输出] 文件大小
 * 返回:     数据缓冲 (g_malloc, 调用方 g_free); 失败返回 NULL
 */
uint8_t *jxl_read_file(const char *path, size_t *len_out);

#endif /* JXL_CODEC_H */
