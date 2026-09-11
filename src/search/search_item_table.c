/**
 * search_item_table.c - search 模块: g_item_table / 引用计数 / LRU 逐出
 *
 * g_item_table (filepath → pipe_item_t*) 保存已处理图像, 供 pipe_diff
 * 直接获取 base 图像数据, 避免重新读取解码。
 *
 * 内存管理: 占用内存受 ITEM_TABLE_MAX_MEMORY 限制, 超过高水位
 * (ITEM_TABLE_HIGH_WATERMARK_PCT) 即逐出最近最少访问的 item, 直到降至
 * 低水位 (ITEM_TABLE_LOW_WATERMARK_PCT)。LRU 用侵入式双向链表 (g_lru,
 * pipe_item_t.lru_link) 维护: store/hold 移到链头, 逐出从链尾 O(1) 摘链。
 *
 * 逐出拆成两段以削掉 search 的停顿尖峰:
 *   ① 摘除 (锁内, 必须持 g_search_mutex): "判定 ref_count==1" 与 "摘链 +
 *      移表 + 记账" 必须原子——否则 search_item_table_hold 可能刚加完引用
 *      就被销毁 (use-after-free)。每条都是 O(1) 指针操作, 与 item 大小无关;
 *   ② 销毁 (锁外, 后台回收线程 evict_free_thread): free image/dct/jpeg_head
 *      等大块缓冲, 这才是逐出里真正的耗时项 (大块 munmap / TLB shootdown)。
 *      销毁不需要任何共享结构, 因此移出临界区。附带收益: pipe_item_destroy
 *      可能在 held_base 非空时回调 pipe_search_put_item (自行加锁), 锁内
 *      销毁埋着非递归锁自死锁的隐患, 锁外销毁天然消除它。
 * 交接走无界 GAsyncQueue (push 不阻塞), 生产端 (search) 永不等回收线程,
 * 不构成死锁环。已摘出但尚未 free 的字节记为 g_evict_pending_bytes
 * (仅作观测统计 evict_pending_max): 它**不参与**触发判定——摘除并不立刻
 * 降低 RSS, 若把待回收计入触发条件, 回收线程稍有滞后就会持续触发, 把缓存
 * 抽空, 使刚 reload 回来的 base 在等到它打回的 cur 之前又被逐出, 形成
 * reload 活锁。回收线程远快于生产端 (纯 free), 正常配置下不会积压。
 *
 * 逐出仅取 ref_count==1 的 item (write 已完成的静止 item), 只在 store
 * (唯一的触发点, 与改动前一致) 检查水位。release 不触发: 它常落在 reload
 * 完成、打回的 cur 尚未回到 search 的窗口内, 此刻逐出会抽走刚 reload 的
 * base → reload 活锁。特征索引与常驻特征副本 (search_index.c) 永不逐出,
 * 被逐出的 base 仍可被匹配到, 经 reload 打回机制重载 (search_reload.c)。
 *
 * 引用计数: 表持 1 份引用; pipeline 持 1 份 (write 阶段释放);
 * search 匹配成功时再持 1 份 (item->held_base, 防止 diff 前被逐出,
 * 由 diff 经 take_held_base 消费)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image_dedup.h"
#include "search_internal.h"

/* ---- 模块全局锁: 保护 item_table / 特征索引 / reload 全部共享状态 ---- */
GMutex g_search_mutex;

/* 已处理图像索引: filepath → pipe_item_t* (保留 image 供 diff 使用) */
static GHashTable *g_item_table;

/* 内存跟踪与 LRU */
static gint64 g_item_table_memory = 0;   /* g_item_table 中 item 占用内存总量 */

/* LRU 链 (侵入式): 头 = 最近访问, 尾 = 最旧。与 g_item_table 成员严格
 * 同步 (在表 ⟺ 在链, store/remove/逐出三处成对维护), 链位序即原
 * last_access 计数的新旧序——store/hold 都移到链头。 */
static GQueue *g_lru = NULL;

/* ============================================================
 *  逐出水位与后台回收 (销毁与临界区解耦)
 * ============================================================ */

/* 高/低水位阈值 (字节) */
#define EVICT_HIGH_WATER \
    ((gint64)((guint64)ITEM_TABLE_MAX_MEMORY * ITEM_TABLE_HIGH_WATERMARK_PCT / 100))
