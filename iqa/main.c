/**
 * iqa/main.c - 图像质量评估工具入口
 *
 * 用法: iqa <orig_dir> <restore_dir> <method> [--base-bytes]
 *   method: psnr | ssim
 *   --base-bytes: 恢复图与原图逐位一致的文件记为 base (压缩端回退保留
 *       原 JPEG 字节、未真正压缩的图), 跳过解码与打分, 仅计数输出
 *       (iqa.sh 据此把 base 按无损计入 "含 base" 口径的箱线图统计;
 *        均值/质量分段等汇总只覆盖非 base 图)
 *
 * 遍历 restore_dir 下所有 .jpg, 与 orig_dir 下同名文件比较,
 * 输出每个文件的 IQA 值和总体均值。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>
#include <dirent.h>
#include <sys/stat.h>
#include <jpeglib.h>

#include "iqa.h"
#include "../include/omp_threads.h"

/* ============================================================
 *  方法注册 (各方法定义在独立 .c 中, extern 声明在此)
 * ============================================================ */

extern double iqa_psnr(const uint8_t *a, const uint8_t *b, int w, int h);
extern double iqa_ssim(const uint8_t *a, const uint8_t *b, int w, int h);

const iqa_method_t iqa_methods[] = {
    /* 低/中分界 mid_threshold, 达标阈值 threshold, 完美分值 perfect */
    { "psnr", iqa_psnr, 30.0, 40.0, 100.0 },   // <30 较差; 30~40 中等; >=40 达标; ==100 完全一致
    { "ssim", iqa_ssim,  0.9,  0.95,  1.0 },   // <0.9 较差; 0.9~0.95 中等; >=0.95 达标; ==1.0 完全一致
    /* LPIPS 用 Python 脚本: python3 iqa/lpips_torch.py <a> <b> [alex|vgg|squeeze] */   // < 0.05; ==0 完全一致
};
const int iqa_method_count = sizeof(iqa_methods) / sizeof(iqa_methods[0]);

/* ============================================================
 *  JPEG 解码 (灰度)
 * ============================================================ */

/* libjpeg 默认 error_exit 会直接终止整个进程; 覆盖为 longjmp,
 * 让 read_jpeg_gray 以 -1 返回, 单个无法解码的文件被跳过而不是
 * 中断整个 IQA 评估 */
struct iqa_jpeg_error_mgr {
    struct jpeg_error_mgr pub;
    jmp_buf setjmp_buffer;
};

static void iqa_error_exit(j_common_ptr cinfo)
{
    struct iqa_jpeg_error_mgr *e = (struct iqa_jpeg_error_mgr *)cinfo->err;
    char msg[JMSG_LENGTH_MAX];
    (*cinfo->err->format_message)(cinfo, msg);
    fprintf(stderr, "[iqa] JPEG 致命错误: %s\n", msg);
    longjmp(e->setjmp_buffer, 1);
}

int read_jpeg_gray(const char *path, int *width, int *height,
                   uint8_t **pixels, size_t *pixels_len)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[iqa] 无法打开: %s\n", path);
        return -1;
    }

    struct jpeg_decompress_struct cinfo;
    struct iqa_jpeg_error_mgr     jerr;
    uint8_t *buf = NULL;

    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = iqa_error_exit;
    if (setjmp(jerr.setjmp_buffer)) {
        /* 解码中任一致命错误落到此处: 清理后按失败返回 */
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        free(buf);
        return -1;
    }
    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);

    if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
        fprintf(stderr, "[iqa] JPEG 头部读取失败: %s\n", path);
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    cinfo.out_color_space = JCS_GRAYSCALE;
    jpeg_start_decompress(&cinfo);

    int w = (int)cinfo.output_width;
    int h = (int)cinfo.output_height;
    size_t n = (size_t)w * h;

    buf = malloc(n);
    if (!buf) {
        jpeg_destroy_decompress(&cinfo);
        fclose(fp);
        return -1;
    }

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = buf + (size_t)cinfo.output_scanline * w;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    fclose(fp);

    *width  = w;
    *height = h;
    *pixels = buf;
    *pixels_len = n;
    return 0;
}

