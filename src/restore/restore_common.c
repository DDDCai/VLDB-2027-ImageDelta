/**
 * restore_common.c - 恢复模式公共函数
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "../include/image_dedup.h"
#include "common/image_utils.h"
#include "common/selective_common.h"
#include "../compress/compress_common.h"
#include "restore_common.h"

/* ============================================================
 *  常量定义
 * ============================================================ */

/* 使用 image_dedup.h 中定义的常量 */
#define CMP_MAGIC_LEN 4
/* CMP_MAGIC 和 CMP_VERSION 已在 image_dedup.h 中定义 */

/* ============================================================
 *  辅助函数
 * ============================================================ */

static inline uint16_t read_u16(const uint8_t *p)
{
    return ((uint16_t)p[1] << 8) | p[0];
}

static inline uint32_t read_u32(const uint8_t *p)
{
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[1] << 8) | p[0];
}

/* ============================================================
 *  cmp_data 解析与释放
 * ============================================================ */

/* 方法特定的解析函数声明 */
static int cmp_parse_imdedup_data(const uint8_t *data, size_t data_len, size_t *offset, cmp_data_t *cmp);
static int cmp_parse_non_imdedup_data(const uint8_t *data, size_t data_len, size_t *offset, cmp_data_t *cmp);

/* 内部解析函数: 从内存中解析 cmp_data */
static int cmp_parse_internal(const uint8_t *data, size_t data_len, cmp_data_t *cmp);

int cmp_parse(const char *cmp_path, cmp_data_t *cmp)
{
    FILE *fp = fopen(cmp_path, "rb");
    if (!fp) {
        fprintf(stderr, "[restore] 无法打开 cmp 文件: %s\n", cmp_path);
        return -1;
    }

    fseek(fp, 0, SEEK_END);
    size_t file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);

    if (file_size > 100 * 1024 * 1024) {  /* 100MB 限制 */
        fprintf(stderr, "[restore] cmp 文件过大: %zu bytes\n", file_size);
        fclose(fp);
        return -1;
    }

    uint8_t *data = g_malloc(file_size);
    if (!data) {
        fclose(fp);
        return -1;
    }

    size_t nread = fread(data, 1, file_size, fp);
    fclose(fp);

    if (nread != file_size) {
        fprintf(stderr, "[restore] 读取 cmp 文件不完整\n");
        g_free(data);
        return -1;
    }

    /* 调用内部解析函数 */
    int ret = cmp_parse_internal(data, file_size, cmp);
    g_free(data);
    return ret;
}

/* IMDEDUP 方法特定的数据解析 */
static int cmp_parse_imdedup_data(const uint8_t *data, size_t data_len, size_t *offset, cmp_data_t *cmp)
{
    /* cmds_comp (压缩后的指令流) */
    if (*offset + 4 > data_len) return -1;
    cmp->cmds_comp_len = read_u32(data + *offset);
    *offset += 4;

    if (cmp->cmds_comp_len > 0) {
        if (*offset + cmp->cmds_comp_len > data_len) return -1;
        cmp->cmds_comp = g_malloc(cmp->cmds_comp_len);
        if (!cmp->cmds_comp) return -1;
        memcpy(cmp->cmds_comp, data + *offset, cmp->cmds_comp_len);
        *offset += cmp->cmds_comp_len;
    }

    /* unique_jpeg (非重复DCT块的JPEG编码) */
    if (*offset + 4 > data_len) return -1;
    cmp->unique_jpeg_len = read_u32(data + *offset);
    *offset += 4;

    if (cmp->unique_jpeg_len > 0) {
        if (*offset + cmp->unique_jpeg_len > data_len) return -1;
        cmp->unique_jpeg_data = g_malloc(cmp->unique_jpeg_len);
        if (!cmp->unique_jpeg_data) return -1;
        memcpy(cmp->unique_jpeg_data, data + *offset, cmp->unique_jpeg_len);
        *offset += cmp->unique_jpeg_len;
    }

    return 0;
}

