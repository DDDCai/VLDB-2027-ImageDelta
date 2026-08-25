/**
 * image_utils.h - 图像处理公共工具函数
 *
 * 提供跨模块复用的图像处理函数:
 *   - JPEG 解码为 YCbCr 像素
 *   - 平面下采样/上采样
 *   - JPEG 头部提取
 */

#ifndef IMAGE_UTILS_H
#define IMAGE_UTILS_H

#include <stdint.h>
#include <stddef.h>
#include "image_dedup.h"

/* 前置声明 (避免 -Wvisibility 警告) */
struct jpeg_decompress_struct;

/* ============================================================
 *  平面下采样/上采样
 * ============================================================ */

/**
 * downsample_plane_2x - 将平面下采样 (每2个像素取1个, JPEG 4:2:0 方式)
 * 输出尺寸: (src_w+1)/2 x (src_h+1)/2
 */
uint8_t *downsample_plane_2x(const uint8_t *src, int src_w, int src_h,
                              int *dst_w, int *dst_h);

/**
 * upsample_plane_2x - 将平面上采样 (横竖都扩充一倍, 最近邻)
 * 输出尺寸: src_w*2 x src_h*2
 */
uint8_t *upsample_plane_2x(const uint8_t *src, int src_w, int src_h,
                            int *dst_w, int *dst_h);

/* ============================================================
 *  JPEG 解码为 YCbCr 像素
 * ============================================================ */

/**
 * jpeg_decode_to_pixels - 从内存 JPEG 数据解码为 YCbCr 像素
 * 使用 raw_data_out 模式解码, 不上采样色度
 */
int jpeg_decode_to_pixels(const uint8_t *data, size_t data_len,
                           image_t **image_out);

/**
 * jpeg_decode_file_to_pixels - 从文件解码 JPEG 为 YCbCr 像素
 * 使用 raw_data_out 模式解码, 不上采样色度
 */
int jpeg_decode_file_to_pixels(const char *filepath, image_t **image_out);

/* ============================================================
 *  JPEG 量化表提取
 * ============================================================ */

/**
 * jpeg_extract_quant_tables - 从 JPEG 头部提取量化表
 *
 * 解析 DQT 段, 提取最多 4 张量化表。
 * q_tables 中每个表 64 个 uint16_t 值, 按 zigzag 顺序排列 (与 DCT 块一致)。
 * 未出现的表保持为 0。
 *
 * @head:      JPEG 头部数据
 * @head_len:  头部数据长度
 * @q_tables:  [输出] 量化表数组 [4][64], 调用者分配
 * 返回:       -1 失败, 否则为找到的量化表数量
 */
int jpeg_extract_quant_tables(const uint8_t *head, size_t head_len,
                               uint16_t q_tables[4][64]);

/**
 * jpeg_get_component_quant_table - 获取指定分量的量化表
 *
 * 先解析 DQT 段提取量化表, 再解析 SOF 段确定分量的表 ID,
 * 将对应表复制到 q_table_out。
 *
 * @head:        JPEG 头部数据
 * @head_len:    头部数据长度
 * @comp_idx:    分量索引 0=Y, 1=Cb, 2=Cr
 * @q_table_out: [输出] 64 个 uint16_t, 调用者分配
 * 返回:         0 成功, -1 失败
 */
int jpeg_get_component_quant_table(const uint8_t *head, size_t head_len,
                                    int comp_idx, uint16_t q_table_out[64]);

/* ============================================================
 *  JPEG 头部提取 (从文件)
 * ============================================================ */

/**
 * jpeg_extract_head_from_file - 从文件提取 JPEG 头部
 */
int jpeg_extract_head_from_file(const char *filepath,
                                 uint8_t **head_out, size_t *head_len_out);

/**
 * jpeg_extract_head - 提取 JPEG 头部数据 (SOI ~ SOS 标记前)
 */
int jpeg_extract_head(const uint8_t *data, size_t data_len,
                      uint8_t **head_out, size_t *head_len_out);

/* ============================================================
 *  JPEG DCT 系数读取
 * ============================================================ */

/**
 * jpeg_decode_dct_and_pixels - 单次熵解码, 同时提取 DCT 系数与 YCbCr 像素
 *
 * 原理: 先 jpeg_read_coefficients() 一次性读出量化 DCT 系数 (熵解码一次),
 *       再从同一份系数手动做逆量化+IDCT 重建不上采样平面 (与 raw_data_out
 *       输出位级一致), 避免"DCT 解码"与"像素解码"两次独立熵解码的冗余。
 *
 * @cinfo:       JPEG 解码器 (已调用 jpeg_read_header)
 * @dct_out:     [输出] DCT 系数 (可传 NULL 跳过)
 * @image_out:   [输出] YCbCr 像素 (可传 NULL 跳过)
 * 返回:         0 成功, -1 失败
 *
 * 注意: 调用后 cinfo 仍需由调用者 jpeg_finish_decompress + jpeg_destroy_decompress。
 */
int jpeg_decode_dct_and_pixels(struct jpeg_decompress_struct *cinfo,
                               dct_coeff_t **dct_out,
                               image_t **image_out);

/**
 * jpeg_read_dct_coefficients - 从 JPEG 解码器读取量化后 DCT 系数
 *
 * @cinfo:    JPEG 解码器结构体 (已调用 jpeg_read_header)
 * @dct_out:  [输出] 解码后的 DCT 系数
 * 返回:       0成功, -1失败
 *
 * 注意: 调用此函数后, cinfo 仍需由调用者销毁。
 *       此函数会调用 jpeg_read_coefficients() 来提取系数。
 */
int jpeg_read_dct_coefficients(struct jpeg_decompress_struct *cinfo,
                                dct_coeff_t **dct_out);

