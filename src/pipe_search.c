/**
 * pipe_search.c - Pipe 5: 搜索相似图片 (含 reload 打回机制)
 *
 * 使用 NUM_FEATURES 个独立哈希表, 每个 feature 索引一个表
 *
 * 使用 g_item_table (filepath → pipe_item_t*) 保存已处理图像
 * 供 pipe_diff 直接获取 base 图像数据, 避免重新读取解码
 *
 * 搜索时: 每个 feature 在其对应的哈希表中独立匹配,
 * 统计每个 filepath 在所有匹配结果中出现的次数, 选出现次数最多的作为 base
 *
 * 内存管理:
 *   g_item_table 占用内存受 ITEM_TABLE_MAX_MEMORY 限制,
 *   超限时逐出最近最少访问的 50% item。
 *   被逐出的 base (特征索引永不逐出, 仍可被匹配到) 再次被选中时,
 *   通过 reload 打回机制回到流水线头部重载:
 *     - 首个触发者: 发 BASE 请求 (base 路径), 并把自己作为 CUR 请求打回
 *     - 后续触发者 (base 正在 reload): 只把自己作为 CUR 请求打回
 *     - 打回的 cur 重走流水线 (全程透传), 回到本阶段重新查索引;
 *       base 未完成则再次打回, 完成则正常入库
 *     - base 经 read 重读 + decode 解码 (跳过特征) 回到本阶段重新入库
 *   打回的 cur 始终在流水线队列中受背压约束, 不额外驻留内存。
 *   使用引用计数 (ref_count) 防止正在使用的 item 被销毁。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"
#include "diff/diff_common.h"

/* NUM_FEATURES 个独立哈希表: 每个 feature 索引一个表 */
static GHashTable *g_feat_tables[NUM_FEATURES];  /* 每个 feature 独立索引 */

/* 已处理图像索引: filepath → pipe_item_t* (保留 image 供 diff 使用) */
static GHashTable *g_item_table;
static GMutex      g_db_mutex;

/* 内存跟踪与 LRU */
static gint64  g_item_table_memory = 0;   /* g_item_table 中 item 占用内存总量 */
static gint64  g_access_counter    = 0;   /* 单调递增访问计数器 */

/* ---- reload 打回机制状态 ----
 * g_pending_reload: 正在 reload 的 base 路径集合 (仅字符串 key, 无 value)。
 *   base 请求发出时加入, base 回到 search 重新入库 (或失败拉黑) 时移除。
 *   命中集合 = base 尚未完成 reload, 匹配它的 cur 打回 (不发新 BASE 请求)。
 * g_reload_failed: reload 失败黑名单 (文件丢失/解码失败),
 *   命中者匹配时视为不存在, 避免反复触发必然失败的 reload。 */
static GHashTable *g_pending_reload = NULL;
static GHashTable *g_reload_failed  = NULL;

/* 打回在途的 cur 计数 (位于 reload 反馈队列或 decode→select 途中)。
 * 收敛条件之一: 归零, 否则这些 cur 回到 search 时无人处理而丢失。
 * 由 g_db_mutex 保护。 */
static gint g_recur_inflight = 0;

/* ---- 常驻特征副本 (不随 item 逐出) ----
 *
 * g_feat_tables 索引 (feature → GList<filepath>) 从不逐出, 但 diff 阶段的
 * 偏移/变换检测 (detect_crop_offset / compass_detect_transform) 读的是
 * base item 结构体上的 features/feat_x/feat_y 字段副本——该副本随 item
 * 被 LRU 逐出销毁而丢失, 而 reload_item_from_file 只恢复像素/DCT/JPEG头,
 * 不恢复特征字段 (calloc 全零) → 检测时特征全零与 cur 不匹配 → 误按 base
 * 保留。此处保存与 g_feat_tables 同生命周期、同样永不逐出的副本,
 * reload 时查表恢复, 保证 70GB/200GB 等不同内存上限下结果一致。 */