/* 非 IMDEDUP 方法 (PIXEL_ENTROPY, DELTA_JPEG, DELTA_QUANT 等) 共享的数据解析 */
static int cmp_parse_non_imdedup_data(const uint8_t *data, size_t data_len, size_t *offset, cmp_data_t *cmp)
{
    /* 裁剪偏移 */
    if (*offset + 4 > data_len) return -1;
    cmp->offset_x = (int16_t)read_u16(data + *offset);
    *offset += 2;
    cmp->offset_y = (int16_t)read_u16(data + *offset);
    *offset += 2;

    /* flags (v6+) */
    if (cmp->version >= 6) {
        if (*offset + 2 > data_len) return -1;
        cmp->flags = read_u16(data + *offset);
        *offset += 2;
    }

    /* Y 压缩数据 */
    if (*offset + 4 > data_len) return -1;
    cmp->y_comp_len = read_u32(data + *offset);
    *offset += 4;

    if (cmp->y_comp_len > 0) {
        if (*offset + cmp->y_comp_len > data_len) return -1;
        cmp->y_comp = g_malloc(cmp->y_comp_len);
        if (!cmp->y_comp) return -1;
        memcpy(cmp->y_comp, data + *offset, cmp->y_comp_len);
        *offset += cmp->y_comp_len;
    }

    /* Cb 压缩数据 */
    if (*offset + 4 > data_len) return -1;
    cmp->cb_comp_len = read_u32(data + *offset);
    *offset += 4;

    if (cmp->cb_comp_len > 0) {
        if (*offset + cmp->cb_comp_len > data_len) return -1;
        cmp->cb_comp = g_malloc(cmp->cb_comp_len);
        if (!cmp->cb_comp) return -1;
        memcpy(cmp->cb_comp, data + *offset, cmp->cb_comp_len);
        *offset += cmp->cb_comp_len;
    }

    /* Cr 压缩数据 */
    if (*offset + 4 > data_len) return -1;
    cmp->cr_comp_len = read_u32(data + *offset);
    *offset += 4;

    if (cmp->cr_comp_len > 0) {
        if (*offset + cmp->cr_comp_len > data_len) return -1;
        cmp->cr_comp = g_malloc(cmp->cr_comp_len);
        if (!cmp->cr_comp) return -1;
        memcpy(cmp->cr_comp, data + *offset, cmp->cr_comp_len);
        *offset += cmp->cr_comp_len;
    }

    /* kept_bitmap: u32 stored_len + u32 orig_len + 载荷
     * 载荷为 zstd 压缩位图; stored_len == orig_len 时为未压缩回退 */
    if (*offset + 4 > data_len) return -1;
    uint32_t kbmp_stored = read_u32(data + *offset);
    *offset += 4;
    if (*offset + 4 > data_len) return -1;
    uint32_t kbmp_orig = read_u32(data + *offset);
    *offset += 4;

    cmp->kept_bitmap_len = kbmp_orig;

    if (kbmp_stored > 0) {
        if (kbmp_orig == 0 || *offset + kbmp_stored > data_len) return -1;

        if (kbmp_stored == kbmp_orig) {
            cmp->kept_bitmap = g_malloc(kbmp_orig);
            if (!cmp->kept_bitmap) return -1;
            memcpy(cmp->kept_bitmap, data + *offset, kbmp_orig);
        } else {
            size_t dest_len = 0;
            cmp->kept_bitmap = decompress_plane_zstd(data + *offset, kbmp_stored,
                                                     kbmp_orig, &dest_len);
            if (!cmp->kept_bitmap || dest_len != kbmp_orig) {
                fprintf(stderr, "[restore] kept_bitmap 解压失败或长度不符 "
                                "(orig=%u)\n", kbmp_orig);
                return -1;
            }
        }
        *offset += kbmp_stored;
    }

    /* kept_jpeg */
    if (*offset + 4 > data_len) return -1;
    cmp->kept_jpeg_len = read_u32(data + *offset);
    *offset += 4;

    if (cmp->kept_jpeg_len > 0) {
        if (*offset + cmp->kept_jpeg_len > data_len) return -1;
        cmp->kept_jpeg = g_malloc(cmp->kept_jpeg_len);
        if (!cmp->kept_jpeg) return -1;
        memcpy(cmp->kept_jpeg, data + *offset, cmp->kept_jpeg_len);
        *offset += cmp->kept_jpeg_len;
    }

    /* y_dct_res (压缩后) */
    if (*offset + 4 > data_len) return -1;
    cmp->y_dct_res_comp_len = read_u32(data + *offset);
    *offset += 4;
    if (cmp->y_dct_res_comp_len > 0) {
        if (*offset + cmp->y_dct_res_comp_len > data_len) return -1;
        cmp->y_dct_res_comp = g_malloc(cmp->y_dct_res_comp_len);
        if (!cmp->y_dct_res_comp) return -1;
        memcpy(cmp->y_dct_res_comp, data + *offset, cmp->y_dct_res_comp_len);
        *offset += cmp->y_dct_res_comp_len;
    }

    /* cb_dct_res (压缩后) */
    if (*offset + 4 > data_len) return -1;
    cmp->cb_dct_res_comp_len = read_u32(data + *offset);
    *offset += 4;
    if (cmp->cb_dct_res_comp_len > 0) {
        if (*offset + cmp->cb_dct_res_comp_len > data_len) return -1;
        cmp->cb_dct_res_comp = g_malloc(cmp->cb_dct_res_comp_len);
        if (!cmp->cb_dct_res_comp) return -1;
        memcpy(cmp->cb_dct_res_comp, data + *offset, cmp->cb_dct_res_comp_len);
        *offset += cmp->cb_dct_res_comp_len;
    }

    /* cr_dct_res (压缩后) */
    if (*offset + 4 > data_len) return -1;
    cmp->cr_dct_res_comp_len = read_u32(data + *offset);
    *offset += 4;
    if (cmp->cr_dct_res_comp_len > 0) {
        if (*offset + cmp->cr_dct_res_comp_len > data_len) return -1;
        cmp->cr_dct_res_comp = g_malloc(cmp->cr_dct_res_comp_len);
        if (!cmp->cr_dct_res_comp) return -1;
        memcpy(cmp->cr_dct_res_comp, data + *offset, cmp->cr_dct_res_comp_len);
        *offset += cmp->cr_dct_res_comp_len;
    }

    return 0;
}

