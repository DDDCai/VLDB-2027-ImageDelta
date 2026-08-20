/**
 * feature_window.c - Compass aHash 滑动窗口特征提取 (唯一方法)
 *
 * 将 FEATURE_WIN_SIZE × FEATURE_WIN_SIZE 的窗口划分为 8×8 个子窗口,
 * 每个子窗口大小为 SUB_WIN × SUB_WIN 像素, 取子窗口内像素和的均值
 * 作为该子窗口的代表值, 用 8×8 个均值计算 Compass-aHash
 * (旋转/翻转自适应的 aHash 变体)。
 *
 * SUB_WIN = FEATURE_WIN_SIZE / 8
 */
#include "feature_common.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SUB_WIN  (FEATURE_WIN_SIZE / 8)

_Static_assert(FEATURE_WIN_SIZE % 8 == 0, "FEATURE_WIN_SIZE 必须是 8 的倍数");

/* ============================================================
 *  子窗口和计算
 * ============================================================ */

/**
 * sub_win_sum - 计算一个子窗口的像素总和
 */
static inline uint64_t sub_win_sum(const uint8_t *quant, int img_w,
                                    int sx, int sy, int c, int r)
{
    uint64_t sum = 0;
    int x0 = sx + c * SUB_WIN;
    int y0 = sy + r * SUB_WIN;
    for (int dy = 0; dy < SUB_WIN; dy++)
        for (int dx = 0; dx < SUB_WIN; dx++)
            sum += quant[(y0 + dy) * img_w + (x0 + dx)];
    return sum;
}

/**
 * fill_sub_sums - 完整计算 8×8 个子窗口总和, 填入 ctx->sub_sums
 */
static void fill_sub_sums(hash_ctx_t *ctx, const uint8_t *quant,
                           int img_w, int sx, int sy)
{
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            ctx->sub_sums[c][r] = sub_win_sum(quant, img_w, sx, sy, c, r);
    ctx->row_offset = 0;
}

/**
 * sub_sum_at - 获取逻辑行 r 的子窗口总和 (循环寻址)
 */
static inline uint64_t sub_sum_at(const hash_ctx_t *ctx, int c, int r)
{
    return ctx->sub_sums[c][(ctx->row_offset + r) & 7];
}

/**
 * slide_sub_sums_sum - 向下滑动一个 SUB_WIN 行 (返回旧/新行总和)
 */
static void slide_sub_sums_sum(hash_ctx_t *ctx, const uint8_t *quant,
                                int img_w, int sx, int sy,
                                uint64_t *old_sum_out, uint64_t *new_sum_out)
{
    int phys = ctx->row_offset;
    uint64_t old_sum = 0, new_sum = 0;
    for (int c = 0; c < 8; c++) {
        old_sum += ctx->sub_sums[c][phys];
        ctx->sub_sums[c][phys] = sub_win_sum(quant, img_w, sx, sy, c, 7);
        new_sum += ctx->sub_sums[c][phys];
    }
    ctx->row_offset = (phys + 1) & 7;
    *old_sum_out = old_sum;
    *new_sum_out = new_sum;
}

/* ============================================================
 *  Compass aHash (罗盘哈希): 旋转/翻转自适应的 aHash 变体
 *
 *  8×8 子窗口和与全局均值 avg 比较得到 64 个比特。
 *  区别在于这些比特的组合顺序:
 *
 *    1. 起点: 从 4 个角落(左上/右上/左下/右下)中选"比特 1 数量最少"
 *       的角 (即最暗的角)。比特 1 由子窗口和 > avg 得到, 与比特生成
 *       共用同一个鲁棒阈值比较——避免直接比较子窗口和带来的
 *       微小数值差导致选择翻转的问题。
 *       从 k=4 (4×4 区域, 16 比特) 开始比较, 并列则扩大到 k=5..7;
 *       若直到 k=7 仍无法选出唯一最小, 回退到默认顺序 (见下)。
 *
 *    2. 方向: 起点确定后, 比较起点沿水平/垂直两个内侧方向的
 *       比特 1 数量, 取更少者作为第一行走向 (与起点同理, 基于
 *       鲁棒的比特而非原始和)。从 k=4 起步, 并列扩大到 k=7,
 *       仍无法分出大小则回退到默认方向。
 *
 *    3. 组合: 从起点出发沿方向走满第一行, 再垂直向窗口内侧逐行
 *       推进(光栅), 按扫描顺序拼出 64-bit hash。
 *
 *  回退策略 (方案二): 起点/方向无法确定时不再置 0, 而是回退到
 *  标准 aHash 顺序 (左上角起点、水平向右扫描)。这样匹配能力最差
 *  也等价于原 aHash, 不会因并列而丢失候选窗口。
 *
 *  旋转/翻转不变性: 图像旋转 90°/180°/270° 或水平/垂直翻转后,
 *  比特矩阵、角落区域与方向延伸区域的比特 1 计数在变换下同步
 *  变化且逐位同构, 因此相同内容的窗口会得到完全相同的 hash。
 * ============================================================ */

