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
#include "localfeat.h"
#include "search_internal.h"

/* NUM_FEATURES 个独立哈希表: 每个 feature 索引一个表 */
static GHashTable *g_feat_tables[NUM_FEATURES];

_Static_assert(FEATURE_BUCKET_MAX_LEN >= 1, "特征索引桶长上限必须 >= 1");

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
 * insert_feature - 将 feature 插入指定哈希表 (受 FEATURE_BUCKET_MAX_LEN 限制)
 *
 * 桶长上限: 同一特征值下的图片列表长度达到 FEATURE_BUCKET_MAX_LEN 后,
 * **不再向该桶添加新图片**。这类特征值已被大量图片共享 (aHash 对亮度缩放
 * 不变, 平滑/渐变/背景只产生少数几种通用位图), 已无区分度——对桶内每张图
 * 只均匀贡献 1 票 (噪声), 却让每次投票的代价随数据集线性增长。丢弃插入后
 * 投票代价上界 = NUM_FEATURES × FEATURE_BUCKET_MAX_LEN, 与数据集规模解耦;
 * 保留先到先得, 结果确定。
 *
 * 使用 steal 先取出旧条目 (不触发 destroy), 避免与 new_full 的 value_destroy
 * 冲突; steal 后手动释放旧 key, 防止内存泄漏。
 */