#define EVICT_LOW_WATER \
    ((gint64)((guint64)ITEM_TABLE_MAX_MEMORY * ITEM_TABLE_LOW_WATERMARK_PCT / 100))

_Static_assert(ITEM_TABLE_LOW_WATERMARK_PCT < ITEM_TABLE_HIGH_WATERMARK_PCT,
               "逐出低水位必须小于高水位");
_Static_assert(ITEM_TABLE_HIGH_WATERMARK_PCT <= 100,
               "逐出高水位不得超过内存上限");

/* 待销毁队列 (摘除后 → 回收线程; 无界, push 不阻塞) */
static GAsyncQueue *g_evict_queue = NULL;
static GThread     *g_evict_thread = NULL;

/* 已摘出表、尚未 free 的字节数 (g_search_mutex 保护; 回收线程锁外销毁,
 * 之后在锁内归还) */
static gint64 g_evict_pending_bytes = 0;

/* 停止哨兵: 用地址恒定的对象地址充当"任意非 NULL 指针", 使
 * g_async_queue_try_pop 返回 NULL 时无歧义地表示"队列已空" */
static const char g_evict_stop_token = 0;
#define EVICT_STOP_SENTINEL ((gpointer)&g_evict_stop_token)

/* lru_push - item 入链头 (入库/访问 = 最新) */
static void lru_push(pipe_item_t *item)
{
    g_queue_push_head(g_lru, item);
    item->lru_link = g_queue_peek_head_link(g_lru);   /* 刚入队的节点必在链头 */
}

/* lru_unlink - 把 item 摘出 LRU 链 (O(1)); 未在链上时空操作 */
static void lru_unlink(pipe_item_t *item)
{
    if (item->lru_link) {
        g_queue_unlink(g_lru, item->lru_link);
        item->lru_link = NULL;
    }
}

/**
 * pipe_item_estimate_memory - 估算 pipe_item_t 占用的内存 (字节)
 *
 * 包括: 结构体本身 + image 像素数据 + dct 系数数据 + jpeg_head
 * 不包括: diff 数据 (短暂存在, 由 pipe_write 释放)
 */
static size_t pipe_item_estimate_memory(const pipe_item_t *item)
{
    size_t mem = sizeof(pipe_item_t);

    if (item->image) {
        mem += sizeof(image_t);
        size_t y_sz  = (size_t)item->image->width * item->image->height;
        /* 主管道图像为仅亮度模式 (y_only=1): 色度像素不解码, 不计入内存 */
        size_t cb_sz = item->image->y_only
            ? 0
            : (size_t)item->image->chroma_width * item->image->chroma_height;
        mem += y_sz + 2 * cb_sz;
    }

    if (item->dct) {
        mem += sizeof(dct_coeff_t);
        for (int c = 0; c < 3; c++) {
            mem += (size_t)item->dct->blocks_w[c] * item->dct->blocks_h[c] * 64 * sizeof(int16_t);
        }
    }

    if (item->jpeg_head) {
        mem += item->jpeg_head_len;
    }

    return mem;
}

/**
 * item_table_value_destroy - g_item_table 的 value 销毁回调
 *
 * 当 item 从 g_item_table 移除时调用 (逐出或清理)。
 * 释放表持有的引用 (ref_count--), 仅当 ref_count 降为 0 时才真正销毁。
 */
static void item_table_value_destroy(gpointer data)
{
    pipe_item_t *item = (pipe_item_t *)data;
    if (!item) return;
    /* 防御: item 销毁前必须已摘出 LRU 链 (逐出/remove 均先 unlink)。
     * 此处仍在链上说明有路径遗漏, 兜底摘除避免队列中残留悬垂节点。 */
    lru_unlink(item);
    item->ref_count--;  /* 释放表持有的引用 */
    if (item->ref_count <= 0) {
        pipe_item_destroy(item);
    }
    /* ref_count > 0: diff 仍在使用, 等其调用 put_item 时再销毁 */
}

/* ============================================================
 *  LRU 逐出 (锁内摘除) + 后台回收 (锁外销毁)
 * ============================================================ */

