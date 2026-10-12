/**
 * recompress.h - JPEG 重压缩框架公共头文件
 *
 * 5级线程流水线: read → dct_decode → pixel_decode → recompress → write
 * 统一方法接口，每个方法单独一个 .c 文件
 */
#ifndef RECOMPRESS_H
#define RECOMPRESS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>

/* ============================================================
 *  常量定义
 * ============================================================ */

#define MAX_PATH_LEN      512
#define PIPE_QUEUE_LIMIT   16

/* 调试打印开关 */
#ifndef DEBUG_PRINTF
#define DEBUG_PRINTF 1
#endif

#if DEBUG_PRINTF
#define DPRINTF(...) do { printf(__VA_ARGS__); fflush(stdout); } while(0)
#else
#define DPRINTF(...) do { ((void)0); } while(0)
#endif

/* ============================================================
 *  类型定义
 * ============================================================ */

/* YCbCr 图像 (三平面连续存储) */
typedef struct {
    uint8_t *data;          /* Y[height*width] + Cb[ch*cw] + Cr[ch*cw] */
    int      width;
    int      height;
    int      chroma_width;
    int      chroma_height;
} image_t;

/* DCT 系数 (量化后, 三分量独立块网格) */
typedef struct dct_coeff_s {
    int16_t *coeffs[3];     /* [comp][block_row*blocks_per_row + block_col][64] */
    int      blocks_w[3];
    int      blocks_h[3];
} dct_coeff_t;

dct_coeff_t *dct_coeff_create(const int blocks_w[3], const int blocks_h[3]);
void         dct_coeff_destroy(dct_coeff_t *dct);

/* 流水线传递的条目 */
typedef struct pipe_item_s {
    char     filepath[MAX_PATH_LEN];
    char     rel_path[MAX_PATH_LEN];   /* 相对 input_dir 的路径 (含子目录+文件名), 供保留目录结构 */

    /* pipe_read 产出 */
    uint8_t *raw_data;
    size_t   raw_size;
    size_t   orig_size;

    /* pipe_decode 产出 (拆分: dct_decode → pixel_decode 两阶段) */
    dct_coeff_t *dec_dct;    /* 量化后 DCT 系数 (dct_decode 产出; naive 直接使用,
                              * cheng/mlic 由 pixel_decode 消费后释放) */
    uint8_t *dec_data;       /* RGB 像素 (w*h*3 连续存储, cheng/mlic 方法使用) */
    int      dec_w;
    int      dec_h;
    uint8_t *jpeg_head;      /* JPEG 头 (dct_decode 提取, 供像素 pipe 重建 cinfo) */
    size_t   jpeg_head_len;

    /* pipe_recompress 产出 */
    uint8_t *cmp_data;
    size_t   cmp_len;

    char     output_path[MAX_PATH_LEN];
} pipe_item_t;

/* 根据 rel_path 设置输出路径 (保留子目录结构), 扩展名替换为 ext */
static inline void set_output_path_ext(pipe_item_t *item, const char *ext)
{
    const char *base = (item->rel_path[0] != '\0') ? item->rel_path : item->filepath;
    size_t blen = strlen(base);
    const char *dot = strrchr(base, '.');
    if (dot) blen = (size_t)(dot - base);
    size_t extlen = strlen(ext);
    if (blen > MAX_PATH_LEN - extlen - 1) blen = MAX_PATH_LEN - extlen - 1;
    memcpy(item->output_path, base, blen);
    memcpy(item->output_path + blen, ext, extlen + 1);  /* 含 '\0' */
}

/* 重压缩方法统一接口 */
typedef int (*recompress_func_t)(struct pipe_item_s *item);
typedef int (*recompress_init_func_t)(int quality);
typedef void (*recompress_fini_func_t)(void);

typedef struct {
    const char              *name;
    int                      needs_decode;   /* 1=方法需要解码; 0=不需要 */
    int                      decode_dct;     /* 1=解码到 DCT 系数 (naive); 0=解码到 RGB (cheng/mlic) */
    recompress_init_func_t   init;
    recompress_fini_func_t   fini;
    recompress_func_t        process;
} recompress_method_t;

/* 流水线 stage */
typedef int  (*pipe_func_t)(struct pipe_item_s *item);

