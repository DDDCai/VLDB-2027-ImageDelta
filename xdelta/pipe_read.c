/**
 * pipe_read.c - Stage 1: 读取文件 (递归预扫描 + mtime 老→新排序)
 *
 * 预扫描在 init 阶段完成: 递归收集所有 JPEG 文件 (含子目录), 按 mtime
 * 老→新排序后入队 (与主项目 src/pipe_read.c 一致)。老图先被读入并入库
 * 充当 base —— 差量方向与"以原始图压缩修改版"一致, 且排序保证确定性。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include "xdelta.h"

/* 正常文件路径队列 (init 预扫描填充) */
static GAsyncQueue *g_path_queue = NULL;
/* 输入根目录 (rel_path 计算用) */
static char g_input_dir[MAX_PATH_LEN];

/* 目录栈: 预扫描递归遍历子目录 (动态扩容) */
#define STACK_INIT_CAP   1024
#define STACK_GROW_STEP  1024
static char **g_dir_stack     = NULL;
static int    g_dir_stack_cap = 0;
static int    g_dir_stack_top = -1;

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

/* 预扫描条目: 路径 + mtime (处理顺序键) */
typedef struct {
    char  *path;
    time_t m_sec;
    long   m_nsec;
} path_ent_t;

static path_ent_t *g_ents  = NULL;
static size_t      g_nents = 0, g_cap = 0;

static int ents_push(const char *path, const struct stat *st)
{
    if (g_nents == g_cap) {
        size_t ncap = g_cap ? g_cap * 2 : 4096;
        path_ent_t *ne = realloc(g_ents, ncap * sizeof(path_ent_t));
        if (!ne) {
            fprintf(stderr, "[pipe_read] 预扫描条目扩容失败, 忽略: %s\n", path);
            return -1;
        }
        g_ents = ne;
        g_cap = ncap;
    }
    char *p = g_strdup(path);
    if (!p) return -1;
    g_ents[g_nents].path   = p;
    g_ents[g_nents].m_sec  = st->st_mtim.tv_sec;
    g_ents[g_nents].m_nsec = st->st_mtim.tv_nsec;
    g_nents++;
    return 0;
}

/* 排序键: mtime 老→新; 同刻按路径字典序保持确定性 */
static int ents_time_asc(const void *a, const void *b)
{
    const path_ent_t *ea = a, *eb = b;
    if (ea->m_sec != eb->m_sec) return ea->m_sec < eb->m_sec ? -1 : 1;
    if (ea->m_nsec != eb->m_nsec) return ea->m_nsec < eb->m_nsec ? -1 : 1;
    return strcmp(ea->path, eb->path);
}

/* 预扫描: 递归收集所有 JPEG 文件, 按 mtime 老→新排序后入队 */
static void preload_paths(void)
{
    char next_dir[MAX_PATH_LEN];

    while (dir_stack_pop(next_dir, sizeof(next_dir)) == 0) {
        DIR *d = opendir(next_dir);
        if (!d) {
            perror("[pipe_read] opendir 失败");
            continue;
        }

        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;

            char full_path[MAX_PATH_LEN * 2];
            snprintf(full_path, sizeof(full_path), "%s/%s", next_dir, e->d_name);

            struct stat st;
            if (stat(full_path, &st) != 0)
                continue;

            if (S_ISDIR(st.st_mode)) {
                dir_stack_push(full_path);
                continue;
            }

            if (S_ISREG(st.st_mode) && is_jpeg_file(e->d_name))
                ents_push(full_path, &st);
        }
        closedir(d);
    }

    qsort(g_ents, g_nents, sizeof(path_ent_t), ents_time_asc);
    for (size_t i = 0; i < g_nents; i++)
        g_async_queue_push(g_path_queue, g_ents[i].path);

    DPRINTF("[pipe_read] 预扫描完成, 共 %zu 个文件 (mtime 老→新)\n", g_nents);
}

