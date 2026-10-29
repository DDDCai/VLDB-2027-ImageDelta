/**
 * feature_localfeat.c - feature pipe: 在线提局部特征 (XFeat/SIFT)
 *
 * 只负责把像素交给 worker 并记录关键点数; 描述子留在 worker 侧,
 * C 侧不解释其内容 (因此换提取器/维度无需改 C)。检索在 search pipe。
 */
#include <stdio.h>

#include "image_dedup.h"
#include "localfeat.h"

int feature_localfeat_init(void)
{
    return localfeat_init();
}

void feature_localfeat_cleanup(void)
{
    /* 统计必须在 worker 退出前取 (pipeline_run 末尾就会走到这里) */
    localfeat_report();
    localfeat_cleanup();
}

int feature_localfeat_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* 单图失败 (太小/解码异常) 不中断流水线: 按"无特征"处理, 该图
     * 自然退化为未匹配的 base, 与 compass 小图路径同款降级。 */
    if (!item->image) {
        item->lf_nkp = 0;
        return 0;
    }

    int n = localfeat_extract(item->filepath, item->image);
    item->lf_nkp = (n > 0) ? n : 0;
    return 0;
}
