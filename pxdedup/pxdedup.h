/**
 * pxdedup.h - PXDedup 公共头文件
 *
 * 独立于主项目的像素块级去重工具，6级线程流水线，三路(Y/Cb/Cr)独立50x50块指纹去重。
 */
#ifndef PXDEDUP_H
#define PXDEDUP_H

#include <stddef.h>
#include <stdint.h>
#include <glib.h>

/* ============================================================
 *  常量定义
 * ============================================================ */

#define BLOCK_SIZE      50
#define SUB_SIZE         5
#define FP_HASH_LEN     20          /* SHA-1 原始字节数 */
#define FP_HEX_LEN      41          /* 20字节 hex + '\0' */
#define SUB_PER_BLOCK  ((BLOCK_SIZE/SUB_SIZE)*(BLOCK_SIZE/SUB_SIZE))  /* 100 */
#define MAX_PATH_LEN   512
#define PIPE_QUEUE_LIMIT 16

#define PXDEDUP_QUANT_DIV 5

#define CMP_MAGIC      "PXDD"
#define CMP_MAGIC_LEN   4
#define CMP_VERSION     1

#define COMPONENT_Y   0
#define COMPONENT_CB  1
#define COMPONENT_CR  2
#define NUM_COMPONENTS 3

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

/* SHA-1 指纹 (20 字节原始数据) */
typedef struct {
    uint8_t data[FP_HASH_LEN];
} fp_t;

/* YCbCr 图像 (三平面连续存储) */
typedef struct {
    uint8_t *data;          /* Y[height*width] + Cb[ch*cw] + Cr[ch*cw] */
    int      width;
    int      height;
    int      chroma_width;  /* 灰度图为 0 */
    int      chroma_height; /* 灰度图为 0 */
    int      ncomp;         /* 实际分量数: 1=灰度, 3=YCbCr */
} image_t;

/* DCT 系数 (量化后, 三分量独立块网格) */
typedef struct dct_coeff_s {
    int16_t *coeffs[3];     /* [comp][block_row*blocks_per_row + block_col][64] */
    int      blocks_w[3];
    int      blocks_h[3];
} dct_coeff_t;

dct_coeff_t *dct_coeff_create(const int blocks_w[3], const int blocks_h[3]);
void         dct_coeff_destroy(dct_coeff_t *dct);

/* 指纹索引条目: 仅存路由信息 (不存像素数据) */
typedef struct {
    fp_t    fp;
    char    *source_file;                /* 所在的 cmp 文件名 (动态分配, 由 fp_entry_free 释放) */
    int     block_x;                     /* 块列索引 */
    int     block_y;                     /* 块行索引 */
    int     pixel_w;                     /* 块实际像素宽度 (边缘块可能<50) */
    int     pixel_h;                     /* 块实际像素高度 */
    int     component;                   /* COMPONENT_Y/CB/CR */
} fp_entry_t;

/* 流水线传递的条目 */
typedef struct pipe_item_s {
    char     filepath[MAX_PATH_LEN];
    char     rel_path[MAX_PATH_LEN];   /* 相对 input_dir 的路径 (含子目录+文件名), 供保留目录结构 */

    /* pipe_read 产出 */
    uint8_t *raw_data;
    size_t   raw_size;
    size_t   orig_size;

    /* pipe_decode 产出 (拆分: dct_decode → pixel_decode 两阶段) */
    dct_coeff_t *dct;    /* dct_decode 产出, pixel_decode 消费后释放 */
    image_t *image;
    uint8_t *jpeg_head;
    size_t   jpeg_head_len;
    int      quality_Q;
    int      compress_q;
    int      decode_failed;   /* dct_decode 失败标记 (4 分量 CMYK 图、
                               * Cb/Cr 采样不一致等不支持的变体):
                               * 下游 fp/dedup/compress 静默空走,
                               * write 回退保留原图 */

    /* pipe_fp 产出: 三路各自独立的块网格 */
    /* Y 路 */
    int      num_blocks_x_y, num_blocks_y_y;
    fp_t    *block_fp_y;        /* [num_blocks_y_y * num_blocks_x_y] */
    int     *block_kept_y;      /* 1=kept, 0=not_kept */
    /* Cb 路 */
    int      num_blocks_x_cb, num_blocks_y_cb;
    fp_t    *block_fp_cb;
    int     *block_kept_cb;
    /* Cr 路 */
    int      num_blocks_x_cr, num_blocks_y_cr;
    fp_t    *block_fp_cr;
    int     *block_kept_cr;

    /* pipe_compress 产出 */
    uint8_t *cmp_data;
    size_t   cmp_len;

    char     output_path[MAX_PATH_LEN];
} pipe_item_t;

