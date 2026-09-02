/**
 * pipe_search.c - Pipe 5: 搜索相似图片 (阶段骨架)
 *
 * 职责: 编排 "特征匹配 → base 选取 → 打回/入库" 的主流程, 以及 search
 * 阶段线程的队列流转与收尾同步。具体实现拆分在 src/search/ 下
 * (模块地图见 search/search_internal.h):
 *
 *   search_item_table.c : g_item_table / 引用计数 / 内存估算 / LRU 逐出
 *   search_index.c      : NUM_FEATURES 个特征索引表 + 常驻特征副本
 *   search_reload.c     : reload 打回机制 (pending 集合/黑名单/在途计数)
 *   search_transform.c  : 变换检测预计算 (8 种 D4 rot/flip 投票)
 *
 * 匹配规则: 使用 NUM_FEATURES 个独立哈希表, 每个 feature 索引一个表,
 * 统计每个 filepath 在所有匹配结果中出现的次数, 选出现次数最多者;
 * 达到 SEARCH_MATCH_THRESHOLD 才认为相似, 否则作为 base 入库。
 *
 * reload 打回机制 (详见 search_reload.c): 匹配到的 base 被 LRU 逐出时,
 * cur 打回流水线头部, base 经 read 重读后回到本阶段重新入库。
 * 打回的 cur 始终在流水线队列中受背压约束, 不额外驻留内存。
 *
 * 对外 API (pipe_search_get_item / take_held_base / put_item) 供 diff
 * 阶段获取/归还 base item, 实现转调 search_item_table.c。
 */
#include <stdio.h>
#include <string.h>
#include "image_dedup.h"
#include "search/search_internal.h"

/* ============================================================
 *  入库编排
 * ============================================================ */

/**
 * settle_item_locked - 将 item 正常入库 (要求持有 g_search_mutex)
 *
 * 1. 差量链限制 (§7.7): 层数 < M 才入库——特征加入 NUM_FEATURES 个
 *    索引哈希表 + 保存常驻特征副本 (永不逐出), 存入 g_item_table
 *    (ref_count=2: 表 + pipeline), 超限则 LRU 逐出。
 *    第 M 层的图不允许再被当作 base: 不加入特征索引 (不会成为任何
 *    候选), 也无需存入 g_item_table (不会被匹配/查表, 省内存); item
 *    由 write 末尾的 release 回收 (ref_count 0 → 销毁)。若 write 阶段
 *    放弃压缩, 经 search_write_fallback_publish 以第 1 层身份补入库。
 */
static void settle_item_locked(pipe_item_t *item)
{
    if (item->chain_depth < CHAIN_MAX_DEPTH) {
        search_index_publish(item);
        search_item_table_store(item);
    } else {
        DPRINTF("[pipe_search] %s 已达差量链最高层 (%d), 不加入特征索引\n",
                item->filepath, item->chain_depth);
    }
}

/**
 * settle_matched_locked - 匹配成功的入库路径 (要求持有 g_search_mutex)
 *
 * 1. 持有 base 引用 (held_base, ref_count 已++, 防止 cur 在 diff 前
 *    被 LRU 逐出; diff 阶段经 take_held_base 消费)
 * 2. 变换检测预计算: votes < 2 → 视为未匹配 (差量链规则要求选 base
 *    时即判定链性质, 判定必须在 search 闭合)
 * 3. 压缩状态三态预判 (宽松链策略; 按 CLI -m 压缩策略分派: 纯 DCT
 *    模式下无损条件不满足同样视为未匹配直接不压缩, 纯像素模式一律
 *    预判有损)
 * 4. 入库
 *
 * votes < 2 或纯 DCT 模式下无损条件不满足时, 弃用的 base 引用经
 * *dropped_base_out 交还调用方, 必须在锁外释放 (search_item_table_release
 * 内部会加锁, 锁内调用 = 非递归锁自死锁, search 全程持锁)。
 */