static void insert_feature(GHashTable *feat_table,
                           const feature_t *feat,
                           const char *filepath)
{
    feature_t *key = g_new(feature_t, 1);
    *key = *feat;

    GList *existing = g_hash_table_lookup(feat_table, key);
    if (existing) {
        /* 数到上限即止 (桶长已被上限约束, 代价 O(FEATURE_BUCKET_MAX_LEN)) */
        guint n = 0;
        for (GList *l = existing; l; l = l->next) {
            if (++n >= FEATURE_BUCKET_MAX_LEN) break;
        }
        if (n >= FEATURE_BUCKET_MAX_LEN) {
            g_free(key);   /* key 未入库, 手动释放 (value 侧不动) */
            return;
        }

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
                             GHashTable *match_counter,
                             uint64_t *scanned)
{
    GList *filepaths = g_hash_table_lookup(feat_table, feat);
    for (GList *l = filepaths; l; l = l->next) {
        const char *fp = (const char *)l->data;
        (*scanned)++;   /* 投票规模统计: 累计扫过的桶条目数 */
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

gboolean search_candidate_better(const base_quality_info_t *a,
                                 const base_quality_info_t *b)
{
    /* 1. 链纯度: 无损(0) 优于 有损(1) (最高优先级: 保证 DCT_SUB
     *    无损链的可用性) */
    if (a->state != b->state)
        return a->state < b->state;
    /* 2. 差量链层数 (§7.7): 低者优——有损链的损失放大与恢复端递归
     *    代价都随层数增长, 同状态候选间先保证链最短 */
    if (a->chain_depth != b->chain_depth)
        return a->chain_depth < b->chain_depth;
    /* 3. 质量: 亮度量化表总和越小 = 量化越轻 = 质量越高
     *    (差量方向不对称——高质量 base 的差量 ≈ 量化噪声 (高度可压),
     *    低质量 base 的差量 ≈ 全部高频细节 (接近反压缩临界), §7.9) */
    if (a->lum_quant_sum != b->lum_quant_sum)
        return a->lum_quant_sum < b->lum_quant_sum;
    /* 4. 尺寸: Y 像素面积 (w×h) 越大越优先 (裁剪场景下大 base
     *    覆盖冗余更大); 不用文件字节数, 它混入压缩质量因素 */
    if (a->pixel_count != b->pixel_count)
        return a->pixel_count > b->pixel_count;
    return FALSE;   /* 全部相等: 保持先到先得 */
}

/**
 * pixel_area - Y 像素尺寸 (width × height); 无像素数据返回 0
 */
static uint64_t pixel_area(const image_t *img)
{
    return img ? (uint64_t)img->width * (uint64_t)img->height : 0;
}

/**
 * item_pixel_count - base 优选的 Y 像素面积 (尺寸 tie-break 依据)
 *
 * 有像素图取 Y 平面宽×高; 不解码像素的方法 (IMDEDUP) 取 dct_decode
 * 阶段按 SOF 尺寸预填的 pixel_count——两者同源 (均为 SOF 尺寸)。
 * 否则无像素方法的面积恒为 0, 尺寸级比较退化为恒相等 (先到先得)。
 */
static uint64_t item_pixel_count(const pipe_item_t *item)
{
    if (item->image)
        return pixel_area(item->image);
    return item->pixel_count;
}

/**
 * lookup_candidate_info - 取候选者的优选比较信息 (要求持锁)
 * 优先取表中 item 的实时值 (state 经 write 权威化); item 已被 LRU
 * 逐出时回退常驻特征副本 (state 为 search 预判态, 偏差只会"更无损")。
 * 返回 FALSE = 两处均无 (异常), 调用方按最差处理。
 */
static gboolean lookup_candidate_info(const char *filepath,
                                      base_quality_info_t *out)
{
    const pipe_item_t *item = search_item_table_find(filepath);
    if (item) {
        out->state = item->state;
        out->chain_depth = item->chain_depth;
        out->lum_quant_sum = item->lum_quant_sum;
        out->pixel_count = item_pixel_count(item);
        return TRUE;
    }

    const item_feature_record_t *rec =
        (const item_feature_record_t *)g_hash_table_lookup(g_feat_records, filepath);
    if (rec) {
        out->state = rec->state;
        out->chain_depth = rec->chain_depth;
        out->lum_quant_sum = rec->lum_quant_sum;
        out->pixel_count = rec->pixel_count;
        return TRUE;
    }
    return FALSE;
}

int search_index_vote_best(const pipe_item_t *item,
                           char *best_filepath, size_t best_size)
{
    best_filepath[0] = '\0';

    uint64_t scanned = 0;

    GHashTable *match_counter = g_hash_table_new_full(
        g_str_hash, g_str_equal,
        g_free,          /* key destroy: g_strdup 的字符串 */
        free_int_value   /* value destroy: g_new(int) */
    );

    /* 每个 feature 在其对应的哈希表中匹配 (排除自身) */
    for (int i = 0; i < NUM_FEATURES; i++) {
        lookup_and_count(g_feat_tables[i], &item->features[i],
                         item->filepath, match_counter, &scanned);
    }

    /* 投票规模统计: 扫到的桶条目总数与候选数直接反映索引膨胀程度
     * (索引永不逐出; 链条越深 → 被 publish 的图越多 → 代价越高) */
    uint64_t cand = (uint64_t)g_hash_table_size(match_counter);
    g_exp_stats.vote_bucket_total += scanned;
    g_exp_stats.vote_cand_total   += cand;
    if (scanned > g_exp_stats.vote_bucket_max) g_exp_stats.vote_bucket_max = scanned;
    if (cand    > g_exp_stats.vote_cand_max)   g_exp_stats.vote_cand_max   = cand;
    g_exp_stats.vote_count++;

    /* 第一遍: 找最高票数 */
    int best_count = 0;
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, match_counter);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        int cnt = *(int *)value;
        if (cnt > best_count)
            best_count = cnt;
    }

    /* 第二遍: 最高票并列者中按 (无损 > 低层数 > 高质量 > 大尺寸)
     * tie-break 选优。先到者保底填入 (信息缺失时保持确定性),
     * 后续更优者覆盖。 */
    gboolean have_best = FALSE;
    base_quality_info_t best_q = { ITEM_LOSSY, CHAIN_MAX_DEPTH, UINT64_MAX, 0 };

    g_hash_table_iter_init(&iter, match_counter);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        if (*(int *)value != best_count)
            continue;
        const char *fp = (const char *)key;
        if (!have_best) {
            strncpy(best_filepath, fp, best_size - 1);
            best_filepath[best_size - 1] = '\0';
            lookup_candidate_info(fp, &best_q);   /* 失败则按最差值参与比较 */
            have_best = TRUE;
            continue;
        }
        base_quality_info_t q;
        if (lookup_candidate_info(fp, &q) &&
            search_candidate_better(&q, &best_q)) {
            best_q = q;
            strncpy(best_filepath, fp, best_size - 1);
            best_filepath[best_size - 1] = '\0';
        }
    }

    g_hash_table_destroy(match_counter);
    return best_count;
}

