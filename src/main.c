/**
 * main.c - 入口
 */
#include <stdio.h>
#include <string.h>
#include "image_dedup.h"
#include "omp_threads.h"

static void print_usage(const char *prog)
{
    const method_desc_t *m = method_get_current();
    fprintf(stderr, "用法: %s -c <input_dir> <output_dir>   压缩模式\n", prog);
    fprintf(stderr, "      %s -r <input_dir|file.cmp> <output_dir>   恢复模式 (输入可为目录或单个 cmp)\n", prog);
    fprintf(stderr, "\n当前方法: %s (ID=%d) - %s\n",
            m->name, m->method_id, m->description);
}

int main(int argc, char *argv[])
{
    /* 统一设置 OpenMP 线程数 (编译期宏 COMPASS_NTHREADS, 见 omp_threads.h) */
    setup_omp_threads();

    if (argc < 4) {
        print_usage(argv[0]);
        return 1;
    }

    const char *mode = argv[1];
    const char *input_dir  = argv[2];
    const char *output_dir = argv[3];

    const method_desc_t *m = method_get_current();
    printf("[main] 方法: %s (%s)\n", m->name, m->description);

    if (strcmp(mode, "-c") == 0) {
        /* 压缩模式 */
        exp_stats_init(input_dir, output_dir, argv[0]);

        pipeline_t *pl = pipeline_create(input_dir, output_dir);
        if (!pl) {
            fprintf(stderr, "[main] pipeline 创建失败\n");
            return 1;
        }

        int ret = pipeline_run(pl);
        if (ret != 0) {
            fprintf(stderr, "[main] pipeline 运行出错\n");
        }

        pipeline_destroy(pl);
        exp_stats_finish();

    } else if (strcmp(mode, "-r") == 0) {
        /* 恢复模式 */
        int ret = restore_run(input_dir, output_dir);
        if (ret != 0) {
            fprintf(stderr, "[main] 恢复失败\n");
            return 1;
        }

    } else {
        print_usage(argv[0]);
        return 1;
    }

    return 0;
}