/**
 * evict_free_thread - 后台回收线程: 在锁外销毁被逐出的 item
 *
 * 从 g_evict_queue 阻塞取 item, 取到一个后尽量把队列取空成批, 逐个
 * pipe_item_destroy (free image/dct/jpeg_head), 最后一次性在
 * g_search_mutex 下归还 g_evict_pending_bytes。
 *
 * 不持任何锁做销毁: pipe_item_destroy 可能在 held_base 非空时回调
 * pipe_search_put_item (自行加 g_search_mutex), 锁内销毁会自死锁。
 * 收回 pending 计数时只做减法, 持锁时间与条数无关。
 *
 * 哨兵 (EVICT_STOP_SENTINEL) 到达即退出; 哨兵由 cleanup 在所有生产者
 * (阶段线程) 停止后压入, GAsyncQueue 的 FIFO 保证它之前入队的 item
 * 都已先被取出销毁。
 */
static gpointer evict_free_thread(gpointer arg)
{
    (void)arg;
    gboolean stop = FALSE;

    while (!stop) {
        gpointer p = g_async_queue_pop(g_evict_queue);
        if (p == EVICT_STOP_SENTINEL)
            break;

        gint64 bytes = 0;
        pipe_item_t *item = (pipe_item_t *)p;
        while (item) {
            bytes += (gint64)item->est_mem;
            pipe_item_destroy(item);

            gpointer next = g_async_queue_try_pop(g_evict_queue);
            if (next == EVICT_STOP_SENTINEL) {   /* 队列已空 → NULL, 哨兵 → 退出 */
                stop = TRUE;
                break;
            }
            item = (pipe_item_t *)next;
        }

        g_mutex_lock(&g_search_mutex);
        g_evict_pending_bytes -= bytes;
        g_mutex_unlock(&g_search_mutex);
    }

    return NULL;
}

/**
 * check_and_evict - 高水位触发 LRU 逐出; 锁内只摘除, 销毁移交后台线程
 *
 * 要求已持有 g_search_mutex。
 * 表内占用超过高水位即从 LRU 尾部 (最旧) 摘到低水位为止, 或到无可摘
 * 对象为止 (ref_count > 1 = 仍被 pipeline/diff/held 引用, 与原实现一致
 * 地跳过)。
 *
 * 摘除用 g_hash_table_steal (不触发 value_destroy → 不在锁内 free),
 * key 手动释放; item 的 ref_count 保持 1, 所有权随 g_async_queue_push
 * 转移给回收线程, 由它在锁外 pipe_item_destroy。
 * 每条摘除都是 O(1) 指针操作, 故临界区耗时只与"条数"相关, 与 item
 * 大小无关——这是把 free 移出临界区带来的核心收益 (原实现一次逐出 50%,
 * 并在锁内 free 全部大块缓冲)。
 */