typedef struct {
    feature_t features[NUM_FEATURES];
    int16_t   feat_x[NUM_FEATURES];
    int16_t   feat_y[NUM_FEATURES];
    item_state_t state;         /* 压缩状态 (search 预判态, reload 重新入库时恢复) */
} item_feature_record_t;

static GHashTable *g_feat_records;   /* filepath → item_feature_record_t* (常驻) */

/**
 * glist_destroy - GList* 的 GDestroyNotify 包装, 释放链表及其所有节点数据
 */
static void glist_destroy(gpointer list)
{
    g_list_free_full((GList *)list, g_free);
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

/* ============================================================
 *  item 引用计数管理
 * ============================================================ */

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
    item->ref_count--;  /* 释放表持有的引用 */
    if (item->ref_count <= 0) {
        pipe_item_destroy(item);
    }
    /* ref_count > 0: pipe_diff 仍在使用, 等其调用 put_item 时再销毁 */
}

/* ============================================================
 *  LRU 逐出
 * ============================================================ */

typedef struct {
    char   *filepath;
    gint64  last_access;
} item_access_info_t;

static int compare_access_asc(const void *a, const void *b)
{
    gint64 diff = ((const item_access_info_t *)a)->last_access
                - ((const item_access_info_t *)b)->last_access;
    return (diff > 0) - (diff < 0);
}

/**
 * check_and_evict - 检查内存上限, 超限时逐出最近最少访问的 50% item
 *
 * 必须在持有 g_db_mutex 时调用。
 * 只逐出 ref_count == 1 的 item (仅被表引用, 无 pipeline/diff 引用)。
 */
static void check_and_evict(void)
{
    if ((guint64)g_item_table_memory <= ITEM_TABLE_MAX_MEMORY)
        return;

    guint n_items = g_hash_table_size(g_item_table);
    if (n_items == 0) return;

    /* 收集所有 item 的访问信息 */
    item_access_info_t *infos = g_new(item_access_info_t, n_items);
    guint idx = 0;

    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, g_item_table);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const char *fp = (const char *)key;
        pipe_item_t *item = (pipe_item_t *)value;
        infos[idx].filepath = g_strdup(fp);
        infos[idx].last_access = item->last_access;
        idx++;
    }

    /* 按访问时间升序排列 (最旧的在前) */
    qsort(infos, n_items, sizeof(item_access_info_t), compare_access_asc);

    /* 逐出最旧的 50%, 但跳过 ref_count > 1 的 (正在被使用) */
    guint evict_target = n_items / 2;
    guint evicted = 0;
    for (guint i = 0; i < n_items && evicted < evict_target; i++) {
        pipe_item_t *item = g_hash_table_lookup(g_item_table, infos[i].filepath);
        if (!item) continue;  /* 已被移除 */
        if (item->ref_count > 1) continue;  /* 正在被 pipe_diff 使用 */

        size_t mem = pipe_item_estimate_memory(item);
        g_hash_table_remove(g_item_table, infos[i].filepath);
        /* 注意: remove 会调用 item_table_value_destroy, 它做 ref_count--
            *       如果 ref_count 降为 0 则销毁 item。
            *       对于 ref_count == 1 的情况, item 会被销毁。 */
        g_item_table_memory -= (gint64)mem;
        evicted++;
    }

    if (evicted > 0) {
        DPRINTF("[pipe_search] 内存超限 (%.1f GB / %.1f GB), 逐出 %u/%u 个 item (LRU)\n",
                (double)g_item_table_memory / (1024.0 * 1024 * 1024),
                (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024 * 1024),
                evicted, n_items);
    }

    for (guint i = 0; i < n_items; i++)
        g_free(infos[i].filepath);
    g_free(infos);
}

/* ============================================================
 *  reload 打回机制辅助
 * ============================================================ */