/**
 * compass_pick_start - 选起点: 4 个角落 k×k 区域比特 1 最少者
 *
 * 比特 = 子窗口和 > avg (与 aHash 相同的鲁棒阈值比较)。
 * 从 k=4 (4×4 区域, 16 比特) 起步, 并列时扩大到 k=5..7。
 * 返回 1 并输出起点 (out_r, out_c); k=7 仍并列返回 0 (调用方回退)。
 */
static int compass_pick_start(const hash_ctx_t *ctx, int *out_r, int *out_c)
{
    uint64_t avg = ctx->extra / 64;

    for (int k = 4; k <= 7; k++) {
        int o_tl = 0, o_tr = 0, o_bl = 0, o_br = 0;
        for (int r = 0; r < k; r++) {
            for (int c = 0; c < k; c++) {
                o_tl += sub_sum_at(ctx, c,     r)     > avg;  /* 左上 */
                o_tr += sub_sum_at(ctx, 7 - c, r)     > avg;  /* 右上 */
                o_bl += sub_sum_at(ctx, c,     7 - r) > avg;  /* 左下 */
                o_br += sub_sum_at(ctx, 7 - c, 7 - r) > avg;  /* 右下 */
            }
        }

        int ones[4] = { o_tl, o_tr, o_bl, o_br };
        int min = o_tl;
        if (o_tr < min) min = o_tr;
        if (o_bl < min) min = o_bl;
        if (o_br < min) min = o_br;

        int count = 0, best = -1;
        for (int i = 0; i < 4; i++) {
            if (ones[i] == min) { count++; best = i; }
        }
        if (count == 1) {
            switch (best) {
                case 0: *out_r = 0; *out_c = 0; break;  /* TL */
                case 1: *out_r = 0; *out_c = 7; break;  /* TR */
                case 2: *out_r = 7; *out_c = 0; break;  /* BL */
                default:*out_r = 7; *out_c = 7; break;  /* BR */
            }
            return 1;
        }
        /* 仍有并列: 扩大比较范围 */
    }
    return 0;  /* k=7 仍无法选出唯一最小 */
}

/**
 * compass_pick_direction - 选第一行方向: 起点两内侧方向上比特 1 更少者
 *
 * 水平方向 (dh_r, dh_c) 沿行向内, 垂直方向 (dv_r, dv_c) 沿列向内。
 * 从 k=4 起步, 沿方向延伸 k 个子窗口统计比特 1 数量, 并列扩大到 k=7。
 * 返回 1 并输出方向向量 (out_dr, out_dc); 无法分出大小返回 0 (调用方回退)。
 */
static int compass_pick_direction(const hash_ctx_t *ctx, int sr, int sc,
                                  int *out_dr, int *out_dc)
{
    uint64_t avg = ctx->extra / 64;

    /* 水平: 列向内; 垂直: 行向内 (起点必在角落, sr/sc ∈ {0,7}) */
    int dh_r = 0,     dh_c = (sc < 4) ? +1 : -1;
    int dv_r = (sr < 4) ? +1 : -1, dv_c = 0;

    for (int k = 4; k <= 7; k++) {
        int ones_h = 0, ones_v = 0;
        for (int i = 0; i < k; i++) {
            ones_h += sub_sum_at(ctx, sc + i * dh_c, sr + i * dh_r) > avg;
            ones_v += sub_sum_at(ctx, sc + i * dv_c, sr + i * dv_r) > avg;
        }
        if (ones_h < ones_v) { *out_dr = dh_r; *out_dc = dh_c; return 1; }
        if (ones_v < ones_h) { *out_dr = dv_r; *out_dc = dv_c; return 1; }
    }
    return 0;  /* k=7 仍无法分出大小 */
}

