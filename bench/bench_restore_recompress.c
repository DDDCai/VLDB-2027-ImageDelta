/**
 * bench_restore_recompress.c - recompress 系列方法单图恢复时延基准测试
 *
 * 支持方法: jxl_restore / cheng_restore / mlic_restore / jpegls_restore (-m 选择)。
 *
 * 语义: 逐文件复刻 recompress 流水线 read → recompress → write 的
 *       单图路径, 计时包含压缩文件读取、方法恢复 (cheng/mlic 经
 *       Python 子进程, 子进程在 bench 生命周期内常驻) 与恢复 jpg
 *       落盘。方法 init (模型加载/子进程启动) 在计时前完成, 不进入
 *       样本。每图独立处理, 无跨图状态。
 *
 * 计时: CLOCK_MONOTONIC, WALL 时延 (ms)。
 *
 * 统计: 同 bench_restore (箱线图分位 + 总耗时/吞吐, 全部样本计算,
 *       不剔除离群点)。recompress 为逐图独立重压缩, 不产生引用链,
 *       不做链深度统计 (csv 无 depth 列, summary 无 chain_depth_* 键)。
 *
 * 用法:
 *   bin/bench_restore_recompress -m <jxl_restore|cheng_restore|mlic_restore> \
 *       -d <数据集目录|单个文件> -o <输出目录> \
 *       [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] \
 *       [-w <预热遍数>] [-q <质量等级>]
 *
 *   扩展名按方法过滤: jxl_restore→.jxl, cheng_restore→.cheng,
 *   mlic_restore→.mlic, jpegls_restore→.jls。
 *
 *   -q 质量:    cheng/mlic 恢复加载的模型质量等级, 应与压缩时一致
 *              (默认 6, 与 recompress CLI 一致); 0 = 自动检测,
 *              但模型加载会落入首个样本, 污染统计, 不推荐
 *   -c csv:     逐样本明细 "cmp,rep,ms"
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
#include "recompress.h"
#include "../include/omp_threads.h"
#include "bench_common.h"

/* 方法名 → 压缩文件扩展名 */
static const char *method_ext_of(const char *method)
{
    if (strcmp(method, "jxl_restore")    == 0) return ".jxl";
    if (strcmp(method, "cheng_restore")  == 0) return ".cheng";
    if (strcmp(method, "mlic_restore")   == 0) return ".mlic";
    if (strcmp(method, "dlpr_restore")   == 0) return ".dlpr";
    if (strcmp(method, "jpegls_restore") == 0) return ".jls";
    return NULL;
}

