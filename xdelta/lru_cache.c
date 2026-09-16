/**
 * lru_cache.c - 按字节数限额的 LRU 缓存实现 (见 lru_cache.h)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "lru_cache.h"

typedef struct {
    char    *key;    /* 条目私有副本 (哈希表 key 另有一份, 避免双重释放) */
    uint8_t *data;
    size_t   len;
    GList   *link;   /* g_lru 中的节点, 节点数据即本条目指针 */
} lru_ent_t;

struct lru_cache_s {
    GHashTable *index;      /* char* → lru_ent_t* */
    GQueue     *lru;        /* 队首 = 最近使用 */
    size_t      bytes;
    size_t      max_bytes;
    uint64_t    hits;
    uint64_t    misses;
    uint64_t    evictions;
};

static void lru_ent_free(gpointer data)
{
    lru_ent_t *e = (lru_ent_t *)data;
    if (!e) return;
    g_free(e->key);
    g_free(e->data);
    g_free(e);
}

lru_cache_t *lru_cache_new(size_t max_bytes)
{
    lru_cache_t *c = g_new0(lru_cache_t, 1);
    if (!c) return NULL;

    c->index = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, lru_ent_free);
    c->lru   = g_queue_new();
    c->max_bytes = max_bytes;

    if (!c->index || !c->lru) {
        lru_cache_free(c);
        return NULL;
    }
    return c;
}

void lru_cache_free(lru_cache_t *c)
{
    if (!c) return;
    if (c->index) g_hash_table_destroy(c->index);
    if (c->lru)   g_queue_free(c->lru);
    g_free(c);
}

uint8_t *lru_cache_get(lru_cache_t *c, const char *key, size_t *len_out)
{
    if (len_out) *len_out = 0;
    if (!c || !key) return NULL;

    lru_ent_t *e = (lru_ent_t *)g_hash_table_lookup(c->index, key);
    if (!e) {
        c->misses++;
        return NULL;
    }

    /* 命中: 移到队首标记最近使用 */
    g_queue_unlink(c->lru, e->link);
    g_queue_push_head_link(c->lru, e->link);

    c->hits++;
    if (len_out) *len_out = e->len;
    return e->data;
}

int lru_cache_put(lru_cache_t *c, const char *key, uint8_t *data, size_t len)
{
    if (!c || !key || !data) return -1;
    if (len == 0 || len > c->max_bytes) return -1;   /* 超限: 不入缓存 */
    if (g_hash_table_contains(c->index, key)) return -1;  /* 已存在: 由调用方处理 */

    lru_ent_t *e = g_new0(lru_ent_t, 1);
    char      *hkey = g_strdup(key);
    if (!e || !hkey) {
        g_free(e);
        g_free(hkey);
        return -1;
    }

    e->key  = g_strdup(key);
    e->data = data;
    e->len  = len;
    e->link = g_list_alloc();
    if (!e->key || !e->link) {
        g_free(e->key);
        g_list_free(e->link);
        g_free(e);
        g_free(hkey);
        return -1;
    }

    e->link->data = e;
    g_queue_push_head_link(c->lru, e->link);
    g_hash_table_insert(c->index, hkey, e);
    c->bytes += len;

    /* 超限: 从队尾淘汰 (至少保留最近一条) */
    while (c->bytes > c->max_bytes && g_queue_get_length(c->lru) > 1) {
        GList *tail = g_queue_pop_tail_link(c->lru);
        lru_ent_t *victim = (lru_ent_t *)tail->data;
        size_t vlen = victim->len;

        g_hash_table_remove(c->index, victim->key);   /* 触发 lru_ent_free */
        c->bytes -= vlen;
        c->evictions++;

        g_list_free_1(tail);
    }

    return 0;
}

void lru_cache_stats(const lru_cache_t *c, uint64_t *hits, uint64_t *misses,
                     uint64_t *evictions)
{
    if (!c) return;
    if (hits)      *hits = c->hits;
    if (misses)    *misses = c->misses;
    if (evictions) *evictions = c->evictions;
}
