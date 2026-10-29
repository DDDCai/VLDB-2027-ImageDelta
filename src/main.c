/**
 * main.c - 入口
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image_dedup.h"
#include "localfeat.h"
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
    fprintf(stderr, "      --base-codec <none|jxl|jpegls>  base 图压缩编码 (默认 none):\n");
    fprintf(stderr, "                  jxl     base 图与反压缩放弃图以 JPEG-XL 无损重压缩\n");
    fprintf(stderr, "                          落盘 (.jxl), 所有图片要么被 compass 压缩要么被\n");
    fprintf(stderr, "                          JXL 压缩; 恢复时自动识别\n");
    fprintf(stderr, "                  jpegls  base 图以 JPEG-LS 近无损压缩落盘 (.jls), 误差界\n");
    fprintf(stderr, "                          Near=DELTA_QUANT_DIV-1; 反压缩放弃图保留原图;\n");
    fprintf(stderr, "                          仅像素解码方法 (IMDEDUP 不支持); 恢复时自动识别\n");
    fprintf(stderr, "      --jxl-base  等价于 --base-codec jxl (兼容别名)\n");
    fprintf(stderr, "\n局部特征基线 (METHOD_LOCALFEAT, METHOD=11 时生效):\n");
    fprintf(stderr, "      --lf-extractor <xfeat|sift>  提取器 (默认 xfeat)\n");
    fprintf(stderr, "      --lf-index <exact|hnsw>      向量索引 (默认 exact)\n");
    fprintf(stderr, "      --lf-topk N                  每图关键点数 (默认 32)\n");
    fprintf(stderr, "      --lf-k N                     每描述子近邻数 (默认 10)\n");
    fprintf(stderr, "      --lf-verify-top N            进入几何投票的候选图数 (默认 10)\n");
    fprintf(stderr, "      --lf-ratio F                 ratio test 阈值 (默认 0.95)\n");
    fprintf(stderr, "      --lf-min-votes N             接受匹配的最小票数 (默认 4)\n");
    fprintf(stderr, "      --lf-d4 0|1                  D4 旋转/翻转枚举 (默认 1; 恒等失败才枚举)\n");
    fprintf(stderr, "      --lf-tol F                   平移一致性容差, 像素 (默认 1)\n");
    fprintf(stderr, "      --lf-python PATH             worker 解释器路径\n");
    fprintf(stderr, "      --lf-device <auto|cpu|cuda[:N]>  特征提取设备 (默认 auto; SIFT 忽略)\n");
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
    const char *base_codec_str = NULL;
    int jxl_base_alias = 0;   /* --jxl-base 兼容别名 (与 --base-codec 冲突时报错) */

    /* 参数解析: -m <auto|dct|pixel> 可出现在任意位置, 其余按位置依次为
     * mode/input/output (兼容旧调用 "prog -c <in> <out>") */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--base-codec") == 0 && i + 1 < argc) {
            base_codec_str = argv[++i];
        } else if (strcmp(argv[i], "--lf-extractor") == 0 && i + 1 < argc) {
            g_localfeat_cfg.extractor = argv[++i];
        } else if (strcmp(argv[i], "--lf-index") == 0 && i + 1 < argc) {
            g_localfeat_cfg.index = argv[++i];
        } else if (strcmp(argv[i], "--lf-topk") == 0 && i + 1 < argc) {
            g_localfeat_cfg.topk = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--lf-k") == 0 && i + 1 < argc) {
            g_localfeat_cfg.k = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--lf-verify-top") == 0 && i + 1 < argc) {
            g_localfeat_cfg.verify_top = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--lf-ratio") == 0 && i + 1 < argc) {
            g_localfeat_cfg.ratio = (float)atof(argv[++i]);
        } else if (strcmp(argv[i], "--lf-min-votes") == 0 && i + 1 < argc) {
            g_localfeat_cfg.min_votes = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--lf-tol") == 0 && i + 1 < argc) {
            g_localfeat_cfg.tol = (float)atof(argv[++i]);
        } else if (strcmp(argv[i], "--lf-d4") == 0 && i + 1 < argc) {
            g_localfeat_cfg.d4 = atoi(argv[++i]) ? 1 : 0;
        } else if (strcmp(argv[i], "--lf-python") == 0 && i + 1 < argc) {
            g_localfeat_cfg.python = argv[++i];
        } else if (strcmp(argv[i], "--lf-device") == 0 && i + 1 < argc) {
            g_localfeat_cfg.device = argv[++i];
        } else if (strcmp(argv[i], "--jxl-base") == 0) {
            jxl_base_alias = 1;   /* --base-codec jxl 兼容别名 */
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

    /* base 压缩编码: --base-codec 显式指定; --jxl-base 为兼容别名。
     * 同时给出时冲突报错 (避免歧义)。 */
    if (base_codec_str) {
        if (strcmp(base_codec_str, "none") == 0)        g_base_codec = BASE_CODEC_NONE;
        else if (strcmp(base_codec_str, "jxl") == 0)    g_base_codec = BASE_CODEC_JXL;
        else if (strcmp(base_codec_str, "jpegls") == 0) g_base_codec = BASE_CODEC_JPEGLS;
        else {
            fprintf(stderr, "[main] 无效的 base 压缩编码: %s (可选: none|jxl|jpegls)\n",
                    base_codec_str);
            print_usage(argv[0]);
            return 1;
        }
        if (jxl_base_alias) {
            fprintf(stderr, "[main] --jxl-base 与 --base-codec 同时给出, 请只用其一\n");
            return 1;
        }
    } else if (jxl_base_alias) {
        g_base_codec = BASE_CODEC_JXL;
    }
    /* 派生既有 jxl 开关 (pipe_write/exp_stats 的 jxl 分支沿用) */
    g_compress_base_jxl = (g_base_codec == BASE_CODEC_JXL) ? 1 : 0;

    const method_desc_t *m = method_get_current();
    printf("[main] 方法: %s (%s)\n", m->name, m->description);

    if (strcmp(mode, "-c") == 0) {
        /* 压缩模式 */
        /* jpegls base 依赖像素数据 (往返需三平面), DCT-only 方法不支持 */
        if (g_base_codec == BASE_CODEC_JPEGLS &&
            !(m->need_pixel_decode || m->diff_need_pixel)) {
            fprintf(stderr, "[main] --base-codec jpegls 不支持当前方法 %s "
                            "(需要像素解码, IMDEDUP 等 DCT-only 方法不可用)\n",
                    m->name);
            return 1;
        }

        /* 局部特征基线: worker 起不来必须立即失败。
         * 否则特征恒为空 → 所有图都退化成 base → 输出"压缩率 100%",
         * 这种假结果比崩溃更难发现。 */
        if (m->match_fn && localfeat_init() != 0) {
            fprintf(stderr, "[main] localfeat worker 启动失败, 中止 (详见 %s)\n",
                    "/tmp/localfeat_worker.log");
            return 1;
        }

        printf("[main] 压缩策略: %s\n", compress_mode_name(g_compress_mode));
        if (g_compress_base_jxl)
            printf("[main] base JXL 压缩: 开启 (base/放弃图 → .jxl, 恢复端自动解码)\n");
        if (g_base_codec == BASE_CODEC_JPEGLS)
            printf("[main] base JPEG-LS 压缩: 开启 (base → .jls, Near=%d, 恢复端自动解码)\n",
                   DELTA_QUANT_DIV - 1);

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

        /* worker 的耗时/内存统计在 pipeline_run 末尾的 feature cleanup 内输出 */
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
