/**
 * pipe_recompress.c - Stage 2: 方法注册表 + 方法分派
 */
#include "recompress.h"

static const recompress_method_t *g_method = NULL;
static int                        g_quality = 6;

/* 方法注册表: 新增方法只需在这里加一项即可 */
static const recompress_method_t g_methods[] = {
    { "naive",          1, 1, method_naive_init,           method_naive_fini,           method_naive_process          },
    { "jxl",            0, 0, method_jxl_init,             method_jxl_fini,             method_jxl_process            },
    { "jxl_restore",    0, 0, NULL,                        NULL,                        method_jxl_restore_process    },
    { "cheng",          1, 0, method_cheng_init,           method_cheng_fini,           method_cheng_process          },
    { "cheng_restore",  0, 0, method_cheng_restore_init,   method_cheng_restore_fini,   method_cheng_restore_process  },
    { "mlic",           1, 0, method_mlic_init,            method_mlic_fini,            method_mlic_process           },
    { "mlic_restore",   0, 0, method_mlic_restore_init,    method_mlic_restore_fini,    method_mlic_restore_process   },
    { "dlpr",           1, 0, method_dlpr_init,            method_dlpr_fini,            method_dlpr_process           },
    { "dlpr_restore",   0, 0, method_dlpr_restore_init,    method_dlpr_restore_fini,    method_dlpr_restore_process   },
    { "jpegls",         0, 0, method_jpegls_init,          method_jpegls_fini,          method_jpegls_process         },
    { "jpegls_restore", 0, 0, NULL,                        NULL,                        method_jpegls_restore_process },
};
static const int g_method_count = sizeof(g_methods) / sizeof(g_methods[0]);

const recompress_method_t *get_method_registry(int *count_out)
{
    if (count_out) *count_out = g_method_count;
    return g_methods;
}

int pipe_recompress_init(const recompress_method_t *method, int quality)
{
    g_method  = method;
    g_quality = quality;

    if (g_method && g_method->init) {
        if (g_method->init(g_quality) != 0) {
            fprintf(stderr, "[pipe_recompress] 方法初始化失败: %s\n", g_method->name);
            return -1;
        }
    }

    DPRINTF("[pipe_recompress] 初始化完成, 方法: %s, 质量: %d\n",
            g_method ? g_method->name : "NULL", g_quality);
    return 0;
}

int pipe_recompress_process(pipe_item_t *item)
{
    if (!item || !g_method || !g_method->process)
        return -1;

    DPRINTF("[pipe_recompress] 处理: %s (%zu bytes)\n",
            item->filepath, item->raw_size);

    return g_method->process(item);
}

void pipe_recompress_cleanup(void)
{
    if (g_method && g_method->fini)
        g_method->fini();

    g_method  = NULL;
    g_quality = 6;
    DPRINTF("[pipe_recompress] 资源已释放\n");
}