/* 内部解析函数: 从内存中解析 cmp_data */
static int cmp_parse_internal(const uint8_t *data, size_t data_len, cmp_data_t *cmp)
{
    memset(cmp, 0, sizeof(*cmp));

    size_t offset = 0;

    /* 魔数 */
    if (data_len < CMP_MAGIC_LEN || memcmp(data, CMP_MAGIC, CMP_MAGIC_LEN) != 0) {
        fprintf(stderr, "[restore] 无效的 cmp 文件 (魔数不匹配)\n");
        return -1;
    }
    offset += CMP_MAGIC_LEN;

    /* 版本 */
    if (offset + 2 > data_len) return -1;
    cmp->version = read_u16(data + offset);
    offset += 2;

    if (cmp->version < 5 || cmp->version > CMP_VERSION) {
        fprintf(stderr, "[restore] 不支持的 cmp 版本: %u (支持 5~%d)\n", cmp->version, CMP_VERSION);
        return -1;
    }

    /* diff_method */
    if (offset + 2 > data_len) return -1;
    cmp->diff_method = read_u16(data + offset);
    offset += 2;

    /* compress_method */
    if (offset + 2 > data_len) return -1;
    cmp->compress_method = read_u16(data + offset);
    offset += 2;

    /* base 路径 */
    if (offset + 4 > data_len) return -1;
    uint32_t base_path_len = read_u32(data + offset);
    offset += 4;

    if (base_path_len >= MAX_PATH_LEN || offset + base_path_len > data_len) return -1;
    memcpy(cmp->base_path, data + offset, base_path_len);
    cmp->base_path[base_path_len] = '\0';
    offset += base_path_len;

    /* JPEG 头部: 最高位为 CMP_JHEAD_DELTA_FLAG 时为 xdelta 差量载荷
     * (v8): u32 差量长度 (低 31 位) + u32 原始 head 长度 + 载荷。
     * 此时 jpeg_head/jpeg_head_len 暂存载荷, 差量在 restore_single_ex
     * 拿到 base 产物 head 后解码; ncomp 等待解码后采集。 */
    if (offset + 4 > data_len) return -1;
    uint32_t jhead_field = read_u32(data + offset);
    offset += 4;

    if (jhead_field & CMP_JHEAD_DELTA_FLAG) {
        cmp->jpeg_head_is_delta = 1;
        cmp->jpeg_head_len = jhead_field & ~CMP_JHEAD_DELTA_FLAG;
        if (cmp->jpeg_head_len == 0) return -1;

        if (offset + 4 > data_len) return -1;
        cmp->jpeg_head_orig_len = read_u32(data + offset);
        offset += 4;
        if (cmp->jpeg_head_orig_len == 0) return -1;

        if (offset + cmp->jpeg_head_len > data_len) return -1;
        cmp->jpeg_head = g_malloc(cmp->jpeg_head_len);
        if (!cmp->jpeg_head) return -1;
        memcpy(cmp->jpeg_head, data + offset, cmp->jpeg_head_len);
        offset += cmp->jpeg_head_len;
    } else {
        cmp->jpeg_head_len = jhead_field;

        if (cmp->jpeg_head_len > 0) {
            if (offset + cmp->jpeg_head_len > data_len) return -1;
            cmp->jpeg_head = g_malloc(cmp->jpeg_head_len);
            if (!cmp->jpeg_head) return -1;
            memcpy(cmp->jpeg_head, data + offset, cmp->jpeg_head_len);
            offset += cmp->jpeg_head_len;
            /* 分量数在解析时点采集一次 (1=灰度, 3=YCbCr), 下游直接消费 */
            cmp->ncomp = (uint8_t)jpeg_get_num_components(cmp->jpeg_head,
                                                           cmp->jpeg_head_len);
        }
    }

    /* cur 块结构 (v2) */
    if (offset + 12 > data_len) return -1;
    for (int c = 0; c < 3; c++)
        cmp->cur_blocks_w[c] = (int)read_u16(data + offset + c * 2);
    offset += 6;
    for (int c = 0; c < 3; c++)
        cmp->cur_blocks_h[c] = (int)read_u16(data + offset + c * 2);
    offset += 6;

    /* 根据不同方法解析额外数据 */
    switch (cmp->diff_method) {
        case METHOD_IMDEDUP:
            /* IMDEDUP 特有：不需要 offset_x, offset_y, flags, Y/Cb/Cr 压缩数据 */
            if (cmp_parse_imdedup_data(data, data_len, &offset, cmp) != 0) {
                fprintf(stderr, "[restore] IMDEDUP 数据解析失败\n");
                return -1;
            }
            break;

        case METHOD_COMPASS:
            /* 非 IMDEDUP 方法共享相同的数据结构 */
            if (cmp_parse_non_imdedup_data(data, data_len, &offset, cmp) != 0) {
                fprintf(stderr, "[restore] 非 IMDEDUP 数据解析失败 (method=%d)\n", cmp->diff_method);
                return -1;
            }
            break;

        default:
            fprintf(stderr, "[restore] 未知的 diff_method: %d\n", cmp->diff_method);
            return -1;
    }

    return 0;
}

void cmp_data_free(cmp_data_t *cmp)
{
    if (!cmp) return;
    g_free(cmp->jpeg_head);
    g_free(cmp->y_comp);
    g_free(cmp->cb_comp);
    g_free(cmp->cr_comp);
    g_free(cmp->kept_bitmap);
    g_free(cmp->kept_jpeg);
    g_free(cmp->y_dct_res_comp);
    g_free(cmp->cb_dct_res_comp);
    g_free(cmp->cr_dct_res_comp);
    g_free(cmp->cmds_comp);
    g_free(cmp->unique_jpeg_data);
}

/* ============================================================
 *  像素差量解压 (zstd + RLE) — shared by selective/quant/signed_quant
 * ============================================================ */

