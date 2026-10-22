/**
 * bench_restore_xdelta.c - XDelta 单图恢复时延基准测试
 *
 * 语义: 只压缩输出目录下逐个 .cmp 调用 restore_run_single 单图入口 ——
 *       一次只恢复一个文件: 该文件的 base (以及 base 的 base, 差量链上
 *       的全部中间文件) 只在内存中递归解开, **不落盘**。故每次调用是
 *       "只恢复该图" 的冷恢复, 调用之间无跨图复用。
 *
 * 计时 (统一口径 "恢复 = 解码出像素"):
 *       .cmp 一次恢复 = .cmp 读取 + base 链读取/xd3 解码 + 还原 jpg 解码为
 *       像素 (libjpeg raw_data_out, YCbCr 不上采样), 样本止于像素产出。
 *       默认落盘模式会先把还原 jpg 写到 -o 目录再读回解码 (供 iqa 使用);
 *       -M 内存模式则直接在内存解码, 不写盘、不跑 iqa (xdelta 为无损方法,
 *       恢复止于像素), 实验脚本 abs_delta/xdelta.sh 使用该模式。
 *
 * 统计: 输出绘制箱线图所需的全部数据 (分位数线性插值, 与
 *       numpy.percentile/R 默认一致; 全部指标按所有样本计算, 不做离群点
 *       检测与剔除): 最小值 / P1 / P10 / Q1 / 中位数 / Q3 / P90 / P99 /
 *       最大值 / 平均值 / IQR。
 *       XDelta 只把差量划算的图写成 .cmp, 其余图回退保留原 JPEG (cmp 不
 *       比原图小 → 不产生压缩输出)。这些保留原图同样是恢复目标: 统一
 *       口径下从 JPEG 解码出像素并实测时延 (不再按 0ms 计)。summary 同
 *       文件三段 (段间以 # 注释行分隔, 键名与 bench_restore_pxdedup 一致):
 *         [含 base]   首段: .cmp 到像素 + 保留原图解码到像素, 全部实测;
 *         [不含 base] 尾段 (键名加 nonbase_ 前缀): 仅 .cmp 到像素;
 *         [仅 base]   末段 (键名加 base_ 前缀): 仅保留原图 JPEG 解码。
 *       summary 另含总耗时 (wall_s)、成功恢复图片数与总吞吐; chain_depth_*
 *       为 .cmp 的静态链深度统计。
 *       .cmp 还原出的 jpg 若属本项目解码器明确不支持的变体 (4 分量
 *       CMYK/YCCK、Cb/Cr 采样不一致等), 与保留原图同口径: 跳过计样本,
 *       summary 的 fail 字段如实记录, 但不判为流水线失败 —— xdelta 恢复
 *       本身是字节级无损, 解码失败的只是像素口径; 只有恢复失败或其它
 *       解码错误 (疑恢复产物损坏) 才判失败。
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
 *   bin/bench_restore_xdelta -d <数据集根目录|单个.cmp> [-o <输出目录>] [-M] \
 *       [-c <csv路径>] [-s <summary路径>] [-n <每图重复次数>] [-w <预热遍数>] \
 *       [-b <base图数>]
 *
 *   数据集根目录: 压缩端 xdelta -c 的输出目录 (.cmp 与回退保留的 .jpg
 *   均在其下; 保留原图即 base); 单个 .cmp 输入以其所在目录为根。
 *
 *   -c csv:     逐样本明细 "cmp,depth,rep,ms"
 *   -s summary: 箱线图统计汇总 (key=value, 含/不含 base/仅 base 三段)
 *   -n 重复:    每张图恢复 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把数据集全部文件读入 page cache (默认 0)
 *   -b 图数:    回退保留原图 (未压缩) 的张数; 仅作实际清单一致性校验
 *               (保留原图从输出目录逐张解码出像素并计时, 默认自动发现)
 *   -M:         内存模式: 恢复出的 jpg 直接在内存解码为像素, 不写盘、不需要
 *               -o (无 iqa 场景; abs_delta/xdelta.sh 使用)
 *   -o 指向 /dev/shm 可基本剔除输出写盘的方差
 * 默认落盘模式输出保持与数据集一致的相对子目录结构 (<out>/<rel>.jpg)
 *
 * 注: 本 bench 与子项目共用编译宏 (xdelta/xdelta.h 的默认值); 若用非默认
 *     参数构建子项目 (如 XDELTA_CHAIN_MAX_DEPTH=), 请同步重建本 bench。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>
#include <jpeglib.h>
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

/* summary 文件: 三段 key=value。首段 [含 base] = .cmp 到像素 + 保留原图
 * 解码到像素; 尾段 [不含 base] 仅 .cmp (nonbase_ 前缀); 末段 [仅 base]
 * 仅保留原图 JPEG 解码 (base_ 前缀) */
