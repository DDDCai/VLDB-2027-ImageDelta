/**
 * restore.c - 恢复模式: 从 .cmp 差量文件恢复 JPG 图片
 *
 * 流程:
 *   1. 读取 .cmp 文件, 解析头部 (base路径 + JPEG头 + 压缩差量)
 *   2. 读取 base JPG, 解码得到 DCT 系数
 *   3. 解压差量, XOR 恢复 cur DCT 系数
 *   4. 用 JPEG 头 + 恢复的 DCT 系数重新编码为 JPG
 */
#include <stdio.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "restore/restore_common.h"
#include "restore/restore_methods.h"

/* 声明 compress_common.c 中的解压函数 */

/* ============================================================
 *  恢复单个 .cmp 文件
 * ============================================================ */

/* 链深上限 (防引用环; 正常压缩顺序保证无环, 此为防御) */
#define MAX_RESTORE_DEPTH 64

/* restore_run 保存的恢复输入目录, 供递归时从 base_path (绝对路径)
 * 推导 base 的相对路径 (输出命名用) */
static char g_restore_input_dir[MAX_PATH_LEN];

static int is_cmp_file(const char *name);

static int restore_single(const char *cmp_path, const char *rel_path,
                          const char *output_dir, int depth)
{
    /* 解析 cmp 文件。
     * 零初始化保证 cmp_parse 早期失败(如文件过大/内存不足, 尚未 memset cmp)时,
     * 下面失败分支调用 cmp_data_free 也不会误 free 野指针。 */
    cmp_data_t cmp = {0};
    if (cmp_parse(cmp_path, &cmp) != 0) {
        fprintf(stderr, "[restore] cmp 文件解析失败: %s\n", cmp_path);
        /* 解析中途可能已分配部分字段, 统一释放 (NULL 字段 g_free 安全) */
        cmp_data_free(&cmp);
        return -1;
    }

    DPRINTF("[restore] cmp 解析成功: base=%s, diff_method=%u, compress=%u\n",
           cmp.base_path, cmp.diff_method, cmp.compress_method);

    /* 仅支持当前保留的两个方法的恢复 */
    if (cmp.diff_method != METHOD_IMDEDUP &&
        cmp.diff_method != METHOD_COMPASS) {
        fprintf(stderr, "[restore] 不支持的差量方法 (diff_method=%u)\n", cmp.diff_method);
        cmp_data_free(&cmp);
        return -1;
    }

    /* base 加载: base_path 指 jpg → 直接解码; 指 cmp (base 已被压缩,
     * 见 pipe_write.c 的 rewrite_base_path_to_cmp) → 先递归恢复 base,
     * 用其重建 jpg 作为 base。无试探: 按指针语义确定, 失败即报错。 */
    char base_load_path[MAX_PATH_LEN * 2];
    const char *use_base = cmp.base_path;
    if (is_cmp_file(cmp.base_path)) {
        if (depth >= MAX_RESTORE_DEPTH) {
            fprintf(stderr, "[restore] 链深超限 (%d), 疑似引用环: %s\n",
                    depth, cmp_path);
            cmp_data_free(&cmp);
            return -1;
        }

        /* base 的相对路径: base_path 剥恢复输入目录前缀 */
        char base_rel[MAX_PATH_LEN];
        {
            const char *p = cmp.base_path;
            size_t ilen = strlen(g_restore_input_dir);
            if (ilen && strncmp(p, g_restore_input_dir, ilen) == 0) {
                p += ilen;
                while (*p == '/') p++;
            }
            snprintf(base_rel, sizeof(base_rel), "%s", p);
        }

        if (restore_single(cmp.base_path, base_rel, output_dir, depth + 1) != 0) {
            fprintf(stderr, "[restore] base 恢复失败 (差量链): %s\n", cmp.base_path);
            cmp_data_free(&cmp);
            return -1;
        }

        /* base 的重建 jpg: 输出目录下同 rel (扩展名 .cmp → .jpg) */
        char base_rel_jpg[MAX_PATH_LEN];
        {
            size_t rlen = strlen(base_rel);
            const char *dot = strrchr(base_rel, '.');
            if (dot && strcasecmp(dot, ".cmp") == 0)
                rlen = (size_t)(dot - base_rel);
            if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
            memcpy(base_rel_jpg, base_rel, rlen);
            memcpy(base_rel_jpg + rlen, ".jpg", 5);
        }
        snprintf(base_load_path, sizeof(base_load_path),
                 "%s/%s", output_dir, base_rel_jpg);
        use_base = base_load_path;

        /* 写回: 下游 restore_by_xxx 从 cmp.base_path 读取 base 的 JPEG 头 /
         * 像素 (restore_adaptive/restore_compass), 必须指向解析后的
         * 实际可读路径 (原 jpg 或链上重建 jpg) */
        snprintf(cmp.base_path, sizeof(cmp.base_path), "%.*s",
                 (int)sizeof(cmp.base_path) - 1, use_base);
    }

    /* 解码 base 的 DCT 系数 */
    dct_coeff_t *base_dct = NULL;
    if (jpeg_decode_dct_from_file(use_base, &base_dct) != 0) {
        fprintf(stderr, "[restore] base DCT 解码失败: %s\n", use_base);
        cmp_data_free(&cmp);
        return -1;
    }

    /* 使用 cmp 中存储的 cur 块结构 */
    int cur_bw[3], cur_bh[3];
    for (int c = 0; c < 3; c++) {
        cur_bw[c] = cmp.cur_blocks_w[c];
        cur_bh[c] = cmp.cur_blocks_h[c];
        if (cur_bw[c] <= 0 || cur_bh[c] <= 0) {
            cur_bw[c] = base_dct->blocks_w[c];
            cur_bh[c] = base_dct->blocks_h[c];
        }
    }

    /* 输出路径: 保留子目录结构, 扩展名 .cmp → .jpg */
    char rel_jpg[MAX_PATH_LEN];
    {
        size_t rlen = strlen(rel_path);
        const char *dot = strrchr(rel_path, '.');
        if (dot && strcasecmp(dot, ".cmp") == 0)
            rlen = (size_t)(dot - rel_path);
        if (rlen > MAX_PATH_LEN - 5) rlen = MAX_PATH_LEN - 5;
        memcpy(rel_jpg, rel_path, rlen);
        memcpy(rel_jpg + rlen, ".jpg", 5);  /* 含 '\0' */
    }

    char output_path[MAX_PATH_LEN * 2];
    snprintf(output_path, sizeof(output_path), "%s/%s", output_dir, rel_jpg);

    /* 创建输出文件的父目录 (output_path 可能含子目录结构) */
    {
        char dir[MAX_PATH_LEN * 2];
        snprintf(dir, sizeof(dir), "%s", output_path);
        char *slash = strrchr(dir, '/');
        if (slash) {
            *slash = '\0';
            ensure_dir_exists(dir);
        }
    }

    int ret = -1;

    /* 根据差量方法调用相应的恢复函数 */
    if (cmp.diff_method == METHOD_IMDEDUP) {
        ret = restore_by_imdedup(output_path, &cmp, base_dct, cur_bw, cur_bh);
    } else if (cmp.diff_method == METHOD_COMPASS) {
        ret = restore_by_compass(output_path, &cmp, base_dct, cur_bw, cur_bh);
    }

    /* 清理公共资源 */
    dct_coeff_destroy(base_dct);
    cmp_data_free(&cmp);
    return ret;
}
/* ============================================================
 *  恢复模式入口
 * ============================================================ */

