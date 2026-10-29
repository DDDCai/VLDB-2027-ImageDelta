/**
 * method_registry.c - 方法注册表
 *
 * 每个总方法在这里注册其 feature / diff / compress / restore 函数。
 * 新增方法只需: (1) 实现各阶段函数 (2) 在 method_table 中添加一行。
 *
 * 当前仅保留两个稳定方法:
 *   - METHOD_IMDEDUP  (ID=3)  DCT块去重
 *   - METHOD_COMPASS  (ID=10) 旋转/翻转自适应 (复用 compress_adaptive)
 *
 * 注意: 方法 ID 保持与历史版本一致, 已产出的 .cmp 文件在恢复时
 * 按 ID 分发不受影响。
 */
#include <stdio.h>
#include <string.h>
#include "image_dedup.h"

/* ============================================================
 *  各方法的函数声明 (extern)
 * ============================================================ */

/* ---- Feature 方法 ---- */
extern int  feature_window_init(void);
extern void feature_window_cleanup(void);

/* ---- 局部特征基线 (METHOD_LOCALFEAT) ---- */
extern int  feature_localfeat_init(void);
extern void feature_localfeat_cleanup(void);
extern int  feature_localfeat_process(pipe_item_t *item);
extern int  search_match_local(pipe_item_t *item, char *best_filepath,
                               size_t best_size, lf_match_t *out);

extern int  feature_imdedup_init(void);
extern void feature_imdedup_cleanup(void);
extern int  feature_imdedup_process(pipe_item_t *item);

/* ---- Diff 方法 ---- */
extern int  diff_imdedup_init(void);
extern void diff_imdedup_cleanup(void);
extern int  diff_imdedup_process(pipe_item_t *item);

extern int  diff_compass_init(void);
extern void diff_compass_cleanup(void);
extern int  diff_compass_process(pipe_item_t *item);

/* ---- Compress 方法 ---- */
extern int  compress_imdedup_init(void);
extern void compress_imdedup_cleanup(void);
extern int  compress_imdedup_process(pipe_item_t *item);

/* compass 复用 adaptive 压缩器 (compress_adaptive.c) */
extern int  compress_adaptive_init(void);
extern void compress_adaptive_cleanup(void);
extern int  compress_adaptive_process(pipe_item_t *item);

/* ---- Restore 方法 ----
 * 恢复分派在 restore.c 内按 cmp.diff_method 直接调用 (见
 * restore_by_imdedup / restore_by_compass), 方法表不再保存 restore 指针 */

/* ============================================================
 *  方法注册表
 * ============================================================ */

static const method_desc_t method_table[] = {
    /* METHOD_IMDEDUP: DCT块去重 + zstd */
    {
        .method_id          = METHOD_IMDEDUP,
        .name               = "imdedup",
        .description        = "DCT block dedup + zstd",
        .feat_init          = feature_imdedup_init,
        .feat_cleanup       = feature_imdedup_cleanup,
        .feat_process       = feature_imdedup_process,
        .need_pixel_decode  = 0,
        .diff_init          = diff_imdedup_init,
        .diff_cleanup       = diff_imdedup_cleanup,
        .diff_process       = diff_imdedup_process,
        .diff_need_pixel    = 0,
        .diff_need_dct      = 1,
        .comp_init          = compress_imdedup_init,
        .comp_cleanup       = compress_imdedup_cleanup,
        .comp_process       = compress_imdedup_process,
        .compress_method_id = 1,
    },
    /* METHOD_COMPASS: 旋转/翻转自适应 */
    {
        .method_id          = METHOD_COMPASS,
        .name               = "compass",
        .description        = "Adaptive with rotation/flip detection",
        .feat_init          = feature_window_init,
        .feat_cleanup       = feature_window_cleanup,
        .feat_process       = NULL,  /* 单线程路径已移除, feature 阶段走 fp 流水线 */
        .need_pixel_decode  = 1,
        .diff_init          = diff_compass_init,
        .diff_cleanup       = diff_compass_cleanup,
        .diff_process       = diff_compass_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 1,
        .comp_init          = compress_adaptive_init,
        .comp_cleanup       = compress_adaptive_cleanup,
        .comp_process       = compress_adaptive_process,
        .compress_method_id = 1,
    },
    /* METHOD_LOCALFEAT: 局部特征基线 (XFeat/SIFT + 向量索引)
     * 差异只在检测器: feature 走 worker 提特征, search 走 worker 检索;
     * 差量/压缩/恢复全部复用 compass 链路, 产物格式与 compass 相同。 */
    {
        .method_id          = METHOD_LOCALFEAT,
        .name               = "localfeat",
        .description        = "Local features (XFeat/SIFT) + vector index",
        .feat_init          = feature_localfeat_init,
        .feat_cleanup       = feature_localfeat_cleanup,
        .feat_process       = feature_localfeat_process,
        .need_pixel_decode  = 1,     /* 需要像素: worker 从三平面转 RGB */
        .diff_init          = diff_compass_init,
        .diff_cleanup       = diff_compass_cleanup,
        .diff_process       = diff_compass_process,
        .diff_need_pixel    = 1,
        .diff_need_dct      = 1,
        .comp_init          = compress_adaptive_init,
        .comp_cleanup       = compress_adaptive_cleanup,
        .comp_process       = compress_adaptive_process,
        .match_fn           = search_match_local,
        .need_rgb_decode    = 1,     /* 解三平面 (色度 IDCT 成本计入本方法) */
        .compress_method_id = 1,
    },
};

#define METHOD_TABLE_SIZE (sizeof(method_table) / sizeof(method_table[0]))

const method_desc_t *method_get_current(void)
{
    return method_get_by_id(METHOD);
}

const method_desc_t *method_get_by_id(int method_id)
{
    for (size_t i = 0; i < METHOD_TABLE_SIZE; i++) {
        if (method_table[i].method_id == method_id)
            return &method_table[i];
    }
    fprintf(stderr, "[method_registry] 未知方法 ID: %d\n", method_id);
    return &method_table[0];  /* 回退到第一个方法 (imdedup) */
}