static int box_save(const char *path, const bench_box_t *b_with,
                    const bench_box_t *b_without, const bench_box_t *b_base,
                    int fail, size_t ok_imgs, size_t base_imgs,
                    int fail_base, double wall_s)
{
    FILE *f = fopen(path, "w");
    if (!f) {
        fprintf(stderr, "[bench] summary 打开失败: %s\n", path);
        return -1;
    }
    fprintf(f, "# bench_restore_xdelta 箱线图统计 (单位: ms, 全部按所有样本计算)\n");
    fprintf(f, "# 统一口径: 每张图实测 \"从该文件得到像素所需时间\";\n");
    fprintf(f, "#   .cmp: 恢复出 jpg 后立即解码为像素 (raw YCbCr, 止于像素产出);\n");
    fprintf(f, "#   保留原图: 从原 JPEG 解码出像素并计时 (不再按 0ms);\n");
    fprintf(f, "# [含 base] 全体 = .cmp + 保留原图, 全部实测;\n");
    fprintf(f, "#   chain_depth/total_*/throughput 为全部实测样本汇总\n");
    bench_box_save_block(f, b_with, "", fail + fail_base, wall_s);
    depth_hist_save(f);
    fprintf(f, "total_time_s=%.2f\n", wall_s);
    fprintf(f, "total_images=%zu\n", ok_imgs + base_imgs);
    fprintf(f, "fallback_images=%zu\n", base_imgs);
    fprintf(f, "throughput_imgs_per_s=%.3f\n",
            wall_s > 0.0 ? (double)(ok_imgs + base_imgs) / wall_s : 0.0);
    fprintf(f, "# [不含 base] 仅 .cmp (差量项) 的单图恢复时延 "
               "(键名加 nonbase_ 前缀)\n");
    if (b_without)
        bench_box_save_block(f, b_without, "nonbase_", fail, wall_s);
    fprintf(f, "# [仅 base] 仅保留原图的 JPEG 解码到像素 "
               "(键名加 base_ 前缀; 归因段)\n");
    if (b_base)
        bench_box_save_block(f, b_base, "base_", fail_base, wall_s);
    fclose(f);
    return 0;
}

/* ============================================================
 *  JPEG 解码到像素 (raw_data_out YCbCr, 与其它 bench 同口径)
 *
 *  输出像素只用于计时, 逐 MCU 行读入后直接丢弃; 时延 = 读文件 +
 *  libjpeg 熵解码/反量化/IDCT 到全部像素产出。
 * ============================================================ */
static int decode_jpeg_mem_to_pixels(const uint8_t *data, size_t fsize);

static int decode_jpeg_to_pixels(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return -1;

    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long fsize = ftell(fp);
    if (fsize <= 0) { fclose(fp); return -1; }
    rewind(fp);

    uint8_t *data = malloc((size_t)fsize);
    if (!data) { fclose(fp); return -1; }
    size_t nread = fread(data, 1, (size_t)fsize, fp);
    fclose(fp);
    if (nread != (size_t)fsize) { free(data); return -1; }

    int ret = decode_jpeg_mem_to_pixels(data, (size_t)fsize);
    free(data);
    return ret;
}