void search_index_publish(pipe_item_t *item)
{
#if DEBUG_PRINTF
    /* [DBG] publish 前检测桶中是否已有本 filepath (重复 publish 检测)。
     * 该检查是 O(桶长) 全链表扫描且被调用在锁内, 仅调试构建保留 */
    for (int i = 0; i < NUM_FEATURES; i++) {
        GList *l = (GList *)g_hash_table_lookup(g_feat_tables[i], &item->features[i]);
        for (; l; l = l->next) {
            if (strcmp((const char *)l->data, item->filepath) == 0) {
                fprintf(stderr, "[DBG-DUPPUB] table=%d fp=%s\n",
                        i, item->filepath);
                break;
            }
        }
    }
#endif

    /* 将当前图片的特征分别加入对应的哈希表 */
    for (int i = 0; i < NUM_FEATURES; i++) {
        insert_feature(g_feat_tables[i], &item->features[i], item->filepath);
    }

    /* 保存特征副本 (常驻, 永不逐出): reload 恢复 item 特征字段 +
     * 并列候选 tie-break 比较用。
     * 副本已存在时 (reload/交换后的重 publish) 继承其 child_count——
     * 该计数是永不回退的引用痕迹, 重入库不得清零 (§7.9)。 */
    item_feature_record_t *old =
        (item_feature_record_t *)g_hash_table_lookup(g_feat_records, item->filepath);
    uint32_t child_count = old ? old->child_count : 0;

    item_feature_record_t *rec = g_new(item_feature_record_t, 1);
    memcpy(rec->features, item->features, sizeof(rec->features));
    memcpy(rec->feat_x,   item->feat_x,   sizeof(rec->feat_x));
    memcpy(rec->feat_y,   item->feat_y,   sizeof(rec->feat_y));
    rec->state = item->state;
    rec->chain_depth = item->chain_depth;
    rec->base_jpegls = item->base_jpegls;
    rec->lum_quant_sum = item->lum_quant_sum;
    rec->pixel_count = item_pixel_count(item);
    rec->width  = item->image ? item->image->width  : 0;
    rec->height = item->image ? item->image->height : 0;
    rec->child_count = child_count;
    g_hash_table_insert(g_feat_records, g_strdup(item->filepath), rec);

    /* 局部特征基线: worker 侧检索索引与哈希索引同生命周期地维护可见性
     * (非 localfeat 方法为空操作)。PUBLISH 只做 32 条向量入库, 锁内代价可忽略。 */
    if (localfeat_enabled())
        localfeat_publish(item->filepath);
}

/**
 * feature_bucket_remove - 从单个索引表中移除 filepath 的特征条目
 * steal 模式保留原 key 指针 (与 insert_feature 的 steal 模式一致):
 * 桶非空则原 key 重插, 桶空则释放 key。
 */
static void feature_bucket_remove(GHashTable *feat_table,
                                  const feature_t *feat,
                                  const char *filepath)
{
    GList *filepaths = (GList *)g_hash_table_lookup(feat_table, feat);
    if (!filepaths) return;

    for (GList *l = filepaths; l; l = l->next) {
        if (strcmp((const char *)l->data, filepath) == 0) {
            g_free(l->data);
            filepaths = g_list_delete_link(filepaths, l);
            break;
        }
    }

    gpointer old_key = NULL;
    g_hash_table_lookup_extended(feat_table, feat, &old_key, NULL);
    g_hash_table_steal(feat_table, feat);
    if (filepaths) {
        g_hash_table_insert(feat_table, old_key, filepaths);
    } else {
        g_free(old_key);   /* 空桶: 释放 key */
    }
}

