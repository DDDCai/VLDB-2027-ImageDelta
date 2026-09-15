/**
 * pipeline.c - 7级线程流水线框架
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include "pxdedup.h"
#include "exp_stats.h"

/* ============================================================
 *  image 创建/销毁
 * ============================================================ */

image_t *image_create(int width, int height, int chroma_width, int chroma_height,
                      int ncomp)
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
    img->ncomp         = ncomp;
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
    if (!dir_path) return -1;

    struct stat st;
    if (stat(dir_path, &st) == 0) {
        if (S_ISDIR(st.st_mode)) return 0;
        fprintf(stderr, "[pxdedup] 路径已存在但不是目录: %s\n", dir_path);
        return -1;
    }

    /* 逐级 mkdir(2) 创建 (与主项目 src/common/utils.c 一致)。
     * 不要用 system("mkdir -p ..."): 本进程有 7 个线程且常驻内存达十几 GB
     * (指纹索引), 此时每次 fork+exec 实测需 90~460ms (≈25ms/GB RSS),
     * 而输出目录与输入同构 (本数据集约 2.2 万个), 会凭空多出数小时开销。 */
    char tmp[MAX_PATH_LEN];
    snprintf(tmp, sizeof(tmp), "%s", dir_path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
                fprintf(stderr, "[pxdedup] 创建目录失败: %s (%s)\n",
                        tmp, strerror(errno));
                *p = '/';
                return -1;
            }
            *p = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) {
        fprintf(stderr, "[pxdedup] 创建目录失败: %s (%s)\n",
                tmp, strerror(errno));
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
    dct_coeff_destroy(item->dct);
    if (item->image) image_destroy(item->image);
    g_free(item->jpeg_head);

    g_free(item->block_fp_y);
    g_free(item->block_kept_y);
    g_free(item->block_fp_cb);
    g_free(item->block_kept_cb);
    g_free(item->block_fp_cr);
    g_free(item->block_kept_cr);

    g_free(item->cmp_data);

    free(item);
}

/* ============================================================
 *  7级流水线框架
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

            uint64_t start_us = pxd_stats_pipe_start(idx);
            int ret = stage->process(item);
            pxd_stats_pipe_end(idx, start_us);

            if (ret != 0) {
                /* 无更多文件, 正常结束 */
                pipe_item_destroy(item);
                DPRINTF("[pipeline] 阶段 %d (%s) 输入结束\n", idx, stage->name);
                /* 向下游发送哨兵 */
                if (idx + 1 < pl->count)
                    g_async_queue_push(pl->queues[idx + 1], SENTINEL);
                break;
            }

            /* read 阶段: 将 item push 到下一阶段 (有界) */
            bounded_push(pl->queues[1], item);

        } else {
            /* 非首阶段: 从输入队列阻塞等待 */
            GAsyncQueue *in_queue  = pl->queues[idx];
            GAsyncQueue *out_queue = (idx + 1 < pl->count) ? pl->queues[idx + 1] : NULL;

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
            uint64_t start_us = pxd_stats_pipe_start(idx);
            int ret = stage->process(item);
            pxd_stats_pipe_end(idx, start_us);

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

    pl->input_dir  = input_dir;
    pl->output_dir = output_dir;

    /* 注册 7 个管道阶段: decode 拆分为 dct_decode + pixel_decode 两级
     * (与主项目 src/pipeline.c 阶段粒度一致, 熵解码与像素重建可重叠) */
    static pipe_stage_t stages[] = {
        { "read",         pipe_read_process          },
        { "dct_decode",   pipe_decode_dct_process    },
        { "pixel_decode", pipe_decode_pixel_process  },
        { "fp",           pipe_fp_process            },
        { "dedup",        pipe_dedup_process         },
        { "compress",     pipe_compress_process      },
        { "write",        pipe_write_process         },
    };
    int count = sizeof(stages) / sizeof(stages[0]);

    pl->stages = malloc(count * sizeof(pipe_stage_t));
    memcpy(pl->stages, stages, count * sizeof(pipe_stage_t));
    pl->count = count;

    /* 创建阶段间队列 (0=read前, 1=read→dct_decode, ..., 6=compress→write, 7=write后) */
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
    pipe_fp_init();
    pipe_dedup_init();
    pipe_compress_init();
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
    pipe_fp_cleanup();
    pipe_dedup_cleanup();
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