/**
 * send_reload_request - 向 read 发送 reload 请求 (要求未持有 g_db_mutex)
 *
 * BASE 请求: base 重读文件重新入库; CUR 请求: cur 打回重走流水线重查。
 * 反馈队列容量远大于流水线在途 item 总量 (见 RELOAD_QUEUE_LIMIT),
 * push 不会阻塞, 不构成 search(消费正向)/read(生产正向) 的环死锁。
 */
static void send_reload_request(int type, const char *base_filepath,
                                pipe_item_t *cur)
{
    reload_request_t *req = g_new(reload_request_t, 1);
    req->type = type;
    if (base_filepath) {
        strncpy(req->base_filepath, base_filepath, MAX_PATH_LEN - 1);
        req->base_filepath[MAX_PATH_LEN - 1] = '\0';
    } else {
        req->base_filepath[0] = '\0';
    }
    req->cur = cur;
    pipe_queue_push(g_reload_feedback_queue, req);
}

/* ============================================================
 *  Pipe 接口
 * ============================================================ */

int pipe_search_init(void)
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

    g_item_table = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,                          /* key destroy: g_strdup 的 filepath */
        item_table_value_destroy         /* value destroy: 带引用计数的销毁 */
    );

    g_feat_records = g_hash_table_new_full(
        g_str_hash,
        g_str_equal,
        g_free,                          /* key destroy: g_strdup 的 filepath */
        g_free                           /* value destroy: item_feature_record_t* */
    );

    /* reload 打回机制状态 (集合: key=g_strdup 路径, value=NULL) */
    g_pending_reload = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_reload_failed  = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (!g_feat_tables[0] || !g_item_table || !g_feat_records ||
        !g_pending_reload || !g_reload_failed) {
        fprintf(stderr, "[pipe_search] GHashTable 创建失败\n");
        return -1;
    }

    g_mutex_init(&g_db_mutex);
    g_item_table_memory = 0;
    g_access_counter = 0;

    DPRINTF("[pipe_search] 初始化完成, 使用 %d 个独立哈希表索引, "
           "内存上限 %.1f GB\n",
           NUM_FEATURES,
           (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024 * 1024));
    return 0;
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
 * free_int_value - int* 的 GDestroyNotify 包装
 */
static void free_int_value(gpointer p)
{
    g_free(p);
}

/**
 * settle_item_locked - 将 item 正常入库 (要求持有 g_db_mutex)
 *
 * 1. 特征加入 NUM_FEATURES 个索引哈希表
 * 2. 保存常驻特征副本 (永不逐出, 供 reload 恢复特征字段)
 * 3. 存入 g_item_table (保留数据供后续 diff 作 base 使用)
 * 4. 检查内存上限, 超限则 LRU 逐出
 */
static void settle_item_locked(pipe_item_t *item)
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

    /* 将当前 item 存入 g_item_table (保留数据供后续 diff 使用) */
    item->ref_count = 2;  /* 1 = g_item_table 持有, 1 = pipeline 持有 (write 阶段释放) */
    item->last_access = ++g_access_counter;
    size_t mem = pipe_item_estimate_memory(item);
    g_hash_table_insert(g_item_table, g_strdup(item->filepath), item);
    g_item_table_memory += (gint64)mem;

    /* 检查内存上限, 超限则逐出 */
    check_and_evict();
}

/**
 * handle_reload_base - RELOAD_BASE 分支: base reload 完成
 *
 * base 经 read 重读 + decode 解码后回到本阶段:
 * 1. 从"正在 reload"集合移除 (等待它的 cur 会自行打回重查并命中)
 * 2. 恢复特征字段 (diff 检测依赖), 重新入 g_item_table
 * 3. 本 item 终止流转 (不进入 diff/compress/write)
 */
