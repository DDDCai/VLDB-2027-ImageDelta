/**
 * pipe_compress.c - 压缩管道阶段 (通过方法注册表分发)
 */
#include <stdio.h>
#include <stdlib.h>
#include "image_dedup.h"

static const method_desc_t *g_method = NULL;

int pipe_compress_init(void)
{
    g_method = method_get_current();
    if (g_method && g_method->comp_init)
        return g_method->comp_init();
    return 0;
}

void pipe_compress_cleanup(void)
{
    if (g_method && g_method->comp_cleanup)
        g_method->comp_cleanup();
    g_method = NULL;
}

int pipe_compress_process(pipe_item_t *item)
{
    if (!item) return -1;
    if (g_method && g_method->comp_process)
        return g_method->comp_process(item);
    return -1;
}
