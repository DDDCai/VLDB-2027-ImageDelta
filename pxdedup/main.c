/**
 * main.c - PXDedup 入口
 *
 * 用法:
 *   压缩: ./pxdedup -c <input_dir> <output_dir>
 *   恢复: ./pxdedup -r <input_dir> <output_dir>
 */
#include <stdio.h>
#include <string.h>
#include "pxdedup.h"

static void print_usage(const char *prog)
{
    fprintf(stderr, "用法: %s -c <input_dir> <output_dir>    (压缩模式)\n", prog);
    fprintf(stderr, "       %s -r <input_dir> <output_dir>    (恢复模式)\n", prog);
}

int main(int argc, char *argv[])
{
    if (argc < 4) {
        print_usage(argv[0]);
        return 1;
    }

    int mode = -1;  /* 0=compress, 1=restore */
    const char *cmd = argv[1];

    if (strcmp(cmd, "-c") == 0) {
        mode = 0;
    } else if (strcmp(cmd, "-r") == 0) {
        mode = 1;
    } else {
        print_usage(argv[0]);
        return 1;
    }

    const char *input_dir  = argv[2];
    const char *output_dir = argv[3];

    if (mode == 0) {
        /* 压缩模式: 6级流水线 */
        printf("[pxdedup] 压缩模式: %s → %s\n", input_dir, output_dir);

        fp_index_init();

        pipeline_t *pl = pipeline_create(input_dir, output_dir);
        if (!pl) {
            fprintf(stderr, "[pxdedup] 流水线创建失败\n");
            fp_index_cleanup();
            return 1;
        }

        int ret = pipeline_run(pl);

        /* 序列化指纹索引 */
        fp_index_serialize(output_dir);
        fp_index_cleanup();

        pipeline_destroy(pl);

        if (ret != 0) {
            fprintf(stderr, "[pxdedup] 流水线执行失败\n");
            return 1;
        }
    } else {
        /* 恢复模式 */
        printf("[pxdedup] 恢复模式: %s → %s\n", input_dir, output_dir);

        int ret = restore_run(input_dir, output_dir);
        if (ret != 0) {
            fprintf(stderr, "[pxdedup] 恢复失败\n");
            return 1;
        }
    }

    printf("[pxdedup] 完成\n");
    return 0;
}