/**
 * jpeg_decode_pixels_from_dct_coeffs - 从 dct_coeff_t 缓冲重建不上采样 YCbCr 平面
 *
 * 供"像素解码"独立 pipe 使用: 熵解码已在上游 (DCT 解码 pipe) 完成,
 * 系数以 dct_coeff_t 传递; 本函数用 jpeg_head 重建 cinfo (须已调用
 * jpeg_read_header) 后逐块逆量化+IDCT, 结果与融合版逐位一致。
 *
 * @cinfo:      JPEG 解码器 (jpeg_create_decompress + jpeg_read_header 后)
 * @dct:        DCT 系数 (jpeg_read_coefficients 产物)
 * @image_out:  [输出] YCbCr 像素 (需用 image_destroy 释放)
 * 返回:        0 成功, -1 失败
 */
int jpeg_decode_pixels_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                       const dct_coeff_t *dct,
                                       image_t **image_out);

/**
 * jpeg_decode_dct_from_mem - 从内存 JPEG 数据解码 DCT 系数
 *
 * @data:       JPEG 数据指针
 * @data_len:   JPEG 数据长度
 * @dct_out:    [输出] 解码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:         0 成功, -1 失败
 */
int jpeg_decode_dct_from_mem(const uint8_t *data, size_t data_len,
                              dct_coeff_t **dct_out);

/**
 * jpeg_decode_dct_from_file - 从文件解码 DCT 系数
 *
 * @filepath:   JPEG 文件路径
 * @dct_out:   [输出] 解码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:        0 成功, -1 失败
 */
int jpeg_decode_dct_from_file(const char *filepath, dct_coeff_t **dct_out);

/**
 * jpeg_encode_pixels_to_dct_direct - 将像素编码为 DCT 系数 (直接方法)
 *
 * 核心优化: 在压缩过程中, FDCT+量化产生的 DCT 系数会被存入 whole_image[] 虚拟数组,
 * 我们直接从这个数组读取系数, 而不需要"编码成JPG再解码回来"的迂回路径。
 *
 * 原理: 设置 optimize_coding=TRUE, 让 libjpeg 分配 whole_image[] 缓冲区,
 * 压缩完成后通过 cinfo->coef 的私有结构直接访问 whole_image[],
 * 用 access_virt_barray 读取量化后 DCT 系数。
 *
 * @y/cb/cr:        YCbCr 像素平面数据
 * @y_w/y_h:       Y 分量尺寸
 * @cb_w/cb_h:     Cb/Cr 分量尺寸
 * @jpeg_head:      JPEG 头部数据 (含量化表、Huffman表等)
 * @jpeg_head_len:  JPEG 头部长度
 * @dct_out:       [输出] 编码后的 DCT 系数 (需用 dct_coeff_destroy 释放)
 * 返回:            0 成功, -1 失败
 */
int jpeg_encode_pixels_to_dct_direct(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                   int y_w, int y_h, int cb_w, int cb_h,
                                   const uint8_t *jpeg_head, size_t jpeg_head_len,
                                   dct_coeff_t **dct_out);

/**
 * jpeg_pixels_roundtrip - 像素经 DCT 量化往返变换
 *
 * 将像素用 jpeg_head 参数编码为 DCT 再解码回像素。
 * 用于像素布局优化: 使 base 像素经历与 cur 相同的 DCT 量化, 减小差量。
 *
 * @y/cb/cr:        YCbCr 像素平面数据
 * @y_w/y_h:       Y 分量尺寸
 * @cb_w/cb_h:     Cb/Cr 分量尺寸
 * @jpeg_head:      JPEG 头部数据 (含量化表、Huffman表等)
 * @jpeg_head_len:  JPEG 头部长度
 * @fitted_img_out: [输出] 经 DCT 量化的像素 (需用 image_destroy 释放)
 * 返回:            0 成功, -1 失败
 */
int jpeg_pixels_roundtrip(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                           int y_w, int y_h, int cb_w, int cb_h,
                           const uint8_t *jpeg_head, size_t jpeg_head_len,
                           image_t **fitted_img_out);

/* ============================================================
 *  DCT → JPEG 编码
 * ============================================================ */

/**
 * jpeg_encode_dct_to_mem - 将 DCT 系数编码为 JPEG 数据 (内存输出)
 *
 * @dct:            DCT 系数
 * @jpeg_head:       JPEG 头部数据 (含量化表、Huffman表等)
 * @jpeg_head_len:    JPEG 头部长度
 * @kept_bmps:       保留区域位图数组 (NULL 表示保留所有块)
 * @sg_cols_arr:     各分量子图列数数组 (kept_bmps不为NULL时使用)
 * @sg_rows_arr:     各分量子图行数数组 (kept_bmps不为NULL时使用)
 * @grid_size:       子图边长(像素) (kept_bmps不为NULL时使用)
 * @include_header:   是否包含JPEG头部 (1=包含, 0=只返回扫描数据)
 * @out_data:        [输出] JPEG 数据 (调用者释放)
 * @out_len:         [输出] 数据长度
 * 返回:             0 成功, -1 失败
 *
 * 说明:
 *   - 当 kept_bmps 为 NULL 时, 编码所有 DCT 块
 *   - 当 kept_bmps 不为 NULL 时, 只编码标记为保留的块
 *   - 当 include_header=0 时, 只返回 SOS (0xDA) 标记后的扫描数据
 */
int jpeg_encode_dct_to_mem(const dct_coeff_t *dct,
                          const uint8_t *jpeg_head, size_t jpeg_head_len,
                          const uint8_t *kept_bmps[3],
                          const int sg_cols_arr[3], const int sg_rows_arr[3],
                          int grid_size, int include_header,
                          uint8_t **out_data, size_t *out_len);

#endif /* IMAGE_UTILS_H */