/* ============================================================
 *  主函数
 * ============================================================ */

static int has_ext(const char *name, const char *ext)
{
    size_t nl = strlen(name), el = strlen(ext);
    return nl > el && strcasecmp(name + nl - el, ext) == 0;
}

/* 是否为 jpg/jpeg 后缀 (不分大小写) */
static int is_jpeg_name(const char *name)
{
    return has_ext(name, ".jpg") || has_ext(name, ".jpeg");
}

/* ============================================================
 *  原始图路径解析 (后缀回退)
 *
 *  恢复输出统一写成 .jpg (见 pxdedup/restore.c: 去扩展名 + .jpg),
 *  而原始数据集里同一张图可能带 .jpeg/.JPG 等后缀, 只按同名查找会
 *  误判为 "原图缺失"。这里先按同名尝试, 失败再在 rel 所在目录下查找
 *  去掉后缀后同名 (后缀为 jpg/jpeg, 不分大小写) 的文件。
 *  成功写入 out 并返回 0, 找不到返回 -1。
 * ============================================================ */
static int resolve_orig_path(const char *orig_dir, const char *rel,
                             char *out, size_t out_size)
{
    struct stat st;
    snprintf(out, out_size, "%s/%s", orig_dir, rel);
    if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
        return 0;

    /* 拆出目录与文件名: rel 用 '/' 分隔, 文件名后缀必为 jpg/jpeg */
    const char *slash = strrchr(rel, '/');
    const char *base  = slash ? slash + 1 : rel;
    char dir_path[2048];
    if (slash)
        snprintf(dir_path, sizeof(dir_path), "%s/%.*s",
                 orig_dir, (int)(slash - rel), rel);
    else
        snprintf(dir_path, sizeof(dir_path), "%s", orig_dir);

    const char *dot = strrchr(base, '.');
    size_t stem_len = dot ? (size_t)(dot - base) : strlen(base);

    DIR *dir = opendir(dir_path);
    if (!dir) return -1;

    int found = -1;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!is_jpeg_name(ent->d_name))
            continue;
        const char *edot = strrchr(ent->d_name, '.');
        if (!edot || (size_t)(edot - ent->d_name) != stem_len)
            continue;
        if (strncmp(ent->d_name, base, stem_len) != 0)
            continue;
        /* 手工拼接, 避免 snprintf 截断告警; 装不下则视为未找到 */
        size_t dlen = strlen(dir_path), nlen = strlen(ent->d_name);
        if (dlen + 1 + nlen + 1 > out_size)
            continue;
        memcpy(out, dir_path, dlen);
        out[dlen] = '/';
        memcpy(out + dlen + 1, ent->d_name, nlen + 1);
        found = 0;
        break;
    }
    closedir(dir);
    return found;
}

/* ============================================================
 *  逐字节比较两个文件 (先比大小, 相同再分块比较内容)
 *  用于 --base-bytes: 恢复图与原图逐位一致 => 压缩端回退保留原
 *  JPEG 字节, 该图未真正压缩, 记为 base
 * ============================================================ */
static int file_bytes_equal(const char *a, const char *b)
{
    struct stat sa, sb;
    if (stat(a, &sa) != 0 || !S_ISREG(sa.st_mode)) return 0;
    if (stat(b, &sb) != 0 || !S_ISREG(sb.st_mode)) return 0;
    if (sa.st_size != sb.st_size) return 0;

    FILE *fa = fopen(a, "rb");
    if (!fa) return 0;
    FILE *fb = fopen(b, "rb");
    if (!fb) { fclose(fa); return 0; }

    /* 主循环单线程遍历, 静态缓冲避免反复分配 */
    static uint8_t ba[1 << 20], bb[1 << 20];
    size_t na, nb;
    int equal = 1;
    do {
        na = fread(ba, 1, sizeof(ba), fa);
        nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || memcmp(ba, bb, na) != 0) { equal = 0; break; }
    } while (na > 0);
    fclose(fa);
    fclose(fb);
    return equal;
}

/* ============================================================
 *  目录栈递归遍历辅助 (仿 pipe_read / restore)
 * ============================================================ */