/* 单图恢复: 读压缩文件 → 方法恢复 → 恢复 jpg 落盘 (全部在计时区间内) */
static int restore_one(const bench_ent_t *e, const recompress_method_t *method,
                       const char *out)
{
    pipe_item_t *item = pipe_item_create();
    if (!item) return -1;
    if (strlen(e->abs) >= sizeof(item->filepath) ||
        strlen(e->rel) >= sizeof(item->rel_path)) {
        fprintf(stderr, "[bench] 路径超出 item 上限, 跳过: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    FILE *fp = fopen(e->abs, "rb");
    if (!fp) {
        fprintf(stderr, "[bench] 无法打开: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    item->raw_data = g_malloc((size_t)fsize);
    if (!item->raw_data) {
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    if (fread(item->raw_data, 1, (size_t)fsize, fp) != (size_t)fsize) {
        fprintf(stderr, "[bench] 读取不完整: %s\n", e->abs);
        fclose(fp);
        pipe_item_destroy(item);
        return -1;
    }
    fclose(fp);
    item->raw_size  = (size_t)fsize;
    item->orig_size = (size_t)fsize;
    snprintf(item->filepath, sizeof(item->filepath), "%.*s",
             (int)sizeof(item->filepath) - 1, e->abs);
    snprintf(item->rel_path, sizeof(item->rel_path), "%.*s",
             (int)sizeof(item->rel_path) - 1, e->rel);

    int ret = method->process(item);
    if (ret != 0 || !item->cmp_data || item->cmp_len == 0) {
        fprintf(stderr, "[bench] 恢复失败: %s\n", e->abs);
        pipe_item_destroy(item);
        return -1;
    }

    /* 输出路径: 方法已设 output_path (<rel>.jpg, 保留子目录结构);
     * 未设则按 rel 补全 (防御) */
    if (item->output_path[0] == '\0')
        set_output_path_ext(item, ".jpg");

    char out_path[BENCH_PATH_MAX * 2];
    snprintf(out_path, sizeof(out_path), "%s/%s", out, item->output_path);
    char dir[BENCH_PATH_MAX * 2];
    snprintf(dir, sizeof(dir), "%s", out_path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        ensure_dir_exists(dir);
    }

    FILE *ofp = fopen(out_path, "wb");
    if (!ofp) {
        fprintf(stderr, "[bench] 无法创建输出文件: %s\n", out_path);
        pipe_item_destroy(item);
        return -1;
    }
    size_t written = fwrite(item->cmp_data, 1, item->cmp_len, ofp);
    fclose(ofp);
    if (written != item->cmp_len) {
        fprintf(stderr, "[bench] 写入不完整: %s (%zu/%zu)\n",
                out_path, written, item->cmp_len);
        pipe_item_destroy(item);
        return -1;
    }

    pipe_item_destroy(item);
    return 0;
}

int main(int argc, char *argv[])
{
    setup_omp_threads();

    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    const char *method_name = NULL;
    int reps = 1, warm = 0, quality = 6;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) method_name = argv[++i];
        else if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-q") == 0 && i + 1 < argc) {
            quality = atoi(argv[++i]);
            if (quality < 0) quality = 0;
        }
        else {
            fprintf(stderr, "用法: %s -m <jxl_restore|cheng_restore|mlic_restore|dlpr_restore|jpegls_restore>"
                            " -d <数据集目录|单个文件> -o <输出目录>"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                            " [-q 质量等级]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!method_name || !input || !out || reps < 1) {
        fprintf(stderr, "用法: %s -m <jxl_restore|cheng_restore|mlic_restore|dlpr_restore|jpegls_restore>"
                        " -d <数据集目录|单个文件> -o <输出目录>"
                        " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                        " [-q 质量等级]\n",
                argv[0]);
        return 1;
    }

    const char *ext = method_ext_of(method_name);
    if (!ext) {
        fprintf(stderr, "[bench] 不支持的恢复方法: %s"
                        " (仅 jxl_restore/cheng_restore/mlic_restore/dlpr_restore/jpegls_restore)\n",
                method_name);
        return 1;
    }

    /* 方法查找 (与方法注册表一致) */
    const recompress_method_t *methods = get_method_registry(NULL);
    int mcount;
    get_method_registry(&mcount);
    const recompress_method_t *method = NULL;
    for (int i = 0; i < mcount; i++) {
        if (strcmp(methods[i].name, method_name) == 0) {
            method = &methods[i];
            break;
        }
    }
    if (!method || !method->process) {
        fprintf(stderr, "[bench] 方法未注册: %s\n", method_name);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        if (bench_push_single_file(input, ext) != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ext);
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (bench_nents == 0) {
        fprintf(stderr, "[bench] 未找到 %s 文件: %s\n", ext, input);
        free(bench_ents);
        return 1;
    }
    bench_sort_ents();

    printf("[bench] 方法: %s (recompress, 扩展名 %s, 质量 %d)\n",
           method->name, ext, quality);
    printf("[bench] 数据集: %s (%zu 个文件), 每图 %d 次, 预热 %d 遍, 输出: %s\n",
           input, bench_nents, reps, warm, out);

    /* 方法初始化 (cheng/mlic 启动 Python 子进程并加载模型) 在计时前完成 */
    if (method->init && method->init(quality) != 0) {
        fprintf(stderr, "[bench] 方法初始化失败: %s\n", method->name);
        free(bench_ents);
        return 1;
    }

    if (warm > 0) {
        for (int w = 0; w < warm; w++)
            bench_warm_tree(input);
        printf("[bench] 预热完成\n");
    }

    ensure_dir_exists(out);
    FILE *csvf = NULL;
    if (csv) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] CSV 打开失败: %s\n", csv);
            if (method->fini) method->fini();
            free(bench_ents);
            return 1;
        }
        fprintf(csvf, "cmp,rep,ms\n");
    }

    double *samples = malloc(bench_nents * (size_t)reps * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        if (method->fini) method->fini();
        free(bench_ents);
        return 1;
    }
    size_t ns = 0;
    int fail = 0;
    double t0 = bench_now_ms();

    for (size_t i = 0; i < bench_nents; i++) {
        for (int r = 1; r <= reps; r++) {
            double a = bench_now_ms();
            int ret = restore_one(&bench_ents[i], method, out);
            double b = bench_now_ms();
            if (ret != 0) {
                fail++;
                continue;
            }
            samples[ns++] = b - a;
            if (csvf)
                fprintf(csvf, "%s,%d,%.3f\n", bench_ents[i].rel, r, b - a);
        }
    }
    double wall_s = (bench_now_ms() - t0) / 1e3;
    printf("\n");

    if (method->fini) method->fini();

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
    if (sum && bench_box_save(sum, &box, fail, ns, wall_s) == 0)
        printf("[bench] 箱线图统计: %s\n", sum);
    bench_box_print(&box, fail, wall_s);

    bench_box_free(&box);
    free(samples);
    free(bench_ents);
    return fail > 0 ? 1 : 0;
}
