/**
 * search_index.c - search 模块: 特征索引与常驻特征副本
 *
 * NUM_FEATURES 个独立哈希表 (feature → GList<filepath>), 每个特征值
 * 索引一个表; 匹配时每个 feature 在自己的表中独立查命中, 投票选出
 * base (票数最多且达到 SEARCH_MATCH_THRESHOLD 的 filepath)。
 *
 * 索引与常驻特征副本 (g_feat_records) 永不随 item 的 LRU 逐出:
 * - 被逐出的 base 仍可通过特征索引被匹配到 (触发 reload 打回重载);
 * - 副本供 reload 后恢复 item 的特征字段 (diff 的偏移/变换检测依赖),
 *   保证不同 ITEM_TABLE_MAX_MEMORY 下结果一致。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "image_dedup.h"
#include "search_internal.h"

/* NUM_FEATURES 个独立哈希表: 每个 feature 索引一个表 */
static GHashTable *g_feat_tables[NUM_FEATURES];

/* filepath → item_feature_record_t* (常驻特征副本, 永不逐出) */
static GHashTable *g_feat_records;

/**
 * glist_destroy - GList* 的 GDestroyNotify 包装, 释放链表及其所有节点数据
 */
static void glist_destroy(gpointer list)
{
    g_list_free_full((GList *)list, g_free);
}

/**
 * free_int_value - int* 的 GDestroyNotify 包装
 */
static void free_int_value(gpointer p)
{
    g_free(p);
}

/**
 * insert_feature - 将 feature 插入指定哈希表
 * 使用 steal 先取出旧条目 (不触发 destroy), 避免与 new_full 的 value_destroy 冲突
 * steal 后手动释放旧 key, 防止内存泄漏
 */
static void insert_feature(GHashTable *feat_table,
                           const feature_t *feat,
                           const char *filepath)
{
    feature_t *key = g_new(feature_t, 1);
    *key = *feat;

    GList *existing = g_hash_table_lookup(feat_table, key);
    if (existing) {
        /* steal: 取出旧条目但不触发 key/value 的 destroy 回调,
         * 然后手动释放旧 key (steal 后旧 key 无人释放) */
        gpointer old_key = NULL;
        g_hash_table_lookup_extended(feat_table, key, &old_key, NULL);
        g_hash_table_steal(feat_table, key);
        if (old_key) g_free(old_key);  /* 释放被 steal 的旧 key */

        GList *new_list = g_list_prepend(existing, g_strdup(filepath));
        g_hash_table_insert(feat_table, key, new_list);
    } else {
        GList *new_list = g_list_prepend(NULL, g_strdup(filepath));
        g_hash_table_insert(feat_table, key, new_list);
    }
}

/**
 * lookup_and_count - 在指定哈希表中查找 feature, 累计 filepath 出现次数
 */
static void lookup_and_count(GHashTable *feat_table,
                             const feature_t *feat,
                             const char *self_filepath,
                             GHashTable *match_counter)
{
    GList *filepaths = g_hash_table_lookup(feat_table, feat);
    for (GList *l = filepaths; l; l = l->next) {
        const char *fp = (const char *)l->data;
        if (strcmp(fp, self_filepath) == 0)
            continue;
        int *count = g_hash_table_lookup(match_counter, fp);
        if (count) {
            (*count)++;
        } else {
            count = g_new(int, 1);
            *count = 1;
            g_hash_table_insert(match_counter, g_strdup(fp), count);
        }
    }
}

/**
 * debug_dump_matched_features - 输出与 best_filepath 匹配的特征值与位置
 */
#if DEBUG_PRINTF
static void debug_dump_matched_features(const pipe_item_t *item,
                                        const char *best_filepath)
{
    /* 检查哪些特征匹配上了 */
    int matched_feat_indices[NUM_FEATURES];  /* 记录匹配的特征索引 */
    int matched_feat_count = 0;

    for (int i = 0; i < NUM_FEATURES; i++) {
        GList *filepaths = g_hash_table_lookup(g_feat_tables[i], &item->features[i]);
        if (filepaths) {
            for (GList *l = filepaths; l; l = l->next) {
                if (strcmp((const char *)l->data, item->filepath) == 0)
                    continue;
                if (strcmp((const char *)l->data, best_filepath) == 0) {
                    matched_feat_indices[matched_feat_count++] = i;
                    break;
                }
            }
        }
    }

    /* 输出匹配成功的特征值（16进制）和位置 */
    DPRINTF("[pipe_search] 匹配的特征值和位置:\n");
    for (int i = 0; i < matched_feat_count; i++) {
        int idx = matched_feat_indices[i];
        const feature_t *feat = &item->features[idx];
        DPRINTF("  [%d] 值: ", idx);
        for (int j = 0; j < FEATURE_DIM; j++) {
            DPRINTF("%02x", feat->vector[j]);
        }
        DPRINTF(", 位置: ");
        if (item->feat_x[idx] >= 0 && item->feat_y[idx] >= 0) {
            DPRINTF("(%d, %d)\n", item->feat_x[idx], item->feat_y[idx]);
        } else {
            DPRINTF("(无位置信息)\n");
        }
    }
}
#endif  /* DEBUG_PRINTF */

