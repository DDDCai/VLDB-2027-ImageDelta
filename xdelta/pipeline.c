/**
 * pipeline.c - 6 级线程流水线框架 (read → odess → select → search → xdelta → write)
 *
 * 与 pxdedup/recompress 子项目保持同一套框架: 每级一个线程, 级间用
 * GAsyncQueue 传递 item (有界, 队列满时生产者短暂休眠), 首级创建 item,
 * 末级消费完 item 后销毁。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "xdelta.h"

/* input_dir 全局 (xdelta 阶段据此定位 base 原始文件) */
static const char *g_input_dir = NULL;

const char *xdelta_input_dir(void)
{
    return g_input_dir;
}

/* ============================================================
 *  image 无关: item 创建/销毁
 * ============================================================ */

pipe_item_t *pipe_item_create(void)
{
    pipe_item_t *item = calloc(1, sizeof(pipe_item_t));
    if (!item) return NULL;
    item->base_id = UINT32_MAX;   /* 未匹配 */
    item->depth   = 1;            /* 默认未压缩: 第 1 层 */
    return item;
}

void pipe_item_destroy(pipe_item_t *item)
{
    if (!item) return;
    g_free(item->raw_data);
    g_free(item->candidates);
    g_free(item->cmp_data);
    free(item);
}

/* ============================================================
 *  工具函数
 * ============================================================ */

int ensure_dir_exists(const char *dir_path)
{
    if (!dir_path) return -1;

    struct stat st;
    if (stat(dir_path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return 0;
        fprintf(stderr, "[xdelta] 路径已存在但不是目录: %s\n", dir_path);
        return -1;
    }

    /* 逐级 mkdir(2) 创建 (与主项目 src/common/utils.c 一致)。
     * 不用 system("mkdir -p ..."): 输出目录数按输入目录结构同构,
     * 每次 fork+exec 的开销在小目录场景下占比可观。 */
    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", dir_path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                fprintf(stderr, "[xdelta] 创建目录失败: %s (%s)\n",
                        tmp, strerror(errno));
                *p = '/';
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "[xdelta] 创建目录失败: %s (%s)\n",
                tmp, strerror(errno));
        return -1;
    }
    return 0;
}

/* ============================================================
 *  6 级流水线框架
 * ============================================================ */

/* NULL 哨兵: GLib 的 g_async_queue_push 不允许 NULL */
static const intptr_t SENTINEL_VALUE = 0;
#define SENTINEL ((gpointer)&SENTINEL_VALUE)

/* 有界推送: 队列长度 >= PIPE_QUEUE_LIMIT 时短暂休眠等待下游消费 */
static void bounded_push(GAsyncQueue *queue, gpointer data)
{
    while (g_async_queue_length(queue) >= PIPE_QUEUE_LIMIT)
        g_usleep(1000);  /* 1ms */
    g_async_queue_push(queue, data);
}

typedef struct {
    pipeline_t *pl;
    int         stage_idx;
} thread_arg_t;

