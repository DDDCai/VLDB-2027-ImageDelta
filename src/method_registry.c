/**
 * method_registry.c - 方法注册表
 *
 * 每个总方法在这里注册其 feature / diff / compress / restore 函数。
 * 新增方法只需: (1) 实现各阶段函数 (2) 在 method_table 中添加一行。
 */
#include <stdio.h>
#include <string.h>
#include "image_dedup.h"

/* ============================================================
 *  各方法的函数声明 (extern)
 * ============================================================ */

/* ---- Feature 方法 ---- */
extern int  feature_window_init(void);
extern void feature_window_cleanup(void);

extern int  feature_imdedup_init(void);
extern void feature_imdedup_cleanup(void);
extern int  feature_imdedup_process(pipe_item_t *item);

/* ---- Diff 方法 ---- */
extern int  diff_pixel_init(void);
extern void diff_pixel_cleanup(void);
extern int  diff_pixel_process(pipe_item_t *item);

extern int  diff_dct_init(void);
extern void diff_dct_cleanup(void);
extern int  diff_dct_process(pipe_item_t *item);

extern int  diff_entropy_init(void);
extern void diff_entropy_cleanup(void);
extern int  diff_entropy_process(pipe_item_t *item);

extern int  diff_imdedup_init(void);
extern void diff_imdedup_cleanup(void);
extern int  diff_imdedup_process(pipe_item_t *item);

extern int  diff_quant_init(void);
extern void diff_quant_cleanup(void);
extern int  diff_quant_process(pipe_item_t *item);

extern int  diff_signed_quant_init(void);
extern void diff_signed_quant_cleanup(void);
extern int  diff_signed_quant_process(pipe_item_t *item);

extern int  diff_dct_sub_init(void);
extern void diff_dct_sub_cleanup(void);
extern int  diff_dct_sub_process(pipe_item_t *item);

extern int  diff_adaptive_init(void);
extern void diff_adaptive_cleanup(void);
extern int  diff_adaptive_process(pipe_item_t *item);

extern int  diff_compass_init(void);
extern void diff_compass_cleanup(void);
extern int  diff_compass_process(pipe_item_t *item);

/* ---- Compress 方法 ---- */

/* 独立压缩方法的 init/cleanup/process 函数 */
extern int  compress_pixel_sub_init(void);
extern void compress_pixel_sub_cleanup(void);
extern int  compress_pixel_sub_process(pipe_item_t *item);

extern int  compress_dct_xor_init(void);
extern void compress_dct_xor_cleanup(void);
extern int  compress_dct_xor_process(pipe_item_t *item);

extern int  compress_pixel_entropy_init(void);
extern void compress_pixel_entropy_cleanup(void);
extern int  compress_pixel_entropy_process(pipe_item_t *item);

extern int  compress_pixel_sub_png_init(void);
extern void compress_pixel_sub_png_cleanup(void);
extern int  compress_pixel_sub_png_process(pipe_item_t *item);

extern int  compress_imdedup_init(void);
extern void compress_imdedup_cleanup(void);
extern int  compress_imdedup_process(pipe_item_t *item);

extern int  compress_delta_jpeg_init(void);
extern void compress_delta_jpeg_cleanup(void);
extern int  compress_delta_jpeg_process(pipe_item_t *item);

/* compress_adaptive */
extern int  compress_adaptive_init(void);
extern void compress_adaptive_cleanup(void);
extern int  compress_adaptive_process(pipe_item_t *item);

/* compress_dct_sub 复用 compress_dct_xor */

