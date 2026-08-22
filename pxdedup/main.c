/**
 * main.c - PXDedup 入口
 *
 * 用法:
 *   压缩: ./pxdedup -c <input_dir> <output_dir>
 *   恢复: ./pxdedup -r <input_dir> <output_dir>
 */
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "pxdedup.h"
#include "exp_stats.h"
#include "../include/omp_threads.h"

static void print_usage(const char *prog)
{
    fprintf(stderr, "用法: %s -c <input_dir> <output_dir>    (压缩模式)\n", prog);
    fprintf(stderr, "       %s -r <input_dir> <output_dir>    (恢复模式)\n", prog);
}

int main(int argc, char *argv[])
{
    /* 统一设置 OpenMP 线程数 (编译期宏 COMPASS_NTHREADS, 见 omp_threads.h) */
    setup_omp_threads();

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

        pxd_stats_init(input_dir, output_dir, argv[0]);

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

        /* 填入指纹索引统计 (条目数 + 索引文件大小) */
        {
            static const char *comp_names[NUM_COMPONENTS] = { "Y", "Cb", "Cr" };
            for (int c = 0; c < NUM_COMPONENTS; c++) {
                g_pxd_stats.fp_entries[c] = fp_index_entry_count(c);
                char path[MAX_PATH_LEN];
                snprintf(path, sizeof(path), "%s/fp_index_%s.dat",
                         output_dir, comp_names[c]);
                struct stat st;
                g_pxd_stats.fp_bytes[c] = (stat(path, &st) == 0)
                                          ? (uint64_t)st.st_size : 0;
            }
        }

        fp_index_cleanup();

        pipeline_destroy(pl);

        pxd_stats_finish();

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