void search_index_remove(pipe_item_t *item)
{
#if DEBUG_PRINTF
    /* [DBG] remove 前取副本特征快照 (publish 时的特征); 仅调试构建保留 */
    item_feature_record_t *rec_dbg =
        (item_feature_record_t *)g_hash_table_lookup(g_feat_records, item->filepath);
    feature_t snap_dbg[NUM_FEATURES];
    int have_snap = 0;
    if (rec_dbg) {
        memcpy(snap_dbg, rec_dbg->features, sizeof(snap_dbg));
        have_snap = 1;
    }
#endif

    for (int i = 0; i < NUM_FEATURES; i++) {
        feature_bucket_remove(g_feat_tables[i], &item->features[i],
                              item->filepath);
    }
    g_hash_table_remove(g_feat_records, item->filepath);
    if (localfeat_enabled())
        localfeat_unpublish(item->filepath);

#if DEBUG_PRINTF
    /* [DBG] 用副本快照特征查 16 表残留 (remove 后不应再有本 filepath) */
    if (have_snap) {
        for (int i = 0; i < NUM_FEATURES; i++) {
            GList *l = (GList *)g_hash_table_lookup(g_feat_tables[i], &snap_dbg[i]);
            for (; l; l = l->next) {
                if (strcmp((const char *)l->data, item->filepath) == 0) {
                    fprintf(stderr, "[DBG-RESIDUE] table=%d fp=%s\n",
                            i, item->filepath);
                    break;
                }
            }
        }
    } else {
        fprintf(stderr, "[DBG-NOREC] %s\n", item->filepath);
    }
#endif
}

/* ============================================================
 *  子代引用计数 (角色交换安全门, §7.9)
 * ============================================================ */

void search_index_child_count_inc(const char *filepath)
{
    item_feature_record_t *rec =
        (item_feature_record_t *)g_hash_table_lookup(g_feat_records, filepath);
    /* 副本必然存在 (能被匹配到的图必然已 publish); 防御性忽略 */
    if (rec && rec->child_count < UINT32_MAX)
        rec->child_count++;
}

uint32_t search_index_child_count_get(const char *filepath)
{
    item_feature_record_t *rec =
        (item_feature_record_t *)g_hash_table_lookup(g_feat_records, filepath);
    /* 副本缺失按"已被引用"最保守处理 (阻止交换) */
    return rec ? rec->child_count : UINT32_MAX;
}

gboolean search_index_record_restore(pipe_item_t *item)
{
    item_feature_record_t *rec = g_hash_table_lookup(g_feat_records, item->filepath);
    if (!rec) return FALSE;

    memcpy(item->features, rec->features, sizeof(item->features));
    memcpy(item->feat_x,   rec->feat_x,   sizeof(item->feat_x));
    memcpy(item->feat_y,   rec->feat_y,   sizeof(item->feat_y));
    item->state = rec->state;
    item->chain_depth = rec->chain_depth;
    /* jpegls base 标志随 state 一并恢复: reload 回来的 base 表项像素
     * 为 .jls 重建的恢复像素 (image=恢复, dct=原系数双参考), 角色交换
     * 安全门依赖本标志将其排除 */
    item->base_jpegls = rec->base_jpegls;
    return TRUE;
}