static int handle_reload_base(pipe_item_t *item)
{
    g_mutex_lock(&g_db_mutex);

    /* 从"正在 reload"集合移除 */
    g_hash_table_remove(g_pending_reload, item->filepath);

    if (!item->dct) {
        /* reload 失败 (文件丢失/解码失败): 拉黑。
         * 打回重查的 cur 会再次匹配到它 → 命中黑名单 → 视为未匹配,
         * 自动收敛, 避免反复触发必然失败的 reload。 */
        fprintf(stderr, "[pipe_search] base reload 失败, 拉黑: %s\n",
                item->filepath);
        g_hash_table_insert(g_reload_failed, g_strdup(item->filepath), NULL);
        g_mutex_unlock(&g_db_mutex);
        pipe_item_destroy(item);   /* 未入表, 直接销毁 */
        return PIPE_STAGE_CONSUMED;
    }

    /* 恢复特征字段 (查常驻 g_feat_records; diff 的偏移/变换检测依赖,
     * 不恢复则 calloc 全零 → 检测失败 → 误按 base 保留) */
    item_feature_record_t *rec = g_hash_table_lookup(g_feat_records, item->filepath);
    if (rec) {
        memcpy(item->features, rec->features, sizeof(item->features));
        memcpy(item->feat_x,   rec->feat_x,   sizeof(item->feat_x));
        memcpy(item->feat_y,   rec->feat_y,   sizeof(item->feat_y));
        item->state = rec->state;
    } else {
        fprintf(stderr, "[pipe_search] base reload: 特征副本缺失: %s\n", item->filepath);
    }

    /* 重新入表 */
    item->ref_count = 2;  /* 1 = g_item_table 持有, 1 = pipeline 持有 */
    item->last_access = ++g_access_counter;
    size_t mem = pipe_item_estimate_memory(item);
    g_hash_table_insert(g_item_table, g_strdup(item->filepath), item);
    g_item_table_memory += (gint64)mem;

    /* 重新入库后也可能超限, 检查一下 */
    check_and_evict();

    g_mutex_unlock(&g_db_mutex);

    /* 释放 pipeline 持有的引用 (表仍持有 1, 供 diff 使用/LRU 管理) */
    pipe_search_put_item(item);

    DPRINTF("[pipe_search] base reload 完成并重新入库: %s\n", item->filepath);
    return PIPE_STAGE_CONSUMED;
}

int pipe_search_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* reload 完成的 base: 重新入库并终止流转, 不进入下游 */
    if (item->reload_state == RELOAD_BASE)
        return handle_reload_base(item);

    g_mutex_lock(&g_db_mutex);

    /* 打回在途的 cur 到达 (经 read→decode→select 回流), 释放在途计数 */
    if (item->reload_state == RELOAD_CUR)
        g_recur_inflight--;

    int best_count = 0;
    char best_filepath[MAX_PATH_LEN] = "";
#if DEBUG_PRINTF
    int matched_feat_indices[NUM_FEATURES];  /* 记录匹配的特征索引 */
    int matched_feat_count = 0;
