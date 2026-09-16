/**
 * pipe_search.c - Stage 4: 搜索 base (特征索引投票)
 *
 * 1. 用当前文件的 XDELTA_FEA_NUM (32) 个特征值查特征索引, 对桶内图片
 *    文件投票 (索引以单个图像文件为单位);
 * 2. 最高票数达到 XDELTA_MATCH_THRESHOLD 才认为找到可靠 base, 记下其
 *    rel_path (xdelta 阶段据此读 base 原始字节) 与差量链层数;
 * 3. 无论是否匹配, 自身都登记进索引 (层数 < XDELTA_CHAIN_MAX_DEPTH 时),
 *    供后续文件匹配 —— 流式单遍处理, base 只能是"此前已处理"的文件,
 *    故差量链必然无环。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xdelta.h"

int pipe_search_init(void)
{
    fea_index_init();
    return 0;
}

int pipe_search_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* 特征无效 (文件过小/无有效候选): 不匹配, 不入索引; 按未压缩处理 */
    if (!item->fea_valid) {
        item->base_id = UINT32_MAX;
        item->base_rel_path[0] = '\0';
        item->depth = 1;
        DPRINTF("[pipe_search] %s: 特征无效, 按未压缩处理\n", item->filepath);
        return 0;
    }

    /* ① 投票: 取票数最高的候选作为 base */
    uint32_t best  = UINT32_MAX;
    int      votes = 0;
    fea_index_vote(item->fea, &best, &votes);

    if (best != UINT32_MAX && votes >= XDELTA_MATCH_THRESHOLD) {
        const char *base_rel = fea_index_rel_path(best);

        item->base_id = best;
        snprintf(item->base_rel_path, MAX_PATH_LEN, "%s",
                 base_rel ? base_rel : "");
        item->depth = fea_index_depth(best) + 1;

        DPRINTF("[pipe_search] %s: 命中 base (票数 %d/%d, 层数 %d): %s\n",
                item->filepath, votes, XDELTA_FEA_NUM, item->depth,
                item->base_rel_path);
    } else {
        item->base_id = UINT32_MAX;
        item->base_rel_path[0] = '\0';
        item->depth = 1;
        DPRINTF("[pipe_search] %s: 未找到可靠 base (最高票数 %d, 阈值 %d), "
                "按未压缩处理\n", item->filepath, votes, XDELTA_MATCH_THRESHOLD);
    }

    /* ② 自身入库 (差量链层数限制: 第 M 层不再作为任何文件的 base 候选) */
    if (item->depth < XDELTA_CHAIN_MAX_DEPTH) {
        fea_index_add(item->rel_path, item->depth, item->orig_size, item->fea);
    } else {
        DPRINTF("[pipe_search] %s: 已达差量链最高层 (%d), 不入特征索引\n",
                item->filepath, item->depth);
    }

    return 0;
}

void pipe_search_cleanup(void)
{
    /* 索引随压缩结束即销毁 (恢复端不需要), 销毁前把最终规模记入统计 */
    g_xd_stats.fea_entries        = fea_index_entry_count();
    g_xd_stats.fea_buckets        = fea_index_bucket_count();
    g_xd_stats.fea_bytes_estimate = fea_index_bytes_estimate();

    fea_index_cleanup();
}
