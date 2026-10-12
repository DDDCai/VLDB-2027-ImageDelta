/**
 * main.c - recompress 入口
 *
 * 用法: ./recompress -m <method> -i <input_dir> -o <output_dir>
 */
#include <stdio.h>
#include <string.h>
#include "recompress.h"
#include "exp_stats.h"
#include "../include/omp_threads.h"

static void print_usage(const char *prog)
{
    fprintf(stderr, "用法: %s -m <method> [-q <quality>] -i <input_dir> -o <output_dir> [--png]\n", prog);
    fprintf(stderr, "  --png: PNG 模式, 只处理 .png 图片 (解码 RGB 后直接送模型压缩)\n");
    fprintf(stderr, "\n可用方法:\n");
    const recompress_method_t *methods = get_method_registry(NULL);
    int count;
    get_method_registry(&count);
    for (int i = 0; i < count; i++) {
        fprintf(stderr, "  %s\n", methods[i].name);
    }
}

int main(int argc, char *argv[])
{
    /* 统一设置 OpenMP 线程数 (编译期宏 COMPASS_NTHREADS, 见 omp_threads.h) */
    setup_omp_threads();

    char *method     = NULL;
    char *input_dir  = NULL;
    char *output_dir = NULL;
    int   quality    = 6;   /* cheng/mlic 质量等级 1-6 (restore 时 0=自动检测) */
    int   png_mode   = 0;   /* --png: 只处理 .png (解码 RGB 直送模型) */

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            method = argv[++i];
        } else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) {
            quality = atoi(argv[++i]);
            if (quality < 0) quality = 0;
        } else if (strcmp(argv[i], "-i") == 0 && i + 1 < argc) {
            input_dir = argv[++i];
        } else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) {
            output_dir = argv[++i];
        } else if (strcmp(argv[i], "--png") == 0) {
            png_mode = 1;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (!method || !input_dir || !output_dir) {
        print_usage(argv[0]);
        return 1;
    }

    /* 查找方法 */
    const recompress_method_t *methods = get_method_registry(NULL);
    int count;
    get_method_registry(&count);

    const recompress_method_t *selected = NULL;
    for (int i = 0; i < count; i++) {
        if (strcmp(methods[i].name, method) == 0) {
            selected = &methods[i];
            break;
        }
    }

    if (!selected) {
        fprintf(stderr, "未知方法: %s\n", method);
        print_usage(argv[0]);
        return 1;
    }

    printf("[recompress] 方法: %s, 质量: %d, 输入: %s, 输出: %s%s\n",
           method, quality, input_dir, output_dir, png_mode ? " (PNG 模式)" : "");

    rc_stats_init(input_dir, output_dir, argv[0], selected->name, quality);

    /* 创建并运行流水线 */
    pipeline_t *pl = pipeline_create(input_dir, output_dir, selected, quality, png_mode);
    if (!pl) {
        fprintf(stderr, "[recompress] 流水线创建失败\n");
        return 1;
    }

    int ret = pipeline_run(pl);
    pipeline_destroy(pl);

    rc_stats_finish();

    if (ret != 0) {
        fprintf(stderr, "[recompress] 流水线执行失败\n");
        return 1;
    }

    printf("[recompress] 完成\n");
    return 0;
}