static void check_and_evict(void)
{
    /* 触发与目标口径都只看表内占用: 摘除并不立刻减少 RSS (内存只是转到
     * 待回收队列), 若把待回收也计入触发条件, 回收线程稍有滞后就会持续
     * 触发——而"继续摘除"并不会降低 RSS, 只会把缓存抽空, 使刚 reload
     * 回来的 base 在等到它打回的 cur 之前又被逐出 → reload 活锁。
     * 待回收字节只作为观测统计 (evict_pending_max), 回收线程远快于生产端
     * (纯 free), 在正常配置下不会积压。 */
    if (g_item_table_memory <= EVICT_HIGH_WATER)
        return;

    if (g_hash_table_size(g_item_table) == 0) return;

    gint64 t0 = g_get_monotonic_time();
    guint evicted = 0;
    guint64 evicted_bytes = 0;

    GList *l = g_lru->tail;
    while (l && g_item_table_memory > EVICT_LOW_WATER) {
        GList *prev = l->prev;   /* unlink 会清空 link->prev, 先保存 */
        pipe_item_t *item = (pipe_item_t *)l->data;

        if (item->ref_count > 1) {
            l = prev;
            continue;   /* 正在被 pipeline/diff 使用, 与原实现一致地跳过 */
        }

        size_t mem = item->est_mem;

        /* ① 锁内: 原子地摘链 + 移表 + 记账 (全 O(1)) */
        lru_unlink(item);
        gpointer key = NULL;
        g_hash_table_lookup_extended(g_item_table, item->filepath, &key, NULL);
        g_hash_table_steal(g_item_table, item->filepath);
        g_free(key);                          /* steal 不释放 key, 手动释放 */
        g_item_table_memory -= (gint64)mem;
        g_evict_pending_bytes += (gint64)mem;

        /* ② 交接: item 所有权转移给回收线程 (push 不阻塞, 生产端永不等
         * 回收线程, 无死锁环) */
        g_async_queue_push(g_evict_queue, item);

        evicted_bytes += mem;
        evicted++;
        l = prev;
    }

    if (evicted > 0) {
        /* 统计 (search 线程单写, 无需加锁) */
        g_exp_stats.evict_events++;
        g_exp_stats.evict_items += evicted;
        g_exp_stats.evict_bytes += evicted_bytes;
        g_exp_stats.evict_hold_us += (uint64_t)(g_get_monotonic_time() - t0);
        if ((uint64_t)g_evict_pending_bytes > g_exp_stats.evict_pending_max)
            g_exp_stats.evict_pending_max = (uint64_t)g_evict_pending_bytes;

        DPRINTF("[pipe_search] 内存超水位 (表 %.1f GB + 待回收 %.1f GB / 上限 %.1f GB), "
                "逐出 %u 个 item (LRU, 后台回收)\n",
                (double)g_item_table_memory / (1024.0 * 1024 * 1024),
                (double)g_evict_pending_bytes / (1024.0 * 1024 * 1024),
                (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024 * 1024),
                evicted);
    }
}

/* ============================================================
 *  模块接口
 * ============================================================ */

int search_item_table_init(void)
{
    g_item_table = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,                          /* key destroy: g_strdup 的 filepath */
        item_table_value_destroy         /* value destroy: 带引用计数的销毁 */
    );
    if (!g_item_table) {
        fprintf(stderr, "[pipe_search] GHashTable 创建失败 (item_table)\n");
        return -1;
    }

    g_item_table_memory = 0;
    g_evict_pending_bytes = 0;

    g_lru = g_queue_new();
    if (!g_lru) {
        fprintf(stderr, "[pipe_search] LRU 队列创建失败\n");
        return -1;
    }

    /* 待回收队列 + 后台回收线程 (见 evict_free_thread)。线程只消费,
     * 生产端 push 不阻塞, 因此不会形成等待环。 */
    g_evict_queue = g_async_queue_new();
    if (!g_evict_queue) {
        fprintf(stderr, "[pipe_search] 待回收队列创建失败\n");
        return -1;
    }
    g_evict_thread = g_thread_new("item_evict", evict_free_thread, NULL);

    DPRINTF("[pipe_search] 逐出水位: 高 %d%% (%.1f GB) → 低 %d%% (%.1f GB), "
            "销毁移交后台回收线程\n",
            ITEM_TABLE_HIGH_WATERMARK_PCT,
            (double)EVICT_HIGH_WATER / (1024.0 * 1024 * 1024),
            ITEM_TABLE_LOW_WATERMARK_PCT,
            (double)EVICT_LOW_WATER / (1024.0 * 1024 * 1024));
    return 0;
}

void search_item_table_cleanup(void)
{
    /* 先停后台回收线程并 join: 它可能在 pipe_item_destroy 里回调
     * search_item_table_release (自行加 g_search_mutex), 必须在本函数
     * 末尾 g_mutex_clear 之前结束。停止哨兵在所有生产者 (阶段线程) 已
     * 停止后压入, 队列 FIFO 保证此前入队的待回收项已全部销毁。 */
    if (g_evict_thread) {
        g_async_queue_push(g_evict_queue, EVICT_STOP_SENTINEL);
        g_thread_join(g_evict_thread);
        g_evict_thread = NULL;
    }
    if (g_evict_queue) {
        g_async_queue_unref(g_evict_queue);
        g_evict_queue = NULL;
    }
    g_evict_pending_bytes = 0;

    if (g_lru) {
        /* 先解除 item 与链的关联, 再释放队列、销毁表——保证表销毁时
         * value_destroy 的防御性 unlink 不会触到已释放的队列。 */
        for (GList *l = g_lru->head; l; l = l->next)
            ((pipe_item_t *)l->data)->lru_link = NULL;
        g_queue_free(g_lru);
        g_lru = NULL;
    }

    if (g_item_table) {
        g_hash_table_destroy(g_item_table);
        g_item_table = NULL;
    }

    g_mutex_clear(&g_search_mutex);

    DPRINTF("[pipe_search] 资源已释放 (表内占用峰值 %.1f GB, 逐出 %llu 个 / %.1f GB)\n",
           (double)g_exp_stats.table_mem_peak / (1024.0 * 1024 * 1024),
           (unsigned long long)g_exp_stats.evict_items,
           (double)g_exp_stats.evict_bytes / (1024.0 * 1024 * 1024));
}

