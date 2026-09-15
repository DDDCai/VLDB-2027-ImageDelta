/**
 * bench_restore_pxdedup.c - PXDedup 单图恢复时延基准测试
 *
 * 语义: 指纹索引常驻 (整个 bench 生命周期只 fp_index_init +
 *       deserialize 一次, 与数据集目录恢复一致), 逐 .cmp 调用
 *       restore_run_single 单图入口。每图独立解析其引用的源 cmp/jpg,
 *       且只解出被请求的源区域 (不做源整帧解码) → 调用间无跨图去重,
 *       即 "只恢复该图" 的冷恢复。计时包含 cmp 读取、指纹查询、源
 *       区域解码/像素提取、JPEG 重编码与输出落盘。相比逐图 fork 进程,
 *       免去 exec/动态链接开销, 计时更纯净。
 *
 * 计时: CLOCK_MONOTONIC 包裹每次 restore_run_single, 统计 WALL
 *       时延 (ms)。
 *
 * 统计: 输出绘制箱线图所需的全部数据 (分位数线性插值,
 *       与 numpy.percentile/R 默认一致; 全部指标按所有样本计算,
 *       不做离群点检测与剔除):
 *         最小值 / P1 / P10 / Q1 / 中位数 / Q3 / P90 / P99 /
 *         最大值 / 平均值 / IQR
 *       summary 另含总耗时 (wall_s)、成功恢复图片数与总吞吐。
 *
 * 链深度统计 (PXDedup 口径, 不同于主项目 §7.7 的层数口径): 一个
 *       cmp 通过指纹引用的其他文件数量 (逐个非 kept 块查指纹索引,
 *       按 source_file 去重, 含回退为原图的 jpg 源)。PXDedup 去重
 *       为块级单层引用 (源块恒为源文件中的 kept 块), 无递归链, 故
 *       深度 = 引用文件数。该静态分析只读 cmp 与索引, 在计时前
 *       完成, 不扰动时延测量。控制台打印直方图, summary 逐档写
 *       chain_depth_<n>=<count> (未知单列 chain_depth_unknown,
 *       cmp 解析失败为 -1, 0 = 自包含无外部引用), csv 增加逐样本
 *       depth 列。
 *
 * 用法:
 *   bin/bench_restore_pxdedup -d <数据集根目录|单个.cmp> -o <输出目录> \
 *       [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] [-w <预热遍数>]
 *
 *   数据集根目录: 压缩端 pxdedup -c 的输出目录 (fp_index_*.dat 与
 *   .cmp 均在其下); 单个 .cmp 输入以其所在目录为根。
 *
 *   -c csv:     逐样本明细 "cmp,depth,rep,ms"
 *   -s summary: 箱线图统计汇总 (key=value)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0)
 *   -o 指向 /dev/shm 可基本剔除输出写盘的方差
 * 输出保持与数据集一致的相对子目录结构 (<out>/<rel 路径>.jpg)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "pxdedup.h"
#include "restore.h"
#include "../include/omp_threads.h"
#include "bench_common.h"

/* ---- 链深度 (引用文件数) 直方图 ----
 * [0]=未知 (cmp 解析失败), [1]=引用0个文件 (自包含), [2]=引用1个, ... */
#define PXD_REF_MAX_SLOTS  513

static size_t g_depth_hist[PXD_REF_MAX_SLOTS];

static void depth_hist_add(int depth)
{
    if (depth < 0) { g_depth_hist[0]++; return; }
    size_t slot = (size_t)depth + 1;
    if (slot >= PXD_REF_MAX_SLOTS) slot = PXD_REF_MAX_SLOTS - 1;
    g_depth_hist[slot]++;
}

/* 控制台打印直方图 (仅非零档) */
static void depth_hist_print(void)
{
    printf("[bench] 链深度分布 (PXDedup 口径: 一个 cmp 经指纹引用的其他文件数, 按源文件去重):\n");
    for (int d = 0; d < PXD_REF_MAX_SLOTS - 1; d++) {
        if (!g_depth_hist[d + 1]) continue;
        printf("[bench]   引用%d个文件: %zu (%.1f%%)\n", d, g_depth_hist[d + 1],
               bench_nents ? 100.0 * (double)g_depth_hist[d + 1] / (double)bench_nents : 0.0);
    }
    if (g_depth_hist[0])
        printf("[bench]   未知 (cmp 解析失败): %zu (%.1f%%)\n",
               g_depth_hist[0],
               bench_nents ? 100.0 * (double)g_depth_hist[0] / (double)bench_nents : 0.0);
}