/* 像素解码返回码: 0 = 成功, -1 = 其它失败 (疑文件损坏),
 * DEC_UNSUPPORTED = 数据侧变体 (本项目解码器明确不支持, 与恢复正确性无关) */
#define DEC_UNSUPPORTED (-2)

/* 内存 JPEG 字节 → 像素 (供 -M 不落盘模式: 恢复出的 jpg 直接在内存解码) */
static int decode_jpeg_mem_to_pixels(const uint8_t *data, size_t fsize)
{
    if (!data || fsize == 0) return -1;

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)fsize);

    int ret = -1;
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK)
        goto out_destroy;
    /* 4 分量 CMYK/YCCK、Cb/Cr 采样不一致: 本项目解码器明确不支持的变体
     * (与 bench_restore_jpeg 判定一致), 属数据侧限制而非恢复错误 */
    if (cinfo.num_components < 1 || cinfo.num_components > 3) {
        ret = DEC_UNSUPPORTED;
        goto out_destroy;
    }
    if (cinfo.num_components == 3 &&
        (cinfo.comp_info[1].h_samp_factor != cinfo.comp_info[2].h_samp_factor ||
         cinfo.comp_info[1].v_samp_factor != cinfo.comp_info[2].v_samp_factor)) {
        ret = DEC_UNSUPPORTED;
        goto out_destroy;
    }

    int ncomp = cinfo.num_components;
    cinfo.out_color_space     = (ncomp >= 3) ? JCS_YCbCr : JCS_GRAYSCALE;
    cinfo.raw_data_out        = TRUE;
    cinfo.do_fancy_upsampling = FALSE;

    if (!jpeg_start_decompress(&cinfo))
        goto out_destroy;

    {
        const int lines = cinfo.max_v_samp_factor * DCTSIZE;
        uint8_t  *buf[3]  = { NULL, NULL, NULL };
        JSAMPROW *rows[3] = { NULL, NULL, NULL };
        int ok = 1;

        for (int c = 0; c < ncomp && ok; c++) {
            size_t stride = (size_t)cinfo.comp_info[c].width_in_blocks * DCTSIZE;
            buf[c]  = malloc(stride * (size_t)lines);
            rows[c] = malloc(sizeof(JSAMPROW) * (size_t)lines);
            if (!buf[c] || !rows[c]) { ok = 0; break; }
            for (int i = 0; i < lines; i++)
                rows[c][i] = buf[c] + stride * (size_t)i;
        }

        if (ok) {
            while (cinfo.output_scanline < cinfo.output_height) {
                if (jpeg_read_raw_data(&cinfo, rows, lines) == 0) { ok = 0; break; }
            }
        }

        for (int c = 0; c < 3; c++) { free(buf[c]); free(rows[c]); }
        if (ok) {
            jpeg_finish_decompress(&cinfo);
            ret = 0;
        }
    }

out_destroy:
    jpeg_destroy_decompress(&cinfo);
    return ret;
}

/* ============================================================
 *  保留原图 (仅作 base) 发现: 输入根下全部 jpg/jpeg
 *  xdelta -c 的输出目录只含 .cmp、回退保留的 jpg 与日志, 目录下全部
 *  jpg 即未压缩的 base 图。
 * ============================================================ */
typedef struct {
    char *abs;
    char *rel;
} xd_base_t;

static xd_base_t *g_bases     = NULL;
static size_t     g_nbases    = 0;
static size_t     g_bases_cap = 0;

static int base_ent_push(const char *abs, const char *rel)
{
    if (g_nbases == g_bases_cap) {
        size_t ncap = g_bases_cap ? g_bases_cap * 2 : 1024;
        xd_base_t *ne = realloc(g_bases, ncap * sizeof(*ne));
        if (!ne) return -1;
        g_bases = ne;
        g_bases_cap = ncap;
    }
    char *a = strdup(abs);
    char *r = strdup(rel);
    if (!a || !r) { free(a); free(r); return -1; }
    g_bases[g_nbases].abs = a;
    g_bases[g_nbases].rel = r;
    g_nbases++;
    return 0;
}