int decompress_pixel_diff(const cmp_data_t *cmp,
                          const int cur_bw[3], const int cur_bh[3],
                          pixel_diff_t *diff)
{
    int cur_w = cur_bw[0] * 8;
    int cur_h = cur_bh[0] * 8;
    int cur_cw = cur_bw[1] * 8;
    int cur_ch = cur_bh[1] * 8;
    get_pixel_dims_from_jpeg_head(cmp->jpeg_head, cmp->jpeg_head_len,
                                  &cur_w, &cur_h, &cur_cw, &cur_ch);

    size_t y_plane_size = (size_t)cur_w * cur_h;
    size_t cb_plane_size = (size_t)cur_cw * cur_ch;

    uint8_t *y_decomp = cmp_decompress_plane(cmp->y_comp, cmp->y_comp_len,
                                              y_plane_size * 2, cmp->compress_method, &diff->y_len);
    /* 灰度图 (head 1 分量): 色度平面尺寸为 0, cmp 中 cb/cr 段恒空,
     * 直接置空跳过解压 (g_malloc(0)=NULL 是正常语义而非分配失败) */
    uint8_t *cb_decomp = NULL, *cr_decomp = NULL;
    if (cb_plane_size > 0) {
        cb_decomp = cmp_decompress_plane(cmp->cb_comp, cmp->cb_comp_len,
                                          cb_plane_size * 4, cmp->compress_method, &diff->cb_len);
        cr_decomp = cmp_decompress_plane(cmp->cr_comp, cmp->cr_comp_len,
                                          cb_plane_size * 4, cmp->compress_method, &diff->cr_len);
    } else {
        diff->cb_len = 0;
        diff->cr_len = 0;
    }

    if (!y_decomp || (cb_plane_size > 0 && (!cb_decomp || !cr_decomp))) {
        fprintf(stderr, "[restore] 差量解压失败\n");
        g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);
        return -1;
    }

    DPRINTF("[restore] 像素差量解压完成 (RLE前): Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);

    size_t y_rle_len = 0, cb_rle_len = 0, cr_rle_len = 0;
    diff->y = rle_decode_zeros(y_decomp, diff->y_len, &y_rle_len);
    diff->cb = (cb_plane_size > 0)
             ? rle_decode_zeros(cb_decomp, diff->cb_len, &cb_rle_len) : NULL;
    diff->cr = (cb_plane_size > 0)
             ? rle_decode_zeros(cr_decomp, diff->cr_len, &cr_rle_len) : NULL;

    g_free(y_decomp); g_free(cb_decomp); g_free(cr_decomp);

    if (!diff->y || (cb_plane_size > 0 && (!diff->cb || !diff->cr))) {
        fprintf(stderr, "[restore] RLE 解码失败\n");
        g_free(diff->y); g_free(diff->cb); g_free(diff->cr);
        return -1;
    }

    diff->y_len = y_rle_len;
    diff->cb_len = cb_rle_len;
    diff->cr_len = cr_rle_len;

    DPRINTF("[restore] 像素差量RLE解码完成: Y=%zu, Cb=%zu, Cr=%zu bytes\n",
           diff->y_len, diff->cb_len, diff->cr_len);
    return 0;
}

/* ============================================================
 *  JPEG 头部工具函数
 * ============================================================ */

size_t check_jpeg_header(const uint8_t *data, size_t data_len, uint8_t marker)
{
    if (data_len < 4 || data[0] != 0xFF || data[1] != 0xD8)
        return 0;

    size_t pos = 2;
    while (pos + 1 < data_len) {
        if (data[pos] != 0xFF) {
            pos++;
            continue;
        }
        uint8_t m = data[pos + 1];
        /* 跳过填充字节 */
        if (m == 0xFF) { pos++; continue; }
        /* RST 标记无长度 */
        if (m >= 0xD0 && m <= 0xD7) { pos += 2; continue; }

        if (m == marker) {
            if (pos + 3 >= data_len) return 0;
            uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
            return pos + 2 + seg_len;
        }

        /* 其他标记: 跳过 */
        if (pos + 3 >= data_len) return 0;
        uint16_t seg_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];
        if (seg_len < 2) return 0;
        pos += 2 + seg_len;
    }
    return 0;
}

int get_pixel_dims_from_jpeg_head(const uint8_t *jpeg_head, size_t jpeg_head_len,
                                   int *width, int *height,
                                   int *chroma_width, int *chroma_height)
{
    if (!jpeg_head || jpeg_head_len == 0) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);

    size_t fake_len = jpeg_head_len + 2;
    uint8_t *fake = g_malloc(fake_len);
    if (!fake) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    memcpy(fake, jpeg_head, jpeg_head_len);
    fake[jpeg_head_len] = 0xFF;
    fake[jpeg_head_len + 1] = 0xD9;

    jpeg_mem_src(&cinfo, fake, fake_len);
    int ret = -1;
    if (jpeg_read_header(&cinfo, TRUE) == JPEG_HEADER_OK) {
        *width = (int)cinfo.image_width;
        *height = (int)cinfo.image_height;
        /* 分量数感知: 灰度 (1 分量) 无色度, 置 0; comp_info 由 libjpeg
         * 按 num_components 分配, 越界读是未定义行为 */
        *chroma_width = (cinfo.num_components >= 2)
                        ? (int)cinfo.comp_info[1].downsampled_width : 0;
        *chroma_height = (cinfo.num_components >= 2)
                        ? (int)cinfo.comp_info[1].downsampled_height : 0;
        ret = 0;
    }

    g_free(fake);
    jpeg_destroy_decompress(&cinfo);
    return ret;
}

/* ============================================================
 *  XOR 恢复 DCT 系数
 * ============================================================ */

void restore_dct_xor(const dct_coeff_t *base, const int16_t *diff,
                     size_t diff_len, int comp_idx, dct_coeff_t *out)
{
    int cur_bw  = out->blocks_w[comp_idx];
    int cur_bh  = out->blocks_h[comp_idx];
    int base_bw = base->blocks_w[comp_idx];
    int base_bh = base->blocks_h[comp_idx];

    /* 1. 先复制全部 diff 到 out */
    size_t diff_count = diff_len / sizeof(int16_t);
    size_t out_count = (size_t)cur_bw * cur_bh * 64;
    size_t copy_count = diff_count < out_count ? diff_count : out_count;
    for (size_t i = 0; i < copy_count; i++) {
        out->coeffs[comp_idx][i] = diff[i];
    }

    /* 2. 重叠区域: XOR 恢复 */
    int overlap_bw = cur_bw < base_bw ? cur_bw : base_bw;
    int overlap_bh = cur_bh < base_bh ? cur_bh : base_bh;

    for (int by = 0; by < overlap_bh; by++) {
        for (int bx = 0; bx < overlap_bw; bx++) {
            const int16_t *base_block = &base->coeffs[comp_idx][((size_t)by * base_bw + bx) * 64];
            int16_t *out_block = &out->coeffs[comp_idx][((size_t)by * cur_bw + bx) * 64];
            for (int i = 0; i < 64; i++) {
                out_block[i] = (int16_t)((uint16_t)out_block[i] ^ (uint16_t)base_block[i]);
            }
        }
    }
}

