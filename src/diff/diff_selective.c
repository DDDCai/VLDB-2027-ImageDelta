/**
 * diff_selective.c - 选择性差量共享底层函数库
 *
 * 本文件的函数作为共享底层, 供 METHOD_COMPASS 的差量路径使用
 * (经 diff_adaptive.c 的 SIGNED_QUANT 路径间接调用):
 *
 *   - selective_init_check               差量初始化检查 / base 获取
 *   - selective_compute_pixel_diff_s16   int16 带符号像素差量计算
 *   - selective_finalize_output          组装输出 diff 结构与统计
 *
 * 注: 原熵值判定函数 (entropy_scan_plane / entropy_classify /
 * entropy_classify_subgrids_merge) 与 kept 清零 (selective_zero_kept_regions)
 * 已删除——三者处理的块集合与量化函数 (convert_non_kept_to_uint8) 完全
 * 一致, 已融合进 diff_adaptive.c 的单遍流式实现
 * (convert_non_kept_to_uint8_classify): 量化与非零率统计一遍完成,
 * 块收尾立即判定并清零, 消除独立重扫与全图直方图数组。
 */
#include "diff_common.h"

/* ============================================================
 *  pipe_diff 辅助函数
 * ============================================================ */

/**
 * selective_init_check - 初始化检查和验证
 * 检查是否有匹配图片，获取 base_item，初始化差量结构
 */
int selective_init_check(pipe_item_t *item, pipe_item_t **out_base_item)
{
    if (!item) return -1;

    if (item->match_filepath[0] == '\0') {
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.kept_bitmap = NULL; item->diff.kept_bitmap_len = 0;
        item->diff.kept_jpeg  = NULL;  item->diff.kept_jpeg_len = 0;
        item->diff.y_dct_res  = NULL;  item->diff.y_dct_res_len  = 0;
        item->diff.cb_dct_res = NULL;  item->diff.cb_dct_res_len = 0;
        item->diff.cr_dct_res = NULL;  item->diff.cr_dct_res_len = 0;
        item->diff.offset_x   = 0;
        item->diff.offset_y   = 0;
        item->diff.flags      = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        DPRINTF("[pipe_diff] 无相似图片, 跳过差量计算\n");
        *out_base_item = NULL;
        return 0;
    }

    pipe_item_t *base_item = pipe_search_take_held_base(item);
    if (!base_item || !base_item->image) {
        fprintf(stderr, "[pipe_diff] 无法获取 base 图像: %s\n", item->match_filepath);
        pipe_search_put_item(base_item);
        item->diff.y_diff     = NULL;  item->diff.y_diff_len   = 0;
        item->diff.cb_diff    = NULL;  item->diff.cb_diff_len  = 0;
        item->diff.cr_diff    = NULL;  item->diff.cr_diff_len  = 0;
        item->diff.kept_bitmap = NULL; item->diff.kept_bitmap_len = 0;
        item->diff.kept_jpeg  = NULL;  item->diff.kept_jpeg_len = 0;
        item->diff.y_dct_res  = NULL;  item->diff.y_dct_res_len  = 0;
        item->diff.cb_dct_res = NULL;  item->diff.cb_dct_res_len = 0;
        item->diff.cr_dct_res = NULL;  item->diff.cr_dct_res_len = 0;
        item->diff.offset_x   = 0;
        item->diff.offset_y   = 0;
        item->diff.flags      = 0;
        item->diff.compressed = NULL;  item->diff.compressed_len = 0;
        *out_base_item = NULL;
        return -1;
    }

    if (!item->dct) {
        fprintf(stderr, "[pipe_diff] 当前图片无 DCT 系数: %s\n", item->filepath);
        pipe_search_put_item(base_item);
        *out_base_item = NULL;
        return -1;
    }

    *out_base_item = base_item;
    return 0;
}

