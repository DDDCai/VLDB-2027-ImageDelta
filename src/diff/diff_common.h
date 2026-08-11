#ifndef DIFF_COMMON_H
#define DIFF_COMMON_H

#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <jpeglib.h>
#include "image_dedup.h"

/* signed_quant / adaptive 共享: int16 差量溢出阈值 (|diff| > 127 无法存为 int8) */
#define OVERFLOW_THRESHOLD 127

#if DEBUG_DIFF_VISUALIZE
/**
 * write_gray_jpeg - 将灰度像素数据写入 JPEG 文件
 * @path:     输出文件路径
 * @pixels:   灰度像素数据 (uint8_t, width*height)
 * @width:    图像宽度
 * @height:   图像高度
 * 返回: 0 成功, -1 失败
 */
static inline int write_gray_jpeg(const char *path, const uint8_t *pixels,
                                   int width, int height)
{
    struct jpeg_compress_struct cinfo;
    struct jpeg_error_mgr jerr;
    FILE *fp = NULL;

    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_compress(&cinfo);

    fp = fopen(path, "wb");
    if (!fp) {
        fprintf(stderr, "[pipe_diff:vis] 无法创建文件: %s\n", path);
        jpeg_destroy_compress(&cinfo);
        return -1;
    }
    jpeg_stdio_dest(&cinfo, fp);

    cinfo.image_width      = (JDIMENSION)width;
    cinfo.image_height     = (JDIMENSION)height;
    cinfo.input_components = 1;
    cinfo.in_color_space   = JCS_GRAYSCALE;

    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, 90, TRUE);
    jpeg_start_compress(&cinfo, TRUE);

    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = (JSAMPROW)(pixels + (size_t)cinfo.next_scanline * width);
        jpeg_write_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_compress(&cinfo);
    fclose(fp);
    jpeg_destroy_compress(&cinfo);
    return 0;
}
#endif /* DEBUG_DIFF_VISUALIZE */

/**
 * detect_crop_offset - 通过匹配特征的位置差检测裁剪偏移
 * 遍历 cur 的每个特征, 在 base 的特征中找 hash 相同的,
 * 计算 offset = base_feat_pos - cur_feat_pos (像素),
 * 转换为 8 像素块单位, 投票取众数。
 * 若投票分散 (无一致偏移), 使用第一个匹配产生的偏移。
 * 若无匹配, 偏移为 (0,0) 即左上角对齐 (当前行为)。
 *
 * 返回: 最佳偏移的得票数 (0 = 无任何特征匹配, 1 = 仅一个特征匹配,
 *       可能不可靠)。调用方可据此决定是否值得做差量压缩。
 */
int detect_crop_offset(const pipe_item_t *cur, const pipe_item_t *base,
                       int16_t *offset_x, int16_t *offset_y);

/**
 * diff_skip_as_base - 清理 diff 字段, 将当前图片按 base 保留
 * (不做差量压缩)。与 selective_init_check 的"无相似图片"分支一致:
 * compress 阶段因 y_diff 为空而跳过, write 阶段按 base 处理。
 * 调用方需自行释放 base_item 引用。
 */
void diff_skip_as_base(pipe_item_t *item);

/**
 * compute_plane_sub_offset - 计算差量, base 平面按裁剪偏移对齐
 *
 * offset_x_px, offset_y_px: cur 的 (cx,cy) 对应 base 的 (cx+ox, cy+oy)
 * 若 base 对应坐标越界, diff = cur (减 0)
 */
void compute_plane_sub_offset(const uint8_t *cur, int cur_w, int cur_h,
                              const uint8_t *base, int base_w, int base_h,
                              int offset_x_px, int offset_y_px,
                              uint8_t *diff_out);

void compute_plane_sub_s16(const uint8_t *cur, int cur_w, int cur_h,
                           const uint8_t *base, int base_w, int base_h,
                           int offset_x_px, int offset_y_px,
                           int16_t *diff_out);

/**
 * create_fitted_base_image - 创建 DCT 拟合的 base 像素图
 *
 * 当 cur 与 base 的 offset 非8倍数时, 两图的 8x8 DCT 块边界错位,
 * 导致相同的像素值因 DCT 量化处理不同而产生较大差量。
 * 本函数将 base 重叠区域的像素放入一个 cur 大小的缓冲区
 * (非重叠区域用 128 中性灰填充), 然后用 cur 的 jpeg_head
 * 进行 DCT 量化往返变换, 使像素经历与 cur 相同的量化处理。
 *
 * 128 的选择: JPEG 中像素先减 128 再 FDCT, 128 经 level-shift 为 0,
 * FDCT 产生全零系数, 量化/反量化后仍为 0, IDCT 后加回 128 = 128,
 * 因此 roundtrip(128) = 128, 非重叠区域差量 = cur - 128。
 *
 * @optimize_chroma: 是否也优化色度分量 (仅当 cur/base 色度下采样方案相同时为 true)
 * @fitted_img_out:  [输出] 拟合后的像素图 (需调用 image_destroy 释放)
 * 返回: 0 成功, -1 失败
 */