#endif

    GHashTable *match_counter = g_hash_table_new_full(
        g_str_hash, g_str_equal,
        g_free,          /* key destroy: g_strdup 的字符串 */
        free_int_value   /* value destroy: g_new(int) */
    );

    /* 每个 feature 在其对应的哈希表中匹配 */
    for (int i = 0; i < NUM_FEATURES; i++) {
        lookup_and_count(g_feat_tables[i], &item->features[i],
                         item->filepath, match_counter);
    }

    /* 找出现次数最多的 filepath */
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, match_counter);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        const char *fp = (const char *)key;
        int cnt = *(int *)value;
        if (cnt > best_count) {
            best_count = cnt;
            strncpy(best_filepath, fp, MAX_PATH_LEN - 1);
            best_filepath[MAX_PATH_LEN - 1] = '\0';
        }
    }

    g_hash_table_destroy(match_counter);

    if (best_count >= SEARCH_MATCH_THRESHOLD) {
        strncpy(item->match_filepath, best_filepath, MAX_PATH_LEN - 1);
        item->match_filepath[MAX_PATH_LEN - 1] = '\0';
        DPRINTF("[pipe_search] 当前图: %s → 找到最相似图片 (匹配特征数=%d/%d, 阈值=%d): %s\n",
               item->filepath, best_count, NUM_FEATURES, SEARCH_MATCH_THRESHOLD, best_filepath);

#if DEBUG_PRINTF
        /* 检查哪些特征匹配上了 */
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
#endif  /* DEBUG_PRINTF */

        if (g_hash_table_lookup(g_item_table, best_filepath)) {
            /* base 可用: 立即持有引用 (防止 cur 在 diff 前被 LRU 逐出 base),
             * 再正常入库 (加入特征索引)。diff 经 take_held_base 消费该引用 */
            item->held_base = (pipe_item_t *)g_hash_table_lookup(g_item_table, best_filepath);
            item->held_base->ref_count++;
            item->held_base->last_access = ++g_access_counter;

            /* 变换检测提前到 search: 与 diff 端原判定逐条一致 (检测仅依赖
             * 双方特征字段, 两时刻输入相同且只读)。votes 不足 → 视为未匹配,
             * match 清空, diff 端经 selective_init_check 跳过差量 */
            int rot = 0, flip = 0;
            int16_t tox = 0, toy = 0;
            int votes = compass_detect_transform(item, item->held_base,
                                                 &rot, &flip, &tox, &toy);
            if (votes < 2) {
                DPRINTF("[pipe_search] %s → 变换检测不可靠 (票数=%d), 视为未匹配, 按 base 保留\n",
                        item->filepath, votes);
                item->match_filepath[0] = '\0';
                item->state = ITEM_UNCOMPRESSED;   /* 原图保留: 未压缩 */
                /* base 引用挪到锁外释放: pipe_search_put_item 内部会加
                 * g_db_mutex, 锁内调用 = 非递归锁自死锁 */
                pipe_item_t *dropped_base = item->held_base;
                item->held_base = NULL;
                settle_item_locked(item);
                g_mutex_unlock(&g_db_mutex);
                pipe_search_put_item(dropped_base);
                return 0;
            }

            item->trans_rot  = (int8_t)rot;
            item->trans_flip = (int8_t)flip;
            item->trans_ox   = tox;
            item->trans_oy   = toy;

            /* 压缩状态预判 (宽松链策略): 无损路径 (恒等变换 + DCT 对齐) 且
             * base 非有损链 → 无损压缩; 否则降级走 SIGNED_QUANT, 记有损。
             * 预判偏差 (diff 失败/反压缩) 只会向"未压缩"修正 (write 权威化) */
            int lossless_path = (rot == 0 && flip == 0 &&
                                 tox % 8 == 0 && toy % 8 == 0);
            if (lossless_path && item->held_base->state != ITEM_LOSSY)
                item->state = ITEM_LOSSLESS;
            else
                item->state = ITEM_LOSSY;

            settle_item_locked(item);
            g_mutex_unlock(&g_db_mutex);
            return 0;
        }

        if (g_hash_table_lookup(g_reload_failed, best_filepath)) {
            /* base reload 失败 (黑名单): 视为未匹配, 按 base 保留 */
            DPRINTF("[pipe_search] 匹配的 base 曾 reload 失败, 视为未匹配: %s\n",
                    best_filepath);
            item->match_filepath[0] = '\0';
            item->state = ITEM_UNCOMPRESSED;
            settle_item_locked(item);
            g_mutex_unlock(&g_db_mutex);
            return 0;
        }

        /* base 被逐出/正在 reload: cur 打回重走流水线 (不加入特征索引,
         * 待 base reload 完成后重查, 防止期间有更相似的图加入)。
         * 首个触发者额外发 BASE 请求; 后续触发者只打回 cur 自身。
         * base 未完成期间 cur 可能多轮打回, 每轮仅是队列搬运 (全程透传),
         * 数量受流水线各队列背压约束, 不会堆积爆内存。 */
        int first = (g_hash_table_lookup(g_pending_reload, best_filepath) == NULL);
        if (first)
            g_hash_table_insert(g_pending_reload, g_strdup(best_filepath), NULL);
        item->reload_state = RELOAD_CUR;
        g_recur_inflight++;
        g_mutex_unlock(&g_db_mutex);

        /* BASE 请求先入队 (FIFO 保证 base 先于 cur 被 read 处理) */
        if (first)
            send_reload_request(RELOAD_REQ_BASE, best_filepath, NULL);
        send_reload_request(RELOAD_REQ_CUR, NULL, item);

        DPRINTF("[pipe_search] %s, cur 打回重走流水线: cur=%s (base=%s)\n",
                first ? "base 已被逐出" : "base reload 进行中",
                item->filepath, best_filepath);
        return PIPE_STAGE_CONSUMED;
    }

    item->match_filepath[0] = '\0';
    item->state = ITEM_UNCOMPRESSED;
    DPRINTF("[pipe_search] 当前图: %s → 未找到可靠相似图片 (匹配特征数=%d, 阈值=%d), 作为 base 入库\n",
           item->filepath, best_count, SEARCH_MATCH_THRESHOLD);

    settle_item_locked(item);
    g_mutex_unlock(&g_db_mutex);

    return 0;
}

