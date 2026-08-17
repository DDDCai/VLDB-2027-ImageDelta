/**
 * pipe_read.c - Pipe 1: 读取 JPEG 文件 (I/O 阶段)
 *
 * 递归遍历 input_dir 及其所有子目录, 逐个读取 .jpg/.jpeg 文件路径及完整文件内容到内存
 * 这样 pipe_decode 可以直接解码内存数据, 不触发磁盘 I/O
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include "image_dedup.h"

/* 内部状态: 目录遍历 (栈式递归, 持续读取所有子目录) */
static DIR           *g_dir       = NULL;   /* 当前目录句柄 */
static struct dirent *g_entry     = NULL;   /* 当前目录项 */
static char           g_input_dir[MAX_PATH_LEN]; /* 输入根目录 */
static char           g_cur_dir[MAX_PATH_LEN];   /* 当前正在遍历的目录 */

/* 目录栈: 用于保存待遍历的子目录, 实现持续递归 (动态扩容) */
#define STACK_INIT_CAP   1024
#define STACK_GROW_STEP  1024
static char **g_dir_stack      = NULL;
static int    g_dir_stack_cap  = 0;
static int    g_dir_stack_top  = -1;

/* 判断文件名是否为 JPEG 后缀 */
static int is_jpeg_file(const char *name)
{
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".jpg") == 0 || strcasecmp(ext, ".jpeg") == 0);
}

/* 目录入栈 (动态扩容) */
static void dir_stack_push(const char *path)
{
    if (g_dir_stack_top + 1 >= g_dir_stack_cap) {
        int new_cap = g_dir_stack_cap + STACK_GROW_STEP;
        char **new_stack = realloc(g_dir_stack, (size_t)new_cap * sizeof(char *));
        if (!new_stack) {
            fprintf(stderr, "[pipe_read] 目录栈扩容失败, 忽略: %s\n", path);
            return;
        }
        g_dir_stack = new_stack;
        g_dir_stack_cap = new_cap;
    }

    g_dir_stack[++g_dir_stack_top] = strdup(path);
    if (!g_dir_stack[g_dir_stack_top]) {
        fprintf(stderr, "[pipe_read] 目录路径分配失败, 忽略: %s\n", path);
        g_dir_stack_top--;
    }
}

/* 目录出栈, 返回 0 表示有目录, 非0表示栈空 */
static int dir_stack_pop(char *out, size_t out_size)
{
    if (g_dir_stack_top < 0)
        return -1;
    char *p = g_dir_stack[g_dir_stack_top];
    g_dir_stack_top--;
    if (p) {
        strncpy(out, p, out_size - 1);
        out[out_size - 1] = '\0';
        free(p);
        return 0;
    }
    return -1;
}

/* 打开下一个待遍历的目录, 返回 0 表示成功, 非0表示无更多目录 */
static int open_next_dir(void)
{
    char next_dir[MAX_PATH_LEN];

    /* 若当前目录已打开, 先关闭 */
    if (g_dir) {
        closedir(g_dir);
        g_dir = NULL;
    }

    if (dir_stack_pop(next_dir, sizeof(next_dir)) != 0)
        return -1;

    g_dir = opendir(next_dir);
    if (!g_dir) {
        perror("[pipe_read] opendir 失败");
        return -1;
    }

    strncpy(g_cur_dir, next_dir, MAX_PATH_LEN - 1);
    g_cur_dir[MAX_PATH_LEN - 1] = '\0';
    DPRINTF("[pipe_read] 开始遍历目录: %s\n", g_cur_dir);
    return 0;
}

int pipe_read_init(const char *input_dir)
{
    strncpy(g_input_dir, input_dir, MAX_PATH_LEN - 1);
    g_input_dir[MAX_PATH_LEN - 1] = '\0';

    g_dir_stack_top = -1;
    g_dir_stack_cap = STACK_INIT_CAP;
    g_dir_stack = malloc((size_t)g_dir_stack_cap * sizeof(char *));
    if (!g_dir_stack) {
        fprintf(stderr, "[pipe_read] 目录栈初始化失败\n");
        return -1;
    }

    /* 根目录入栈 */
    dir_stack_push(g_input_dir);

    /* 打开第一个待遍历的目录 */
    if (open_next_dir() != 0) {
        fprintf(stderr, "[pipe_read] 无法打开输入目录: %s\n", g_input_dir);
        return -1;
    }

    DPRINTF("[pipe_read] 初始化完成, 输入目录: %s (递归遍历所有子目录)\n", g_input_dir);
    return 0;
}