static void settle_matched_locked(pipe_item_t *item, const char *best_filepath,
                                  pipe_item_t **dropped_base_out)
{
    *dropped_base_out = NULL;

    /* base 可用: 立即持有引用 (防止 cur 在 diff 前被 LRU 逐出 base) */
    item->held_base = search_item_table_hold(best_filepath);

    /* 变换检测预计算: 检测仅依赖双方特征字段, 与 diff 端原判定逐条一致;
     * votes 不足 → 视为未匹配, match 清空, diff 端经 selective_init_check
     * 跳过差量。
     * 检测依赖 base 宽高 (base->image): 不解码像素的方法 (IMDEDUP,
     * need_pixel_decode=0) 无 image → 跳过检测与 votes 门控, 视为全部
     * 投票有效——其选 base 逻辑就是"最多匹配" (trans_* 字段保持 0,
     * diff_imdedup 不消费)。 */
    int rot = 0, flip = 0;
    int16_t tox = 0, toy = 0;
    int votes = NUM_FEATURES;
    if (item->held_base->image) {
        votes = search_transform_detect(item, item->held_base,
                                        &rot, &flip, &tox, &toy);
        if (votes < 2) {
            DPRINTF("[pipe_search] %s → 变换检测不可靠 (票数=%d), 视为未匹配, 按 base 保留\n",
                    item->filepath, votes);
            item->match_filepath[0] = '\0';
            item->state = ITEM_UNCOMPRESSED;   /* 原图保留: 未压缩 */
            item->chain_depth = 1;             /* 未压缩: 第 1 层 */
            *dropped_base_out = item->held_base;
            item->held_base = NULL;
            settle_item_locked(item);
            return;
        }
    }

    item->trans_rot  = (int8_t)rot;
    item->trans_flip = (int8_t)flip;
    item->trans_ox   = tox;
    item->trans_oy   = toy;

    /* 差量链层数 (§7.7): base 层数 + 1。base 的层数可能已被 write 阶段
     * 权威化 (回退修正), 此处取到的是当前最新值; 若 base 的 write 尚未
     * 发生, 记录层数只会虚高 (保守, 见文档 §7.7 已知缺陷) */
    item->chain_depth = item->held_base->chain_depth + 1;

    /* 压缩状态预判 (宽松链策略), 按 CLI -m 压缩策略分派 (§7.4 扩展):
     * - AUTO (默认, 动态选择): 无损路径 (恒等变换 + DCT 对齐) 且 base 非
     *   有损链 → DCT_SUB (LOSSLESS); 否则降级 SIGNED_QUANT (LOSSY)。
     * - DCT (纯 DCT 模式): 仅无损条件全部满足才走 DCT_SUB; 否则不降级
     *   像素差量, 视为未匹配直接不压缩 (清 match → diff 端经
     *   selective_init_check 跳过, compress 跳过, write 按 base 统计),
     *   与 votes<2 的处理路径一致 (base 引用同样锁外释放)。
     * - PIXEL (纯像素模式): 匹配成功一律走 SIGNED_QUANT (LOSSY),
     *   即使满足无损条件也不走 DCT_SUB。
     * 预判偏差 (diff 失败/反压缩) 只会向"未压缩"修正 (write 权威化) */
    int lossless_path = (rot == 0 && flip == 0 &&
                         tox % 8 == 0 && toy % 8 == 0);

    if (g_compress_mode == COMPRESS_MODE_DCT &&
        !(lossless_path && item->held_base->state != ITEM_LOSSY)) {
        DPRINTF("[pipe_search] %s → 纯DCT模式: 无损条件不满足 (rot=%d flip=%d offset=(%d,%d) base有损=%d), 视为未匹配, 按 base 保留\n",
                item->filepath, rot, flip, tox, toy,
                item->held_base->state == ITEM_LOSSY);
        item->match_filepath[0] = '\0';
        item->state = ITEM_UNCOMPRESSED;   /* 原图保留: 未压缩 */
        item->chain_depth = 1;             /* 未压缩: 第 1 层 */
        *dropped_base_out = item->held_base;
        item->held_base = NULL;
        settle_item_locked(item);
        return;
    }

    if (g_compress_mode == COMPRESS_MODE_PIXEL)
        item->state = ITEM_LOSSY;          /* 纯像素模式: 一律有损 (SIGNED_QUANT) */
    else if (lossless_path && item->held_base->state != ITEM_LOSSY)
        item->state = ITEM_LOSSLESS;
    else
        item->state = ITEM_LOSSY;

    settle_item_locked(item);
}

/* ============================================================
 *  Pipe 接口
 * ============================================================ */

int pipe_search_init(void)
{
    g_mutex_init(&g_search_mutex);

    if (search_item_table_init() != 0 ||
        search_index_init() != 0 ||
        search_reload_init() != 0) {
        fprintf(stderr, "[pipe_search] 子模块初始化失败\n");
        return -1;
    }

    DPRINTF("[pipe_search] 初始化完成, 使用 %d 个独立哈希表索引, "
           "内存上限 %.1f GB\n",
           NUM_FEATURES,
           (double)ITEM_TABLE_MAX_MEMORY / (1024.0 * 1024 * 1024));
    return 0;
}

