/**
 * recompress.h - JPEG 重压缩框架公共头文件
 *
 * 3级线程流水线: read → recompress → write
 * 统一方法接口，每个方法单独一个 .c 文件
 */
#ifndef RECOMPRESS_H
#define RECOMPRESS_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <glib.h>

/* ============================================================
 *  常量定义
 * ============================================================ */

#define MAX_PATH_LEN      512
#define PIPE_QUEUE_LIMIT   16

#define NAIVE_QUALITY_DROP  5

#define DPRINTF(...) do { printf(__VA_ARGS__); fflush(stdout); } while(0)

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

/* 流水线传递的条目 */
typedef struct pipe_item_s {
    char     filepath[MAX_PATH_LEN];

    /* pipe_read 产出 */
    uint8_t *raw_data;
    size_t   raw_size;
    size_t   orig_size;

    /* pipe_recompress 产出 */
    uint8_t *cmp_data;
    size_t   cmp_len;

    char     output_path[MAX_PATH_LEN];
} pipe_item_t;

/* 重压缩方法统一接口 */
typedef int (*recompress_func_t)(struct pipe_item_s *item);

typedef struct {
    const char        *name;
    recompress_func_t  process;
} recompress_method_t;

/* 流水线 stage */
typedef int  (*pipe_func_t)(struct pipe_item_s *item);

typedef struct {
    const char  *name;
    pipe_func_t  process;
} pipe_stage_t;

typedef struct {
    pipe_stage_t      *stages;
    int                count;
    const char        *input_dir;
    const char        *output_dir;
    GAsyncQueue       **queues;
    GThread           **threads;
    recompress_func_t  recompress_fn;  /* 选中的方法 */
} pipeline_t;

/* ============================================================
 *  公共函数声明
 * ============================================================ */

/* pipeline.c */
pipe_item_t *pipe_item_create(void);
void         pipe_item_destroy(pipe_item_t *item);
pipeline_t  *pipeline_create(const char *input_dir, const char *output_dir,
                             recompress_func_t method_fn);
int          pipeline_run(pipeline_t *pl);
void         pipeline_destroy(pipeline_t *pl);

/* pipe_read.c */
int  pipe_read_init(const char *input_dir);
int  pipe_read_process(pipe_item_t *item);
void pipe_read_cleanup(void);

/* pipe_recompress.c */
int  pipe_recompress_init(recompress_func_t method_fn);
int  pipe_recompress_process(pipe_item_t *item);
void pipe_recompress_cleanup(void);
const recompress_method_t *get_method_registry(int *count_out);

/* pipe_write.c */
int  pipe_write_init(const char *output_dir);
int  pipe_write_process(pipe_item_t *item);
void pipe_write_cleanup(void);

/* jpeg_utils.c */
int  jpeg_decode_to_pixels(const uint8_t *data, size_t data_len, image_t **image_out);
int  estimate_jpeg_quality(const uint8_t *raw_data, size_t raw_size, int *q_out);
int  jpeg_encode_pixels_with_quality(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                     int w, int h, int cw, int ch,
                                     const uint8_t *jpeg_head, size_t jpeg_head_len,
                                     int quality, int include_head,
                                     uint8_t **out_data, size_t *out_len);

/* 方法声明 */
int method_naive_process(pipe_item_t *item);
int method_jxl_process(pipe_item_t *item);
int method_jxl_restore_process(pipe_item_t *item);

/* 工具函数 */
int  ensure_dir_exists(const char *dir_path);

/* image 创建/销毁 */
image_t *image_create(int width, int height, int chroma_width, int chroma_height);
void      image_destroy(image_t *img);

#endif /* RECOMPRESS_H */