static void bases_free(void)
{
    for (size_t i = 0; i < g_nbases; i++) {
        free(g_bases[i].abs);
        free(g_bases[i].rel);
    }
    free(g_bases);
    g_bases = NULL;
    g_nbases = 0;
    g_bases_cap = 0;
}

static int base_ent_cmp_rel(const void *a, const void *b)
{
    return strcmp(((const xd_base_t *)a)->rel,
                  ((const xd_base_t *)b)->rel);
}

static void scan_base_tree(const char *dir, const char *rel_prefix)
{
    DIR *d = opendir(dir);
    if (!d) {
        fprintf(stderr, "[bench] opendir 失败: %s\n", dir);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        char full[BENCH_PATH_MAX * 2];
        char rel[BENCH_PATH_MAX];
        int nf = snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);
        int nr = snprintf(rel, sizeof(rel), "%s%s%s", rel_prefix,
                          rel_prefix[0] ? "/" : "", e->d_name);
        if (nf < 0 || (size_t)nf >= sizeof(full) ||
            nr < 0 || (size_t)nr >= sizeof(rel)) {
            fprintf(stderr, "[bench] 路径过长, 跳过: %s/%s\n", dir, e->d_name);
            continue;
        }
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            scan_base_tree(full, rel);
            continue;
        }
        if (!S_ISREG(st.st_mode))
            continue;
        if (!bench_is_ext(e->d_name, ".jpg") &&
            !bench_is_ext(e->d_name, ".jpeg"))
            continue;
        if (base_ent_push(full, rel) != 0)
            fprintf(stderr, "[bench] 保留原图条目分配失败: %s\n", full);
    }
    closedir(d);
}

