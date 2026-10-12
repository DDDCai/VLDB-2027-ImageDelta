/**
 * pipeline.c - 5级线程流水线框架
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "recompress.h"
#include "exp_stats.h"

/* ============================================================
 *  image 创建/销毁
 * ============================================================ */

image_t *image_create(int width, int height, int chroma_width, int chroma_height)
{
    image_t *img = calloc(1, sizeof(image_t));
    if (!img) return NULL;

    size_t y_size  = (size_t)width * height;
    size_t cb_size = (size_t)chroma_width * chroma_height;
    size_t total   = y_size + cb_size * 2;

    img->data = malloc(total);
    if (!img->data) {
        free(img);
        return NULL;
    }

    img->width         = width;
    img->height        = height;
    img->chroma_width  = chroma_width;
    img->chroma_height = chroma_height;
    return img;
}

void image_destroy(image_t *img)
{
    if (!img) return;
    free(img->data);
    free(img);
}

/* ============================================================
 *  工具函数
 * ============================================================ */

int ensure_dir_exists(const char *dir_path)
{
    struct stat st;
    if (stat(dir_path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return 0;
        fprintf(stderr, "[recompress] 路径已存在但不是目录: %s\n", dir_path);
        return -1;
    }

    char cmd[MAX_PATH_LEN + 32];
    snprintf(cmd, sizeof(cmd), "mkdir -p \"%s\"", dir_path);
    int ret = system(cmd);
    if (ret != 0) {
        fprintf(stderr, "[recompress] 创建目录失败: %s\n", dir_path);
        return -1;
    }
    return 0;
}

/* ============================================================
 *  pipe_item 创建/销毁
 * ============================================================ */

pipe_item_t *pipe_item_create(void)
{
    pipe_item_t *item = calloc(1, sizeof(pipe_item_t));
    return item;
}

void pipe_item_destroy(pipe_item_t *item)
{
    if (!item) return;

    g_free(item->raw_data);
    dct_coeff_destroy(item->dec_dct);
    g_free(item->dec_data);
    g_free(item->jpeg_head);
    g_free(item->cmp_data);

    free(item);
}

/* ============================================================
 *  PNG 模式全局开关 (recompress --png)
 * ============================================================ */
static int g_png_mode = 0;

void recompress_set_png_mode(int on)
{
    g_png_mode = on ? 1 : 0;
}

int recompress_png_mode(void)
{
    return g_png_mode;
}

/* ============================================================
 *  3级流水线框架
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

    DPRINTF("[pipeline] 阶段 %d (%s) 启动\n", idx, stage->name);

    while (1) {
        pipe_item_t *item;

        if (idx == 0) {
            /* read 阶段: 创建新 item, 调用 process */
            item = pipe_item_create();
            if (!item) {
                fprintf(stderr, "[pipeline] item 分配失败\n");
                break;
            }

            uint64_t start_us = rc_stats_pipe_start(idx);
            int ret = stage->process(item);
            rc_stats_pipe_end(idx, start_us);

            if (ret != 0) {
                /* 无更多文件, 正常结束 */
                pipe_item_destroy(item);
                DPRINTF("[pipeline] 阶段 %d (%s) 输入结束\n", idx, stage->name);
                /* 向下游发送哨兵 */
                if (idx + 1 < pl->count)
                    g_async_queue_push(pl->queues[idx + 1], SENTINEL);
                break;
            }

            /* push 到下一阶段 (有界) */
            bounded_push(pl->queues[1], item);

        } else {
            /* 非首阶段: 从输入队列阻塞等待 */
            GAsyncQueue *in_queue  = pl->queues[idx];
            GAsyncQueue *out_queue = (idx + 1 < pl->count) ? pl->queues[idx + 1] : NULL;

            item = (pipe_item_t *)g_async_queue_pop(in_queue);
            if (item == SENTINEL) {
                /* 收到哨兵, 上游已结束 */
                DPRINTF("[pipeline] 阶段 %d (%s) 收到结束信号\n", idx, stage->name);
                if (out_queue)
                    g_async_queue_push(out_queue, SENTINEL);
                break;
            }

            /* 执行本阶段处理 */
            uint64_t start_us = rc_stats_pipe_start(idx);
            int ret = stage->process(item);
            rc_stats_pipe_end(idx, start_us);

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

pipeline_t *pipeline_create(const char *input_dir, const char *output_dir,
                            const recompress_method_t *method, int quality,
                            int png_mode)
{
    pipeline_t *pl = calloc(1, sizeof(pipeline_t));
    if (!pl) return NULL;

    pl->input_dir  = input_dir;
    pl->output_dir = output_dir;
    pl->method     = method;
    pl->quality    = quality;

    /* PNG 模式 (recompress --png): pipe_read/pipe_decode/pipe_write 经
     * recompress_png_mode() 查询, 只读 .png 并解码为 RGB 直送模型 */
    recompress_set_png_mode(png_mode);

    /* 注册 5 个管道阶段: read → dct_decode → pixel_decode → recompress → write
     * (decode 拆分与主项目 src/pipeline.c 阶段粒度一致, 熵解码与像素
     *  重建可重叠流动) */
    static pipe_stage_t stages[] = {
        { "read",         pipe_read_process          },
        { "dct_decode",   pipe_decode_dct_process    },
        { "pixel_decode", pipe_decode_pixel_process  },
        { "recompress",   pipe_recompress_process    },
        { "write",        pipe_write_process         },
    };
    int count = sizeof(stages) / sizeof(stages[0]);

    pl->stages = malloc(count * sizeof(pipe_stage_t));
    memcpy(pl->stages, stages, count * sizeof(pipe_stage_t));
    pl->count = count;

    /* 创建阶段间队列 (0=输入, 1=read→decode, 2=decode→recompress, 3=recompress→write, 4=write后) */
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
    pipe_decode_set_mode(pl->method ? pl->method->needs_decode : 1,
                         pl->method ? pl->method->decode_dct : 0);
    pipe_recompress_init(pl->method, pl->quality);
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
    for (int i = 0; i < pl->count; i++) {
        g_thread_join(pl->threads[i]);
    }

    /* 清理 */
    pipe_read_cleanup();
    pipe_decode_cleanup();
    pipe_recompress_cleanup();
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