/**
 * selective_compute_pixel_diff_s16 - int16 版本像素域减法差量 (仅 Y 平面)
 *
 * 输出 int16_t* (保留符号), 供 compass 的 SIGNED_QUANT 路径使用。
 * 调用者负责释放返回的 int16_t 缓冲区。
 *
 * 色度策略 (已彻底废除色度差量): 像素差量只处理 Y 平面, 色度不参与
 * 差量压缩, 恢复时整分量从 cur 原生 DCT (kept_jpeg) 原样恢复。
 * 原因: 色度 DCT 码流占原图比例低 (4:2:0 + 粗量化), 而独立编码的
 * 量化抖动 + 块网格错位使色度差量场熵居高不下, 收益/成本比极差。
 */
int selective_compute_pixel_diff_s16(pipe_item_t *item,
                                      const pipe_item_t *base_item,
                                      int16_t offset_x_px, int16_t offset_y_px,
                                      int16_t **out_y_diff, size_t *out_y_size)
{
    const image_t *cur_img  = item->image;
    const image_t *base_img = base_item->image;

    int w      = cur_img->width;
    int h      = cur_img->height;
    int base_w = base_img->width;
    int base_h = base_img->height;

    size_t y_size = (size_t)w * h;

    int16_t *y_s16 = g_malloc_n(y_size, sizeof(int16_t));
    if (!y_s16)
        return -1;

    const uint8_t *p_cur_y  = cur_img->data;   /* y_only 图像: data 即 Y 平面 */
    const uint8_t *p_base_y = base_img->data;

    compute_plane_sub_s16(p_cur_y, w, h, p_base_y, base_w, base_h,
                          offset_x_px, offset_y_px, y_s16);

    *out_y_diff = y_s16;  *out_y_size = y_size;
    return 0;
}

/**
 * selective_finalize_output - 设置输出和统计
 * 设置差量结构体，输出可视化，累积统计信息
 */
void selective_finalize_output(pipe_item_t *item,
                                        uint8_t *kept_bmp, size_t total_bmp_len,
                                        int bmp_y_cols, int bmp_y_rows,
                                        int bmp_cb_cols, int bmp_cb_rows,
                                        int bmp_cr_cols, int bmp_cr_rows,
                                        int kept_count,
                                        size_t y_size)
{
    /* 设置输出 (色度差量已废除: cb/cr 差量流为空, 位图色度段为全 1) */
    item->diff.y_diff_len  = y_size;
    item->diff.cb_diff     = NULL;
    item->diff.cb_diff_len = 0;
    item->diff.cr_diff     = NULL;
    item->diff.cr_diff_len = 0;
    item->diff.kept_bitmap = kept_bmp;
    item->diff.kept_bitmap_len = total_bmp_len;
    item->diff.kept_jpeg  = NULL;
    item->diff.kept_jpeg_len = 0;
    item->diff.bmp_cols[0] = bmp_y_cols;  item->diff.bmp_rows[0] = bmp_y_rows;
    item->diff.bmp_cols[1] = bmp_cb_cols; item->diff.bmp_rows[1] = bmp_cb_rows;
    item->diff.bmp_cols[2] = bmp_cr_cols; item->diff.bmp_rows[2] = bmp_cr_rows;
    item->diff.kept_count = kept_count;
    /* DCT 残差已在第4步设置; 若第4步未执行, 确保为 NULL */
    if (!item->diff.y_dct_res) { item->diff.y_dct_res_len = 0; }
    if (!item->diff.cb_dct_res) { item->diff.cb_dct_res_len = 0; }
    if (!item->diff.cr_dct_res) { item->diff.cr_dct_res_len = 0; }
    item->diff.compressed = NULL;
    item->diff.compressed_len = 0;

    /* 累积差量直方图 (仅 Y) - 使用 exp_stats 模块 */
    exp_stats_diff_hist_add(item->diff.y_diff, y_size);
    g_exp_stats.diff_file_count++;

    DPRINTF("[pipe_diff] 选择性像素域差量计算完成 (match=%s, Y:%zu, 色度整分量 kept, kept_count:%d)\n",
           item->match_filepath, y_size, kept_count);
}
