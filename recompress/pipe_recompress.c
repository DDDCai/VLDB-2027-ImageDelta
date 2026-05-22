/**
 * pipe_recompress.c - Stage 2: 方法注册表 + 方法分派
 */
#include "recompress.h"

static recompress_func_t g_method_fn = NULL;

/* 方法注册表: 新增方法只需在这里加一项即可 */
static const recompress_method_t g_methods[] = {
    { "naive",        method_naive_process        },
    { "jxl",          method_jxl_process          },
    { "jxl_restore",  method_jxl_restore_process  },
};
static const int g_method_count = sizeof(g_methods) / sizeof(g_methods[0]);

const recompress_method_t *get_method_registry(int *count_out)
{
    if (count_out) *count_out = g_method_count;
    return g_methods;
}

int pipe_recompress_init(recompress_func_t method_fn)
{
    g_method_fn = method_fn;
    DPRINTF("[pipe_recompress] 初始化完成\n");
    return 0;
}

int pipe_recompress_process(pipe_item_t *item)
{
    if (!item || !g_method_fn)
        return -1;

    DPRINTF("[pipe_recompress] 处理: %s (%zu bytes)\n",
            item->filepath, item->raw_size);

    return g_method_fn(item);
}

void pipe_recompress_cleanup(void)
{
    g_method_fn = NULL;
    DPRINTF("[pipe_recompress] 资源已释放\n");
}