static int is_cmp_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".cmp") == 0);
}

/* ---- 目录栈递归遍历辅助 ---- */
#define RSTACK_INIT_CAP   1024
#define RSTACK_GROW_STEP  1024
static DIR   *g_rdir       = NULL;
static char   g_rcur_dir[MAX_PATH_LEN];
static char **g_rstack     = NULL;
static int    g_rstack_cap = 0;
static int    g_rstack_top = -1;

static void rdir_push(const char *path)
{
    if (g_rstack_top + 1 >= g_rstack_cap) {
        int new_cap = g_rstack_cap + RSTACK_GROW_STEP;
        char **ns = realloc(g_rstack, (size_t)new_cap * sizeof(char *));
        if (!ns) {
            fprintf(stderr, "[restore] 目录栈扩容失败, 忽略: %s\n", path);
            return;
        }
        g_rstack = ns;
        g_rstack_cap = new_cap;
    }
    g_rstack[++g_rstack_top] = strdup(path);
    if (!g_rstack[g_rstack_top]) {
        fprintf(stderr, "[restore] 目录路径分配失败, 忽略: %s\n", path);
        g_rstack_top--;
    }
}

static int rdir_pop(char *out, size_t out_size)
{
    if (g_rstack_top < 0) return -1;
    char *p = g_rstack[g_rstack_top];
    g_rstack_top--;
    if (p) {
        strncpy(out, p, out_size - 1);
        out[out_size - 1] = '\0';
        free(p);
        return 0;
    }
    return -1;
}