/* ============================================================
 *  JPEG 编码 (从 DCT 系数写回 JPG)
 * ============================================================ */

/* ============================================================
 *  差量链内存产物辅助
 * ============================================================ */

int restore_base_y_pixels(const restore_product_t *base, image_t **img_out)
{
    if (!base || !img_out) return -1;

    /* 1. 产物自带像素 (SQ/旋转路径节点) → 拷贝 Y 平面 */
    if (base->img) {
        image_t *im = image_create_y(base->img->width, base->img->height,
                                     base->img->chroma_width, base->img->chroma_height);
        if (!im) return -1;
        memcpy(im->data, base->img->data, (size_t)im->width * im->height);
        *img_out = im;
        return 0;
    }

    /* 2. 由产物 DCT + head 反演 (DCT 路径节点 / 文件产物)。
     *    与压缩端像素管道同源 (jpeg_decode_pixels_from_dct_coeffs),
     *    和 diff 阶段看到的 base 像素逐位一致 */
    if (!base->dct || !base->head || base->head_len == 0) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, base->head, base->head_len);
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_decompress(&cinfo);
        return -1;
    }
    int ret = jpeg_decode_pixels_from_dct_coeffs(&cinfo, base->dct, img_out);
    jpeg_destroy_decompress(&cinfo);
    return ret;
}

int product_derive_dct(restore_product_t *p)
{
    if (!p || p->dct || !p->img) return -1;
    if (p->img->y_only) return -1;   /* 需要三平面 (色度 DCT 也要反演) */

    size_t y_sz = (size_t)p->img->width * p->img->height;
    size_t c_sz = (size_t)p->img->chroma_width * p->img->chroma_height;
    /* 分量数感知: 灰度产物 (色度尺寸 0) 走单分量 FDCT 反演, cb/cr 传 NULL */
    const uint8_t *cb = (c_sz > 0) ? p->img->data + y_sz : NULL;
    const uint8_t *cr = (c_sz > 0) ? cb + c_sz : NULL;

    return jpeg_encode_pixels_to_dct_direct(p->img->data, cb, cr,
                                            p->img->width, p->img->height,
                                            p->img->chroma_width, p->img->chroma_height,
                                            p->head, p->head_len, &p->dct);
}

