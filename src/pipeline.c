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

    /* 防御: 未被 diff 消费的 held_base 引用 (正常流程不会发生) */
    if (item->held_base) {
        pipe_item_t *b = item->held_base;
        item->held_base = NULL;
        pipe_search_put_item(b);
    }

    g_free(item->raw_data);
    if (item->image) image_destroy(item->image);
    if (item->dct)   dct_coeff_destroy(item->dct);
    g_free(item->jpeg_head);

    /* 解码端一致重建 (闭环差量) 兜底释放: 正常流程中 write 已交换
     * (成功) 或释放 (放弃), 此处覆盖未走完 write 的销毁路径 */
    free(item->recon_y);
    item->recon_y = NULL;

    /* 释放线性变换候选集 (select 阶段消费后置 NULL; 未消费时兜底释放) */
    g_free(item->candidates);

    /* --base-codec jpegls: base 往返位流缓存 (compress 正常流转时已
     * 所有权转移给 diff.compressed, 此处兜底未走完 compress 的销毁路径) */
    g_free(item->jls_bitstream);
    item->jls_bitstream = NULL;

    /* 释放 diff 数据 */
    g_free(item->diff.y_diff);
    g_free(item->diff.cb_diff);
    g_free(item->diff.cr_diff);
    g_free(item->diff.kept_bitmap);
    g_free(item->diff.kept_jpeg);
    g_free(item->diff.kept_jls);
    g_free(item->diff.y_dct_res);
    g_free(item->diff.cb_dct_res);
    g_free(item->diff.cr_dct_res);
    g_free(item->diff.commands);
    g_free(item->diff.unique_bitmap);
    g_free(item->diff.unique_jpeg);
    g_free(item->diff.compressed);

    free(item);
}

/* feature 阶段专用线程函数 (图像级流水线, 定义于 feature_window.c) */
extern gpointer fp_feature_stage_thread(gpointer arg);
/* 像素窗口特征 init (判据: 仅当方法 feat_init 是它时才走 fp 流水线) */
extern int feature_window_init(void);

/* write 阶段的 wrapper: 将 (pipe_item_t*, const char*) 签名适配为 (pipe_item_t*) */
static int write_stage_wrapper(pipe_item_t *item)
{
    /* output_dir 通过 pipeline 全局传递 (image_dedup.h 声明) */
    return pipe_write_process(item, g_pipeline_output_dir);
}

/* 全局 output_dir, 供 write wrapper 使用 */
const char *g_pipeline_output_dir = NULL;
/* 全局 input_dir, 供 write 阶段剥离 base rel_path (base_path 形态改写) */
const char *g_pipeline_input_dir = NULL;
/* 差量压缩策略 (main 解析 CLI -m 设置, 默认动态选择; 见 image_dedup.h) */
compress_mode_t g_compress_mode = COMPRESS_MODE_AUTO;
/* base 图压缩编码 (main 解析 CLI --base-codec; --jxl-base 为 jxl 别名;
 * g_compress_base_jxl 随之派生, 见 image_dedup.h) */
base_codec_t g_base_codec = BASE_CODEC_NONE;
/* base 图 JPEG-XL 压缩开关 (main 解析 CLI --jxl-base 设置, 默认关闭) */
int g_compress_base_jxl = 0;

/* 结束哨兵 (定义见 image_dedup.h, 供各阶段线程/自定义线程使用) */
const intptr_t g_pipeline_sentinel_value = 0;

/* ---- reload 打回机制共享元素/队列 ---- */
const intptr_t g_reload_drain_mark_value = 0;
const intptr_t g_reload_end_token_value  = 0;
pipe_queue_t *g_reload_feedback_queue = NULL;  /* search → read 的 reload 请求 (有界, 大容量) */

/* ============================================================
 *  有界异步队列 (单生产者-单消费者 + 背压)
 *
 *  每个阶段间队列只有唯一的生产者 (上一阶段的唯一线程) 和唯一的
 *  消费者 (下一阶段的唯一线程)。当队列深度达到 PIPE_QUEUE_LIMIT 时,
 *  生产者阻塞等待, 防止上游过快导致队列无限堆积、内存爆炸。
 *  (定义在 image_dedup.h, 供自定义阶段线程复用)
 * ============================================================ */

pipe_queue_t *pipe_queue_new(gint capacity)
{
    pipe_queue_t *pq = g_new0(pipe_queue_t, 1);
    pq->q = g_async_queue_new();
    g_mutex_init(&pq->mutex);
    g_cond_init(&pq->not_full);
    pq->size = 0;
    pq->capacity = capacity > 0 ? capacity : PIPE_QUEUE_LIMIT;
    return pq;
}

