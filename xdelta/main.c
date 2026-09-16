/**
 * main.c - XDelta 入口
 *
 * 用法:
 *   压缩: ./xdelta -c <input_dir> <output_dir>
 *   恢复: ./xdelta -r <input_dir> <output_dir>
 *
 * 压缩: read → odess → select → search → xdelta → write
 * 恢复: 遍历输出目录, .cmp 差量项递归取 base 解码为 jpg, 原图直接保留
 */
#include <stdio.h>
#include <string.h>
#include "xdelta.h"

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

    int mode = -1;   /* 0=compress, 1=restore */
    if (strcmp(argv[1], "-c") == 0)
        mode = 0;
    else if (strcmp(argv[1], "-r") == 0)
        mode = 1;
    else {
        print_usage(argv[0]);
        return 1;
    }

    const char *input_dir  = argv[2];
    const char *output_dir = argv[3];

    if (mode == 0) {
        printf("[xdelta] 压缩模式: %s → %s\n", input_dir, output_dir);
        printf("[xdelta] 配置: %d 个特征 (线性变换极值, 不组合), "
               "匹配阈值 %d, 链深上限 %d, base 缓存 %.2f GB\n",
               XDELTA_FEA_NUM, XDELTA_MATCH_THRESHOLD, XDELTA_CHAIN_MAX_DEPTH,
               (double)XDELTA_BASE_CACHE_MAX / (1024.0 * 1024.0 * 1024.0));

        xd_stats_init(input_dir, output_dir, argv[0]);

        pipeline_t *pl = pipeline_create(input_dir, output_dir);
        if (!pl) {
            fprintf(stderr, "[xdelta] 流水线创建失败\n");
            xd_stats_finish();
            return 1;
        }

        int ret = pipeline_run(pl);
        pipeline_destroy(pl);

        /* 统计 (含各阶段收尾时记录的索引/缓存规模) */
        xd_stats_finish();

        if (ret != 0) {
            fprintf(stderr, "[xdelta] 流水线执行失败\n");
            return 1;
        }
        printf("[xdelta] 结果报告: %s\n", g_xd_stats.result_filepath);
    } else {
        printf("[xdelta] 恢复模式: %s → %s\n", input_dir, output_dir);
        int ret = restore_run(input_dir, output_dir);
        if (ret != 0) {
            fprintf(stderr, "[xdelta] 恢复存在失败项\n");
            return 1;
        }
    }

    printf("[xdelta] 完成\n");
    return 0;
}