int encode_jpeg_from_dct(const char *output_path,
                         const dct_coeff_t *dct,
                         const uint8_t *jpeg_head, size_t jpeg_head_len)
{
    if (!jpeg_head || jpeg_head_len == 0) {
        fprintf(stderr, "[restore] 无 cur JPEG 头部, 无法编码\n");
        return -1;
    }

    DPRINTF("[restore] 编码参数: image=%ux%u\n",
           (unsigned)dct->blocks_w[0] * DCTSIZE, (unsigned)dct->blocks_h[0] * DCTSIZE);

    /* 编码 DCT 为 JPEG */
    uint8_t *mem_outbuf = NULL;
    size_t mem_outbuf_sz = 0;
    if (jpeg_encode_dct_to_mem(dct, jpeg_head, jpeg_head_len,
                               NULL, NULL, NULL, 1, /* include_header=1 */
                               0, /* optimize_coding=0: 复用 head 表,
                                   * 恢复的系数==原图系数, 表必覆盖 */
                               &mem_outbuf, &mem_outbuf_sz) != 0) {
        fprintf(stderr, "[restore] DCT编码为JPEG失败\n");
        return -1;
    }

    /* 检测 head 是否为渐进式 JPEG (SOF2 标记)。
     * 按 JPEG 标记结构解析 (与 jpeg_extract_head 一致), 不能盲扫字节:
     * APP 段 (EXIF 等) 内容可能含巧合的 0xFF 0xC0/0xC2 序列。
     * 基线 head: 用 head 替换编码输出头部, 保留原始 head → 文件级无损。
     * 渐进式 head: 其 Huffman 表与基线扫描不匹配, 直接用编码器完整输出
     * (含优化生成的基线表), 仅保证像素无损。 */
    int head_is_progressive = 0;
    {
        size_t pos = 2;
        while (pos + 1 < jpeg_head_len) {
            if (jpeg_head[pos] != 0xFF) { pos++; continue; }
            uint8_t marker = jpeg_head[pos + 1];
            if (marker == 0xFF) { pos++; continue; }
            if (marker >= 0xD0 && marker <= 0xD7) { pos += 2; continue; }
            if (marker == 0xDA) break;  /* SOS: 头部结束 */
            if (pos + 3 >= jpeg_head_len) break;
            if (marker == 0xC0 || marker == 0xC1) break;  /* 基线/扩展 SOF: 非渐进式 */
            if (marker == 0xC2) { head_is_progressive = 1; break; }  /* SOF2: 渐进式 */
            uint16_t seg_len = ((uint16_t)jpeg_head[pos + 2] << 8) | jpeg_head[pos + 3];
            if (seg_len < 2) break;
            pos += 2 + seg_len;
        }
    }

    if (head_is_progressive) {
        /* 渐进式: 保留原始 head 的 APP 元数据段 (EXIF 等), 扫描用编码器的渐进式输出。
         * 结构: SOI + 原始head的APP段(SOF之前) + 编码器输出的SOF之后部分(含SOF2/表/扫描)。 */
        size_t orig_app_end = 2;   /* 原始 head 中 SOF 之前的字节结束位置 */
        size_t enc_sof_pos = 0;    /* 编码器输出中 SOF 标记位置 */
        {
            size_t pos = 2;
            while (pos + 1 < jpeg_head_len) {
                if (jpeg_head[pos] != 0xFF) { pos++; break; }
                uint8_t m = jpeg_head[pos + 1];
                if (m == 0xFF) { pos++; continue; }
                if (m >= 0xD0 && m <= 0xD7) { pos += 2; continue; }
                if (m == 0xDA) break;
                if (pos + 3 >= jpeg_head_len) break;
                uint16_t segl = ((uint16_t)jpeg_head[pos+2] << 8) | jpeg_head[pos+3];
                if (segl < 2) break;
                if (m == 0xC0 || m == 0xC1 || m == 0xC2) { orig_app_end = pos; break; }
                pos += 2 + segl;
            }
            pos = 2;
            while (pos + 1 < mem_outbuf_sz) {
                if (mem_outbuf[pos] != 0xFF) { pos++; continue; }
                uint8_t m = mem_outbuf[pos + 1];
                if (m == 0xFF) { pos++; continue; }
                if (m >= 0xD0 && m <= 0xD7) { pos += 2; continue; }
                if (m == 0xDA) break;
                if (pos + 3 >= mem_outbuf_sz) break;
                uint16_t segl = ((uint16_t)mem_outbuf[pos+2] << 8) | mem_outbuf[pos+3];
                if (segl < 2) break;
                if (m == 0xC0 || m == 0xC1 || m == 0xC2) { enc_sof_pos = pos; break; }
                pos += 2 + segl;
            }
        }
        if (enc_sof_pos == 0) {
            /* 找不到 SOF, 直接写编码器完整输出 */
            FILE *fp = fopen(output_path, "wb");
            if (!fp) {
                fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
                g_free(mem_outbuf);
                return -1;
            }
            fwrite(mem_outbuf, 1, mem_outbuf_sz, fp);
            fclose(fp);
        } else {
            FILE *fp = fopen(output_path, "wb");
            if (!fp) {
                fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
                g_free(mem_outbuf);
                return -1;
            }
            /* SOI + 原始 APP 段 + 编码器 SOF 之后部分 */
            fwrite(jpeg_head, 1, orig_app_end, fp);
            fwrite(mem_outbuf + enc_sof_pos, 1, mem_outbuf_sz - enc_sof_pos, fp);
            fclose(fp);
        }
    } else {
        /* 基线: 用 jpeg_head 替换编码输出的头部, 保留原始 head */
        size_t scan_start = check_jpeg_header(mem_outbuf, mem_outbuf_sz, 0xDA);
        if (scan_start == 0) {
            fprintf(stderr, "[restore] 编码输出中未找到 SOS 标记, 直接写入\n");
            FILE *fp = fopen(output_path, "wb");
            if (!fp) {
                fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
                g_free(mem_outbuf);
                return -1;
            }
            fwrite(mem_outbuf, 1, mem_outbuf_sz, fp);
            fclose(fp);
        } else {
            size_t scan_data_len = mem_outbuf_sz - scan_start;
            FILE *fp = fopen(output_path, "wb");
            if (!fp) {
                fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
                g_free(mem_outbuf);
                return -1;
            }
            fwrite(jpeg_head, 1, jpeg_head_len, fp);
            fwrite(mem_outbuf + scan_start, 1, scan_data_len, fp);
            fclose(fp);
        }
    }

    DPRINTF("[restore] JPG 已恢复: %s\n", output_path);
    g_free(mem_outbuf);
    return 0;
}

/* ============================================================
 *  JPEG 编码 (从像素数据写回 JPG)
 * ============================================================ */

