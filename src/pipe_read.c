/**
 * pipe_read.c - Pipe 1: 读取 JPEG 文件 (I/O 阶段)
 *
 * 两个输入来源 (reload 请求优先):
 *   1. g_path_queue           : init 时预扫描目录树填充的正常文件路径
 *   2. g_reload_feedback_queue: search 发来的 reload 请求, 优先消费,
 *      保证被逐出的 base 尽快重新入库
 *
 * 处理顺序: 正常路径按 mtime 老→新排序后消费, 老图先入库充当 base
 * (与压缩端 base 选取逻辑一致)
 *
 * reload 请求按类型分派:
 *   - BASE 请求: 创建新 item (RELOAD_BASE), 读文件填 raw_data, 正常进入解码
 *   - CUR 请求 : cur 原样透传 (RELOAD_CUR, 数据完整, 无需重读/重解码)
 *   处理后 push 到 read 输出队列。
 *
 * 收尾同步: 正常路径耗尽后向下游发 RELOAD_DRAIN_MARK; 收到 search 发来的
 * RELOAD_END_TOKEN (确认无未完成的 reload) 后向下游发哨兵并退出。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include "image_dedup.h"

/* 正常文件路径队列 (init 预扫描填充) */
static GAsyncQueue *g_path_queue = NULL;
/* 输入根目录 (rel_path 计算用) */
static char g_input_dir[MAX_PATH_LEN];

/* 目录栈: 用于预扫描时递归遍历子目录 (动态扩容) */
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

/* 预扫描条目: 路径 + mtime (处理顺序键) */
typedef struct {
    char  *path;    /* 绝对路径 (g_strdup, 排序入队后所有权转交 g_path_queue) */
    time_t m_sec;   /* mtime 秒: 老→新排序键 (老图先入库充当 base) */
    long   m_nsec;  /* mtime 纳秒: 区分同一秒内落盘的先后 */
} path_ent_t;

static path_ent_t *g_ents  = NULL;
static size_t      g_nents = 0, g_cap = 0;

/* 条目入数组 (动态扩容), 返回 0 成功 */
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
    g_ents[g_nents].path  = p;
    g_ents[g_nents].m_sec  = st->st_mtim.tv_sec;
    g_ents[g_nents].m_nsec = st->st_mtim.tv_nsec;
    g_nents++;
    return 0;
}

/* 排序键: mtime 老→新 (老图先处理, 在去重链中充当 base);
 * 同刻按路径字典序保持确定性 */
static int ents_time_asc(const void *a, const void *b)
{
    const path_ent_t *ea = a, *eb = b;
    if (ea->m_sec != eb->m_sec) return ea->m_sec < eb->m_sec ? -1 : 1;
    if (ea->m_nsec != eb->m_nsec) return ea->m_nsec < eb->m_nsec ? -1 : 1;
    return strcmp(ea->path, eb->path);
}

/* 预扫描: 递归收集所有 JPEG 文件, 按 mtime 老→新排序后入 g_path_queue
 * (老图先被读入, 作为去重链的 base; 同刻按路径字典序保持确定) */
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

    /* mtime 老→新排序后入队, 路径所有权转交 g_path_queue */
    qsort(g_ents, g_nents, sizeof(path_ent_t), ents_time_asc);
    for (size_t i = 0; i < g_nents; i++)
        g_async_queue_push(g_path_queue, g_ents[i].path);

    DPRINTF("[pipe_read] 预扫描完成, 共 %d 个文件 (mtime 老→新)\n",
            g_async_queue_length(g_path_queue));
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

    /* 根目录入栈并递归预扫描 */
    dir_stack_push(input_dir);
    preload_paths();

    if (g_async_queue_length(g_path_queue) == 0) {
        fprintf(stderr, "[pipe_read] 输入目录无 JPEG 文件: %s\n", input_dir);
        return -1;
    }

    DPRINTF("[pipe_read] 初始化完成, 输入目录: %s (递归预扫描所有子目录)\n", input_dir);
    return 0;
}

/**
 * read_path_into_item - 读取单个文件到 item (raw_data/rel_path/orig_jpg_size)
 * 返回 0 成功, 非0失败 (item 数据不完整, 交给下游报错处理)
 */
