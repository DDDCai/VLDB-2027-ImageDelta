/**
 * iqa.h - Image Quality Assessment 公共头文件
 *
 * 支持 PSNR / SSIM 等方法, 每个方法独立一个 .c 文件。
 */
#ifndef IQA_H
#define IQA_H

#include <stddef.h>
#include <stdint.h>

/* ============================================================
 *  方法注册
 * ============================================================ */

typedef double (*iqa_func_t)(const uint8_t *a, const uint8_t *b,
                              int width, int height);

typedef struct {
    const char *name;          /* 命令行参数名, 如 "psnr" */
    iqa_func_t  func;          /* 评分函数指针 */
    double      mid_threshold; /* 中/低分界: 低于该值计为质量较差 (如 psnr=30, ssim=0.9) */
    double      threshold;     /* 达标阈值: 低于该值的文件计为不达标 (如 psnr=40, ssim=0.95) */
    double      perfect;       /* 完美分值: 等于该值的文件计为完美一致 (如 psnr=100, ssim=1.0) */
} iqa_method_t;

extern const iqa_method_t iqa_methods[];
extern const int           iqa_method_count;

/* ============================================================
 *  JPEG 解码工具
 * ============================================================ */

/**
 * read_jpeg_gray - 将 JPEG 文件解码为灰度像素数组
 *   @path:      JPEG 文件路径
 *   @width:     [输出] 图像宽度
 *   @height:    [输出] 图像高度
 *   @pixels:    [输出] 灰度像素 (调用者 malloc, 需 free)
 *   @pixels_len:[输出] 像素数
 * 返回: 0 成功, -1 失败
 */
int read_jpeg_gray(const char *path, int *width, int *height,
                   uint8_t **pixels, size_t *pixels_len);

#endif /* IQA_H */
