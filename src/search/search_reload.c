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
#include "common/jxl_codec.h"
#include "common/jpegls_codec.h"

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
 * base_rel_path - item 的 base 产物相对路径推导 (剥 input_dir 前缀 +
 * 去扩展名), 供 cmp/jls 重建定位共用 (locate_base_cmp 同款规则)
 */
static void base_rel_path(const pipe_item_t *item, char *rel, size_t cap)
{
    snprintf(rel, cap, "%s", item->filepath);
    if (g_pipeline_input_dir) {
        size_t ilen = strlen(g_pipeline_input_dir);
        if (strncmp(item->filepath, g_pipeline_input_dir, ilen) == 0) {
            const char *p = item->filepath + ilen;
            while (*p == '/') p++;
            snprintf(rel, cap, "%s", p);
        }
    }
    size_t rlen = strlen(rel);
    const char *dot = strrchr(rel, '.');
    if (dot && (strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0))
        rlen = (size_t)(dot - rel);
    if (rlen >= cap) rlen = cap - 1;
    rel[rlen] = '\0';
}

/**
 * reload_rebuild_recon - reload 回来的 LOSSY base 重建解码端一致 Y
 *
 * reload 的 base 是全新 jpg 解码 (原图)。闭环差量下, 常驻副本 state 为
 * LOSSY ⟹ 本图 write 已完成且写成 cmp (放弃时 fallback_publish 已把
 * 副本权威化为 LOSSLESS; 能被 reload 说明曾被逐出 ⟹ write 已完成) ⟹
 * 解码端像素 = cmp 恢复产物 ≠ 原图。此处按 pipe_write 的落盘约定定位
 * cmp, 经 restore_cmp_y_plane (恢复端同代码路径) 取回重建 Y 并**替换**
 * item->image->data (宽高不变, y_only 语义保持), 使子代捕获的参考与
 * 未逐出时 (recon_y) 逐位一致。
 *
 * 失败 (cmp 缺失/恢复失败/维度不匹配): 保留原图并告警计数——该图
 * 退化为原图参考 (开环, 子代误差至多叠加本图单层量化误差)。
 *
 * 锁外执行 (文件 IO + 递归恢复, 耗时); base 此刻仍 在 pending 集合,
 * 打回的 cur 会持续等待, 无并发风险。
 */
static void reload_rebuild_recon(pipe_item_t *item)
{
    if (!item->image || !g_pipeline_output_dir) return;

    /* rel: filepath 剥 g_pipeline_input_dir 前缀 (locate_base_cmp 同款) */
    char rel[MAX_PATH_LEN];
    base_rel_path(item, rel, sizeof(rel));

    char cmp_path[MAX_PATH_LEN * 2];
    int n = snprintf(cmp_path, sizeof(cmp_path), "%s/%s.cmp",
                     g_pipeline_output_dir, rel);
    if (n < 0 || (size_t)n >= sizeof(cmp_path)) return;

    uint64_t t0 = g_get_monotonic_time();
    uint8_t *recon = NULL;
    int rw = 0, rh = 0;
    int rc = restore_cmp_y_plane(cmp_path, g_pipeline_output_dir,
                                 &recon, &rw, &rh);
    g_exp_stats.reload_recon_us += g_get_monotonic_time() - t0;
    g_exp_stats.reload_recon_count++;

    if (rc != 0 || !recon ||
        rw != item->image->width || rh != item->image->height) {
        g_exp_stats.reload_recon_fail++;
        fprintf(stderr, "[pipe_search] reload 重建失败, 保留原图参考: %s (cmp=%s rc=%d)\n",
                item->filepath, cmp_path, rc);
        free(recon);   /* rc==0 但维度不匹配时释放 (malloc 分配) */
        return;
    }

    /* 替换 jpg 解码的原图 Y (image_create_y 的 malloc 分配器一致) */
    free(item->image->data);
    item->image->data = recon;
    DPRINTF("[pipe_search] reload 重建完成 (解码端一致 Y): %s\n", item->filepath);
}