static void *stage_thread_func(void *arg)
{
    thread_arg_t *ta = (thread_arg_t *)arg;
    pipeline_t *pl = ta->pl;
    int idx = ta->stage_idx;
    pipe_stage_t *stage = &pl->stages[idx];
    gboolean is_first = (idx == 0);

    DPRINTF("[pipeline] 阶段 %d (%s) 启动\n", idx, stage->name);

    while (1) {
        pipe_item_t *item = NULL;

        if (is_first) {
            /* read 阶段: 每次创建新 item, 调用 process */
            item = pipe_item_create();
            if (!item) {
                fprintf(stderr, "[pipeline] item 分配失败\n");
                break;
            }

            uint64_t start_us = xd_stats_pipe_start(idx);
            int ret = stage->process(item);
            xd_stats_pipe_end(idx, start_us);

            if (ret != 0) {
                /* 无更多文件, 正常结束 */
                pipe_item_destroy(item);
                DPRINTF("[pipeline] 阶段 %d (%s) 输入结束\n", idx, stage->name);
                if (idx + 1 < pl->count)
                    g_async_queue_push(pl->queues[idx + 1], SENTINEL);
                break;
            }

            bounded_push(pl->queues[1], item);

        } else {
            /* 非首阶段: 从输入队列阻塞等待 */
            GAsyncQueue *in_queue  = pl->queues[idx];
            GAsyncQueue *out_queue = (idx + 1 < pl->count) ? pl->queues[idx + 1] : NULL;

            item = (pipe_item_t *)g_async_queue_pop(in_queue);
            if (item == SENTINEL) {
                DPRINTF("[pipeline] 阶段 %d (%s) 收到结束信号\n", idx, stage->name);
                if (out_queue)
                    g_async_queue_push(out_queue, SENTINEL);
                break;
            }

            uint64_t start_us = xd_stats_pipe_start(idx);
            int ret = stage->process(item);
            xd_stats_pipe_end(idx, start_us);

            if (ret != 0) {
                fprintf(stderr, "[pipeline] 阶段 %d (%s) 处理失败: %s\n",
                        idx, stage->name, item->filepath);
            }

            if (out_queue)
                bounded_push(out_queue, item);
            else
                pipe_item_destroy(item);
        }
    }

    DPRINTF("[pipeline] 阶段 %d (%s) 结束\n", idx, stage->name);
    return NULL;
}

pipeline_t *pipeline_create(const char *input_dir, const char *output_dir)
{
    pipeline_t *pl = calloc(1, sizeof(pipeline_t));
    if (!pl) return NULL;

    g_input_dir = input_dir;

    pl->input_dir  = input_dir;
    pl->output_dir = output_dir;

    static pipe_stage_t stages[] = {
        { "read",   pipe_read_process   },
        { "odess",  pipe_odess_process  },
        { "select", pipe_select_process },
        { "search", pipe_search_process },
        { "xdelta", pipe_xdelta_process },
        { "write",  pipe_write_process  },
    };
    int count = sizeof(stages) / sizeof(stages[0]);

    pl->stages = malloc(count * sizeof(pipe_stage_t));
    memcpy(pl->stages, stages, count * sizeof(pipe_stage_t));
    pl->count = count;

    pl->queues = malloc((count + 1) * sizeof(GAsyncQueue *));
    for (int i = 0; i <= count; i++) {
        pl->queues[i] = g_async_queue_new();
        g_async_queue_ref(pl->queues[i]);
    }

    return pl;
}

int pipeline_run(pipeline_t *pl)
{
    if (!pl) return -1;

    /* 初始化各阶段 */
    if (pipe_read_init(pl->input_dir) != 0) {
        fprintf(stderr, "[pipeline] read 阶段初始化失败\n");
        return -1;
    }
    pipe_odess_init();
    pipe_select_init();
    pipe_search_init();
    pipe_xdelta_init();
    pipe_write_init(pl->output_dir);

    /* 启动线程 */
    pl->threads = malloc(pl->count * sizeof(GThread *));
    thread_arg_t *args = malloc(pl->count * sizeof(thread_arg_t));

    for (int i = 0; i < pl->count; i++) {
        args[i].pl = pl;
        args[i].stage_idx = i;

        char thread_name[32];
        snprintf(thread_name, sizeof(thread_name), "pipe_%s", pl->stages[i].name);
        pl->threads[i] = g_thread_new(thread_name, stage_thread_func, &args[i]);
    }

    /* 等待所有线程结束 */
    for (int i = 0; i < pl->count; i++)
        g_thread_join(pl->threads[i]);

    /* 清理 */
    pipe_read_cleanup();
    pipe_odess_cleanup();
    pipe_select_cleanup();
    pipe_search_cleanup();
    pipe_xdelta_cleanup();
    pipe_write_cleanup();

    free(args);
    free(pl->threads);

    return 0;
}

void pipeline_destroy(pipeline_t *pl)
{
    if (!pl) return;

    if (pl->queues) {
        for (int i = 0; i <= pl->count; i++) {
            if (pl->queues[i])
                g_async_queue_unref(pl->queues[i]);
        }
        free(pl->queues);
    }

    free(pl->stages);
    free(pl);
}
