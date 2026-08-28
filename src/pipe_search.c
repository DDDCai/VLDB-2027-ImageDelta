/**
 * pipe_search.c - Pipe 4: 搜索相似图片
 *
 * 使用 NUM_FEATURES 个独立哈希表, 每个 feature 索引一个表
 *
 * 使用 g_item_table (filepath → pipe_item_t*) 保存已处理图像
 * 供 pipe_diff 直接获取 base 图像像素, 避免重新读取解码
 *
 * 搜索时: 每个 feature 在其对应的哈希表中独立匹配,
 * 统计每个 filepath 在所有匹配结果中出现的次数, 选出现次数最多的作为 base
 *
 * 内存管理:
 *   g_item_table 占用内存受 ITEM_TABLE_MAX_MEMORY 限制,
 *   超限时逐出最近最少访问的 50% item。
 *   被逐出的 item 若后续被引用, 则从原始文件重新读取解码。
 *   使用引用计数 (ref_count) 防止正在使用的 item 被销毁。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>
#include "image_dedup.h"
#include "common/image_utils.h"

/* NUM_FEATURES 个独立哈希表: 每个 feature 索引一个表 */
static GHashTable *g_feat_tables[NUM_FEATURES];  /* 每个 feature 独立索引 */

/* 已处理图像索引: filepath → pipe_item_t* (保留 image 供 diff 使用) */
static GHashTable *g_item_table;
static GMutex      g_db_mutex;

/* 内存跟踪与 LRU */
static gint64  g_item_table_memory = 0;   /* g_item_table 中 item 占用内存总量 */
static gint64  g_access_counter    = 0;   /* 单调递增访问计数器 */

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
 *  从文件重新加载被逐出的 item
 * ============================================================ */

/*
 * 运行时判断是否需要像素解码
 * 当 diff_need_pixel 为真时, 重新加载 item 需要解码像素
 */

/**
 * reload_item_from_file - 从原始文件重新读取并解码, 构造 pipe_item_t
 *
 * 当 pipe_diff 需要的 base item 已被逐出时调用。
 * 不持有 g_db_mutex (避免在 I/O + 解码期间阻塞其他线程)。
 */
