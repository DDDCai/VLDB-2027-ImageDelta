/**
 * bench_restore_xdelta.c - XDelta 单图恢复时延基准测试
 *
 * 语义: 只压缩输出目录下逐个 .cmp 调用 restore_run_single 单图入口 ——
 *       一次只恢复一个文件: 该文件的 base (以及 base 的 base, 差量链上
 *       的全部中间文件) 只在内存中递归解开, **不落盘**。故每次调用是
 *       "只恢复该图" 的冷恢复, 调用之间无跨图复用; 计时包含 .cmp 读取、
 *       base 链读取与 xd3 解码、输出 jpg 落盘。相比逐图 fork 进程,
 *       免去 exec/动态链接开销, 计时更纯净。
 *
 * 计时: CLOCK_MONOTONIC 包裹每次 restore_run_single, 统计 WALL 时延 (ms)。
 *
 * 统计: 输出绘制箱线图所需的全部数据 (分位数线性插值, 与
 *       numpy.percentile/R 默认一致; 全部指标按所有样本计算, 不做离群点
 *       检测与剔除): 最小值 / P1 / P10 / Q1 / 中位数 / Q3 / P90 / P99 /
 *       最大值 / 平均值 / IQR。
 *       XDelta 只把差量划算的图写成 .cmp, 其余图回退保留原 JPEG (cmp 不
 *       比原图小 → 不产生压缩输出, 恢复时延实为 0); 与全量压缩方法对比时
 *       若只统计 .cmp 会高估时延。故按两种口径各出一段统计 (summary 同
 *       文件两段, 段间以 # 注释行分隔, 键名与 bench_restore_pxdedup 一致):
 *         [含 base]   首段: 样本 = .cmp 的单图恢复时延 + 回退保留原图的
 *                     0ms 样本 (-b 指定张数, 每张按 -n 重复数计一个 0ms
 *                     样本), 即完整数据集口径;
 *         [不含 base] 尾段 (键名加 nonbase_ 前缀): 仅 .cmp 的单图恢复
 *                     时延。
 *       summary 另含总耗时 (wall_s)、成功恢复图片数与总吞吐; 该汇总与
 *       chain_depth_* 均为实测口径 (仅 .cmp), 两段相同。
 *
 * 链深度统计 (引用文件数口径): 一个 .cmp 沿底 base 链引用的其他文件数 ——
 *       1 = base 是保留原图 (链在此结束), 2 = base 自身也是差量, 再引一层
 *       (与主项目 §7.7 层数口径不同: 这里数的是链上文件数, 不含自身)。
 *       该静态分析只读 .cmp 头, 在计时前完成, 不扰动时延测量。控制台打印
 *       直方图, summary 逐档写 chain_depth_<n>=<count> (未知单列
 *       chain_depth_unknown, .cmp 头解析失败为 -1), csv 增加逐样本
 *       depth 列。
 *
 * 用法:
 *   bin/bench_restore_xdelta -d <数据集根目录|单个.cmp> -o <输出目录> \
 *       [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] [-w <预热遍数>] \
 *       [-b <base图数>]
 *
 *   数据集根目录: 压缩端 xdelta -c 的输出目录 (.cmp 与回退保留的 .jpg
 *   均在其下); 单个 .cmp 输入以其所在目录为根。
 *
 *   -c csv:     逐样本明细 "cmp,depth,rep,ms"
 *   -s summary: 箱线图统计汇总 (key=value, 含/不含 base 两段)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0)
 *   -b 图数:    回退保留原图 (未压缩) 的张数, 以 0ms 样本计入 [含 base]
 *               口径 (每张按 -n 重复数计, 默认 0); 由压缩报告 (exp_stats)
 *               的 "回退保留原图数: N" 得到
 *   -o 指向 /dev/shm 可基本剔除输出写盘的方差
 * 输出保持与数据集一致的相对子目录结构 (<out>/<rel 路径>.jpg)
 *
 * 注: 本 bench 与子项目共用编译宏 (xdelta/xdelta.h 的默认值); 若用非默认
 *     参数构建子项目 (如 XDELTA_CHAIN_MAX_DEPTH=), 请同步重建本 bench。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "xdelta.h"
#include "bench_common.h"

/* ---- 链深度 (引用文件数) 直方图 ----
 * [0]=未知 (cmp 头解析失败), [1]=引用1个文件 (base 为原图), [2]=引用2个, ... */
#define XD_REF_MAX_SLOTS  513

static size_t g_depth_hist[XD_REF_MAX_SLOTS];

static void depth_hist_add(int depth)
{
    if (depth < 0) { g_depth_hist[0]++; return; }
    size_t slot = (size_t)depth + 1;
    if (slot >= XD_REF_MAX_SLOTS) slot = XD_REF_MAX_SLOTS - 1;
    g_depth_hist[slot]++;
}

/* 控制台打印直方图 (仅非零档) */
static void depth_hist_print(void)
{
    printf("[bench] 链深度分布 (引用文件数: 一个 .cmp 沿 base 链引用的其他文件数):\n");
    for (int d = 0; d < XD_REF_MAX_SLOTS - 1; d++) {
        if (!g_depth_hist[d + 1]) continue;
        printf("[bench]   引用%d个文件: %zu (%.1f%%)\n", d, g_depth_hist[d + 1],
               bench_nents ? 100.0 * (double)g_depth_hist[d + 1] / (double)bench_nents : 0.0);
    }
    if (g_depth_hist[0])
        printf("[bench]   未知 (.cmp 头解析失败): %zu (%.1f%%)\n",
               g_depth_hist[0],
               bench_nents ? 100.0 * (double)g_depth_hist[0] / (double)bench_nents : 0.0);
}