int pipe_search_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* reload 完成的 base: 重新入库并终止流转, 不进入下游 */
    if (item->reload_state == RELOAD_BASE)
        return search_reload_handle_base(item);

    g_mutex_lock(&g_search_mutex);

    /* 打回在途的 cur 到达 (经 read→decode→select 回流), 释放在途计数 */
    if (item->reload_state == RELOAD_CUR)
        search_reload_inflight_dec();

    /* ① 特征索引投票匹配: 每个 feature 在自己的表中独立匹配 (排除
     * 自身), 取命中次数最多的 filepath */
    char best_filepath[MAX_PATH_LEN] = "";
    int best_count = search_index_vote_best(item, best_filepath,
                                            sizeof(best_filepath));

    /* ② 未达阈值: 未匹配, 清空 match, 作为 base 入库 */
    if (best_count < SEARCH_MATCH_THRESHOLD) {
        item->match_filepath[0] = '\0';
        item->state = ITEM_UNCOMPRESSED;
        item->chain_depth = 1;             /* 未压缩: 第 1 层 (§7.7) */
        DPRINTF("[pipe_search] 当前图: %s → 未找到可靠相似图片 (匹配特征数=%d, 阈值=%d), 作为 base 入库\n",
               item->filepath, best_count, SEARCH_MATCH_THRESHOLD);
        settle_item_locked(item);
        g_mutex_unlock(&g_search_mutex);
        return 0;
    }

    strncpy(item->match_filepath, best_filepath, MAX_PATH_LEN - 1);
    item->match_filepath[MAX_PATH_LEN - 1] = '\0';
    DPRINTF("[pipe_search] 当前图: %s → 找到最相似图片 (匹配特征数=%d/%d, 阈值=%d): %s\n",
           item->filepath, best_count, NUM_FEATURES, SEARCH_MATCH_THRESHOLD, best_filepath);
    search_index_debug_dump_matched(item, best_filepath);

    /* ③ base 可用 (在 g_item_table 中): 持有引用 + 变换检测预计算 +
     * 压缩状态预判 + 入库 */
    if (search_item_table_find(best_filepath)) {
        pipe_item_t *dropped_base = NULL;
        settle_matched_locked(item, best_filepath, &dropped_base);
        g_mutex_unlock(&g_search_mutex);
        if (dropped_base)   /* votes<2 弃用的 base 引用, 锁外释放 */
            search_item_table_release(dropped_base);
        return 0;
    }

    /* ④ base 曾 reload 失败 (黑名单): 视为未匹配, 按 base 保留 */
    if (search_reload_base_failed(best_filepath)) {
        DPRINTF("[pipe_search] 匹配的 base 曾 reload 失败, 视为未匹配: %s\n",
                best_filepath);
        item->match_filepath[0] = '\0';
        item->state = ITEM_UNCOMPRESSED;
        item->chain_depth = 1;             /* 未压缩: 第 1 层 (§7.7) */
        settle_item_locked(item);
        g_mutex_unlock(&g_search_mutex);
        return 0;
    }

    /* ⑤ base 被逐出/正在 reload: cur 打回重走流水线 (不加入特征索引,
     * 待 base reload 完成后重查, 防止期间有更相似的图加入)。
     * 首个触发者额外发 BASE 请求; 后续触发者只打回 cur 自身。
     * base 未完成期间 cur 可能多轮打回, 每轮仅是队列搬运 (全程透传),
     * 数量受流水线各队列背压约束, 不会堆积爆内存。 */
    gboolean first = search_reload_kick_cur(item, best_filepath);
    g_mutex_unlock(&g_search_mutex);

    /* BASE 请求先入队 (FIFO 保证 base 先于 cur 被 read 处理) */
    if (first)
        search_reload_send_request(RELOAD_REQ_BASE, best_filepath, NULL);
    search_reload_send_request(RELOAD_REQ_CUR, NULL, item);

    DPRINTF("[pipe_search] %s, cur 打回重走流水线: cur=%s (base=%s)\n",
            first ? "base 已被逐出" : "base reload 进行中",
            item->filepath, best_filepath);
    return PIPE_STAGE_CONSUMED;
}

/* ============================================================
 *  对外 API (供 diff 阶段获取/归还 base item)
 * ============================================================ */

pipe_item_t *pipe_search_get_item(const char *filepath)
{
    return search_item_table_acquire(filepath);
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
    search_item_table_release(item);
}

/* ============================================================
 *  阶段线程
 * ============================================================ */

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
            g_mutex_lock(&g_search_mutex);
            gboolean settled_now = search_reload_settled();
            g_mutex_unlock(&g_search_mutex);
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
    /* 顺序: reload 状态 → 特征索引 → item_table (含 g_search_mutex 清理) */
    search_reload_cleanup();
    search_index_cleanup();
    search_item_table_cleanup();
}