/* 管道阶段 */
typedef int  (*pipe_func_t)(pipe_item_t *item);

typedef struct {
    const char  *name;
    pipe_func_t  process;
} pipe_stage_t;

typedef struct {
    pipe_stage_t *stages;
    int           count;
    const char   *input_dir;
    const char   *output_dir;
    GAsyncQueue  **queues;
    GThread      **threads;
} pipeline_t;

/* ============================================================
 *  公共函数声明
 * ============================================================ */

/* pipeline.c */
pipe_item_t *pipe_item_create(void);
void         pipe_item_destroy(pipe_item_t *item);
pipeline_t  *pipeline_create(const char *input_dir, const char *output_dir);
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

/* pipe_fp.c */
int  pipe_fp_init(void);
int  pipe_fp_process(pipe_item_t *item);
void pipe_fp_cleanup(void);

/* pipe_dedup.c */
int  pipe_dedup_init(void);
int  pipe_dedup_process(pipe_item_t *item);
void pipe_dedup_cleanup(void);

/* pipe_compress.c */
int  pipe_compress_init(void);
int  pipe_compress_process(pipe_item_t *item);
void pipe_compress_cleanup(void);

/* pipe_write.c */
int  pipe_write_init(const char *output_dir);
int  pipe_write_process(pipe_item_t *item);
void pipe_write_cleanup(void);

/* jpeg_utils.c */
int  jpeg_decode_to_pixels(const uint8_t *data, size_t data_len, image_t **image_out);
int  jpeg_decode_file_to_pixels(const char *filepath, image_t **image_out);
int  jpeg_extract_head(const uint8_t *data, size_t data_len,
                       uint8_t **head_out, size_t *head_len_out);
int  estimate_jpeg_quality(const uint8_t *raw_data, size_t raw_size, int *q_out);
int  derive_compress_q(int quality_Q);
int  jpeg_encode_pixels_with_quality(const uint8_t *y, const uint8_t *cb, const uint8_t *cr,
                                     int w, int h, int cw, int ch,
                                     const uint8_t *jpeg_head, size_t jpeg_head_len,
                                     int quality, int include_head,
                                     uint8_t **out_data, size_t *out_len);
/* DCT 域解码 (decode 拆分: dct_decode/pixel_decode 两阶段) */
struct jpeg_decompress_struct;   /* 前向声明: 本头文件不包含 jpeglib.h */
int  jpeg_decode_to_dct(const uint8_t *data, size_t data_len, const char *filepath,
                        dct_coeff_t **dct_out);
int  jpeg_decode_pixels_from_dct_coeffs(struct jpeg_decompress_struct *cinfo,
                                        const dct_coeff_t *dct,
                                        image_t **image_out);

/* 按区域解码 (恢复端按需取源块): 只对覆盖请求区域的 8x8 DCT 块做
 * 逆量化+IDCT, 结果直接写入目标平面。整帧熵解码一次 (scan 内无法跳过),
 * 但不做与请求无关的 IDCT 与整平面拷贝 */
typedef struct {
    int      component;      /* COMPONENT_Y / COMPONENT_CB / COMPONENT_CR */
    int      src_x, src_y;   /* 源平面像素原点 */
    int      w, h;           /* 请求尺寸 (源平面边界处自动收缩) */
    uint8_t *dst;            /* 目标平面 */
    int      dst_stride;     /* 目标平面行距 */
    int      dst_x, dst_y;   /* 目标像素原点 */
} jpeg_region_t;

int  jpeg_decode_regions(const uint8_t *data, size_t data_len,
                         const jpeg_region_t *regions, int nregions,
                         int *skipped_out);

/* fp_index.c */
void fp_index_init(void);
void fp_index_cleanup(void);
uint32_t fp_index_entry_count(int component);
int  fp_index_lookup(const fp_t *fp, int component, fp_entry_t **entry_out);
void fp_index_insert(const fp_t *fp, int component,
                     const char *source_file, int block_x, int block_y,
                     int pixel_w, int pixel_h);
int  fp_index_serialize(const char *output_dir);
int  fp_index_deserialize(const char *output_dir);

/* restore.c */
int restore_run(const char *input_dir, const char *output_dir);

/* 工具函数 */
int  ensure_dir_exists(const char *dir_path);

/* image 创建/销毁 */
image_t *image_create(int width, int height, int chroma_width, int chroma_height,
                      int ncomp);
void      image_destroy(image_t *img);

#endif /* PXDEDUP_H */