/* ============================================================
 *  模块接口
 * ============================================================ */

int search_index_init(void)
{
    /* 创建 NUM_FEATURES 个独立哈希表, 每个 feature 索引一个表 */
    for (int i = 0; i < NUM_FEATURES; i++) {
        g_feat_tables[i] = g_hash_table_new_full(
            (GHashFunc)feature_hash,
            (GEqualFunc)feature_equal,
            g_free,            /* key destroy: feature_t* */
            glist_destroy      /* value destroy: GList* 及其字符串节点 */
        );
        if (!g_feat_tables[i]) {
            fprintf(stderr, "[pipe_search] GHashTable 创建失败 (feat_table[%d])\n", i);
            return -1;
        }
    }

    g_feat_records = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,   /* key destroy: g_strdup 的 filepath */
        g_free    /* value destroy: item_feature_record_t* */
    );
    if (!g_feat_records) {
        fprintf(stderr, "[pipe_search] GHashTable 创建失败 (feat_records)\n");
        return -1;
    }

    return 0;
}

void search_index_cleanup(void)
{
    for (int i = 0; i < NUM_FEATURES; i++) {
        if (g_feat_tables[i]) {
            g_hash_table_destroy(g_feat_tables[i]);
            g_feat_tables[i] = NULL;
        }
    }

    if (g_feat_records) {
        g_hash_table_destroy(g_feat_records);
        g_feat_records = NULL;
    }
}

int search_index_vote_best(const pipe_item_t *item,
                           char *best_filepath, size_t best_size)
{
    best_filepath[0] = '\0';

    GHashTable *match_counter = g_hash_table_new_full(
        g_str_hash, g_str_equal,
        g_free,          /* key destroy: g_strdup 的字符串 */
        free_int_value   /* value destroy: g_new(int) */
    );

    /* 每个 feature 在其对应的哈希表中匹配 (排除自身) */
    for (int i = 0; i < NUM_FEATURES; i++) {
        lookup_and_count(g_feat_tables[i], &item->features[i],
                         item->filepath, match_counter);
    }

    /* 找出现次数最多的 filepath */
    int best_count = 0;
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, match_counter);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        int cnt = *(int *)value;
        if (cnt > best_count) {
            best_count = cnt;
            strncpy(best_filepath, (const char *)key, best_size - 1);
            best_filepath[best_size - 1] = '\0';
        }
    }

    g_hash_table_destroy(match_counter);
    return best_count;
}

void search_index_publish(pipe_item_t *item)
{
    /* 将当前图片的特征分别加入对应的哈希表 */
    for (int i = 0; i < NUM_FEATURES; i++) {
        insert_feature(g_feat_tables[i], &item->features[i], item->filepath);
    }

    /* 保存特征副本 (常驻, 永不逐出): reload 恢复 item 特征字段用 */
    item_feature_record_t *rec = g_new(item_feature_record_t, 1);
    memcpy(rec->features, item->features, sizeof(rec->features));
    memcpy(rec->feat_x,   item->feat_x,   sizeof(rec->feat_x));
    memcpy(rec->feat_y,   item->feat_y,   sizeof(rec->feat_y));
    rec->state = item->state;
    g_hash_table_insert(g_feat_records, g_strdup(item->filepath), rec);
}

gboolean search_index_record_restore(pipe_item_t *item)
{
    item_feature_record_t *rec = g_hash_table_lookup(g_feat_records, item->filepath);
    if (!rec) return FALSE;

    memcpy(item->features, rec->features, sizeof(item->features));
    memcpy(item->feat_x,   rec->feat_x,   sizeof(item->feat_x));
    memcpy(item->feat_y,   rec->feat_y,   sizeof(item->feat_y));
    item->state = rec->state;
    return TRUE;
}

void search_index_debug_dump_matched(const pipe_item_t *item,
                                     const char *best_filepath)
{
#if DEBUG_PRINTF
    debug_dump_matched_features(item, best_filepath);
#else
    (void)item;
    (void)best_filepath;
#endif
}