int encode_jpeg_pixels_with_head_replace(const char *output_path,
                                        const uint8_t *cur_y, const uint8_t *cur_cb, const uint8_t *cur_cr,
                                        int cur_w, int cur_h, int cur_cw, int cur_ch,
                                        const uint8_t *jpeg_head, size_t jpeg_head_len)
{
    if (!jpeg_head || jpeg_head_len == 0) {
        fprintf(stderr, "[restore] 无 JPEG 头部, 无法编码\n");
        return -1;
    }

    struct jpeg_compress_struct ccinfo;
    struct jpeg_error_mgr cjerr;
    ccinfo.err = jpeg_std_error(&cjerr);
    jpeg_create_compress(&ccinfo);

    struct jpeg_decompress_struct dcinfo;
    struct jpeg_error_mgr djerr;
    dcinfo.err = jpeg_std_error(&djerr);
    jpeg_create_decompress(&dcinfo);

    size_t fake_jpeg_len = jpeg_head_len + 3;
    uint8_t *fake_jpeg = g_malloc(fake_jpeg_len);
    if (!fake_jpeg) {
        jpeg_destroy_compress(&ccinfo);
        jpeg_destroy_decompress(&dcinfo);
        return -1;
    }
    memcpy(fake_jpeg, jpeg_head, jpeg_head_len);
    fake_jpeg[jpeg_head_len] = 0x00;
    fake_jpeg[jpeg_head_len + 1] = 0xFF;
    fake_jpeg[jpeg_head_len + 2] = 0xD9;

    jpeg_mem_src(&dcinfo, fake_jpeg, fake_jpeg_len);
    if (jpeg_read_header(&dcinfo, TRUE) != JPEG_HEADER_OK) {
        jpeg_destroy_compress(&ccinfo);
        jpeg_destroy_decompress(&dcinfo);
        g_free(fake_jpeg);
        return -1;
    }

    uint8_t *tmp_outbuf = NULL;
    unsigned long tmp_outbuf_sz = 0;
    jpeg_mem_dest(&ccinfo, &tmp_outbuf, &tmp_outbuf_sz);
    jpeg_copy_critical_parameters(&dcinfo, &ccinfo);

    /* 检测 head 是否为渐进式 (SOF2)。渐进式 head 必须以渐进式编码重建扫描段:
     * 若仍用基线编码, 下方拼接会把 head 的 SOF2 与基线式单扫描 (Ss=0,Se=63)
     * 拼在一起, 产出 libjpeg 解码器拒绝的"伪渐进"非法文件
     * (Invalid progressive parameters Ss=0 Se=63 Ah=0 Al=0)。
     * 处理方式与 DCT_SUB 路径 (image_utils.c jpeg_encode_dct_to_mem) 一致。 */
    int head_is_progressive = 0;
    size_t head_sof_pos = 0;   /* head 中首个 SOF (C0/C1/C2) 位置 */
    {
        size_t pos = 2;
        while (pos + 3 < jpeg_head_len) {
            if (jpeg_head[pos] != 0xFF) { pos++; continue; }
            uint8_t m = jpeg_head[pos + 1];
            if (m == 0xFF) { pos++; continue; }
            if (m >= 0xD0 && m <= 0xD7) { pos += 2; continue; }
            if (m == 0xDA) break;
            if (m == 0xC0 || m == 0xC1 || m == 0xC2) {
                head_sof_pos = pos;
                if (m == 0xC2) head_is_progressive = 1;
                break;
            }
            uint16_t seg_len = ((uint16_t)jpeg_head[pos + 2] << 8) | jpeg_head[pos + 3];
            if (seg_len < 2) break;
            pos += 2 + seg_len;
        }
    }
    if (head_is_progressive) {
        ccinfo.progressive_mode = TRUE;
        jpeg_simple_progression(&ccinfo);
    } else {
        ccinfo.progressive_mode = FALSE;
    }
    /* 让编码器自动生成完整 Huffman 表, 避免 Pillow 的优化表缺失符号 */
    ccinfo.optimize_coding = TRUE;

    /* 分量数感知: 灰度 head (1 分量) 走单平面 grayscale raw-data 编码,
     * 保证恢复文件与原图格式结构一致 (字节级无损的前提) */
    int ncomp = (dcinfo.num_components >= 1 && dcinfo.num_components <= 3)
                ? dcinfo.num_components : 3;

    ccinfo.image_width = (JDIMENSION)cur_w;
    ccinfo.image_height = (JDIMENSION)cur_h;
    ccinfo.input_components = ncomp;
    ccinfo.in_color_space = (ncomp == 1) ? JCS_GRAYSCALE : JCS_YCbCr;
    ccinfo.raw_data_in = TRUE;

    /* 关键: head 的 DRI 段会被保留拼入输出文件, 编码器必须按相同间隔写入
     * RST 标记, 否则解码器在 restart 边界找不到 RST, resync 会把后续熵数据
     * 当垃圾跳过 (Corrupt JPEG data: N extraneous bytes before marker 0xd9),
     * 图像自首个 restart 边界起损坏。
     * jpeg_copy_critical_parameters 不复制 restart_interval (默认 0), 必须显式设置 */
    ccinfo.restart_interval = dcinfo.restart_interval;

    jpeg_start_compress(&ccinfo, TRUE);

    int max_v_samp = ccinfo.max_v_samp_factor;
    int lines_per_mcu = max_v_samp * DCTSIZE;
    int y_row_stride = ccinfo.comp_info[0].width_in_blocks * DCTSIZE;
    int cb_row_stride = (ncomp >= 2) ? ccinfo.comp_info[1].width_in_blocks * DCTSIZE : 0;
    int cb_samp = (ncomp >= 2) ? ccinfo.comp_info[1].v_samp_factor : 0;

    size_t y_buf_sz = (size_t)lines_per_mcu * y_row_stride;
    size_t cb_buf_sz = (size_t)lines_per_mcu * cb_row_stride;
    uint8_t *y_buf = calloc(y_buf_sz, 1);
    uint8_t *cb_buf = (ncomp >= 2) ? calloc(cb_buf_sz, 1) : NULL;
    uint8_t *cr_buf = (ncomp >= 2) ? calloc(cb_buf_sz, 1) : NULL;
    JSAMPROW *y_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cb_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPROW *cr_ptrs = malloc(sizeof(JSAMPROW) * lines_per_mcu);
    JSAMPARRAY scanlines[3] = { y_ptrs, cb_ptrs, cr_ptrs };

    int y_row = 0, cb_row = 0;

    while (ccinfo.next_scanline < ccinfo.image_height) {
        for (int i = 0; i < lines_per_mcu; i++) {
            y_ptrs[i] = y_buf + (size_t)i * y_row_stride;
            if (ncomp >= 2) {
                cb_ptrs[i] = cb_buf + (size_t)i * cb_row_stride;
                cr_ptrs[i] = cr_buf + (size_t)i * cb_row_stride;
            }
        }

        for (int i = 0; i < lines_per_mcu && y_row + i < cur_h; i++) {
            int row = y_row + i;
            int copy_w = y_row_stride < cur_w ? y_row_stride : cur_w;
            memcpy(y_ptrs[i], cur_y + (size_t)row * cur_w, copy_w);
            if (copy_w < y_row_stride)
                memset(y_ptrs[i] + copy_w, 0, y_row_stride - copy_w);
        }
        int cb_lines = cb_samp * DCTSIZE;
        for (int i = 0; ncomp >= 2 && i < cb_lines && cb_row + i < cur_ch; i++) {
            int row = cb_row + i;
            int copy_w = cb_row_stride < cur_cw ? cb_row_stride : cur_cw;
            memcpy(cb_ptrs[i], cur_cb + (size_t)row * cur_cw, copy_w);
            if (copy_w < cb_row_stride)
                memset(cb_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
            memcpy(cr_ptrs[i], cur_cr + (size_t)row * cur_cw, copy_w);
            if (copy_w < cb_row_stride)
                memset(cr_ptrs[i] + copy_w, 0, cb_row_stride - copy_w);
        }

        jpeg_write_raw_data(&ccinfo, scanlines, lines_per_mcu);
        y_row += lines_per_mcu;
        cb_row += cb_samp * DCTSIZE;
    }

    jpeg_finish_compress(&ccinfo);

    free(y_buf); free(cb_buf); free(cr_buf);
    free(y_ptrs); free(cb_ptrs); free(cr_ptrs);

    int ret = -1;

    /* 写出 JPG */
    if (head_is_progressive && head_sof_pos > 2) {
        /* 渐进式 head: SOI + head 的元数据段 (首个 SOF 之前, 含 DQT/EXIF 等)
         * + 编码器完整输出 (自其 SOF2 起, 含渐进扫描脚本)。
         * 与 DCT_SUB 路径 encode_jpeg_from_dct 的渐进式拼接语义一致,
         * 保证输出为合法渐进式 JPEG (像素无损)。 */
        size_t enc_sof_pos = 0;
        {
            size_t p = 2;
            while (p + 3 < tmp_outbuf_sz) {
                if (tmp_outbuf[p] != 0xFF) { p++; continue; }
                uint8_t m = tmp_outbuf[p + 1];
                if (m == 0xFF) { p++; continue; }
                if (m >= 0xD0 && m <= 0xD7) { p += 2; continue; }
                if (m == 0xDA) break;
                if (m == 0xC0 || m == 0xC1 || m == 0xC2) { enc_sof_pos = p; break; }
                uint16_t sl = ((uint16_t)tmp_outbuf[p + 2] << 8) | tmp_outbuf[p + 3];
                if (sl < 2) break;
                p += 2 + sl;
            }
        }
        FILE *outfp = fopen(output_path, "wb");
        if (!outfp) {
            fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
        } else {
            if (enc_sof_pos > 0) {
                fwrite(jpeg_head, 1, head_sof_pos, outfp);
                fwrite(tmp_outbuf + enc_sof_pos, 1, tmp_outbuf_sz - enc_sof_pos, outfp);
            } else {
                /* 编码器输出中未找到 SOF (异常), 退回完整编码器输出 */
                fwrite(tmp_outbuf, 1, tmp_outbuf_sz, outfp);
            }
            fclose(outfp);
            ret = 0;
        }
    } else if (head_is_progressive) {
        /* 渐进式 head 但未定位到其 SOF (异常 head), 退回完整编码器输出
         * (基线式, 像素无损, 至少保证文件合法可解码) */
        FILE *outfp = fopen(output_path, "wb");
        if (!outfp) {
            fprintf(stderr, "[restore] 无法创建文件: %s\n", output_path);
        } else {
            fwrite(tmp_outbuf, 1, tmp_outbuf_sz, outfp);
            fclose(outfp);
            ret = 0;
        }
    } else {
        /* 基线 head: jpeg_head(去 DHT) + 编码器标准 DHT + 扫描数据(SOS起) */
        size_t scan_start = check_jpeg_header(tmp_outbuf, tmp_outbuf_sz, 0xDA);
        if (scan_start == 0) {
            fprintf(stderr, "[restore] 编码输出中未找到 SOS 标记, 直接写入\n");
            FILE *outfp = fopen(output_path, "wb");
            if (outfp) { fwrite(tmp_outbuf, 1, tmp_outbuf_sz, outfp); fclose(outfp); ret = 0; }
        } else {
            FILE *outfp = fopen(output_path, "wb");
            if (outfp) {
                /* 1. jpeg_head, 跳过 DHT (0xC4) 和 SOS (0xDA) */
                fwrite(jpeg_head, 1, 2, outfp);  /* SOI */
                size_t p = 2;
                while (p + 3 < jpeg_head_len) {
                    if (jpeg_head[p] != 0xFF) { p++; continue; }
                    uint8_t m = jpeg_head[p + 1];
                    if (m == 0xFF) { p++; continue; }
                    if (m == 0xDA) { p += 2 + (((uint16_t)jpeg_head[p+2]<<8)|jpeg_head[p+3]); break; }
                    uint16_t sl = ((uint16_t)jpeg_head[p + 2] << 8) | jpeg_head[p + 3];
                    if (m != 0xC4)
                        fwrite(jpeg_head + p, 1, (size_t)(2 + sl), outfp);
                    p += 2 + sl;
                }
                /* 2. 编码器输出: 从 DHT 段开始 (在 SOS 之前) 写到文件尾 */
                /*    找到编码器输出中第一个 DHT 的位置 */
                p = 2;
                size_t dht_start = 0;
                while (p + 3 < tmp_outbuf_sz) {
                    if (tmp_outbuf[p] != 0xFF) { p++; continue; }
                    uint8_t m = tmp_outbuf[p + 1];
                    if (m == 0xFF) { p++; continue; }
                    if (m == 0xDA) break;
                    uint16_t sl = ((uint16_t)tmp_outbuf[p + 2] << 8) | tmp_outbuf[p + 3];
                    if (m == 0xC4 && dht_start == 0) dht_start = p;
                    p += 2 + sl;
                }
                if (dht_start == 0) {
                    /* 无 DHT 段, 从 SOS 开始写 */
                    dht_start = scan_start;
                }
                fwrite(tmp_outbuf + dht_start, 1, tmp_outbuf_sz - dht_start, outfp);
                fclose(outfp);
                ret = 0;
            }
        }
    }

    g_free(tmp_outbuf);
    g_free(fake_jpeg);
    jpeg_destroy_compress(&ccinfo);
    jpeg_destroy_decompress(&dcinfo);

    if (ret == 0)
        DPRINTF("[restore] JPG 已恢复: %s\n", output_path);

    return ret;
}
