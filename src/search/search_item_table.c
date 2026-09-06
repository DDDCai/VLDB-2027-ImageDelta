/**
 * search_item_table.c - search 模块: g_item_table / 引用计数 / LRU 逐出
 *
 * g_item_table (filepath → pipe_item_t*) 保存已处理图像, 供 pipe_diff
 * 直接获取 base 图像数据, 避免重新读取解码。
 *
 * 内存管理: 占用内存受 ITEM_TABLE_MAX_MEMORY 限制, 超限时逐出最近最少
 * 访问的 50% item。LRU 用侵入式双向链表 (g_lru, pipe_item_t.lru_link)
 * 维护: store/hold 移到链头, 逐出从链尾 O(1) 摘链——替代原"全表收集
 * + g_strdup + qsort"实现 (表常年超限、每次 store 都触发逐出时, 那是
 * search 阶段的主要 CPU 热点)。逐出顺序与原实现逐位一致。
 * 特征索引与常驻特征副本 (search_index.c) 永不逐出,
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
 *  LRU 逐出
 * ============================================================ */

/**
 * check_and_evict - 检查内存上限, 超限时逐出最近最少访问的 50% item
 *
 * 要求已持有 g_search_mutex。
 * 只逐出 ref_count == 1 的 item (仅被表引用, 无 pipeline/diff 引用)。
 *
 * 实现 (与原"全表收集 + qsort 升序"逐位等价): g_lru 链位序 = 原
 * last_access 升序 (两者都由"store/hold 移到链头"维护), 从 tail
 * (最旧) 起遍历, 跳过 ref_count > 1 的 (不占逐出名额), 逐满
 * n_items/2 即止。免去每次触发的 O(n) 全表 g_strdup 收集与
 * O(n log n) 排序, 只余链表指针遍历与 O(1) 摘链。
 */
static void check_and_evict(void)
{
    if ((guint64)g_item_table_memory <= ITEM_TABLE_MAX_MEMORY)
        return;

    guint n_items = g_hash_table_size(g_item_table);
    if (n_items == 0) return;

    /* 逐出最旧的 50%, 跳过 ref_count > 1 的 (正在被使用) */
    guint evict_target = n_items / 2;
    guint evicted = 0;

    GList *l = g_lru->tail;
    while (l && evicted < evict_target) {
        GList *prev = l->prev;   /* unlink 会清空 link->prev, 先保存 */
        pipe_item_t *item = (pipe_item_t *)l->data;

        if (item->ref_count > 1) {
            l = prev;
            continue;   /* 正在被 pipe_diff 使用, 与原实现一致地跳过 */
        }

        size_t mem = item->est_mem;
        lru_unlink(item);   /* 先摘链: remove 触发 value_destroy 时 item 已不在链上 */
        g_hash_table_remove(g_item_table, item->filepath);
        /* 注意: remove 会调用 item_table_value_destroy, 它做 ref_count--
         *       如果 ref_count 降为 0 则销毁 item。 */
        g_item_table_memory -= (gint64)mem;
        evicted++;
        l = prev;
    }

    if (evicted > 0) {
        DPRINTF("[pipe_search] 内存超限 (%.1f GB / %.1f GB), 逐出 %u/%u 个 item (LRU)\n",
                (double)g_item_table_memory / (1024.0 * 1024 * 1024),
                (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024 * 1024),
                evicted, n_items);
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

    g_lru = g_queue_new();
    if (!g_lru) {
        fprintf(stderr, "[pipe_search] LRU 队列创建失败\n");
        return -1;
    }
    return 0;
}

void search_item_table_cleanup(void)
{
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

    DPRINTF("[pipe_search] 资源已释放 (峰值内存 %.1f GB)\n",
           (double)g_item_table_memory / (1024.0 * 1024 * 1024));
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
    lru_push(item);

    /* 入库后可能超限, 检查并逐出 */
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
    g_mutex_unlock(&g_search_mutex);
}