#define IQA_STACK_INIT_CAP   1024
#define IQA_STACK_GROW_STEP  1024
static DIR   *g_dir       = NULL;
static char   g_cur_dir[1024];
static char **g_stack     = NULL;
static int    g_stack_cap = 0;
static int    g_stack_top = -1;

static void dir_push(const char *path)
{
    if (g_stack_top + 1 >= g_stack_cap) {
        int new_cap = g_stack_cap + IQA_STACK_GROW_STEP;
        char **ns = realloc(g_stack, (size_t)new_cap * sizeof(char *));
        if (!ns) {
            fprintf(stderr, "[iqa] 目录栈扩容失败, 忽略: %s\n", path);
            return;
        }
        g_stack = ns;
        g_stack_cap = new_cap;
    }
    g_stack[++g_stack_top] = strdup(path);
    if (!g_stack[g_stack_top]) {
        fprintf(stderr, "[iqa] 目录路径分配失败, 忽略: %s\n", path);
        g_stack_top--;
    }
}

static int dir_pop(char *out, size_t out_size)
{
    if (g_stack_top < 0) return -1;
    char *p = g_stack[g_stack_top];
    g_stack_top--;
    if (p) {
        strncpy(out, p, out_size - 1);
        out[out_size - 1] = '\0';
        free(p);
        return 0;
    }
    return -1;
}

static int dir_open_next(void)
{
    char next[1024];
    if (g_dir) { closedir(g_dir); g_dir = NULL; }
    if (dir_pop(next, sizeof(next)) != 0) return -1;
    g_dir = opendir(next);
    if (!g_dir) { perror("[iqa] opendir 失败"); return -1; }
    strncpy(g_cur_dir, next, sizeof(g_cur_dir) - 1);
    g_cur_dir[sizeof(g_cur_dir) - 1] = '\0';
    return 0;
}

static void dir_cleanup(void)
{
    if (g_dir) { closedir(g_dir); g_dir = NULL; }
    for (int i = 0; i <= g_stack_top; i++) { free(g_stack[i]); g_stack[i] = NULL; }
    free(g_stack);
    g_stack = NULL;
    g_stack_top = -1;
    g_stack_cap = 0;
}

/* 一次解码可同时计算的多个方法的状态 (psnr/ssim) */
typedef struct {
    const char *name;
    iqa_func_t  func;
    double      mid_threshold;
    double      threshold;
    double      perfect;
    const char *unit;
    double      sum;
    double      sum_np;
    int         np_cnt;
    int         count;
    int         bad;
    int         mid_cnt;
    int         good_cnt;
    int         perfect_cnt;
} iqa_sel_t;

/* 输出单个方法的汇总 (格式与旧版单方法输出完全一致) */
static void print_summary(const iqa_sel_t *m, int base_mode, int base_cnt)
{
    printf("\n");
    if (base_mode)
        printf("  base 图 (与原图逐位一致, 记为 base): %d 张\n", base_cnt);
    if (m->count > 0) {
        printf("  均值 (全部 %d%s 文件): %.4f%s\n", m->count,
               base_mode ? " 非base" : "", m->sum / m->count, m->unit);
        if (m->np_cnt > 0)
            printf("  均值 (排除 %d 张完全一致, %d 文件): %.4f%s\n",
                   m->perfect_cnt, m->np_cnt, m->sum_np / m->np_cnt, m->unit);
        else
            printf("  排除完全一致后无差异样本\n");
        printf("  质量分段:\n");
        printf("    较差 (%s < %.2f)          : %d 张\n",
               m->name, m->mid_threshold, m->bad);
        printf("    中等 (%.2f ≤ %s < %.2f) : %d 张\n",
               m->mid_threshold, m->name, m->threshold, m->mid_cnt);
        printf("    达标 (%s ≥ %.2f)         : %d 张\n",
               m->name, m->threshold, m->good_cnt);
        if (m->perfect >= 0.0)
            printf("  完全一致 (等于 %.2f): %d 张\n", m->perfect, m->perfect_cnt);
    } else {
        printf("\n  无有效比较\n");
    }
}