/* summary 追加链深度分布 (key=value, 键名与 bench_restore_pxdedup 一致供绘图统一) */
static void depth_hist_save(FILE *f)
{
    fprintf(f, "chain_depth_unknown=%zu\n", g_depth_hist[0]);
    for (int d = 0; d < XD_REF_MAX_SLOTS - 1; d++)
        if (g_depth_hist[d + 1])
            fprintf(f, "chain_depth_%d=%zu\n", d, g_depth_hist[d + 1]);
}

/* summary 文件: 两段 key=value。首段 [含 base] 键名与 pxdedup bench 一致,
 * 尾段 [不含 base] 为仅 .cmp 的口径 (键名加 nonbase_ 前缀) */
static int box_save(const char *path, const bench_box_t *b_with,
                    const bench_box_t *b_without,
                    int fail, size_t ok_imgs, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore_xdelta 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# [含 base] 时延分位含回退保留原图 (恢复时延计 0ms); "
               "chain_depth/total_*/throughput 为实测汇总 (仅 .cmp)\n");
    bench_box_save_block(f, b_with, "", fail, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)ok_imgs / wall_s : 0.0);
    fprintf(f, "# [不含 base] 仅 .cmp (差量项) 的单图恢复时延 "
               "(键名加 nonbase_ 前缀)\n");
    bench_box_save_block(f, b_without, "nonbase_", fail, wall_s);
    fclose(f);
    return 0;
}

int main(int argc, char *argv[])
{
    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    int reps = 1, warm = 0, base_imgs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) base_imgs = atoi(argv[++i]);
        else {
            fprintf(stderr, "用法: %s -d <数据集根目录|单个.cmp> -o <输出目录>"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                            " [-b base图数]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || !out || reps < 1 || base_imgs < 0) {
        fprintf(stderr, "用法: %s -d <数据集根目录|单个.cmp> -o <输出目录>"
                        " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                        " [-b base图数]\n",
                argv[0]);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    /* 输入根: 目录本身, 或单个 .cmp 所在目录 (base 链与 .cmp 均按相对
     * 该根的路径解析, 与 xdelta -r 目录模式一致) */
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
    /* 处理顺序: mtime 新→旧 (与其它 bench 一致) */
    bench_sort_ents();

    printf("[bench] 方法: XDelta (文件级差量压缩, 特征 %d 个)\n", XDELTA_FEA_NUM);
    printf("[bench] 数据集: %s (%zu 个 cmp), 每图 %d 次, 预热 %d 遍, 输出: %s\n",
           input, bench_nents, reps, warm, out);
    if (base_imgs > 0)
        printf("[bench] 含 base 口径: 另计 %d 张回退保留的原图 (未压缩),"
               " 各 0ms (共 %zu 样本)\n", base_imgs, (size_t)base_imgs * (size_t)reps);

    /* 链深度 (引用文件数) 统计: 计时前完成, 不扰动时延测量 */
    for (size_t i = 0; i < bench_nents; i++) {
        bench_ents[i].depth = restore_count_chain(bench_ents[i].rel, input_root);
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
            free(bench_ents);
            return 1;
        }
        fprintf(csvf, "cmp,depth,rep,ms\n");
    }

    /* 样本缓冲: cmp 样本 + base 0ms 样本 (后者仅计入含 base 口径) */
    const size_t base_samples = (size_t)base_imgs * (size_t)reps;
    double *samples = malloc((bench_nents * (size_t)reps + base_samples) * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        free(bench_ents);
        return 1;
    }
    size_t ns = 0;
    int fail = 0;
    double t0 = bench_now_ms();

    for (size_t i = 0; i < bench_nents; i++) {
        for (int r = 1; r <= reps; r++) {
            double a = bench_now_ms();
            /* restore_run_single 自行创建输出父目录 (保持 rel 子目录结构),
             * 且只写该文件 —— 链上的 base 只在内存中解开 */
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

    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    /* 回退保留的原图 (未压缩, 恢复时延恒 0): 追加为 0ms 样本计入含 base 口径 */
    for (size_t i = 0; i < base_samples; i++)
        samples[ns + i] = 0.0;

    bench_box_t box_with, box_without;
    if (bench_box_compute(samples, ns, &box_without) != 0) {
        fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
        free(samples);
        free(bench_ents);
        return 1;
    }
    if (bench_box_compute(samples, ns + base_samples, &box_with) != 0) {
        fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
        bench_box_free(&box_without);
        free(samples);
        free(bench_ents);
        return 1;
    }
    if (sum && box_save(sum, &box_with, &box_without, fail, ns, wall_s) == 0)
        printf("[bench] 箱线图统计: %s (含 base / 不含 base 两段)\n", sum);
    bench_box_print_tag("含 base", &box_with, base_samples, fail, wall_s);
    bench_box_print_tag("不含 base", &box_without, 0, fail, wall_s);

    bench_box_free(&box_with);
    bench_box_free(&box_without);
    free(samples);
    free(bench_ents);
    return fail > 0 ? 1 : 0;
}
