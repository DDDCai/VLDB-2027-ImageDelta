/**
 * pipe_select.c - 线性变换 + 特征选择管道阶段
 *
 * 统一消费 feature 阶段产出的候选集 (item->candidates), 调用
 * select_features_by_linear_transform 选出 NUM_FEATURES 个特征。
 *
 * 所有需要线性变换的方法 (window 系列 / IMDEDUP) 都只产出 candidates,
 * 由本阶段统一完成选择, 避免各方法重复实现/重复扫描候选集。
 */
#include "image_dedup.h"
#include "feature/feature_common.h"
#include <stdlib.h>

int pipe_select_init(void)
{
    return 0;
}

void pipe_select_cleanup(void)
{
}

int pipe_select_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* reload 打回的 item 跳过特征选择 (特征已在/由 search 恢复) */
    if (item->reload_state != RELOAD_NONE)
        return 0;

    /* feature 阶段无候选 (小图/失败): features 已置零, 直接跳过 */
    if (!item->candidates || item->cand_count <= 0)
        return 0;

    select_features_by_linear_transform(item->candidates, item->cand_count,
                                        item->features,
                                        item->cand_scan_w, item->cand_scan_h,
                                        item->cand_col_major,
                                        item->feat_x, item->feat_y);

    free(item->candidates);
    item->candidates = NULL;
    item->cand_count = 0;
    return 0;
}