int main(int argc, char **argv)
{
    /* 统一设置 OpenMP 线程数 (编译期宏 COMPASS_NTHREADS, 见 omp_threads.h) */
    setup_omp_threads();

    if (argc != 4 && !(argc == 5 && strcmp(argv[4], "--base-bytes") == 0)) {
        fprintf(stderr, "用法: %s <original_dir> <restore_dir> <method[,method...]> [--base-bytes]\n", argv[0]);
        fprintf(stderr, "  method: psnr | ssim (逗号分隔可在一次解码中同时计算)\n");
        fprintf(stderr, "  --base-bytes: 恢复图与原图逐位一致的文件记为 base (压缩端\n");
        fprintf(stderr, "      回退保留原 JPEG 字节、未真正压缩的图), 跳过打分仅计数\n");
        fprintf(stderr, "  LPIPS: python3 iqa/lpips_torch.py <a> <b> [alex|vgg|squeeze]\n");
        return 1;
    }

    const char *orig_dir    = argv[1];
    const char *restore_dir = argv[2];
    const char *methods_arg = argv[3];
    const int   base_mode   = (argc == 5);   /* --base-bytes */

    /* 解析逗号分隔的方法列表: 同一次解码内计算全部指定方法 */
    iqa_sel_t sels[8];
    int nsel = 0;
    char *methods_dup = strdup(methods_arg);
    if (!methods_dup) {
        fprintf(stderr, "[iqa] 内存分配失败\n");
        return 1;
    }
    char *saveptr = NULL;
    for (char *tok = strtok_r(methods_dup, ",", &saveptr);
         tok; tok = strtok_r(NULL, ",", &saveptr)) {
        while (*tok == ' ' || *tok == '\t') tok++;
        char *end = tok + strlen(tok);
        while (end > tok && (end[-1] == ' ' || end[-1] == '\t')) *--end = '\0';
        if (*tok == '\0')
            continue;

        const iqa_method_t *meta = NULL;
        for (int i = 0; i < iqa_method_count; i++) {
            if (strcasecmp(iqa_methods[i].name, tok) == 0) {
                meta = &iqa_methods[i];
                break;
            }
        }
        if (!meta) {
            fprintf(stderr, "[iqa] 未知方法: %s (支持:", tok);
            for (int i = 0; i < iqa_method_count; i++)
                fprintf(stderr, " %s", iqa_methods[i].name);
            fprintf(stderr, ")\n");
            free(methods_dup);
            return 1;
        }
        /* 去重: 同名方法只算一次 */
        int dup = 0;
        for (int i = 0; i < nsel; i++)
            if (sels[i].func == meta->func) { dup = 1; break; }
        if (dup)
            continue;
        if (nsel >= (int)(sizeof(sels) / sizeof(sels[0]))) {
            fprintf(stderr, "[iqa] 方法数量过多\n");
            free(methods_dup);
            return 1;
        }
        iqa_sel_t *s = &sels[nsel++];
        memset(s, 0, sizeof(*s));
        s->name = meta->name;
        s->func = meta->func;
        s->mid_threshold = meta->mid_threshold;
        s->threshold = meta->threshold;
        s->perfect = meta->perfect;
        s->unit = (strcasecmp(meta->name, "psnr") == 0) ? " dB" : "";
    }
    free(methods_dup);
    if (nsel == 0) {
        fprintf(stderr, "[iqa] 未指定有效方法\n");
        return 1;
    }

    /* 递归遍历 restore_dir, 参考图按相同子目录路径在 orig_dir 下查找 */
    {
        size_t restore_len = strlen(restore_dir);

        g_stack_top = -1;
        g_stack_cap = IQA_STACK_INIT_CAP;
        g_stack = malloc((size_t)g_stack_cap * sizeof(char *));
        if (!g_stack) {
            fprintf(stderr, "[iqa] 目录栈初始化失败\n");
            return 1;
        }
        dir_push(restore_dir);
        if (dir_open_next() != 0) {
            fprintf(stderr, "[iqa] 无法打开 restore 目录: %s\n", restore_dir);
            dir_cleanup();
            return 1;
        }

        int      base_cnt     = 0;     /* --base-bytes: 与原图逐位一致 (未压缩) 的文件数 */
        struct dirent *ent;

        for (;;) {
            while ((ent = readdir(g_dir)) != NULL) {
                if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
                    continue;

                char full_path[2048];
                snprintf(full_path, sizeof(full_path), "%s/%s", g_cur_dir, ent->d_name);

                struct stat st;
                if (stat(full_path, &st) != 0)
                    continue;

                if (S_ISDIR(st.st_mode)) {
                    dir_push(full_path);
                    continue;
                }

                if (!S_ISREG(st.st_mode) ||
                    (!has_ext(ent->d_name, ".jpg") && !has_ext(ent->d_name, ".jpeg")))
                    continue;

                /* 计算相对 restore_dir 的路径 (含子目录) */
                const char *rel = full_path;
                if (strncmp(rel, restore_dir, restore_len) == 0) {
                    rel += restore_len;
                    while (*rel == '/') rel++;
                }

                /* 参考图按相同子目录路径在 orig_dir 下查找
                 * (后缀回退: 原图可能是 .jpeg/.JPG, 见 resolve_orig_path) */
                char orig_path[2048];
                int have_orig = resolve_orig_path(orig_dir, rel,
                                                  orig_path, sizeof(orig_path)) == 0;

                /* --base-bytes: 恢复图与原图逐位一致 => 压缩端回退保留
                 * 原 JPEG 字节 (未真正压缩), 记为 base: 跳过解码与打分,
                 * 仅计数; iqa.sh 据此按无损计入 "含 base" 口径 */
                if (base_mode && have_orig && file_bytes_equal(full_path, orig_path)) {
                    base_cnt++;
                    continue;
                }

                int wo, ho, wr, hr;
                uint8_t *po = NULL, *pr = NULL;
                size_t no, nr;

                if (!have_orig ||
                    read_jpeg_gray(orig_path, &wo, &ho, &po, &no) != 0) {
                    fprintf(stderr, "[iqa] 跳过 (原始图缺失或解码失败): %s\n", rel);
                    continue;
                }
                if (read_jpeg_gray(full_path, &wr, &hr, &pr, &nr) != 0) {
                    fprintf(stderr, "[iqa] 跳过 (恢复图解码失败): %s\n", rel);
                    free(po);
                    continue;
                }

                if (wo != wr || ho != hr) {
                    fprintf(stderr, "[iqa] 尺寸不匹配, 跳过: %s (%dx%d vs %dx%d)\n",
                            rel, wo, ho, wr, hr);
                    free(po); free(pr);
                    continue;
                }

                /* 同一对像素缓冲只解码一次, 依次计算所有指定方法 */
                for (int mi = 0; mi < nsel; mi++) {
                    iqa_sel_t *s = &sels[mi];
                    double score = s->func(po, pr, wo, ho);
#ifdef IQA_DEBUG_PER_IMAGE
                    printf("  %-40s  %s = %.4f%s\n", rel, s->name, score, s->unit);
#endif
                    s->sum += score;
                    s->count++;
                    if (score < s->mid_threshold)
                        s->bad++;
                    else if (score < s->threshold)
                        s->mid_cnt++;
                    else
                        s->good_cnt++;
                    if (s->perfect >= 0.0 &&
                        score >= s->perfect - 1e-9 && score <= s->perfect + 1e-9)
                        s->perfect_cnt++;
                    else {
                        s->sum_np += score;
                        s->np_cnt++;
                    }
                }

                free(po); free(pr);
            }

            if (dir_open_next() != 0)
                break;
        }

        dir_cleanup();

        /* 单方法保持旧输出; 多方法用 #METHOD 标记分段, 便于 iqa.sh
         * 拆分出每个方法的“逐图分值 + 汇总块”供统计复用 */
        for (int mi = 0; mi < nsel; mi++) {
            if (nsel > 1)
                printf("#METHOD %s\n", sels[mi].name);
            print_summary(&sels[mi], base_mode, base_cnt);
        }
    }

    return 0;
}
