/**
 * pipe_feature.c - 特征提取管道阶段 (通过方法注册表分发)
 */
#include <stdio.h>
#include <stdlib.h>
#include "image_dedup.h"

static const method_desc_t *g_method = NULL;

int pipe_feature_init(void)
{
    g_method = method_get_current();
    if (g_method && g_method->feat_init)
        return g_method->feat_init();
    return 0;
}

void pipe_feature_cleanup(void)
{
    if (g_method && g_method->feat_cleanup)
        g_method->feat_cleanup();
    g_method = NULL;
}

int pipe_feature_process(pipe_item_t *item)
{
    if (!item) return -1;
    if (g_method && g_method->feat_process)
        return g_method->feat_process(item);
    return -1;
}