typedef struct {
    const char  *name;
    pipe_func_t  process;
} pipe_stage_t;

typedef struct {
    pipe_stage_t         *stages;
    int                   count;
    const char           *input_dir;
    const char           *output_dir;
    GAsyncQueue          **queues;
    GThread              **threads;
    const recompress_method_t *method;  /* 选中的方法 */
    int                   quality;      /* 选中的质量等级 */
} pipeline_t;

/* ============================================================
 *  公共函数声明
 * ============================================================ */

/* pipeline.c */
pipe_item_t *pipe_item_create(void);
void         pipe_item_destroy(pipe_item_t *item);
pipeline_t  *pipeline_create(const char *input_dir, const char *output_dir,
                             const recompress_method_t *method, int quality,
                             int png_mode);
int          pipeline_run(pipeline_t *pl);
void         pipeline_destroy(pipeline_t *pl);

/* pipe_read.c */
int  pipe_read_init(const char *input_dir);
int  pipe_read_process(pipe_item_t *item);
void pipe_read_cleanup(void);

/* pipe_decode.c */
int  pipe_decode_init(void);
int  pipe_decode_dct_process(pipe_item_t *item);
int  pipe_decode_pixel_process(pipe_item_t *item);
void pipe_decode_cleanup(void);
void pipe_decode_set_mode(int needs_decode, int decode_dct);

/* pipe_recompress.c */
int  pipe_recompress_init(const recompress_method_t *method, int quality);
int  pipe_recompress_process(pipe_item_t *item);
void pipe_recompress_cleanup(void);
const recompress_method_t *get_method_registry(int *count_out);

/* pipe_write.c */
int  pipe_write_init(const char *output_dir);
int  pipe_write_process(pipe_item_t *item);
void pipe_write_cleanup(void);

/* jpeg_utils.c */
int  jpeg_decode_to_pixels(const uint8_t *data, size_t data_len, image_t **image_out);
int  jpeg_decode_to_rgb(const uint8_t *data, size_t data_len,
                        uint8_t **rgb_out, int *w_out, int *h_out);
/* 从全尺寸 (可能 padded) RGB 缓冲 crop 出左上 crop_w x crop_h 区域
 * (新分配 *dst_out, 调用者释放; 恢复端免编码模式取原始尺寸像素用) */
int  crop_rgb(const uint8_t *src, int src_w, int src_h,
              int crop_w, int crop_h, uint8_t **dst_out);
/* PNG 解码 (png_utils.c, libpng): 任意 PNG (灰度/RGB/调色板/带 alpha,
 * 8/16-bit, 含 interlace) 解码为 8-bit RGB (w*h*3, 调用者释放) */
int  png_decode_to_rgb(const uint8_t *data, size_t data_len,
                       uint8_t **rgb_out, int *w_out, int *h_out);
/* PNG 文件魔数 (137 'P' 'N' 'G' \r \n \x1a \n) */
static inline int is_png_bytes(const uint8_t *d, size_t n)
{
    return n >= 8 && d[0] == 0x89 && d[1] == 0x50 && d[2] == 0x4E &&
           d[3] == 0x47 && d[4] == 0x0D && d[5] == 0x0A &&
           d[6] == 0x1A && d[7] == 0x0A;
}
int  estimate_jpeg_quality(const uint8_t *raw_data, size_t raw_size, int *q_out);
int  jpeg_extract_head(const uint8_t *data, size_t data_len,
                       uint8_t **head_out, size_t *head_len_out);
int  jpeg_encode_pixels_with_quality(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                     int w, int h, int cw, int ch,
                                     const uint8_t *jpeg_head, size_t jpeg_head_len,
                                     int quality, int include_head,
                                     uint8_t **out_data, size_t *out_len);
int  jpeg_encode_from_rgb(const uint8_t *rgb_full, int w_full, int h_full,
                           int crop_w, int crop_h, int quality,
                           uint8_t **out_data, size_t *out_len);
/* 按源 JPEG 头 (量化表/采样因子/Huffman) 编码 RGB, 恢复端精确重建用 */
int  jpeg_encode_from_rgb_with_head(const uint8_t *rgb_full, int w, int h,
                                    const uint8_t *jpeg_head, size_t jpeg_head_len,
                                    uint8_t **out_data, size_t *out_len);