pipe_item_t *pipe_search_get_item(const char *filepath)
{
    if (!filepath) return NULL;

    g_mutex_lock(&g_db_mutex);
    pipe_item_t *item = (pipe_item_t *)g_hash_table_lookup(g_item_table, filepath);
    if (item) {
        item->last_access = ++g_access_counter;
        item->ref_count++;  /* 为调用者增加引用 */
        g_mutex_unlock(&g_db_mutex);
        return item;
    }
    g_mutex_unlock(&g_db_mutex);

    /* base 不在表中: reload 已改为 search 阶段打回流水线完成,
     * 正常流程下 diff 到达时 base 必已重新入库。此处返回 NULL,
     * 由 diff 按现有失败路径降级 (清空差量, 按 base 保留)。 */
    return NULL;
}

/**
 * pipe_search_take_held_base - 获取 diff 用的 base item
 *
 * 优先取 search 匹配时持有的引用 (held_base, ref_count 已++,
 * 所有权转移给调用者, 用完 pipe_search_put_item 释放);
 * 兼容路径: 无持有引用时查表。
 */
pipe_item_t *pipe_search_take_held_base(pipe_item_t *cur)
{
    if (!cur) return NULL;

    if (cur->held_base) {
        pipe_item_t *base = cur->held_base;
        cur->held_base = NULL;
        return base;
    }
    return pipe_search_get_item(cur->match_filepath);
}

void pipe_search_put_item(pipe_item_t *item)
{
    if (!item) return;
    g_mutex_lock(&g_db_mutex);
    item->ref_count--;
    if (item->ref_count <= 0) {
        /* 所有引用已释放, 销毁 item */
        pipe_item_destroy(item);
    }
    g_mutex_unlock(&g_db_mutex);
}

/**
 * pipe_search_stage_thread - search 阶段自定义线程
 *
 * 除常规 item 外还处理:
 *   - RELOAD_DRAIN_MARK: 上游 read 已耗尽正常路径 (标记不向下游传递)
 *   - 转回的 RELOAD_CUR / reload 完成的 RELOAD_BASE (process 内部分流)
 * 收尾条件: 正常路径耗尽 且 "正在 reload"集合为空 且 无在途打回 cur
 * 且 输入队列已空。满足后向 read 发 END_TOKEN, 向下游发哨兵, 线程退出。
 */
