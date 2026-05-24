/**
 * iqa/main.c - 图像质量评估工具入口
 *
 * 用法: iqa <orig_dir> <restore_dir> <method>
 *   method: psnr | ssim
 *
 * 遍历 restore_dir 下所有 .jpg, 与 orig_dir 下同名文件比较,
 * 输出每个文件的 IQA 值和总体均值。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <jpeglib.h>

#include "iqa.h"

/* ============================================================
 *  方法注册 (各方法定义在独立 .c 中, extern 声明在此)
 * ============================================================ */

extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int w, int h);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int w, int h);

const iqa_method_t iqa_methods[] = {
    { "psnr", iqa_psnr },   // > 40
    { "ssim", iqa_ssim },   // > 0.95
    /* LPIPS 用 Python 脚本: python3 iqa/lpips_torch.py <a> <b> [alex|vgg|squeeze] */   // < 0.05
};
const int iqa_method_count = sizeof(iqa_methods) / sizeof(iqa_methods[0]);

/* ============================================================
 *  JPEG 解码 (灰度)
 * ============================================================ */

int read_jpeg_gray(const char *path, int *width, int *height,
                   uint8_t **pixels, size_t *pixels_len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[iqa] 无法打开: %s\n", path);
        return -1;
    }

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[iqa] JPEG 头部读取失败: %s\n", path);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    cinfo.out_color_space = JCS_GRAYSCALE;
    jpeg_start_decompress(&cinfo);

    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    size_t n = (size_t)w * h;

    uint8_t *buf = malloc(n);
    if (!buf) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = buf + (size_t)cinfo.output_scanline * w;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);

    *width  = w;
    *height = h;
    *pixels = buf;
    *pixels_len = n;
    return 0;
}

/* ============================================================
 *  主函数
 * ============================================================ */

static int has_ext(const char *name, const char *ext)
{
    size_t nl = strlen(name), el = strlen(ext);
    return nl > el && strcasecmp(name + nl - el, ext) == 0;
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "用法: %s <original_dir> <restore_dir> <method>\n", argv[0]);
        fprintf(stderr, "  method: psnr | ssim\n");
        fprintf(stderr, "  LPIPS: python3 iqa/lpips_torch.py <a> <b> [alex|vgg|squeeze]\n");
        return 1;
    }

    const char *orig_dir    = argv[1];
    const char *restore_dir = argv[2];
    const char *method_name = argv[3];

    /* 查找方法 */
    iqa_func_t iqa_func = NULL;
    const char *unit = "";
    for (int i = 0; i < iqa_method_count; i++) {
        if (strcasecmp(iqa_methods[i].name, method_name) == 0) {
            iqa_func = iqa_methods[i].func;
            if (strcasecmp(method_name, "psnr") == 0)
                unit = " dB";
            break;
        }
    }
    if (!iqa_func) {
        fprintf(stderr, "[iqa] 未知方法: %s (支持:", method_name);
        for (int i = 0; i < iqa_method_count; i++)
            fprintf(stderr, " %s", iqa_methods[i].name);
        fprintf(stderr, ")\n");
        return 1;
    }

    /* 遍历 restore_dir */
    DIR *dir = opendir(restore_dir);
    if (!dir) {
        fprintf(stderr, "[iqa] 无法打开 restore 目录: %s\n", restore_dir);
        return 1;
    }

    double   sum   = 0.0;
    int      count = 0;
    struct dirent *ent;

    while ((ent = readdir(dir)) != NULL) {
        if (!has_ext(ent->d_name, ".jpg") && !has_ext(ent->d_name, ".jpeg"))
            continue;

        char orig_path[1024], restore_path[1024];
        snprintf(orig_path,    sizeof(orig_path),    "%s/%s", orig_dir,    ent->d_name);
        snprintf(restore_path, sizeof(restore_path), "%s/%s", restore_dir, ent->d_name);

        int wo, ho, wr, hr;
        uint8_t *po = NULL, *pr = NULL;
        size_t no, nr;

        if (read_jpeg_gray(orig_path, &wo, &ho, &po, &no) != 0) {
            fprintf(stderr, "[iqa] 跳过 (原始图解码失败): %s\n", ent->d_name);
            continue;
        }
        if (read_jpeg_gray(restore_path, &wr, &hr, &pr, &nr) != 0) {
            fprintf(stderr, "[iqa] 跳过 (恢复图解码失败): %s\n", ent->d_name);
            free(po);
            continue;
        }

        if (wo != wr || ho != hr) {
            fprintf(stderr, "[iqa] 尺寸不匹配, 跳过: %s (%dx%d vs %dx%d)\n",
                    ent->d_name, wo, ho, wr, hr);
            free(po); free(pr);
            continue;
        }

        double score = iqa_func(po, pr, wo, ho);
#ifdef IQA_DEBUG_PER_IMAGE
        printf("  %-40s  %s = %.4f%s\n", ent->d_name, method_name, score, unit);
#endif
        sum += score;
        count++;

        free(po); free(pr);
    }
    closedir(dir);

    if (count > 0)
        printf("\n  均值 (%d 文件): %.4f%s\n", count, sum / count, unit);
    else
        printf("\n  无有效比较\n");

    return 0;
}