int pipe_read_init(const char *input_dir)
{
    strncpy(g_input_dir, input_dir, MAX_PATH_LEN - 1);
    g_input_dir[MAX_PATH_LEN - 1] = '\0';

    g_path_queue = g_async_queue_new();

    g_dir_stack_top = -1;
    g_dir_stack_cap = STACK_INIT_CAP;
    g_dir_stack = malloc((size_t)g_dir_stack_cap * sizeof(char *));
    if (!g_dir_stack) {
        fprintf(stderr, "[pipe_read] 目录栈初始化失败\n");
        return -1;
    }

    dir_stack_push(input_dir);
    preload_paths();

    if (g_async_queue_length(g_path_queue) == 0) {
        fprintf(stderr, "[pipe_read] 输入目录无 JPEG 文件: %s\n", input_dir);
        return -1;
    }

    DPRINTF("[pipe_read] 初始化完成, 输入目录: %s\n", input_dir);
    return 0;
}

/**
 * pipe_read_process - 读取队列中下一个可读文件到 item
 * 返回 0 = 成功, 非0 = 无更多文件 (流水线收尾)
 *
 * 单个文件读失败 (权限/损坏/空文件) 只跳过该文件, 不终止整个流水线
 * (与主项目 src/pipe_read.c 的处理一致)。
 */
int pipe_read_process(pipe_item_t *item)
{
    for (;;) {
        char *path = (char *)g_async_queue_try_pop(g_path_queue);
        if (!path)
            return 1;   /* 输入结束 */

        strncpy(item->filepath, path, MAX_PATH_LEN - 1);
        item->filepath[MAX_PATH_LEN - 1] = '\0';

        /* 计算相对 input_dir 的路径 (保留子目录结构, 供输出/base 定位用) */
        size_t input_len = strlen(g_input_dir);
        const char *rel = item->filepath;
        if (strncmp(rel, g_input_dir, input_len) == 0) {
            rel += input_len;
            while (*rel == '/') rel++;
        }
        snprintf(item->rel_path, MAX_PATH_LEN, "%s", rel);

        /* 读取整个文件到内存 */
        FILE *fp = fopen(path, "rb");
        g_free(path);
        if (!fp) {
            perror("[pipe_read] fopen 失败 (跳过该文件)");
            continue;
        }

        fseek(fp, 0, SEEK_END);
        long file_size = ftell(fp);
        fseek(fp, 0, SEEK_SET);

        if (file_size <= 0) {
            fprintf(stderr, "[pipe_read] 文件为空或获取大小失败, 跳过: %s\n",
                    item->filepath);
            fclose(fp);
            continue;
        }

        item->raw_data = g_malloc((size_t)file_size);
        if (!item->raw_data) {
            fprintf(stderr, "[pipe_read] 内存分配失败 (%ld bytes), 跳过: %s\n",
                    file_size, item->filepath);
            fclose(fp);
            continue;
        }

        size_t nread = fread(item->raw_data, 1, (size_t)file_size, fp);
        fclose(fp);

        if ((long)nread != file_size) {
            fprintf(stderr, "[pipe_read] 读取不完整 (%zu/%ld), 跳过: %s\n",
                    nread, file_size, item->filepath);
            g_free(item->raw_data);
            item->raw_data = NULL;
            continue;
        }

        item->raw_size  = nread;
        item->orig_size = nread;

        DPRINTF("[pipe_read] 读取文件: %s (%zu bytes)\n",
                item->filepath, item->raw_size);
        return 0;
    }
}

void pipe_read_cleanup(void)
{
    if (g_path_queue) {
        /* 正常结束时队列应已空; 释放残留路径 */
        char *p;
        while ((p = (char *)g_async_queue_try_pop(g_path_queue)) != NULL)
            g_free(p);
        g_async_queue_unref(g_path_queue);
        g_path_queue = NULL;
    }

    /* 释放目录栈中残留的路径 (预扫描后应为空) */
    for (int i = 0; i <= g_dir_stack_top; i++) {
        free(g_dir_stack[i]);
        g_dir_stack[i] = NULL;
    }
    free(g_dir_stack);
    g_dir_stack = NULL;
    g_dir_stack_top = -1;
    g_dir_stack_cap = 0;

    /* 释放预扫描条目数组 (路径所有权已在入队时转交 g_path_queue) */
    free(g_ents);
    g_ents  = NULL;
    g_nents = 0;
    g_cap   = 0;

    DPRINTF("[pipe_read] 资源已释放\n");
}
