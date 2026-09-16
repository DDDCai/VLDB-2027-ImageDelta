/**
 * pipe_dedup.c - Stage 4: 指纹去重
 *
 * 三路独立查三路 fp_index。
 * 指纹存在 → block_kept[*][i] = 0 (不保留)
 * 指纹不存在 → block_kept[*][i] = 1 (保留) + fp_index_insert 注册
 * 边缘块 (实际像素宽/高 < 50) 直接标记 kept=1, 不查索引。
 */
#include <stdio.h>
#include <string.h>
#include "pxdedup.h"
#include "exp_stats.h"

int pipe_dedup_init(void)
{
    fp_index_init();
    DPRINTF("[pipe_dedup] 初始化完成\n");
    return 0;
}

/* 判断是否是边缘块 */
static int is_edge_block(int bx, int num_bx, int by, int num_by,
                          int plane_w, int plane_h)
{
    int actual_w = BLOCK_SIZE;
    int actual_h = BLOCK_SIZE;
    if (bx == num_bx - 1 && plane_w % BLOCK_SIZE != 0)
        actual_w = plane_w % BLOCK_SIZE;
    if (by == num_by - 1 && plane_h % BLOCK_SIZE != 0)
        actual_h = plane_h % BLOCK_SIZE;
    return (actual_w < BLOCK_SIZE || actual_h < BLOCK_SIZE);
}

static int dedup_component(const char *cmp_name,
                            int component, int num_bx, int num_by,
                            int plane_w, int plane_h,
                            fp_t *block_fps, int *block_kept)
{
    for (int by = 0; by < num_by; by++) {
        for (int bx = 0; bx < num_bx; bx++) {
            int idx = by * num_bx + bx;

            /* 统计: 本路分出的块数 (边缘块也计入) */
            g_pxd_stats.block_total[component]++;

            /* 边缘块直接保留 */
            if (is_edge_block(bx, num_bx, by, num_by, plane_w, plane_h)) {
                block_kept[idx] = 1;
                continue;
            }

            /* 查指纹索引 */
            fp_entry_t *entry = NULL;
            if (fp_index_lookup(&block_fps[idx], component, &entry) == 0) {
                /* 指纹已存在 → 不保留 */
                block_kept[idx] = 0;
                g_pxd_stats.block_dup[component]++;
            } else {
                /* 指纹不存在 → 保留 + 注册 */
                block_kept[idx] = 1;
                fp_index_insert(&block_fps[idx], component,
                                cmp_name, bx, by, BLOCK_SIZE, BLOCK_SIZE);
            }
        }
    }

    return 0;
}

int pipe_dedup_process(pipe_item_t *item)
{
    if (!item)
        return -1;

    /* 上游 dct_decode 失败: 静默空走 (失败已在上游报告, 不触碰 fp_index) */
    if (item->decode_failed)
        return 0;

    if (!item->image) {
        fprintf(stderr, "[pipe_dedup] 无效条目\n");
        return -1;
    }

    image_t *img = item->image;

    /* 构造 cmp 名称: 保留子目录结构 (rel_path 去扩展名 + .cmp) */
    char cmp_name[MAX_PATH_LEN];
    {
        const char *base = (item->rel_path[0] != '\0') ? item->rel_path : item->filepath;
        size_t blen = strlen(base);
        const char *dot = strrchr(base, '.');
        if (dot) blen = (size_t)(dot - base);
        if (blen > MAX_PATH_LEN - 5) blen = MAX_PATH_LEN - 5;
        memcpy(cmp_name, base, blen);
        memcpy(cmp_name + blen, ".cmp", 5);  /* 含 '\0' */
    }

    /* Y 路去重 */
    dedup_component(cmp_name, COMPONENT_Y,
                    item->num_blocks_x_y, item->num_blocks_y_y,
                    img->width, img->height,
                    item->block_fp_y, item->block_kept_y);

    /* Cb 路去重 */
    dedup_component(cmp_name, COMPONENT_CB,
                    item->num_blocks_x_cb, item->num_blocks_y_cb,
                    img->chroma_width, img->chroma_height,
                    item->block_fp_cb, item->block_kept_cb);

    /* Cr 路去重 */
    dedup_component(cmp_name, COMPONENT_CR,
                    item->num_blocks_x_cr, item->num_blocks_y_cr,
                    img->chroma_width, img->chroma_height,
                    item->block_fp_cr, item->block_kept_cr);

    DPRINTF("[pipe_dedup] 去重完成: %s (cmp=%s)\n", item->filepath, cmp_name);

    return 0;
}

void pipe_dedup_cleanup(void)
{
    /* 不在这里清理 fp_index, 由 main 在序列化后调用 */
    DPRINTF("[pipe_dedup] 资源已释放\n");
}