gpointer pipe_search_stage_thread(gpointer arg)
{
    pipe_thread_arg_t *ta = (pipe_thread_arg_t *)arg;
    pipeline_t *pl = ta->pl;
    int idx = ta->stage_idx;
    pipe_queue_t *in_q  = pl->queues[idx];
    pipe_queue_t *out_q = pl->queues[idx + 1];

    DPRINTF("[pipeline] 阶段 %d (search) 启动\n", idx);

    gboolean drain_seen = FALSE;
    gboolean settled    = FALSE;

    while (!settled) {
        gpointer p = pipe_queue_pop(in_q);

        if (p == PIPELINE_SENTINEL) {
            /* 防御: 仅在上游异常收尾时出现, 转发哨兵并退出 */
            fprintf(stderr, "[pipe_search] 异常收到哨兵, 提前收尾\n");
            pipe_queue_push(out_q, PIPELINE_SENTINEL);
            break;
        }

        if (p == RELOAD_DRAIN_MARK) {
            drain_seen = TRUE;
            DPRINTF("[pipe_search] 正常输入耗尽, 等待未完成的 reload 收敛\n");
        } else {
            pipe_item_t *item = (pipe_item_t *)p;
            /* per-item 计时: 只统计实际匹配/入库/打回处理, 不含空闲等待,
             * 与其他阶段的 CPU 耗时可比较 */
            uint64_t t = exp_stats_pipe_start(idx);
            int ret = pipe_search_process(item);
            exp_stats_pipe_end(idx, t);

            if (ret == PIPE_STAGE_CONSUMED) {
                /* item 所有权已转移 (打回/重载入库终止), 不 push 不释放。
                 * 注意: 转移后 pending 状态可能已清空 (如最后一个 reload
                 * 完成且无等待者), 因此 CONSUMED 同样需要做结束检查。 */
            } else {
                if (ret != 0) {
                    fprintf(stderr, "[pipeline] 阶段 %d (search) 处理失败: %s\n",
                            idx, item->filepath);
                }
                pipe_queue_push(out_q, item);
            }
        }

        /* 结束检查: 每轮循环都做。
         * 条件: 正常路径耗尽 且 无未完成 reload 且 无在途打回 cur 且 输入队列已空。
         * - 队列空: 打回重查的 cur 还可能在本队列中排队, 不可省;
         * - inflight==0: 打回的 cur 可能在 reload 请求队列或 decode→select
         *   途中, 集合与输入队列都覆盖不到, 不可省。 */
        if (drain_seen) {
            g_mutex_lock(&g_db_mutex);
            gboolean settled_now =
                (g_hash_table_size(g_pending_reload) == 0 && g_recur_inflight <= 0);
            g_mutex_unlock(&g_db_mutex);
            if (settled_now && g_async_queue_length(in_q->q) <= 0) {
                settled = TRUE;
                DPRINTF("[pipe_search] 所有 reload 已收敛, 通知 read 收尾\n");
            }
        }
    }

    if (settled) {
        /* 通知 read 可以发哨兵结束; 自己向下游发哨兵 */
        pipe_queue_push(g_reload_feedback_queue, RELOAD_END_TOKEN);
        pipe_queue_push(out_q, PIPELINE_SENTINEL);
    }

    DPRINTF("[pipeline] 阶段 %d (search) 结束\n", idx);
    return NULL;
}

void pipe_search_cleanup(void)
{
    for (int i = 0; i < NUM_FEATURES; i++) {
        if (g_feat_tables[i]) {
            g_hash_table_destroy(g_feat_tables[i]);
            g_feat_tables[i] = NULL;
        }
    }

    if (g_item_table) {
        g_hash_table_destroy(g_item_table);
        g_item_table = NULL;
    }

    if (g_feat_records) {
        g_hash_table_destroy(g_feat_records);
        g_feat_records = NULL;
    }

    if (g_pending_reload) {
        g_hash_table_destroy(g_pending_reload);   /* 集合: 仅路径字符串 key */
        g_pending_reload = NULL;
    }

    if (g_reload_failed) {
        g_hash_table_destroy(g_reload_failed);
        g_reload_failed = NULL;
    }

    g_mutex_clear(&g_db_mutex);

    DPRINTF("[pipe_search] 资源已释放 (峰值内存 %.1f GB)\n",
           (double)g_item_table_memory / (1024.0 * 1024 * 1024));
}