const item_feature_record_t *search_index_record_find(const char *filepath)
{
    return (const item_feature_record_t *)g_hash_table_lookup(g_feat_records,
                                                              filepath);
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

/* ============================================================
 *  write 阶段差量链回调 (§7.7; pipe_write.c 调用, 内部自行加锁)
 * ============================================================ */

/**
 * search_write_fallback_publish - 放弃压缩 → 层数权威化为 1 + 回退入库
 *
 * write 阶段放弃压缩 (反压缩/无差量) 的图实际是未压缩原图 = 第 1 层:
 *   - 原为第 M 层 (search 阶段未入索引/未入表): 以第 1 层身份补入特征
 *     索引 + 常驻特征副本 + g_item_table (ref_count=2, write 末尾
 *     release 后归 1), 重新获得被当作 base 的资格——它此前从未进过
 *     索引, 不存在引用它的图, 补入是干净的;
 *   - 原层数 < M (search 阶段已入库): 仅同步 item 与常驻副本的层数,
 *     并把副本 state 权威化为未压缩 (供给 tie-break 与 reload 恢复)。
 *
 * 层数回退不回溯传播: 以本图为 base 的子代层数由其各自 write 阶段的
 * "base 非 cmp → 层数=2" 修正, 孙代不纠 (已知缺陷, 见文档 §7.7)。
 */
void search_write_fallback_publish(pipe_item_t *item)
{
    if (!item) return;

    g_mutex_lock(&g_search_mutex);

    gboolean was_unindexed = (item->chain_depth >= CHAIN_MAX_DEPTH);
    item->chain_depth = 1;

    if (was_unindexed) {
        search_index_publish(item);
        search_item_table_store(item);
        DPRINTF("[pipe_write] 放弃压缩的最高层图回退为第 1 层, 补入索引: %s\n",
                item->filepath);
    } else {
        item_feature_record_t *rec =
            (item_feature_record_t *)g_hash_table_lookup(g_feat_records,
                                                         item->filepath);
        if (rec) {
            rec->chain_depth = 1;
            rec->state = ITEM_LOSSLESS;
        }
    }

    g_mutex_unlock(&g_search_mutex);
}

/**
 * search_write_try_abandon - write 阶段反压缩放弃的锁内仲裁 (闭环差量)
 *
 * 放弃压缩 ⟺ 该图最终形态为原图 (无 cmp), 解码端按 jpg 重建 = 原图。
 * 闭环差量下, 以它为 base 的子代其差量参考可能是本图的解码端重建
 * (probe 捕获 base->recon_y) —— 重建 ≠ 原图, 放弃会让子代参考与解码端
 * 不一致。因此 LOSSY 项的放弃以「无任何子代引用过」为前提:
 * child_count == 0 (子代 settle 锁内计数, 永不回退, 与放弃判定同锁
 * 串行化) 才允许放弃; 否则必须写 cmp (state 保持 LOSSY, 重建与码流
 * 一致)。DCT_SUB/无损项放弃无害 (解码端像素 = 原图), 不门控。
 *
 * 权威化 (state → LOSSLESS) 在锁内完成, 与子代 probe 的捕获读互斥;
 * fallback_publish 的副作用 (层数权威化 + 第 M 层回退补入库) 内部
 * 自行加锁, 由调用方在本函数返回 TRUE 后执行。
 *
 * 返回: TRUE = 允许放弃 (state 已权威化, 调用方执行 fallback_publish
 * 并释放 recon_y); FALSE = 子代引用存在, 必须写 cmp。
 */
gboolean search_write_try_abandon(pipe_item_t *item)
{
    if (!item) return FALSE;

    g_mutex_lock(&g_search_mutex);

    if (item->state == ITEM_LOSSY &&
        search_index_child_count_get(item->filepath) != 0) {
        /* 有子代捕获过本图重建参考: 放弃会使其差量参考 (重建) 与
         * 解码端 (jpg 原图) 脱节 → 否决, 强制写 cmp */
        g_exp_stats.abandon_blocked++;
        g_mutex_unlock(&g_search_mutex);
        DPRINTF("[pipe_search] 放弃被否决 (子代引用重建参考, 强制写 cmp): %s\n",
                item->filepath);
        return FALSE;
    }

    item->state = ITEM_LOSSLESS;   /* write 权威化 (锁内, 与 probe 捕获互斥) */
    g_mutex_unlock(&g_search_mutex);
    return TRUE;
}

/**
 * search_write_fix_depth - base 回退为未压缩时权威化自身层数 (§7.7)
 *
 * write 阶段判定 base 未写成 cmp (保留原图 = 第 1 层) → 自身真实层数
 * 必为 2; 记录层数不为 2 说明 base 是回退图 (search 时记录的是回退前
 * 的层数), 权威化为 depth (2)。同步常驻副本 (若存在; 第 M 层图无副本)。
 * 只改小不回溯: 以本图为 base 的子代层数不再修正 (已知缺陷, 见文档 §7.7)。
 */
void search_write_fix_depth(pipe_item_t *item, int depth)
{
    if (!item) return;

    g_mutex_lock(&g_search_mutex);

    if (item->chain_depth != depth) {
        DPRINTF("[pipe_write] base 已回退为未压缩, 层数修正 %d → %d: %s\n",
                item->chain_depth, depth, item->filepath);
        item->chain_depth = depth;
        item_feature_record_t *rec =
            (item_feature_record_t *)g_hash_table_lookup(g_feat_records,
                                                         item->filepath);
        if (rec)
            rec->chain_depth = depth;
    }

    g_mutex_unlock(&g_search_mutex);
}