static pipe_item_t *reload_item_from_file(const char *filepath)
{
    const method_desc_t *m = method_get_current();
    int need_pixel = (m && (m->need_pixel_decode || m->diff_need_pixel));

    /* 1. 读取文件 */
    FILE *fp = fopen(filepath, "rb");
    if (!fp) {
        fprintf(stderr, "[pipe_search] 重新加载失败, 无法打开: %s\n", filepath);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    long file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (file_size <= 0) {
        fclose(fp);
        return NULL;
    }
    uint8_t *data = g_malloc((size_t)file_size);
    if (!data) { fclose(fp); return NULL; }
    size_t nread = fread(data, 1, (size_t)file_size, fp);
    fclose(fp);
    if ((long)nread != file_size) {
        g_free(data);
        return NULL;
    }

    /* 2. 构造 pipe_item_t */
    pipe_item_t *item = pipe_item_create();
    if (!item) { g_free(data); return NULL; }
    strncpy(item->filepath, filepath, MAX_PATH_LEN - 1);
    item->raw_data = data;
    item->raw_size = nread;

    /* 3. 解码 DCT 系数 */
    {
        struct jpeg_decompress_struct cinfo;
        struct jpeg_error_mgr jerr;
        cinfo.err = jpeg_std_error(&jerr);
        jpeg_create_decompress(&cinfo);
        jpeg_mem_src(&cinfo, data, nread);

        if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
            fprintf(stderr, "[pipe_search] 重新加载: JPEG 头部读取失败: %s\n", filepath);
            jpeg_destroy_decompress(&cinfo);
            pipe_item_destroy(item);
            return NULL;
        }

        /* 提取 JPEG 头部 */
        jpeg_extract_head(data, nread, &item->jpeg_head, &item->jpeg_head_len);

        /* 3+4. 单次熵解码: 同时得到 DCT 系数与像素 (如需要) */
        if (jpeg_decode_dct_and_pixels(&cinfo, &item->dct,
                                       need_pixel ? &item->image : NULL) != 0) {
            fprintf(stderr, "[pipe_search] 重新加载: 解码失败: %s\n", filepath);
            jpeg_destroy_decompress(&cinfo);
            pipe_item_destroy(item);
            return NULL;
        }

        jpeg_finish_decompress(&cinfo);
        jpeg_destroy_decompress(&cinfo);
    }

    /* 5. 释放原始文件数据 */
    g_free(item->raw_data);
    item->raw_data = NULL;
    item->raw_size = 0;

    /* 6. 恢复特征副本 (查常驻 g_feat_records, 与 g_feat_tables 同生命周期、
     * 永不逐出)。diff 的偏移/变换检测依赖 base item 上的特征字段,
     * 不恢复则 calloc 全零 → 检测失败 → 误按 base 保留。 */
    g_mutex_lock(&g_db_mutex);
    {
        item_feature_record_t *rec = g_hash_table_lookup(g_feat_records, filepath);
        if (rec) {
            memcpy(item->features, rec->features, sizeof(item->features));
            memcpy(item->feat_x,   rec->feat_x,   sizeof(item->feat_x));
            memcpy(item->feat_y,   rec->feat_y,   sizeof(item->feat_y));
        } else {
            fprintf(stderr, "[pipe_search] 重新加载: 特征副本缺失: %s\n", filepath);
        }
    }
    g_mutex_unlock(&g_db_mutex);

    DPRINTF("[pipe_search] 已从文件重新加载: %s\n", filepath);
    return item;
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

    if (!g_feat_tables[0] || !g_item_table || !g_feat_records) {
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

int pipe_search_process(pipe_item_t *item)
{
    if (!item) return -1;

    g_mutex_lock(&g_db_mutex);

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
    } else {
        item->match_filepath[0] = '\0';
        DPRINTF("[pipe_search] 当前图: %s → 未找到可靠相似图片 (匹配特征数=%d, 阈值=%d), 作为 base 入库\n",
               item->filepath, best_count, SEARCH_MATCH_THRESHOLD);
    }

    /* 将当前图片的特征分别加入对应的哈希表 */
    for (int i = 0; i < NUM_FEATURES; i++) {
        insert_feature(g_feat_tables[i], &item->features[i], item->filepath);
    }

    /* 保存特征副本 (常驻, 永不逐出): reload 恢复 item 特征字段用 */
    item_feature_record_t *rec = g_new(item_feature_record_t, 1);
    memcpy(rec->features, item->features, sizeof(rec->features));
    memcpy(rec->feat_x,   item->feat_x,   sizeof(rec->feat_x));
    memcpy(rec->feat_y,   item->feat_y,   sizeof(rec->feat_y));
    g_hash_table_insert(g_feat_records, g_strdup(item->filepath), rec);

    /* 将当前 item 存入 g_item_table (保留 image 供后续 diff 使用) */
    item->ref_count = 2;  /* 1 = g_item_table 持有, 1 = pipeline 持有 (write 阶段释放) */
    item->last_access = ++g_access_counter;
    size_t mem = pipe_item_estimate_memory(item);
    g_hash_table_insert(g_item_table, g_strdup(item->filepath), item);
    g_item_table_memory += (gint64)mem;

    /* 检查内存上限, 超限则逐出 */
    check_and_evict();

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

    /* Item 已被逐出, 从文件重新加载 */
    item = reload_item_from_file(filepath);
    if (!item) return NULL;

    g_mutex_lock(&g_db_mutex);
    /* 检查是否有其他线程已经先完成了重新加载 */
    pipe_item_t *existing = g_hash_table_lookup(g_item_table, filepath);
    if (existing) {
        /* 另一个线程抢先完成, 丢弃我们的重新加载结果 */
        pipe_item_destroy(item);
        existing->last_access = ++g_access_counter;
        existing->ref_count++;  /* 为调用者增加引用 */
        g_mutex_unlock(&g_db_mutex);
        return existing;
    }

    /* 插入重新加载的 item */
    item->last_access = ++g_access_counter;
    item->ref_count = 2;  /* 1 for table + 1 for caller */
    size_t mem = pipe_item_estimate_memory(item);
    g_hash_table_insert(g_item_table, g_strdup(item->filepath), item);
    g_item_table_memory += (gint64)mem;

    /* 重新加载后也可能超限, 检查一下 */
    check_and_evict();

    g_mutex_unlock(&g_db_mutex);
    return item;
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

    g_mutex_clear(&g_db_mutex);

    DPRINTF("[pipe_search] 资源已释放 (峰值内存 %.1f GB)\n",
           (double)g_item_table_memory / (1024.0 * 1024 * 1024));
}
