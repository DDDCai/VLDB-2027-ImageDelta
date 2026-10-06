/**
 * compress_common.h - 压缩模块公共头文件
 */
#ifndef COMPRESS_COMMON_H
#define COMPRESS_COMMON_H

#include "image_dedup.h"

/* jpeglib.h 需要 zlib.h 和 stdio.h, 且必须在 image_utils.h 之前包含 */
#include <stdio.h>
#include <zlib.h>
#include <jpeglib.h>
#include <zstd.h>
#include "common/image_utils.h"

/* ============================================================
 *  暴露 jvirt_barray_control 结构 (libjpeg-turbo 私有结构)
 * ============================================================ */
struct jvirt_barray_control {
    JBLOCKARRAY mem_buffer;
    JDIMENSION rows_in_array;
    JDIMENSION blocksperrow;
    JDIMENSION maxaccess;
    JDIMENSION rows_in_mem;
    JDIMENSION rowsperchunk;
    JDIMENSION cur_start_row;
    JDIMENSION first_undef_row;
    boolean pre_zero;
    boolean dirty;
    boolean b_s_open;
    jvirt_barray_ptr next;
};

/* ============================================================
 *  公共函数声明
 * ============================================================ */

/* 压缩方法名称 */
const char *compress_name(void);

/* base 图 (无差量) 的 JPEG-XL 压缩 (--jxl-base, 实现在 compress_common.c):
 * 重读原图字节经 DCT 域无损重压缩为 JXL, 产物写入 item->diff.compressed,
 * output_path 置 .jxl 并标记 item->base_jxl, 供 write 阶段落盘。
 * 编码失败回退默认 base 行为 (compressed=NULL → write 按原图保留)。 */
int compress_base_jxl(pipe_item_t *item, const char *filename);

/* base 图 (无差量) 的 JPEG-LS 压缩 (--base-codec jpegls, 实现在
 * compress_common.c): 复用 search 阶段 base 往返缓存的 .jls 位流
 * (item->jls_bitstream → diff.compressed 所有权转移), output_path 置
 * .jls 并标记 item->base_jpegls, 供 write 阶段落盘。位流缺失 (往返
 * 失败) 回退默认 base 行为 (compressed=NULL → write 按原图保留)。 */
int compress_base_jpegls(pipe_item_t *item, const char *filename);

/* 压缩单个平面 (根据当前方法选择) */
uint8_t *compress_plane(const uint8_t *src, size_t src_len, size_t *dest_len);

/* 各压缩器的独立实现 */
uint8_t *compress_plane_zstd(const uint8_t *src, size_t src_len, size_t *dest_len);

/* ZSTD 压缩级别 (1-22, >=20 requires much more memory) */
#ifndef ZSTD_COMPRESS_LEVEL
#define ZSTD_COMPRESS_LEVEL 8
#endif

/* 解压单个平面 (供恢复模式使用) */
uint8_t *decompress_plane_zstd(const uint8_t *src, size_t src_len, size_t expected_len, size_t *dest_len);
uint8_t *cmp_decompress_plane(const uint8_t *src, size_t src_len, size_t expected_len, int method, size_t *dest_len);

/* 游程编解码 */
uint8_t *rle_encode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len);
uint8_t *rle_decode_zeros(const uint8_t *src, size_t src_len, size_t *dest_len);

/* 对三个平面进行游程编码 */


/* kept_bitmap zstd 编码载荷 (返回调用方释放的缓冲; 失败返回 NULL) */
uint8_t *encode_kept_bitmap(const pipe_item_t *item, uint32_t *out_len);

/* cmp 文件格式写入函数 (来自 compress_format.c) */
void write_cmp_header(uint8_t *combined, pipe_item_t *item,
                     uint32_t base_path_len, uint32_t jhead_len, size_t *offset);
void write_cmp_diff_data(uint8_t *combined,
                        uint8_t *y_comp, size_t y_comp_len,
                        uint8_t *cb_comp, size_t cb_comp_len,
                        uint8_t *cr_comp, size_t cr_comp_len, size_t *offset);
void write_cmp_selective_data(uint8_t *combined, pipe_item_t *item,
                             const uint8_t *kbmp_payload, uint32_t kbmp_stored,
                             uint32_t kjpeg_len,
                             uint8_t *yr_res_comp, uint32_t yr_comp_len,
                             uint8_t *cbr_res_comp, uint32_t cbr_comp_len,
                             uint8_t *crr_res_comp, uint32_t crr_comp_len,
                             size_t *offset);
void finalize_compress(pipe_item_t *item, uint8_t *combined, size_t total_len,
                     const char *filename,
                     uint32_t base_path_len, uint32_t jhead_len,
                     size_t y_comp_len, size_t cb_comp_len, size_t cr_comp_len,
                     uint32_t kbmp_len, uint32_t kjpeg_len,
                     uint32_t yr_comp_len, uint32_t cbr_comp_len, uint32_t crr_comp_len);

/* 辅助函数：写入小端序整数 */
static inline void write_u32_le(uint8_t *buf, uint32_t val)
{
    buf[0] = (uint8_t)(val & 0xFF);
    buf[1] = (uint8_t)((val >> 8) & 0xFF);
    buf[2] = (uint8_t)((val >> 16) & 0xFF);
    buf[3] = (uint8_t)((val >> 24) & 0xFF);
}

static inline void write_u16_le(uint8_t *buf, uint16_t val)
{
    buf[0] = (uint8_t)(val & 0xFF);
    buf[1] = (uint8_t)((val >> 8) & 0xFF);
}

#endif /* COMPRESS_COMMON_H */