/* DCT 域转码 */
struct jpeg_decompress_struct;   /* 前向声明: 本头文件不包含 jpeglib.h */
int  jpeg_decode_to_dct(const uint8_t *data, size_t data_len, dct_coeff_t **dct_out);
int  jpeg_decode_rgb_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                     const dct_coeff_t *dct,
                                     uint8_t **rgb_out, int *w_out, int *h_out);
int  jpeg_requantize_encode_dct(const uint8_t *raw_data, size_t raw_size,
                                const dct_coeff_t *dct, int new_Q,
                                uint8_t **out_data, size_t *out_len);

/* PNG 模式 (recompress --png): 只读 .png, 解码为 RGB 像素后直接送模型压缩
 * (DLPR/MLIC 的模型输入本就是 RGB, 与 JPEG 路径共用同一套压缩/恢复协议;
 * 由 pipeline_create 设置, pipe_read/pipe_decode/pipe_write/方法查询) */
void recompress_set_png_mode(int on);
int  recompress_png_mode(void);

/* 方法声明 */
int method_naive_process(pipe_item_t *item);
int method_naive_init(int quality);
void method_naive_fini(void);
int method_jxl_init(int quality);
void method_jxl_fini(void);
int method_jxl_process(pipe_item_t *item);
int method_jxl_restore_process(pipe_item_t *item);
int method_cheng_process(pipe_item_t *item);
int method_cheng_init(int quality);
void method_cheng_fini(void);
int method_cheng_restore_process(pipe_item_t *item);
int method_cheng_restore_init(int quality);
void method_cheng_restore_fini(void);
int method_mlic_process(pipe_item_t *item);
int method_mlic_init(int quality);
void method_mlic_fini(void);
int method_mlic_restore_process(pipe_item_t *item);
int method_mlic_restore_init(int quality);
void method_mlic_restore_fini(void);
int method_dlpr_process(pipe_item_t *item);
int method_dlpr_init(int quality);
void method_dlpr_fini(void);
int method_dlpr_restore_process(pipe_item_t *item);
int method_dlpr_restore_init(int quality);
void method_dlpr_restore_fini(void);
/* -q → (variant, tau) 映射: q=0 -> (ll, 0) 无损; q>=1 -> (nll, q) 近无损
 * (tau=q, q>5 按 DLPR 官方实现截断为 5) */
void method_dlpr_quality_map(int quality, int *variant, int *tau);
int method_jpegls_init(int quality);
void method_jpegls_fini(void);
int method_jpegls_process(pipe_item_t *item);
int method_jpegls_restore_process(pipe_item_t *item);

/* 可选: 保留 "重编码前" 的全尺寸还原 RGB (默认关闭, 关闭时行为与原先一致)。
 * 供绝对误差判定实验 (bench_mlic_absq) 读取与 abs_delta 同口径的内存像素:
 * 返回值指针在下次 restore_process / fini / set_keep_rgb(0) 前有效。 */
void method_mlic_restore_set_keep_rgb(int on);
int  method_mlic_restore_get_kept_rgb(const uint8_t **rgb_full,
                                      int *w_full, int *h_full);

/* ---- 恢复端 "免编码" raw 模式 (restore+IQA 合并 bench 用) ----
 * 开启后 restore_process 解出 RGB 后不再 JPEG 编码/不产出 cmp_data,
 * 而是 crop 到原始尺寸保留在模块缓冲, 经 get_raw_rgb 取出 (crop 后的
 * 原始尺寸 RGB; 指针在下次 restore_process / set_raw_mode(0) / fini 前有效)。
 * 与 keep_rgb (保留 padded 全尺寸) 互不影响。 */
void method_dlpr_restore_set_raw_mode(int on);
int  method_dlpr_restore_get_raw_rgb(const uint8_t **rgb, int *w, int *h);
void method_mlic_restore_set_raw_mode(int on);
int  method_mlic_restore_get_raw_rgb(const uint8_t **rgb, int *w, int *h);

/* 工具函数 */
int  ensure_dir_exists(const char *dir_path);

/* image 创建/销毁 */
image_t *image_create(int width, int height, int chroma_width, int chroma_height);
void      image_destroy(image_t *img);

#endif /* RECOMPRESS_H */