/* summary 追加链深度分布 (key=value, 键名与 bench_restore 一致供绘图统一) */
static void depth_hist_save(FILE *f)
{
    fprintf(f, "chain_depth_unknown=%zu\n", g_depth_hist[0]);
    for (int d = 0; d < PXD_REF_MAX_SLOTS - 1; d++)
        if (g_depth_hist[d + 1])
            fprintf(f, "chain_depth_%d=%zu\n", d, g_depth_hist[d + 1]);
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    int reps = 1, warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else {
            fprintf(stderr, "用法: %s -d <数据集根目录|单个.cmp> -o <输出目录>"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || !out || reps < 1) {
        fprintf(stderr, "用法: %s -d <数据集根目录|单个.cmp> -o <输出目录>"
                        " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]\n",
                argv[0]);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    /* 输入根: 目录本身, 或单文件所在目录 (fp_index_*.dat 与引用的
     * 源文件均按相对该根的路径解析, 与 pxdedup -r 目录模式一致) */
    char input_root[BENCH_PATH_MAX];
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ".cmp") != 0) return 1;
        snprintf(input_root, sizeof(input_root), "%s", input);
        char *slash = strrchr(input_root, '/');
        if (slash) *slash = '\0';
        else        snprintf(input_root, sizeof(input_root), ".");
    } else if (S_ISDIR(st.st_mode)) {
        snprintf(input_root, sizeof(input_root), "%s", input);
        bench_collect(input, "", ".cmp");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (bench_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .cmp: %s\n", input);
        free(bench_ents);
        return 1;
    }
    /* 处理顺序: mtime 新→旧 (与 bench_restore 一致) */
    bench_sort_ents();

    printf("[bench] 方法: PXDedup (像素块指纹去重)\n");
    printf("[bench] 数据集: %s (%zu 个 cmp), 每图 %d 次, 预热 %d 遍, 输出: %s\n",
           input, bench_nents, reps, warm, out);

    /* 指纹索引: 整个 bench 生命周期常驻 (单图恢复与引用计数共用) */
    fp_index_init();
    if (fp_index_deserialize(input_root) != 0)
        fprintf(stderr, "[bench] 指纹索引加载失败 (%s/fp_index_*.dat): "
                        "引用数统计将为未知, 含非 kept 块的图恢复会失败\n",
                input_root);

    /* 链深度 (引用文件数) 统计: 计时前完成, 不扰动时延测量 */
    for (size_t i = 0; i < bench_nents; i++) {
        bench_ents[i].depth = restore_count_refs(bench_ents[i].rel, input_root);
        depth_hist_add(bench_ents[i].depth);
    }
    depth_hist_print();

    if (warm > 0) {
        for (int w = 0; w < warm; w++)
            bench_warm_tree(input_root);
        printf("[bench] 预热完成\n");
    }

    ensure_dir_exists(out);
    FILE *csvf = NULL;
    if (csv) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] CSV 打开失败: %s\n", csv);
            fp_index_cleanup();
            free(bench_ents);
            return 1;
        }
        fprintf(csvf, "cmp,depth,rep,ms\n");
    }

    double *samples = malloc(bench_nents * (size_t)reps * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        fp_index_cleanup();
        free(bench_ents);
        return 1;
    }
    size_t ns = 0;
    int fail = 0;
    double t0 = bench_now_ms();

    for (size_t i = 0; i < bench_nents; i++) {
        for (int r = 1; r <= reps; r++) {
            double a = bench_now_ms();
            /* restore_run_single 自行创建输出父目录 (保持 rel 子目录结构) */
            int ret = restore_run_single(bench_ents[i].rel, input_root, out);
            double b = bench_now_ms();
            if (ret != 0) {
                fail++;
                fprintf(stderr, "\n[bench] 恢复失败: %s\n", bench_ents[i].abs);
                continue;
            }
            samples[ns++] = b - a;
            if (csvf)
                fprintf(csvf, "%s,%d,%d,%.3f\n", bench_ents[i].rel,
                        bench_ents[i].depth, r, b - a);
        }
    }
    double wall_s = (bench_now_ms() - t0) / 1e3;
    printf("\n");

    fp_index_cleanup();

    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    bench_box_t box;
    if (bench_box_compute(samples, ns, &box) != 0) {
        fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
        free(samples);
        free(bench_ents);
        return 1;
    }
    if (sum && bench_box_save(sum, &box, fail, ns, wall_s) == 0) {
        FILE *f = fopen(sum, "a");
        if (f) {
            depth_hist_save(f);
            fclose(f);
        }
        printf("[bench] 箱线图统计: %s\n", sum);
    }
    bench_box_print(&box, fail, wall_s);

    bench_box_free(&box);
    free(samples);
    free(bench_ents);
    return fail > 0 ? 1 : 0;
}