int create_fitted_base_image(
    int cur_w, int cur_h,
    int cur_cw, int cur_ch,
    const uint8_t *base_y, int base_w, int base_h,
    const uint8_t *base_cb, const uint8_t *base_cr, int base_cw, int base_ch,
    int offset_x_px, int offset_y_px,
    int optimize_chroma,
    const uint8_t *jpeg_head, size_t jpeg_head_len,
    image_t **fitted_img_out);

/* 选择性差量共享函数 (diff_selective.c 中定义, compress_general.c 也需要调用) */
/**
 * selective_zero_kept_regions - 将差量图中被保留的子图区域填0
 */
void selective_zero_kept_regions(uint8_t *diff, int plane_w, int plane_h,
                                  int grid_size,
                                  const uint8_t *kept_bmp,
                                  int sg_cols, int sg_rows);

/**
 * selective_compute_dct_residual - 计算非保留区域的 DCT 残差
 * 对非保留区域: orig_dct XOR sim_dct; 保留区域填0
 */
void selective_compute_dct_residual(pipe_item_t *item,
                                      const uint8_t *p_cur_y, const uint8_t *p_cur_cb, const uint8_t *p_cur_cr,
                                      int w, int h, int chr_w, int chr_h,
                                      const uint8_t *bmp_y, const uint8_t *bmp_cb, const uint8_t *bmp_cr,
                                      int sg_y_cols, int sg_y_rows,
                                      int sg_cb_cols, int sg_cb_rows,
                                      int sg_cr_cols, int sg_cr_rows,
                                      int grid);

/* 熵值判定共享函数 (diff_selective.c 中定义, diff_entropy.c 中调用) */
void entropy_scan_plane(const uint8_t *diff, int plane_w, int plane_h,
                        int grid_size,
                        uint32_t (*histograms)[256], int *sg_counts,
                        int *subgrid_cols, int *subgrid_rows,
                        int offset_x, int offset_y,
                        int base_w, int base_h);

void entropy_classify(const uint32_t (*histograms)[256], const int *sg_counts,
                      int sg_cols, int sg_rows,
                      double threshold,
                      uint8_t *kept_bmp,
                      int offset_x, int offset_y,
                      int base_w, int base_h,
                      int grid_size);

/* entropy_classify_subgrids - 共享函数，diff_entropy.c / diff_quant.c 共用 */
int entropy_classify_subgrids(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
                               int need_layout_opt,
                               int16_t offset_x_px, int16_t offset_y_px,
                               const pipe_item_t *base_item,
                               uint8_t **out_kept_bmp, int *out_sg_y_cols, int *out_sg_y_rows,
                               int *out_sg_cb_cols, int *out_sg_cb_rows,
                               int *out_sg_cr_cols, int *out_sg_cr_rows,
                               size_t *out_bmp_y_len, size_t *out_bmp_cb_len, size_t *out_bmp_cr_len,
                               int *out_kept_count);

/* entropy_classify_subgrids_merge - OR-merge 变体，用于 signed_quant 等已有 bmp 的场景 */
int entropy_classify_subgrids_merge(pipe_item_t *item, int w, int h, int chr_w, int chr_h,
                                     int need_layout_opt,
                                     int16_t offset_x_px, int16_t offset_y_px,
                                     const pipe_item_t *base_item,
                                     uint8_t *kept_bmp,
                                     int sg_y_cols, int sg_y_rows,
                                     int sg_cb_cols, int sg_cb_rows,
                                     int sg_cr_cols, int sg_cr_rows,
                                     size_t bmp_y_len, size_t bmp_cb_len, size_t bmp_cr_len);

/* selective_compute_pixel_diff_s16 - int16 版像素差量计算 (signed_quant 用) */
int selective_compute_pixel_diff_s16(pipe_item_t *item,
                                      const pipe_item_t *base_item,
                                      int16_t offset_x_px, int16_t offset_y_px,
                                      int *out_need_layout_opt,
                                      int16_t **out_y_diff, size_t *out_y_size,
                                      int16_t **out_cb_diff, size_t *out_cb_size,
                                      int16_t **out_cr_diff, size_t *out_cr_size);

#if DEBUG_DIFF_VISUALIZE
void visualize_dct_diff(const char *base_name,
                        const char *comp_name,
                        const int16_t *diff, size_t diff_len,
                        int blocks_w, int blocks_h,
                        const char *output_dir);

void visualize_pixel_diff(const char *base_name,
                           const char *comp_name,
                           const uint8_t *diff, size_t diff_len,
                           int width, int height,
                           const char *output_dir);
#endif /* DEBUG_DIFF_VISUALIZE */

#endif /* DIFF_COMMON_H */