static int read_path_into_item(pipe_item_t *item, const char *path)
{
    strncpy(item->filepath, path, MAX_PATH_LEN - 1);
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

/* 处理单个 reload 请求 (按类型分派: base 重读 / cur 透传)。
 * 计时只包住实际读取; push 的背压阻塞不计入 (与正常路径及其他
 * 阶段 "process 计时、push 在外" 的口径一致) */
static void handle_reload_request(reload_request_t *req, pipe_queue_t *out_q)
{
    if (req->type == RELOAD_REQ_BASE) {
        /* base: 新 item (RELOAD_BASE), 重读文件填 raw_data */
        DPRINTF("[pipe_read] reload 请求: 重读 base=%s\n", req->base_filepath);
        pipe_item_t *base = pipe_item_create();
        base->reload_state = RELOAD_BASE;
        uint64_t t = exp_stats_pipe_start(0);
        int ret = read_path_into_item(base, req->base_filepath);
        exp_stats_pipe_end(0, t);
        if (ret != 0) {
            /* 读失败也 push 下游: decode 将失败, search 据此拉黑该 base,
             * 打回的 cur 重查时命中黑名单, 视为未匹配, 自动收敛 */
            fprintf(stderr, "[pipe_read] base 重读失败: %s\n", req->base_filepath);
        }
        pipe_queue_push(out_q, base);
    } else if (req->cur) {
        /* cur: 原样透传 (数据完整, 跳过读取/解码/特征), 回 search 重查。
         * 无 IO, 不计时 */
        DPRINTF("[pipe_read] reload 请求: cur 打回透传 %s\n", req->cur->filepath);
        req->cur->reload_state = RELOAD_CUR;
        pipe_queue_push(out_q, req->cur);
    }

    g_free(req);
}

/**
 * pipe_read_stage_thread - read 阶段自定义线程
 * 双输入队列 (reload 请求优先), 负责收尾同步 (DRAIN 标记 + 哨兵)
 */
gpointer pipe_read_stage_thread(gpointer arg)
{
    pipe_thread_arg_t *ta = (pipe_thread_arg_t *)arg;
    pipeline_t *pl = ta->pl;
    pipe_queue_t *out_q = pl->queues[1];

    DPRINTF("[pipeline] 阶段 0 (read) 启动\n");

    gboolean drain_pushed = FALSE;

    for (;;) {
        /* 优先消费 reload 请求队列 */
        reload_request_t *req =
            (reload_request_t *)pipe_queue_try_pop(g_reload_feedback_queue);

        if (!req) {
            /* 无 reload 请求: 消费正常路径队列 */
            char *path = (char *)g_async_queue_try_pop(g_path_queue);
            if (path) {
                /* per-item 计时: 只统计实际读取工作; 背压 push 的阻塞
                 * 不计时——read 是最快阶段, 输出队列几乎恒满, push 阻塞
                 * ≈ 下游消费耗时, 计入会让 read ≈ 总时长 (与其他阶段
                 * process 计时、push 在外的口径一致) */
                pipe_item_t *item = pipe_item_create();
                uint64_t t = exp_stats_pipe_start(0);
                int ret = read_path_into_item(item, path);
                g_free(path);
                exp_stats_pipe_end(0, t);
                if (ret == 0) {
                    pipe_queue_push(out_q, item);
                } else {
                    /* 单文件失败: 跳过, 不终止整个流水线 */
                    pipe_item_destroy(item);
                }
                continue;
            }

            /* 正常路径耗尽: 发 DRAIN 标记 (仅一次), 之后阻塞等 reload 队列 */
            if (!drain_pushed) {
                drain_pushed = TRUE;
                pipe_queue_push(out_q, RELOAD_DRAIN_MARK);
                DPRINTF("[pipe_read] 正常路径全部读出, 等待可能的 reload 请求\n");
            }
            req = (reload_request_t *)pipe_queue_pop(g_reload_feedback_queue);
        }

        if (req == RELOAD_END_TOKEN) {
            /* search 确认无未完成的 reload, 正常收尾 */
            DPRINTF("[pipe_read] 收到收尾信号, 结束\n");
            pipe_queue_push(out_q, PIPELINE_SENTINEL);
            break;
        }

        handle_reload_request(req, out_q);
    }

    DPRINTF("[pipeline] 阶段 0 (read) 结束\n");
    return NULL;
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