void pipe_queue_push(pipe_queue_t *pq, gpointer data)
{
    g_mutex_lock(&pq->mutex);
    while (pq->size >= pq->capacity)
        g_cond_wait(&pq->not_full, &pq->mutex);
    g_async_queue_push(pq->q, data);
    pq->size++;
    g_mutex_unlock(&pq->mutex);
}

gpointer pipe_queue_pop(pipe_queue_t *pq)
{
    gpointer data = g_async_queue_pop(pq->q);   /* 空时阻塞 */
    g_mutex_lock(&pq->mutex);
    pq->size--;
    g_cond_signal(&pq->not_full);
    g_mutex_unlock(&pq->mutex);
    return data;
}

gpointer pipe_queue_try_pop(pipe_queue_t *pq)
{
    gpointer data = g_async_queue_try_pop(pq->q);   /* 空时返回 NULL */
    if (data) {
        g_mutex_lock(&pq->mutex);
        pq->size--;
        g_cond_signal(&pq->not_full);
        g_mutex_unlock(&pq->mutex);
    }
    return data;
}

void pipe_queue_free(pipe_queue_t *pq)
{
    if (!pq) return;
    g_async_queue_unref(pq->q);
    g_mutex_clear(&pq->mutex);
    g_cond_clear(&pq->not_full);
    g_free(pq);
}