/* 恢复输出路径: <out>/<rel 去 .cmp 加 .jpg> (与 restore_run_single 一致) */
static int restored_jpg_path(const char *out, const char *rel,
                             char *buf, size_t cap)
{
    char stem[BENCH_PATH_MAX];
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    if (dot && strcasecmp(dot, ".cmp") == 0)
        rlen = (size_t)(dot - rel);
    if (rlen == 0 || rlen >= sizeof(stem)) return -1;
    memcpy(stem, rel, rlen);
    stem[rlen] = '\0';
    int n = snprintf(buf, cap, "%s/%s.jpg", out, stem);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

int main(int argc, char *argv[])
{
    const char *input = NULL, *out = NULL, *csv = NULL, *sum = NULL;
    int reps = 1, warm = 0, mem_only = 0;
    long base_imgs = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) base_imgs = atol(argv[++i]);
        else if (strcmp(argv[i], "-M") == 0) mem_only = 1;
        else {
            fprintf(stderr, "用法: %s -d <数据集根目录|单个.cmp>"
                            " [-o <输出目录>] [-M]"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]"
                            " [-b base图数]\n"
                            "  -M: 内存模式, 恢复出的 jpg 直接解码为像素,"
                            " 不落盘 (无 iqa 场景); 省略 -o\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || reps < 1 || base_imgs < 0 || (!out && !mem_only)) {
        fprintf(stderr, "用法: %s -d <数据集根目录|单个.cmp>"
                        " [-o <输出目录>] [-M]"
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

    /* ---- 保留原图 (base) 发现: 输入根下全部 jpg/jpeg ---- */
    scan_base_tree(input_root, "");
    if (g_nbases > 1)
        qsort(g_bases, g_nbases, sizeof(*g_bases), base_ent_cmp_rel);
    if (base_imgs > 0 && (long)g_nbases != base_imgs) {
        fprintf(stderr, "[bench] 警告: -b %ld 与实际保留原图 %zu 张不一致, "
                        "按实际清单统计\n", base_imgs, g_nbases);
    }

    printf("[bench] 方法: XDelta (文件级差量压缩, 特征 %d 个)\n", XDELTA_FEA_NUM);
    printf("[bench] 数据集: %s (%zu 个 cmp + 保留原图 %zu 张), 每图 %d 次,"
           " 预热 %d 遍, 输出: %s\n",
           input, bench_nents, g_nbases, reps, warm,
           mem_only ? "(内存模式, 不落盘)" : out);
    printf("[bench] 统一口径: .cmp 恢复出 jpg 后立即解码为像素; "
           "保留原图从 JPEG 解码出像素, 均实测\n");
    if (mem_only)
        printf("[bench] 内存模式: 恢复出的 jpg 直接在内存解码, "
               "不写盘、不跑 iqa\n");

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

    if (!mem_only)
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

    /* 样本缓冲: cmp 样本 + 保留原图样本 (分开存放, 便于三段口径) */
    double *samples = malloc((bench_nents * (size_t)reps) * sizeof(double));
    double *base_samples = malloc((g_nbases > 0 ? g_nbases : 1) * sizeof(double));
    if (!samples || !base_samples) {
        fprintf(stderr, "[bench] 样本缓冲分配失败\n");
        if (csvf) fclose(csvf);
        free(bench_ents);
        return 1;
    }
    size_t ns = 0, ns_base = 0;
    int fail = 0, fail_base = 0;
    int skip_dec = 0;   /* .cmp 恢复成功但 jpg 属解码器不支持的变体 (数据侧) */
    double t0 = bench_now_ms();

    for (size_t i = 0; i < bench_nents; i++) {
        char jpg_path[BENCH_PATH_MAX * 2] = "";
        if (!mem_only &&
            restored_jpg_path(out, bench_ents[i].rel,
                              jpg_path, sizeof(jpg_path)) != 0) {
            fprintf(stderr, "[bench] 输出路径过长, 跳过: %s\n", bench_ents[i].abs);
            fail++;
            continue;
        }
        for (int r = 1; r <= reps; r++) {
            double a = bench_now_ms();
            int ret, dec;
            if (mem_only) {
                /* 内存模式: 恢复出的 jpg 字节直接解码为像素, 不落盘 */
                uint8_t *jpg = NULL;
                size_t   jpg_len = 0;
                ret = restore_run_single_mem(bench_ents[i].rel, input_root,
                                             &jpg, &jpg_len);
                dec = (ret == 0)
                      ? decode_jpeg_mem_to_pixels(jpg, jpg_len) : -1;
                g_free(jpg);
            } else {
                /* 落盘模式: 写恢复 jpg (供 iqa) 后从文件解码为像素 */
                ret = restore_run_single(bench_ents[i].rel, input_root, out);
                dec = (ret == 0) ? decode_jpeg_to_pixels(jpg_path) : -1;
            }
            double b = bench_now_ms();
            if (ret != 0) {
                fail++;
                fprintf(stderr, "\n[bench] 恢复失败: %s\n", bench_ents[i].abs);
                continue;
            }
            if (dec == DEC_UNSUPPORTED) {
                /* 数据侧变体 (4 分量 CMYK/YCCK、Cb/Cr 采样不一致等):
                 * 恢复字节正确, 只是像素口径不支持, 与保留原图同口径跳过 */
                skip_dec++;
                fprintf(stderr, "[bench] 恢复 jpg 为解码器不支持的变体, 跳过: %s\n",
                        mem_only ? bench_ents[i].rel : jpg_path);
                continue;
            }
            if (dec != 0) {
                fail++;
                fprintf(stderr, "\n[bench] 恢复 jpg 解码失败: %s\n",
                        mem_only ? bench_ents[i].rel : jpg_path);
                continue;
            }
            samples[ns++] = b - a;
            if (csvf)
                fprintf(csvf, "%s,%d,%d,%.3f\n", bench_ents[i].rel,
                        bench_ents[i].depth, r, b - a);
        }
    }

    /* ---- 保留原图: 恢复 = JPEG 解码出像素, 逐张实测 ----
     * 少数原图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样
     * 不一致等), 压缩端按原样保留写回输出目录, 故此处必然遇到: 计入
     * fail_base 并从统计中排除, 不判为流水线失败 (见文末 rc 计算);
     * 只有一张保留原图都解不出来时才判失败。 */
    for (size_t i = 0; i < g_nbases; i++) {
        double a0 = bench_now_ms();
        int rc = decode_jpeg_to_pixels(g_bases[i].abs);
        double ms = bench_now_ms() - a0;
        if (rc != 0) {
            fail_base++;
            fprintf(stderr, "[bench] 保留原图 JPEG 解码失败, 跳过: %s\n",
                    g_bases[i].abs);
            continue;
        }
        base_samples[ns_base++] = ms;
    }

    double wall_s = (bench_now_ms() - t0) / 1e3;
    printf("\n");

    if (csvf) {
        fclose(csvf);
        printf("[bench] 逐样本明细: %s\n", csv);
    }

    bench_box_t box_with, box_without, box_base;
    memset(&box_base, 0, sizeof(box_base));
    int have_without = (ns > 0) && bench_box_compute(samples, ns, &box_without) == 0;
    int have_base    = (ns_base > 0) &&
                       bench_box_compute(base_samples, ns_base, &box_base) == 0;

    const size_t n_all = ns + ns_base;
    double *all = malloc((n_all > 0 ? n_all : 1) * sizeof(double));
    if (!all) {
        fprintf(stderr, "[bench] 统计缓冲分配失败\n");
        free(samples); free(base_samples); free(bench_ents); bases_free();
        return 1;
    }
    if (ns > 0)      memcpy(all, samples, ns * sizeof(double));
    if (ns_base > 0) memcpy(all + ns, base_samples, ns_base * sizeof(double));
    int have_with = (n_all > 0) && bench_box_compute(all, n_all, &box_with) == 0;

    int rc = 0;
    if (have_with) {
        if (sum && box_save(sum, &box_with,
                            have_without ? &box_without : NULL,
                            have_base ? &box_base : NULL,
                            fail + skip_dec, ns, ns_base, fail_base, wall_s) == 0)
            printf("[bench] 箱线图统计: %s (含 base / 不含 base / 仅 base 三段)\n",
                   sum);
        bench_box_print_tag("含 base", &box_with, 0,
                            fail + skip_dec + fail_base, wall_s);
    }
    if (have_without)
        bench_box_print_tag("不含 base", &box_without, 0, fail + skip_dec, wall_s);
    if (have_base)
        bench_box_print_tag("仅 base (保留原图 JPEG 解码到像素)", &box_base,
                            0, fail_base, wall_s);
    if (!have_with) {
        fprintf(stderr, "[bench] 统计失败 (无有效样本)\n");
        rc = 1;
    }

    /* .cmp 还原出的 jpg 解码失败但属解码器不支持的变体 = 数据侧限制
     * (xdelta 恢复字节无损), 与保留原图同口径: 跳过计样本, 不计为
     * 流水线失败 (summary 的 fail 字段仍如实记录) */
    if (skip_dec > 0) {
        fprintf(stderr, "\n[bench] 注意: %d 个 .cmp 还原出的 jpg 为解码器不支持的"
                        "变体 (4 分量 CMYK/YCCK / Cb/Cr 采样不一致), 已从统计中跳过"
                        " (与保留原图跳过口径一致, 不计为流水线失败)\n", skip_dec);
    }

    /* 保留原图解码失败 = 数据侧不可解码 (与压缩端跳过口径一致), 不计为
     * 流水线失败 (summary 的 fail 字段仍如实记录); 全部失败才报错 */
    if (fail_base > 0) {
        fprintf(stderr, "\n[bench] 注意: %d 张保留原图无法解码, 已从统计中跳过"
                        " (与压缩端跳过口径一致, 不计为流水线失败)\n", fail_base);
        if (ns_base == 0) {
            fprintf(stderr, "[bench] 错误: 保留原图全部解码失败, 请检查输入目录: %s\n",
                    input);
            rc = 1;
        }
    }

    if (have_with)    bench_box_free(&box_with);
    if (have_without) bench_box_free(&box_without);
    if (have_base)    bench_box_free(&box_base);
    free(all);
    free(samples);
    free(base_samples);
    bases_free();
    free(bench_ents);
    return (rc != 0 || fail > 0) ? 1 : 0;
}