int pipe_read_process(pipe_item_t *item)
{
    if (!g_dir) return -1;

    for (;;) {
        /* 持续读取当前目录项 */
        while ((g_entry = readdir(g_dir)) != NULL) {
            char full_path[MAX_PATH_LEN * 2];

            /* 跳过 . 和 .. */
            if (strcmp(g_entry->d_name, ".") == 0 ||
                strcmp(g_entry->d_name, "..") == 0)
                continue;

            /* 拼接完整路径 */
            snprintf(full_path, sizeof(full_path), "%s/%s",
                     g_cur_dir, g_entry->d_name);

            struct stat st;
            if (stat(full_path, &st) != 0)
                continue;

            /* 若是目录, 压入目录栈以持续递归遍历 */
            if (S_ISDIR(st.st_mode)) {
                dir_stack_push(full_path);
                continue;
            }

            /* 若是普通 JPEG 文件, 读取并返回 */
            if (S_ISREG(st.st_mode) && is_jpeg_file(g_entry->d_name)) {
                strncpy(item->filepath, full_path, MAX_PATH_LEN - 1);
                item->filepath[MAX_PATH_LEN - 1] = '\0';

                /* 计算相对 input_dir 的路径 (保留子目录结构, 供输出路径使用) */
                size_t input_len = strlen(g_input_dir);
                const char *rel = item->filepath;
                if (strncmp(rel, g_input_dir, input_len) == 0) {
                    rel += input_len;
                    while (*rel == '/') rel++;
                }
                snprintf(item->rel_path, MAX_PATH_LEN, "%s", rel);

                /* 读取整个文件到内存 */
                FILE *fp = fopen(item->filepath, "rb");
                if (!fp) {
                    perror("[pipe_read] fopen 失败");
                    return -1;
                }

                fseek(fp, 0, SEEK_END);
                long file_size = ftell(fp);
                fseek(fp, 0, SEEK_SET);

                if (file_size <= 0) {
                    fprintf(stderr, "[pipe_read] 文件为空或获取大小失败: %s\n", item->filepath);
                    fclose(fp);
                    return -1;
                }

                item->raw_data = g_malloc((size_t)file_size);
                if (!item->raw_data) {
                    fprintf(stderr, "[pipe_read] 内存分配失败 (%ld bytes): %s\n",
                            file_size, item->filepath);
                    fclose(fp);
                    return -1;
                }

                size_t nread = fread(item->raw_data, 1, (size_t)file_size, fp);
                fclose(fp);

                if ((long)nread != file_size) {
                    fprintf(stderr, "[pipe_read] 读取不完整: 期望 %ld, 实际 %zu: %s\n",
                            file_size, nread, item->filepath);
                    g_free(item->raw_data);
                    item->raw_data = NULL;
                    return -1;
                }

                item->raw_size = nread;
                item->orig_jpg_size = nread;

                DPRINTF("[pipe_read] 读取文件: %s (%zu bytes)\n", item->filepath, item->raw_size);
                return 0;
            }
        }

        /* 当前目录遍历完毕, 打开下一个子目录继续递归 */
        if (open_next_dir() != 0) {
            DPRINTF("[pipe_read] 所有目录递归遍历完毕, 无更多文件\n");
            return 1;  /* 返回非0表示结束 */
        }
    }
}

void pipe_read_cleanup(void)
{
    if (g_dir) {
        closedir(g_dir);
        g_dir = NULL;
    }

    /* 释放目录栈中残留的路径 */
    for (int i = 0; i <= g_dir_stack_top; i++) {
        free(g_dir_stack[i]);
        g_dir_stack[i] = NULL;
    }
    free(g_dir_stack);
    g_dir_stack = NULL;
    g_dir_stack_top = -1;
    g_dir_stack_cap = 0;

    DPRINTF("[pipe_read] 资源已释放\n");
}