/**
 * compass_compute_hash - 从 sub_sums/extra 组合 hash (init 与 slide 共用)
 *
 * 光栅扫描: 每行沿方向 (dr,dc) 走 8 个子窗口, 行间沿 (er,ec) 向
 * 窗口内侧推进。按扫描顺序比较 avg 逐比特生成 64-bit hash。
 * 起点/方向无法确定时回退默认顺序 (左上角 + 水平内向), 保证
 * 匹配能力最差等于原 aHash, 而不是置 0 丢失候选。
 */
static void compass_compute_hash(hash_ctx_t *ctx)
{
    uint64_t avg = ctx->extra / 64;

    int sr, sc;
    if (!compass_pick_start(ctx, &sr, &sc)) {
        /* 回退: 标准 aHash 起点 (左上角) */
        sr = 0; sc = 0;
    }

    int dr, dc;
    if (!compass_pick_direction(ctx, sr, sc, &dr, &dc)) {
        /* 回退: 水平内向方向 (起点在左列向右, 右列向左, 永不越界) */
        dr = 0; dc = (sc < 4) ? +1 : -1;
    }

    /* 行推进方向 (er,ec): 垂直于第一行方向, 指向窗口内部 */
    int er = (dc != 0) ? ((sr < 4) ? +1 : -1) : 0;
    int ec = (dr != 0) ? ((sc < 4) ? +1 : -1) : 0;

    uint64_t h = 0;
    int bit = 0;
    for (int row = 0; row < 8; row++) {
        int rr = sr + row * er;
        int cc = sc + row * ec;
        for (int col = 0; col < 8; col++) {
            if (sub_sum_at(ctx, cc, rr) > avg)
                h |= (1ULL << bit);
            bit++;
            rr += dr;
            cc += dc;
        }
    }
    ctx->hash = h;
}

void compass_ahash_init(hash_ctx_t *ctx, const uint8_t *quant,
                        int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    fill_sub_sums(ctx, quant, img_w, sx, sy);

    uint64_t total = 0;
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            total += sub_sum_at(ctx, c, r);
    ctx->extra = total;

    compass_compute_hash(ctx);
}

void compass_ahash_slide(hash_ctx_t *ctx, const uint8_t *quant,
                         int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    uint64_t old_sum, new_sum;
    slide_sub_sums_sum(ctx, quant, img_w, sx, sy, &old_sum, &new_sum);
    ctx->extra = ctx->extra - old_sum + new_sum;

    compass_compute_hash(ctx);
}

/* ============================================================
 *  统一滑动窗口特征提取
 * ============================================================ */

int compute_window_feature(const uint8_t *quant, int data_w, int data_h,
                          feature_t features[NUM_FEATURES],
                          int win_w, int win_h,
                          hash_init_fn init_fn,
                          hash_slide_fn slide_fn,
                          const char *method_name,
                          int16_t feat_x[NUM_FEATURES],
                          int16_t feat_y[NUM_FEATURES])
{
    if (data_w < win_w || data_h < win_h) {
        fprintf(stderr, "[pipe_feature] %s: 数据太小 (%dx%d < %dx%d), 跳过\n",
                method_name, data_w, data_h, win_w, win_h);
        for (int i = 0; i < NUM_FEATURES; i++) {
            memset(&features[i], 0, sizeof(feature_t));
            feat_x[i] = -1;
            feat_y[i] = -1;
        }
        return -1;
    }

    int scan_w = data_w - win_w + 1;
    int scan_h = data_h - win_h + 1;
    int num_candidates = scan_w * scan_h;

    uint64_t *candidates = (uint64_t *)malloc((size_t)num_candidates * sizeof(uint64_t));
    if (!candidates) return -1;

    int slide_step = SUB_WIN;  /* = FEATURE_WIN_SIZE / 8 */

    int idx = 0;
    hash_ctx_t *ctx_arr = (hash_ctx_t *)malloc((size_t)slide_step * sizeof(hash_ctx_t));
    if (!ctx_arr) {
        free(candidates);
        return -1;
    }

    for (int sx = 0; sx < scan_w; sx++) {
        /* 初始化每列的 slide_step 个上下文 */
        for (int k = 0; k < slide_step && k < scan_h; k++) {
            init_fn(&ctx_arr[k], quant, data_w, sx, k, win_w, win_h);
            candidates[idx++] = ctx_arr[k].hash;
        }
        /* 向下滚动滑动 */
        for (int sy = slide_step; sy < scan_h; sy++) {
            int k = sy % slide_step;
            slide_fn(&ctx_arr[k], quant, data_w, sx, sy, win_w, win_h);
            candidates[idx++] = ctx_arr[k].hash;
        }
    }

    free(ctx_arr);

    select_features_by_linear_transform(candidates, num_candidates, features,
                                         scan_w, scan_h, 1 /* col_major */,
                                         feat_x, feat_y);

    free(candidates);
    return 0;
}

