/**
 * bench_restore_jpeg.c - JPEG 重压缩基线 (jpeg-re) 的恢复时延基准
 *
 * 语义: recompress naive 的输出目录本身就是最终 jpg (成功重压缩的图 + 压缩端
 *       回退、原样保留的 jpg), 没有 .cmp/.jxl 等中间产物。恢复 = 把这些 jpg
 *       解码出像素, 因此本 bench 逐张 jpg 做 "读文件 + libjpeg 解码到像素"
 *       的冷恢复并计时, 样本止于全部像素产出 (与 compass/jls/xdelta 等方法的
 *       "decode to pixels" 口径一致)。
 *
 * 统计: 输出目录内全部 jpg (含回退保留原图) 都是恢复目标, 全部实测, 不做
 *       base/nonbase 拆分 —— 与去重类方法不同, jpeg-re 的每张图都必须解码。
 *
 * 时延: CLOCK_MONOTONIC 包裹 "读文件 + 熵解码/反量化/IDCT 到全部像素", 输出
 *       像素逐 MCU 行读入后直接丢弃; 原图对比 / |Δ| / iqa 均不计时。
 *
 * 用法:
 *   bin/bench_restore_jpeg -d <jpg目录|单个.jpg> [-c <csv路径>] \
 *       [-s <summary路径>] [-n <每图重复次数>] [-w <预热遍数>]
 *
 *   -c csv:     逐样本明细 "jpg,rep,ms"
 *   -s summary: 箱线图统计汇总 (key=value)
 *   -n 重复:    每张图解码 n 次, 全部样本进入统计 (默认 1)
 *   -w 预热:    测量前把目标 jpg 读入 page cache (默认 0 不预热)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <sys/stat.h>

#include <jpeglib.h>

#include "bench_common.h"

/* ============================================================
 *  JPEG 解码到像素 (raw_data_out YCbCr, 与其它 bench 同口径)
 *
 *  返回 0 成功; 仅 1/3 分量且 Cb/Cr 采样一致的常规 JPEG 可解码,
 *  4 分量 (CMYK/YCCK) 与非常规采样直接拒绝 (raw_data_out 行指针
 *  按分量数索引, 只提供 3 路会越界)。
 * ============================================================ */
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

    struct jpeg_decompress_struct cinfo;
    struct jpeg_error_mgr         jerr;
    cinfo.err = jpeg_std_error(&jerr);
    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, (unsigned long)fsize);

    int ret = -1;
    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK)
        goto out_destroy;
    if (cinfo.num_components < 1 || cinfo.num_components > 3)
        goto out_destroy;
    if (cinfo.num_components == 3 &&
        (cinfo.comp_info[1].h_samp_factor != cinfo.comp_info[2].h_samp_factor ||
         cinfo.comp_info[1].v_samp_factor != cinfo.comp_info[2].v_samp_factor))
        goto out_destroy;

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
    free(data);
    return ret;
}