pipe_item_t *search_item_table_find(const char *filepath)
{
    if (!filepath) return NULL;
    return (pipe_item_t *)g_hash_table_lookup(g_item_table, filepath);
}

pipe_item_t *search_item_table_hold(const char *filepath)
{
    pipe_item_t *item = search_item_table_find(filepath);
    if (item) {
        /* 刷新访问时间 = 移到 LRU 链头 (unlink+push, O(1)) */
        lru_unlink(item);
        lru_push(item);
        item->ref_count++;  /* 为调用者增加引用 */
    }
    return item;
}

void search_item_table_store(pipe_item_t *item)
{
    /* 防御: 重复 store 会双计引用/内存 (约定只 store 表外 item;
     * swap 打回重入库前必经 remove 摘链) */
    if (item->lru_link) {
        fprintf(stderr, "[pipe_search] store: item 已在表中, 拒绝重复入库: %s\n",
                item->filepath);
        return;
    }

    item->ref_count = 2;  /* 1 = g_item_table 持有, 1 = pipeline 持有 (write 阶段释放) */
    item->est_mem = pipe_item_estimate_memory(item);
    g_hash_table_insert(g_item_table, g_strdup(item->filepath), item);
    g_item_table_memory += (gint64)item->est_mem;
    if ((uint64_t)g_item_table_memory > g_exp_stats.table_mem_peak)
        g_exp_stats.table_mem_peak = (uint64_t)g_item_table_memory;
    lru_push(item);

    /* 入库后可能越过高水位: 触发逐出 (锁内只摘除, 销毁交后台) */
    check_and_evict();
}

void search_item_table_remove(pipe_item_t *item)
{
    if (!item) return;
    /* 先摘链再移表; 内存统计用 store 时缓存的估算值 (image/dct/
     * jpeg_head 在表期间不可变, 与原"移表时重算"等价)。手动扣减
     * (value_destroy 只做 ref--) */
    lru_unlink(item);
    if (g_hash_table_remove(g_item_table, item->filepath))
        g_item_table_memory -= (gint64)item->est_mem;
    /* 表引用已随 remove 释放; item 若仍被 pipeline/held 引用则存活 */
}

pipe_item_t *search_item_table_acquire(const char *filepath)
{
    if (!filepath) return NULL;

    g_mutex_lock(&g_search_mutex);
    pipe_item_t *item = search_item_table_hold(filepath);
    g_mutex_unlock(&g_search_mutex);

    /* base 不在表中返回 NULL: reload 已改为 search 阶段打回流水线完成,
     * 正常流程下 diff 到达时 base 必已重新入库。此处返回 NULL,
     * 由 diff 按现有失败路径降级 (清空差量, 按 base 保留)。 */
    return item;
}

void search_item_table_release(pipe_item_t *item)
{
    if (!item) return;
    g_mutex_lock(&g_search_mutex);
    item->ref_count--;
    if (item->ref_count <= 0) {
        /* 所有引用已释放, 销毁 item */
        pipe_item_destroy(item);
    }
    /* 注: 不在此处触发逐出。release 恰好发生在 reload 完成、打回的 cur
     * 尚未回到 search 的窗口内, 此刻逐出可能把刚 reload 回来的 base 又
     * 抽走, 形成"reload → 逐出 → 再 reload"的活锁。逐出只在 store 触发
     * (与改动前一致): 流水线在跑就持续有 store, 回收时机不受影响。 */
    g_mutex_unlock(&g_search_mutex);
}
