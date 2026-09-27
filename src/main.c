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
    fprintf(stderr, "用法: %s -c <input_dir> <output_dir> [-m auto|dct|pixel]   压缩模式\n", prog);
    fprintf(stderr, "      %s -r <input_dir|file.cmp> <output_dir>   恢复模式 (输入可为目录或单个 cmp)\n", prog);
    fprintf(stderr, "\n压缩策略 (-m, 仅压缩模式生效, 默认 auto):\n");
    fprintf(stderr, "      auto   动态选择: 满足无损条件走 DCT 差量, 否则像素差量\n");
    fprintf(stderr, "      dct    纯DCT模式: 仅满足无损条件才压缩 (DCT 差量), 否则不压缩\n");
    fprintf(stderr, "      pixel  纯像素模式: 匹配成功一律像素差量压缩\n");
    fprintf(stderr, "\n其他选项:\n");
    fprintf(stderr, "      --jxl-base  base 图 JPEG-XL 压缩 (默认关闭): base 图与反压缩放弃图\n");
    fprintf(stderr, "                  以 JXL 无损重压缩落盘 (.jxl), 该模式下所有图片要么被\n");
    fprintf(stderr, "                  compass 压缩要么被 JPEG-XL 压缩; 恢复时自动识别 .jxl\n");
    fprintf(stderr, "                  base 并先解码再恢复\n");
    fprintf(stderr, "\n当前方法: %s (ID=%d) - %s\n",
            m->name, m->method_id, m->description);
}

static const char *compress_mode_name(compress_mode_t m)
{
    switch (m) {
        case COMPRESS_MODE_DCT:   return "纯DCT (仅无损条件满足才压缩)";
        case COMPRESS_MODE_PIXEL: return "纯像素 (匹配成功一律像素差量)";
        default:                  return "动态选择 (默认)";
    }
}

/**
 * parse_compress_mode - 解析压缩策略字符串, 非法返回 -1
 */
static int parse_compress_mode(const char *s)
{
    if (strcmp(s, "auto") == 0)  return COMPRESS_MODE_AUTO;
    if (strcmp(s, "dct") == 0)   return COMPRESS_MODE_DCT;
    if (strcmp(s, "pixel") == 0) return COMPRESS_MODE_PIXEL;
    return -1;
}

int main(int argc, char *argv[])
{
    /* 统一设置 OpenMP 线程数 (编译期宏 COMPASS_NTHREADS, 见 omp_threads.h) */
    setup_omp_threads();

    const char *mode = NULL, *input_dir = NULL, *output_dir = NULL;
    const char *mode_str = NULL;

    /* 参数解析: -m <auto|dct|pixel> 可出现在任意位置, 其余按位置依次为
     * mode/input/output (兼容旧调用 "prog -c <in> <out>") */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--jxl-base") == 0) {
            g_compress_base_jxl = 1;   /* base 图 JPEG-XL 压缩 (默认关闭) */
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            mode_str = argv[++i];
        } else if (!mode) {
            mode = argv[i];
        } else if (!input_dir) {
            input_dir = argv[i];
        } else if (!output_dir) {
            output_dir = argv[i];
        } else {
            print_usage(argv[0]);
            return 1;
        }
    }

    if (!mode || !input_dir || !output_dir) {
        print_usage(argv[0]);
        return 1;
    }

    if (mode_str) {
        int m = parse_compress_mode(mode_str);
        if (m < 0) {
            fprintf(stderr, "[main] 无效的压缩策略: %s (可选: auto|dct|pixel)\n", mode_str);
            print_usage(argv[0]);
            return 1;
        }
        g_compress_mode = (compress_mode_t)m;
    }

    const method_desc_t *m = method_get_current();
    printf("[main] 方法: %s (%s)\n", m->name, m->description);

    if (strcmp(mode, "-c") == 0) {
        /* 压缩模式 */
        printf("[main] 压缩策略: %s\n", compress_mode_name(g_compress_mode));
        if (g_compress_base_jxl)
            printf("[main] base JXL 压缩: 开启 (base/放弃图 → .jxl, 恢复端自动解码)\n");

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