int main(int argc, char *argv[])
{
    const char *input = NULL, *csv = NULL, *sum = NULL;
    int reps = 1, warm = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0 && i + 1 < argc) input = argv[++i];
        else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) csv = argv[++i];
        else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) sum = argv[++i];
        else if (strcmp(argv[i], "-n") == 0 && i + 1 < argc) reps = atoi(argv[++i]);
        else if (strcmp(argv[i], "-w") == 0 && i + 1 < argc) warm = atoi(argv[++i]);
        else {
            fprintf(stderr, "用法: %s -d <jpg目录|单个.jpg>"
                            " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]\n",
                    argv[0]);
            return 1;
        }
    }
    if (!input || reps < 1) {
        fprintf(stderr, "用法: %s -d <jpg目录|单个.jpg>"
                        " [-c csv] [-s summary] [-n 每图重复] [-w 预热遍数]\n",
                argv[0]);
        return 1;
    }

    struct stat st;
    if (stat(input, &st) != 0) {
        fprintf(stderr, "[bench] 输入不可访问: %s\n", input);
        return 1;
    }
    if (S_ISREG(st.st_mode)) {
        const char *ext = bench_is_ext(input, ".jpeg") ? ".jpeg" : ".jpg";
        if (!bench_is_ext(input, ".jpg") && !bench_is_ext(input, ".jpeg")) {
            fprintf(stderr, "[bench] 单文件输入必须是 .jpg/.jpeg: %s\n", input);
            return 1;
        }
        if (bench_push_single_file(input, ext) != 0) return 1;
    } else if (S_ISDIR(st.st_mode)) {
        bench_collect(input, "", ".jpg");
        bench_collect(input, "", ".jpeg");
    } else {
        fprintf(stderr, "[bench] 输入既非文件也非目录: %s\n", input);
        return 1;
    }
    if (bench_nents == 0) {
        fprintf(stderr, "[bench] 未找到 .jpg/.jpeg: %s\n", input);
        free(bench_ents);
        return 1;
    }
    bench_sort_ents();

    double *samples = malloc(bench_nents * (size_t)reps * sizeof(double));
    if (!samples) {
        fprintf(stderr, "[bench] 样本数组分配失败 (%zu 项 x %d)\n",
                bench_nents, reps);
        free(bench_ents);
        return 1;
    }

    if (warm > 0) {
        for (int w = 0; w < warm; w++) {
            if (S_ISDIR(st.st_mode))
                bench_warm_tree(input);
            else
                bench_warm_read_file(input);
        }
    }

    FILE *csvf = NULL;
    if (csv) {
        csvf = fopen(csv, "w");
        if (!csvf) {
            fprintf(stderr, "[bench] 无法写入 csv: %s\n", csv);
            free(samples);
            free(bench_ents);
            return 1;
        }
        fprintf(csvf, "jpg,rep,ms\n");
    }

    double t_start = bench_now_ms();
    size_t ns = 0;
    int    fail = 0;

    for (size_t i = 0; i < bench_nents; i++) {
        for (int r = 1; r <= reps; r++) {
            double a = bench_now_ms();
            int ret = decode_jpeg_to_pixels(bench_ents[i].abs);
            double b = bench_now_ms();
            if (ret != 0) {
                fail++;
                fprintf(stderr, "\n[bench] JPEG 解码失败: %s\n",
                        bench_ents[i].abs);
                continue;
            }
            samples[ns++] = b - a;
            if (csvf)
                fprintf(csvf, "%s,%d,%.3f\n",
                        bench_ents[i].rel, r, b - a);
        }
    }
    double wall_s = (bench_now_ms() - t_start) / 1000.0;

    if (csvf) fclose(csvf);

    printf("[bench] 方法: JPEG 重压缩输出 (直接解码为像素, 无重编码)\n");
    printf("[bench] 数据集: %s (%zu 张 jpg), 每图 %d 次, 预热 %d 遍\n",
           input, bench_nents, reps, warm);
    printf("[bench] 统一口径: 每张图实测 \"从 jpg 文件解码出像素所需时间\";"
           " 回退保留原图同样实测\n");

    bench_box_t box;
    if (ns == 0 || bench_box_compute(samples, ns, &box) != 0) {
        fprintf(stderr, "[bench] 没有成功的样本\n");
        free(samples);
        free(bench_ents);
        return 1;
    }

    bench_box_print_tag("JPEG 解码到像素", &box, 0, fail, wall_s);
    printf("\n[bench] 总耗时: %.2fs, 总图片数: %zu, 吞吐: %.2f 张/s\n",
           wall_s, ns, wall_s > 0.0 ? (double)ns / wall_s : 0.0);

    /* 少数图本项目的解码器明确不支持 (4 分量 CMYK/YCCK、Cb/Cr 采样不一致
     * 等): 压缩端按原样保留, 此处解码失败只跳过计样本, 不判为流水线失败
     * (与其他 bench 的 base 原图口径一致; summary 的 fail 字段仍如实记录) */
    if (fail > 0)
        printf("[bench] 注意: %d 张 jpg 无法解码, 已从统计中跳过"
               " (压缩端原样保留的不支持变体, 不计为流水线失败)\n", fail);

    if (sum) {
        FILE *f = fopen(sum, "w");
        if (!f) {
            fprintf(stderr, "[bench] summary 打开失败: %s\n", sum);
            bench_box_free(&box);
            free(samples);
            free(bench_ents);
            return 1;
        }
        fprintf(f, "# bench_restore_jpeg 恢复时延统计 (单位: ms, 全部按所有样本计算)\n");
        fprintf(f, "# 统一口径: 每张图实测 \"从 jpg 文件解码出像素所需时间\";\n");
        fprintf(f, "#   jpeg-re 输出目录内的全部 jpg (含重压缩回退保留的原图)\n");
        fprintf(f, "#   都是恢复目标, 全部实测; 无重编码/落盘;\n");
        fprintf(f, "#   wall_s/吞吐含全部样本与失败重试开销\n");
        bench_box_save_block(f, &box, "", fail, wall_s);
        fprintf(f, "total_time_s=%.2f\n", wall_s);
        fprintf(f, "total_images=%zu\n", ns);
        fprintf(f, "throughput_imgs_per_s=%.3f\n",
                wall_s > 0.0 ? (double)ns / wall_s : 0.0);
        fclose(f);
        printf("[bench] 箱线图统计: %s\n", sum);
    }
    if (csv) printf("[bench] 逐样本明细: %s\n", csv);

    bench_box_free(&box);
    free(samples);
    free(bench_ents);
    return 0;
}
