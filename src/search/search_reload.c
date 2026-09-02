/**
 * search_reload.c - search 模块: reload 打回机制
 *
 * 场景边界 (设计决策): 匹配/压缩仅支持单次运行——特征索引不持久化,
 * 运行内 jpg 永不删除, 故 reload 的重读目标 (输入 jpg) 在运行内必然
 * 存在; 跨运行匹配与"从 cmp 递归 reload"明确不做。本机制只需面对
 * 运行内的 LRU 逐出。
 *
 * cur 匹配到的 base 已被逐出时, 不就地重读文件, 而是打回流水线头部重载:
 *   1. 首个触发者: 发 BASE 请求 (base 路径), 并把自己作为 CUR 请求打回;
 *      后续触发者 (base 正在 reload): 只把自己作为 CUR 请求打回。
 *   2. read 优先消费 reload 请求: BASE 生成 RELOAD_BASE item 重读文件
 *      (走正常解码管道, 跳过特征计算), CUR 为 RELOAD_CUR item 原样透传。
 *   3. 打回的 cur 回到 search 重新查索引 (防止 reload 期间有更相似的图
 *      加入索引); base 未完成则再次打回, 完成则正常入库——打回的 cur
 *      在 base 重查成功前不加入特征索引。
 *   4. base 到达 search: 从常驻特征副本恢复特征字段、重新入 g_item_table
 *      后终止流转。reload 失败 (文件丢失/解码失败) 的 base 进黑名单,
 *      命中黑名单的匹配视为未匹配, 自动收敛。
 *   5. 在途打回计数 (g_recur_inflight) 保证收尾同步: 正常路径耗尽且
 *      所有 reload 收敛后, search 才通知 read 结束。
 */
#include <stdio.h>
#include <string.h>
#include "image_dedup.h"
#include "search_internal.h"

/* 正在 reload 的 base 路径集合 (仅字符串 key, 无 value)。
 * base 请求发出时加入, base 回到 search 重新入库 (或失败拉黑) 时移除。
 * 命中集合 = base 尚未完成 reload, 匹配它的 cur 打回 (不发新 BASE 请求)。 */
static GHashTable *g_pending_reload = NULL;

/* reload 失败黑名单 (文件丢失/解码失败):
 * 命中者匹配时视为不存在, 避免反复触发必然失败的 reload。 */
static GHashTable *g_reload_failed  = NULL;

/* 打回在途的 cur 计数 (位于 reload 反馈队列或 decode→select 途中)。
 * 收敛条件之一: 归零, 否则这些 cur 回到 search 时无人处理而丢失。
 * 由 g_search_mutex 保护。 */
static gint g_recur_inflight = 0;

/* ============================================================
 *  模块接口
 * ============================================================ */

int search_reload_init(void)
{
    /* reload 打回机制状态 (集合: key=g_strdup 路径, value=NULL) */
    g_pending_reload = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_reload_failed  = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (!g_pending_reload || !g_reload_failed) {
        fprintf(stderr, "[pipe_search] GHashTable 创建失败 (reload 状态)\n");
        return -1;
    }

    g_recur_inflight = 0;
    return 0;
}

void search_reload_cleanup(void)
{
    if (g_pending_reload) {
        g_hash_table_destroy(g_pending_reload);   /* 集合: 仅路径字符串 key */
        g_pending_reload = NULL;
    }

    if (g_reload_failed) {
        g_hash_table_destroy(g_reload_failed);
        g_reload_failed = NULL;
    }
}

gboolean search_reload_base_failed(const char *filepath)
{
    return g_hash_table_lookup(g_reload_failed, filepath) != NULL;
}

gboolean search_reload_kick_cur(pipe_item_t *cur, const char *base_filepath)
{
    gboolean first = (g_hash_table_lookup(g_pending_reload, base_filepath) == NULL);
    if (first)
        g_hash_table_insert(g_pending_reload, g_strdup(base_filepath), NULL);
    cur->reload_state = RELOAD_CUR;
    g_recur_inflight++;
    return first;
}

void search_reload_kick_rematch(pipe_item_t *cur)
{
    cur->reload_state = RELOAD_CUR;
    g_recur_inflight++;
}

void search_reload_send_request(int type, const char *base_filepath,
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
    /* 反馈队列容量远大于流水线在途 item 总量 (见 RELOAD_QUEUE_LIMIT),
     * push 不会阻塞, 不构成 search(消费正向)/read(生产正向) 的环死锁 */
    pipe_queue_push(g_reload_feedback_queue, req);
}

gboolean search_reload_settled(void)
{
    return g_hash_table_size(g_pending_reload) == 0 && g_recur_inflight <= 0;
}

void search_reload_inflight_dec(void)
{
    g_recur_inflight--;
}

/**
 * search_reload_handle_base - RELOAD_BASE 分支: base reload 完成
 *
 * base 经 read 重读 + decode 解码后回到 search 阶段:
 * 1. 从"正在 reload"集合移除 (等待它的 cur 会自行打回重查并命中)
 * 2. 恢复特征字段 (diff 检测依赖), 重新入 g_item_table
 * 3. 本 item 终止流转 (不进入 diff/compress/write)
 */
int search_reload_handle_base(pipe_item_t *item)
{
    g_mutex_lock(&g_search_mutex);

    /* 从"正在 reload"集合移除 */
    g_hash_table_remove(g_pending_reload, item->filepath);

    if (!item->dct) {
        /* reload 失败 (文件丢失/解码失败): 拉黑。
         * 打回重查的 cur 会再次匹配到它 → 命中黑名单 → 视为未匹配,
         * 自动收敛, 避免反复触发必然失败的 reload。 */
        fprintf(stderr, "[pipe_search] base reload 失败, 拉黑: %s\n",
                item->filepath);
        g_hash_table_insert(g_reload_failed, g_strdup(item->filepath), NULL);
        g_mutex_unlock(&g_search_mutex);
        pipe_item_destroy(item);   /* 未入表, 直接销毁 */
        return PIPE_STAGE_CONSUMED;
    }

    /* 恢复特征字段 (查常驻 g_feat_records; diff 的偏移/变换检测依赖,
     * 不恢复则 calloc 全零 → 检测失败 → 误按 base 保留) */
    if (!search_index_record_restore(item)) {
        fprintf(stderr, "[pipe_search] base reload: 特征副本缺失: %s\n",
                item->filepath);
        /* 防御 (§7.7): 层数缺失按最高层处理——保持"记录层数 ≥ 真实
         * 层数"的上界性质, 防止链长突破 M (calloc 的 0 会被当成第 1 层,
         * 其子代层数被低估) */
        item->chain_depth = CHAIN_MAX_DEPTH;
    }

    /* 重新入表 (ref_count=2, 计内存, 超限则 LRU 逐出) */
    search_item_table_store(item);

    g_mutex_unlock(&g_search_mutex);

    /* 释放 pipeline 持有的引用 (表仍持有 1, 供 diff 使用/LRU 管理) */
    search_item_table_release(item);

    DPRINTF("[pipe_search] base reload 完成并重新入库: %s\n", item->filepath);
    return PIPE_STAGE_CONSUMED;
}
