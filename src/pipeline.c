/**
 * pipeline.c - 并行流水线框架
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <glib.h>
#include "image_dedup.h"

/* pipe_item 创建/销毁 */
pipe_item_t *pipe_item_create(void)
{
    pipe_item_t *item = calloc(1, sizeof(pipe_item_t));
    if (!item) return NULL;
    return item;
}

void pipe_item_destroy(pipe_item_t *item)
{
    if (!item) return;

    g_free(item->raw_data);
    if (item->image) image_destroy(item->image);
    if (item->dct)   dct_coeff_destroy(item->dct);
    g_free(item->jpeg_head);

    /* 释放 diff 数据 */
    g_free(item->diff.y_diff);
    g_free(item->diff.cb_diff);
    g_free(item->diff.cr_diff);
    g_free(item->diff.kept_bitmap);
    g_free(item->diff.kept_jpeg);
    g_free(item->diff.y_dct_res);
    g_free(item->diff.cb_dct_res);
    g_free(item->diff.cr_dct_res);
    g_free(item->diff.commands);
    g_free(item->diff.unique_bitmap);
    g_free(item->diff.unique_jpeg);
    g_free(item->diff.compressed);

    free(item);
}

/* 管道线程函数 */
typedef struct {
    pipeline_t  *pl;
    int          stage_idx;
} thread_arg_t;

/* write 阶段的 wrapper: 将 (pipe_item_t*, const char*) 签名适配为 (pipe_item_t*) */
static int write_stage_wrapper(pipe_item_t *item)
{
    /* output_dir 通过 pipeline 全局传递 */
    extern const char *g_pipeline_output_dir;
    return pipe_write_process(item, g_pipeline_output_dir);
}

/* 全局 output_dir, 供 write wrapper 使用 */
const char *g_pipeline_output_dir = NULL;

/* NULL 哨兵: GLib 的 g_async_queue_push 不允许 NULL, 使用非 NULL 哨兵指针 */
static const intptr_t SENTINEL_VALUE = 0;
#define SENTINEL ((gpointer)&SENTINEL_VALUE)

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

            uint64_t start_us = exp_stats_pipe_start(idx);
            int ret = stage->process(item);
            exp_stats_pipe_end(idx, start_us);

            if (ret != 0) {
                /* 无更多文件, 正常结束 */
                pipe_item_destroy(item);
                DPRINTF("[pipeline] 阶段 %d (%s) 输入结束\n", idx, stage->name);
                /* 向下游发送哨兵 */
                if (pl->queues[idx + 1])
                    g_async_queue_push(pl->queues[idx + 1], SENTINEL);
                break;
            }
        } else {
            /* 非首阶段: 从输入队列阻塞等待 */
            GAsyncQueue *in_queue = pl->queues[idx];
            GAsyncQueue *out_queue = pl->queues[idx + 1];

            item = (pipe_item_t *)g_async_queue_pop(in_queue);
            if (item == SENTINEL) {
                /* 收到哨兵, 上游已结束 */
                DPRINTF("[pipeline] 阶段 %d (%s) 收到结束信号\n", idx, stage->name);
                /* 向下游传递哨兵 */
                if (out_queue)
                    g_async_queue_push(out_queue, SENTINEL);
                break;
            }

            /* 执行本阶段处理 */
            uint64_t start_us = exp_stats_pipe_start(idx);
            int ret = stage->process(item);
            exp_stats_pipe_end(idx, start_us);

            if (ret != 0) {
                fprintf(stderr, "[pipeline] 阶段 %d (%s) 处理失败: %s\n",
                        idx, stage->name, item->filepath);
            }

            g_async_queue_push(out_queue, item);
        }

        if (is_first) {
            /* read 阶段: 将 item push 到下一阶段 */
            g_async_queue_push(pl->queues[1], item);
        }
    }

    DPRINTF("[pipeline] 阶段 %d (%s) 结束\n", idx, stage->name);
    return NULL;
}

pipeline_t *pipeline_create(const char *input_dir, const char *output_dir)
{
    pipeline_t *pl = calloc(1, sizeof(pipeline_t));
    if (!pl) return NULL;

    pl->input_dir  = input_dir;
    pl->output_dir = output_dir;
    g_pipeline_output_dir = output_dir;

    /* 注册管道阶段 */
    static pipe_stage_t stages[] = {
        { "read",     pipe_read_process     },
        { "decode",   pipe_decode_process   },
        { "feature",  pipe_feature_process  },
        { "search",   pipe_search_process   },
        { "diff",     pipe_diff_process     },
        { "compress", pipe_compress_process },
        { "write",    write_stage_wrapper },
    };
    int count = sizeof(stages) / sizeof(stages[0]);

    pl->stages = malloc(count * sizeof(pipe_stage_t));
    memcpy(pl->stages, stages, count * sizeof(pipe_stage_t));
    pl->count = count;

    /* 创建阶段间队列 */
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
    pipe_read_init(pl->input_dir);
    pipe_decode_init();
    pipe_feature_init();
    pipe_search_init();
    pipe_diff_init();
    pipe_compress_init();
    pipe_write_init();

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
    for (int i = 0; i < pl->count; i++) {
        g_thread_join(pl->threads[i]);
    }

    /* 清理 */
    pipe_read_cleanup();
    pipe_decode_cleanup();
    pipe_feature_cleanup();
    pipe_search_cleanup();
    pipe_diff_cleanup();
    pipe_compress_cleanup();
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