static int rdir_open_next(void)
{
    char next[MAX_PATH_LEN];
    if (g_rdir) { closedir(g_rdir); g_rdir = NULL; }
    if (rdir_pop(next, sizeof(next)) != 0) return -1;
    g_rdir = opendir(next);
    if (!g_rdir) { perror("[restore] opendir 失败"); return -1; }
    strncpy(g_rcur_dir, next, MAX_PATH_LEN - 1);
    g_rcur_dir[MAX_PATH_LEN - 1] = '\0';
    return 0;
}

static void rdir_cleanup(void)
{
    if (g_rdir) { closedir(g_rdir); g_rdir = NULL; }
    for (int i = 0; i <= g_rstack_top; i++) { free(g_rstack[i]); g_rstack[i] = NULL; }
    free(g_rstack);
    g_rstack = NULL;
    g_rstack_top = -1;
    g_rstack_cap = 0;
}

int restore_run(const char *input_dir, const char *output_dir)
{
    DPRINTF("[restore] 恢复模式启动, 输入: %s, 输出: %s\n", input_dir, output_dir);
    snprintf(g_restore_input_dir, sizeof(g_restore_input_dir), "%s", input_dir);

    /* 初始化目录栈并打开根目录 */
    g_rstack_top = -1;
    g_rstack_cap = RSTACK_INIT_CAP;
    g_rstack = malloc((size_t)g_rstack_cap * sizeof(char *));
    if (!g_rstack) {
        fprintf(stderr, "[restore] 目录栈初始化失败\n");
        return -1;
    }
    rdir_push(input_dir);
    if (rdir_open_next() != 0) {
        fprintf(stderr, "[restore] 无法打开输入目录: %s\n", input_dir);
        rdir_cleanup();
        return -1;
    }

    int count = 0, errors = 0;
    struct dirent *entry;

    for (;;) {
        while ((entry = readdir(g_rdir)) != NULL) {
            if (strcmp(entry->d_name, ".") == 0 ||
                strcmp(entry->d_name, "..") == 0)
                continue;

            char full_path[MAX_PATH_LEN * 2];
            snprintf(full_path, sizeof(full_path), "%s/%s", g_rcur_dir, entry->d_name);

            struct stat st;
            if (stat(full_path, &st) != 0)
                continue;

            if (S_ISDIR(st.st_mode)) {
                rdir_push(full_path);
                continue;
            }

            if (!S_ISREG(st.st_mode) || !is_cmp_file(entry->d_name))
                continue;

            /* 计算相对 input_dir 的路径 (保留子目录结构, 供输出路径使用) */
            const char *rel = full_path;
            size_t input_len = strlen(input_dir);
            if (strncmp(rel, input_dir, input_len) == 0) {
                rel += input_len;
                while (*rel == '/') rel++;
            }

            DPRINTF("[restore] 处理: %s\n", full_path);

            if (restore_single(full_path, rel, output_dir, 0) != 0) {
                fprintf(stderr, "[restore] 恢复失败: %s\n", full_path);
                errors++;
            } else {
                count++;
            }
        }

        if (rdir_open_next() != 0)
            break;
    }

    rdir_cleanup();

    DPRINTF("[restore] 恢复完成: %d 成功, %d 失败\n", count, errors);
    return errors > 0 ? -1 : 0;
}