/**
 * reload_rebuild_jls - reload 回来的 JPEG-LS base 重建解码端一致 Y
 *
 * --base-codec jpegls: 常驻副本 base_jpegls ⟹ 本图曾被 settle 为
 * JPEG-LS base (settle 前往返, 表项像素 = .jls 解码恢复像素 ≠ 原图)。
 * 此处按 pipe_write 的落盘约定定位 .jls, 解码容器取回恢复 Y 并
 * **替换** item->image->data (宽高不变, y_only 语义保持), 与未逐出时
 * 逐位一致; item->dct 保持 jpg 解码的原系数 (LOSSY 链的子代走
 * SIGNED_QUANT 像素域, 不消费 base DCT, 仅作 diff 前置非空检查)。
 *
 * 失败 (.jls 缺失/解码失败/维度不匹配): 保留原图并告警计数——该图
 * 退化为原图参考 (开环, 子代误差以 Near 为界)。
 *
 * 锁外执行 (文件 IO + 解码); base 此刻仍在 pending 集合, 打回的 cur
 * 会持续等待, 无并发风险。
 */
static void reload_rebuild_jls(pipe_item_t *item)
{
    if (!item->image || !g_pipeline_output_dir) return;

    char rel[MAX_PATH_LEN];
    base_rel_path(item, rel, sizeof(rel));

    char jls_path[MAX_PATH_LEN * 2];
    int n = snprintf(jls_path, sizeof(jls_path), "%s/%s.jls",
                     g_pipeline_output_dir, rel);
    if (n < 0 || (size_t)n >= sizeof(jls_path)) return;

    uint64_t t0 = g_get_monotonic_time();
    size_t jls_len = 0;
    uint8_t *jls = jxl_read_file(jls_path, &jls_len);
    uint8_t *recon = NULL;
    int rw = 0, rh = 0;
    int rc = jls ? jpegls_decode_y(jls, jls_len, &recon, &rw, &rh) : -1;
    g_free(jls);
    g_exp_stats.reload_recon_us += g_get_monotonic_time() - t0;
    g_exp_stats.reload_recon_count++;

    if (rc != 0 || !recon ||
        rw != item->image->width || rh != item->image->height) {
        g_exp_stats.reload_recon_fail++;
        fprintf(stderr, "[pipe_search] reload jls 重建失败, 保留原图参考: %s (jls=%s rc=%d)\n",
                item->filepath, jls_path, rc);
        free(recon);   /* rc==0 但维度不匹配时释放 (malloc 分配) */
        return;
    }

    /* 替换 jpg 解码的原图 Y (image_create_y 的 malloc 分配器一致) */
    free(item->image->data);
    item->image->data = recon;
    DPRINTF("[pipe_search] reload jls 重建完成 (解码端一致恢复 Y): %s\n",
            item->filepath);
}

/**
 * search_reload_handle_base - RELOAD_BASE 分支: base reload 完成
 *
 * base 经 read 重读 + decode 解码后回到 search 阶段:
 * 1. LOSSY 副本先行锁外重建 (cmp → 解码端一致 Y, 见 reload_rebuild_recon;
 *    期间 base 仍在 pending 集合, 打回的 cur 持续等待, 无并发窗口)
 * 2. 从"正在 reload"集合移除 (等待它的 cur 会自行打回重查并命中)
 * 3. 恢复特征字段 (diff 检测依赖), 重新入 g_item_table
 * 4. 本 item 终止流转 (不进入 diff/compress/write)
 */
int search_reload_handle_base(pipe_item_t *item)
{
    /* 重建预判 (锁内读副本): base_jpegls ⟹ .jls base, 解码容器取回
     * 恢复像素; LOSSY (非 jpegls) ⟹ cmp 存在, 需要取回解码端一致
     * 像素; LOSSLESS/副本缺失 → jpg 解码像素即解码端像素, 免重建 */
    gboolean need_recon = FALSE;
    gboolean need_jls   = FALSE;
    g_mutex_lock(&g_search_mutex);
    const item_feature_record_t *rec =
        search_index_record_find(item->filepath);
    need_recon = (rec && rec->state == ITEM_LOSSY && !rec->base_jpegls);
    need_jls   = (rec && rec->base_jpegls);
    g_mutex_unlock(&g_search_mutex);

    /* 锁外 (文件 IO + 解码/递归恢复; base 仍在 pending 集合, 打回的
     * cur 持续等待, 无并发窗口) */
    if (need_jls)
        reload_rebuild_jls(item);
    else if (need_recon)
        reload_rebuild_recon(item);

    g_mutex_lock(&g_search_mutex);

    g_exp_stats.reload_base_count++;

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