static void *stage_thread_func(void *arg)
{
    pipe_thread_arg_t *ta = (pipe_thread_arg_t *)arg;
    pipeline_t *pl = ta->pl;
    int idx = ta->stage_idx;
    pipe_stage_t *stage = &pl->stages[idx];
    gboolean is_last  = (idx == pl->count - 1);

    DPRINTF("[pipeline] 阶段 %d (%s) 启动\n", idx, stage->name);

    while (1) {
        /* 从输入队列阻塞等待 (read/search 用各自的自定义线程, 不走此处) */
        pipe_queue_t *in_queue = pl->queues[idx];
        pipe_queue_t *out_queue = pl->queues[idx + 1];

        pipe_item_t *item = (pipe_item_t *)pipe_queue_pop(in_queue);
        if (item == PIPELINE_SENTINEL) {
            /* 收到哨兵, 上游已结束 */
            DPRINTF("[pipeline] 阶段 %d (%s) 收到结束信号\n", idx, stage->name);
            /* 向下游传递哨兵 */
            if (out_queue)
                pipe_queue_push(out_queue, PIPELINE_SENTINEL);
            break;
        }

        /* reload 打回机制的透传标记: 原样传给下游 (search 为其终点) */
        if (item == RELOAD_DRAIN_MARK) {
            if (out_queue)
                pipe_queue_push(out_queue, item);
            continue;
        }

        /* 执行本阶段处理 */
        uint64_t start_us = exp_stats_pipe_start(idx);
        int ret = stage->process(item);
        exp_stats_pipe_end(idx, start_us);

        if (ret == PIPE_STAGE_CONSUMED) {
            /* item 所有权已被本阶段转移 (reload 打回/重载入库终止), 不 push 不释放 */
            continue;
        }
        if (ret != 0) {
            fprintf(stderr, "[pipeline] 阶段 %d (%s) 处理失败, 跳过该图: %s\n",
                    idx, stage->name, item->filepath);
            /* 失败的 item 终止流转, 不再 push 下游:
             * 无效 item (如损坏 JPEG 解码失败, 无 dct/image) 流入
             * feature/diff 等阶段会解引用 NULL 段错误。
             * - 未入库 (decode/select 阶段, ref_count=0): 直接销毁;
             * - 已入库 (diff/compress 失败, ref_count≥2) 或 write:
             *   释放 pipeline 引用, item 留在 g_item_table 由 LRU 管理
             *   (与 write 正常结束的释放语义一致)。
             * 收尾同步不受影响: 哨兵由 read 耗尽/search 收敛驱动,
             * 与 item 数量无关; 失败图从未入索引, 不会被当作 base。 */
            if (is_last || item->ref_count > 0)
                pipe_search_put_item(item);
            else
                pipe_item_destroy(item);
            continue;
        }

        if (is_last) {
            /* 最后阶段 (write): 不再向下游传递。
             * 释放 pipeline 持有的引用, ref_count 从 2 降为 1
             * (仅 g_item_table 持有), 由 pipe_search 的 LRU 逐出
             * 机制在内存超限时真正销毁 item。
             * 若不释放, item 会堆积在无人消费的末端队列且
             * ref_count 恒为 2 导致 LRU 逐出失效, 内存无限增长。 */
            pipe_search_put_item(item);
        } else {
            pipe_queue_push(out_queue, item);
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
    g_pipeline_input_dir = input_dir;

    /* 注册管道阶段 (decode 拆为 dct_decode + pixel_decode 两 pipe)
     * read/search+diff 用自定义线程 (reload 打回机制: 双输入队列/统一
     * 打回/收尾同步), process 槽位为 NULL (各自线程函数内部调用带出参
     * 的 process 实现)。search 与 diff 合并为单线程 (probe → 锁外 diff
     * → 锁内 commit): 消除两 stage 队列间的开环窗口, 使「表项 ⟺ 已
     * diff ⟺ 解码端一致重建就绪」成为结构不变量 (闭环差量) */
    static pipe_stage_t stages[] = {
        { "read",          NULL,                       pipe_read_stage_thread  },
        { "dct_decode",    pipe_decode_dct_process,    NULL },   /* 熵解码 → DCT 系数 */
        { "pixel_decode",  pipe_decode_pixel_process,  NULL },   /* DCT 系数 → 像素 (不需要时空走) */
        { "feature",       pipe_feature_process,       NULL },   /* thread_func 按方法设置 ↓ */
        { "select",        pipe_select_process,        NULL },   /* 统一线性变换选择 */
        { "search",        NULL,                       pipe_search_stage_thread },
        { "compress",      pipe_compress_process,      NULL },
        { "write",         write_stage_wrapper,        NULL },
    };
    /* feature 阶段: 图像级像素流水线 (fp_feature_stage_thread) 硬编码 window 计算
     * 且不调用 feat_process, 故仅当当前方法的 feat_init 就是 feature_window_init
     * (且需要像素解码以保证 image 存在) 时才启用; 其他方法 (如 IMDEDUP 的
     * feature_imdedup_init) 走默认线程, 由 pipe_feature_process 按方法注册表分派。 */
    const method_desc_t *cur = method_get_current();
    stages[3].thread_func = (cur && cur->need_pixel_decode
                             && cur->feat_init == feature_window_init)
                            ? fp_feature_stage_thread : NULL;
    int count = sizeof(stages) / sizeof(stages[0]);

    pl->stages = malloc(count * sizeof(pipe_stage_t));
    memcpy(pl->stages, stages, count * sizeof(pipe_stage_t));
    pl->count = count;

    /* 创建阶段间队列 (有界, 带背压) */
    pl->queues = malloc((count + 1) * sizeof(pipe_queue_t *));
    for (int i = 0; i <= count; i++) {
        pl->queues[i] = pipe_queue_new(PIPE_QUEUE_LIMIT);
    }

    return pl;
}

int pipeline_run(pipeline_t *pl)
{
    if (!pl) return -1;

    /* reload 打回机制共享队列 (容量须大于流水线在途 item 总量, 见 RELOAD_QUEUE_LIMIT) */
    g_reload_feedback_queue = pipe_queue_new(RELOAD_QUEUE_LIMIT);

    /* 初始化各阶段 */
    pipe_read_init(pl->input_dir);
    pipe_decode_init();
    pipe_feature_init();
    pipe_select_init();
    pipe_search_init();
    pipe_diff_init();
    pipe_compress_init();
    pipe_write_init();

    /* 启动线程 */
    pl->threads = malloc(pl->count * sizeof(GThread *));
    pipe_thread_arg_t *args = malloc(pl->count * sizeof(pipe_thread_arg_t));

    for (int i = 0; i < pl->count; i++) {
        args[i].pl = pl;
        args[i].stage_idx = i;

        char thread_name[32];
        snprintf(thread_name, sizeof(thread_name), "pipe_%s", pl->stages[i].name);
        /* 自定义阶段线程 (feature 图像级流水线) 优先, 否则默认 */
        GThreadFunc tf = pl->stages[i].thread_func
                         ? pl->stages[i].thread_func
                         : (GThreadFunc)stage_thread_func;
        pl->threads[i] = g_thread_new(thread_name, tf, &args[i]);
    }

    /* 等待所有线程结束 */
    for (int i = 0; i < pl->count; i++) {
        g_thread_join(pl->threads[i]);
    }

    /* 清理 */
    pipe_read_cleanup();
    pipe_decode_cleanup();
    pipe_feature_cleanup();
    pipe_select_cleanup();
    pipe_search_cleanup();
    pipe_diff_cleanup();
    pipe_compress_cleanup();
    pipe_write_cleanup();

    /* reload 打回机制队列清理 */
    pipe_queue_free(g_reload_feedback_queue);
    g_reload_feedback_queue = NULL;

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
                pipe_queue_free(pl->queues[i]);
        }
        free(pl->queues);
    }

    free(pl->stages);
    free(pl);
}