/* ============================================================
 *  PIXEL_WINDOW 特定包装函数
 * ============================================================ */

int compute_pixel_window_feature(const image_t *img,
                                 feature_t features[NUM_FEATURES],
                                 int win_w, int win_h,
                                 hash_init_fn init_fn,
                                 hash_slide_fn slide_fn,
                                 const char *method_name,
                                 int16_t feat_x[NUM_FEATURES],
                                 int16_t feat_y[NUM_FEATURES])
{
    int img_w = img->width;
    int img_h = img->height;
    const uint8_t *y_data = img->data;

    size_t npixels = (size_t)img_w * img_h;
    uint8_t *quant = (uint8_t *)malloc(npixels);
    if (!quant) return -1;

    for (size_t i = 0; i < npixels; i++)
        quant[i] = y_data[i] / QUANT_DIV;

    int rc = compute_window_feature(quant, img_w, img_h, features,
                                      win_w, win_h, init_fn, slide_fn,
                                      method_name, feat_x, feat_y);

    free(quant);
    return rc;
}

/* ============================================================
 *  DCT_WINDOW 特定包装函数
 * ============================================================ */

int compute_dct_window_feature(const dct_coeff_t *dct,
                               feature_t features[NUM_FEATURES],
                               int win_w, int win_h,
                               hash_init_fn init_fn,
                               hash_slide_fn slide_fn,
                               const char *method_name,
                               int16_t feat_x[NUM_FEATURES],
                               int16_t feat_y[NUM_FEATURES])
{
    const int16_t *y_coeffs = dct->coeffs[0];
    int blocks_w = dct->blocks_w[0];
    int blocks_h = dct->blocks_h[0];

    size_t num_blocks = (size_t)blocks_w * blocks_h;
    uint8_t *quant = (uint8_t *)malloc(num_blocks);
    if (!quant) return -1;

    for (size_t i = 0; i < num_blocks; i++) {
        int16_t dc = y_coeffs[i * 64];
        quant[i] = (uint8_t)((dc / QUANT_DIV + 128) & 0xFF);
    }

    int rc = compute_window_feature(quant, blocks_w, blocks_h, features,
                                      win_w, win_h, init_fn, slide_fn,
                                      method_name, feat_x, feat_y);

    free(quant);
    return rc;
}

/* ============================================================
 *  Feature init/cleanup/process (注册到方法表)
 * ============================================================ */

int feature_window_init(void)
{
    DPRINTF("[feature] 初始化完成 (方法: compass_ahash, 窗口=%dx%d, SUB_WIN=%d, QUANT_DIV=%d)\n",
           FEATURE_WIN_SIZE, FEATURE_WIN_SIZE, SUB_WIN, QUANT_DIV);
    return 0;
}
void feature_window_cleanup(void) { }

int feature_window_process(pipe_item_t *item)
{
    if (!item || !item->image) {
        fprintf(stderr, "[feature_window] item=%p, image=%p\n", (void*)item, item ? (void*)item->image : NULL);
        return -1;
    }

    int win_w = FEATURE_WIN_SIZE;
    int win_h = FEATURE_WIN_SIZE;

    /* 唯一固定方法: Compass aHash */
    int rc = compute_pixel_window_feature(item->image, item->features,
                                         win_w, win_h,
                                         compass_ahash_init,
                                         compass_ahash_slide,
                                         "compass_ahash",
                                         item->feat_x, item->feat_y);

    #if DEBUG_PRINTF
    {
        /* feature_t.vector 为 8 字节小端存储 (vector[0] 是最低字节),
         * 按与 feature_hash 一致的方式拼回完整 64-bit 特征值再打印 */
        uint64_t f0 = 0;
        for (int i = 0; i < FEATURE_DIM; i++)
            f0 |= ((uint64_t)item->features[0].vector[i]) << (i * 8);
        fprintf(stderr, "[feature_window] 提取完成: %s, rc=%d, feats[0]=%016llx\n",
                item->filepath, rc, (unsigned long long)f0);
    }
    #endif

    return rc;
}