/* ---- Restore 方法 ---- */
extern int  restore_by_pixel(const char *output_path, const void *cmp_data,
                             const dct_coeff_t *base_dct,
                             const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_pixel_png(const char *output_path, const void *cmp_data,
                                 const dct_coeff_t *base_dct,
                                 const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_dct(const char *output_path, const void *cmp_data,
                           const dct_coeff_t *base_dct,
                           const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_selective(const char *output_path, const void *cmp_data,
                                 const dct_coeff_t *base_dct,
                                 const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_imdedup(const char *output_path, const void *cmp_data,
                               const dct_coeff_t *base_dct,
                               const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_delta_jpeg(const char *output_path, const void *cmp_data,
                                   const dct_coeff_t *base_dct,
                                   const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_quant(const char *output_path, const void *cmp_data,
                            const dct_coeff_t *base_dct,
                            const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_signed_quant(const char *output_path, const void *cmp_data,
                                     const dct_coeff_t *base_dct,
                                     const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_dct_sub(const char *output_path, const void *cmp_data,
                               const dct_coeff_t *base_dct,
                               const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_adaptive(const char *output_path, const void *cmp_data,
                                const dct_coeff_t *base_dct,
                                const int cur_bw[3], const int cur_bh[3]);
extern int  restore_by_compass(const char *output_path, const void *cmp_data,
                               const dct_coeff_t *base_dct,
                               const int cur_bw[3], const int cur_bh[3]);

/* ============================================================
 *  方法注册表
 * ============================================================ */

static const method_desc_t method_table[] = {
    /* METHOD_PIXEL_SUB: 像素减法 + zstd */
    {
        .method_id          = METHOD_PIXEL_SUB,
        .name               = "pixel_sub",
        .description        = "Pixel subtraction + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_pixel_init,
        .diff_cleanup       = diff_pixel_cleanup,
        .diff_process       = diff_pixel_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 0,
        .comp_init          = compress_pixel_sub_init,
        .comp_cleanup       = compress_pixel_sub_cleanup,
        .comp_process       = compress_pixel_sub_process,
        .restore            = restore_by_pixel,
        .compress_method_id = 1,  /* zstd */
    },
    /* METHOD_DCT_XOR: DCT域XOR + zstd */
    {
        .method_id          = METHOD_DCT_XOR,
        .name               = "dct_xor",
        .description        = "DCT XOR + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_dct_init,
        .diff_cleanup       = diff_dct_cleanup,
        .diff_process       = diff_dct_process,
        .diff_need_pixel    = 0,
        .diff_need_dct      = 1,
        .comp_init          = compress_dct_xor_init,
        .comp_cleanup       = compress_dct_xor_cleanup,
        .comp_process       = compress_dct_xor_process,
        .restore            = restore_by_dct,
        .compress_method_id = 1,
    },
    /* METHOD_PIXEL_ENTROPY: 选择性像素(熵值判定) + zstd */
    {
        .method_id          = METHOD_PIXEL_ENTROPY,
        .name               = "pixel_entropy",
        .description        = "Selective pixel (entropy) + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_entropy_init,
        .diff_cleanup       = diff_entropy_cleanup,
        .diff_process       = diff_entropy_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 1,
        .comp_init          = compress_pixel_entropy_init,
        .comp_cleanup       = compress_pixel_entropy_cleanup,
        .comp_process       = compress_pixel_entropy_process,
        .restore            = restore_by_selective,
        .compress_method_id = 1,
    },
    /* METHOD_IMDEDUP: DCT块去重 + zstd */
    {
        .method_id          = METHOD_IMDEDUP,
        .name               = "imdedup",
        .description        = "DCT block dedup + zstd",
        .feat_init          = feature_imdedup_init,
        .feat_cleanup       = feature_imdedup_cleanup,
        .feat_process       = feature_imdedup_process,
        .need_pixel_decode  = 0,
        .diff_init          = diff_imdedup_init,
        .diff_cleanup       = diff_imdedup_cleanup,
        .diff_process       = diff_imdedup_process,
        .diff_need_pixel    = 0,
        .diff_need_dct      = 1,
        .comp_init          = compress_imdedup_init,
        .comp_cleanup       = compress_imdedup_cleanup,
        .comp_process       = compress_imdedup_process,
        .restore            = restore_by_imdedup,
        .compress_method_id = 1,
    },
    /* METHOD_PIXEL_SUB_PNG: 像素减法 + PNG_pred+zstd */
    {
        .method_id          = METHOD_PIXEL_SUB_PNG,
        .name               = "pixel_sub_png",
        .description        = "Pixel subtraction + PNG pred + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_pixel_init,
        .diff_cleanup       = diff_pixel_cleanup,
        .diff_process       = diff_pixel_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 0,
        .comp_init          = compress_pixel_sub_png_init,
        .comp_cleanup       = compress_pixel_sub_png_cleanup,
        .comp_process       = compress_pixel_sub_png_process,
        .restore            = restore_by_pixel_png,
        .compress_method_id = 2,  /* PNG_pred+zstd */
    },
    /* METHOD_DELTA_JPEG: 选择性像素(熵值判定) + JPEG差量压缩 */
    {
        .method_id          = METHOD_DELTA_JPEG,
        .name               = "delta_jpeg",
        .description        = "Selective pixel (entropy) + JPEG delta",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_entropy_init,
        .diff_cleanup       = diff_entropy_cleanup,
        .diff_process       = diff_entropy_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 1,
        .comp_init          = compress_delta_jpeg_init,
        .comp_cleanup       = compress_delta_jpeg_cleanup,
        .comp_process       = compress_delta_jpeg_process,
        .restore            = restore_by_delta_jpeg,
        .compress_method_id = 3,  /* JPEG delta */
    },
    /* METHOD_DELTA_QUANT: 量化差量(熵值判定) + zstd */
    {
        .method_id          = METHOD_DELTA_QUANT,
        .name               = "delta_quant",
        .description        = "Quantized diff (entropy) + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_quant_init,
        .diff_cleanup       = diff_quant_cleanup,
        .diff_process       = diff_quant_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 0,  /* 有损，不计算DCT残差 */
        .comp_init          = compress_pixel_entropy_init,
        .comp_cleanup       = compress_pixel_entropy_cleanup,
        .comp_process       = compress_pixel_entropy_process,
        .restore            = restore_by_quant,
        .compress_method_id = 1,  /* zstd */
    },
    /* METHOD_DELTA_SIGNED_QUANT: 带符号有损量化差量(熵值判定) + zstd */
    {
        .method_id          = METHOD_DELTA_SIGNED_QUANT,
        .name               = "delta_signed_quant",
        .description        = "Signed quantized diff (entropy) + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_signed_quant_init,
        .diff_cleanup       = diff_signed_quant_cleanup,
        .diff_process       = diff_signed_quant_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 0,  /* 有损，不计算DCT残差 */
        .comp_init          = compress_pixel_entropy_init,
        .comp_cleanup       = compress_pixel_entropy_cleanup,
        .comp_process       = compress_pixel_entropy_process,
        .restore            = restore_by_signed_quant,
        .compress_method_id = 1,  /* zstd */
    },
    /* METHOD_DCT_SUB: DCT域减法差量 + zstd */
    {
        .method_id          = METHOD_DCT_SUB,
        .name               = "dct_sub",
        .description        = "DCT subtraction + zstd",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_dct_sub_init,
        .diff_cleanup       = diff_dct_sub_cleanup,
        .diff_process       = diff_dct_sub_process,
        .diff_need_pixel    = 0,
        .diff_need_dct      = 1,
        .comp_init          = compress_dct_xor_init,
        .comp_cleanup       = compress_dct_xor_cleanup,
        .comp_process       = compress_dct_xor_process,
        .restore            = restore_by_dct_sub,
        .compress_method_id = 1,
    },
    /* METHOD_ADAPTIVE: 自适应 DCT_SUB(无损) / SIGNED_QUANT */
    {
        .method_id          = METHOD_ADAPTIVE,
        .name               = "adaptive",
        .description        = "Adaptive DCT_SUB / SignedQuant",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_adaptive_init,
        .diff_cleanup       = diff_adaptive_cleanup,
        .diff_process       = diff_adaptive_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 1,
        .comp_init          = compress_adaptive_init,
        .comp_cleanup       = compress_adaptive_cleanup,
        .comp_process       = compress_adaptive_process,
        .restore            = restore_by_adaptive,
        .compress_method_id = 1,
    },
    /* METHOD_COMPASS: 旋转/翻转自适应 */
    {
        .method_id          = METHOD_COMPASS,
        .name               = "compass",
        .description        = "Adaptive with rotation/flip detection",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_compass_init,
        .diff_cleanup       = diff_compass_cleanup,
        .diff_process       = diff_compass_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 1,
        .comp_init          = compress_adaptive_init,
        .comp_cleanup       = compress_adaptive_cleanup,
        .comp_process       = compress_adaptive_process,
        .restore            = restore_by_compass,
        .compress_method_id = 1,
    },
};

#define METHOD_TABLE_SIZE (sizeof(method_table) / sizeof(method_table[0]))

const method_desc_t *method_get_current(void)
{
    return method_get_by_id(METHOD);
}

const method_desc_t *method_get_by_id(int method_id)
{
    for (size_t i = 0; i < METHOD_TABLE_SIZE; i++) {
        if (method_table[i].method_id == method_id)
            return &method_table[i];
    }
    fprintf(stderr, "[method_registry] 未知方法 ID: %d\n", method_id);
    return &method_table[0];  /* 回退到第一个方法 */
}
