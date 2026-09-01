/**
 * search_transform.c - search 模块: 变换检测预计算
 *
 * search 匹配成功并持有 held_base 引用后执行 (由 pipe_search.c 的匹配
 * 分支调用), 结果存入 item->trans_rot/flip/ox/oy, diff 阶段直接消费
 * 做路径分派。
 *
 * 为什么提前到 search: 差量链规则 ("DCT_SUB 只以无损为 base") 要求选
 * base 时即判定候选 base 的链性质, 判定必须在 search 闭合, 等 diff
 * 就晚了。
 *
 * 可行性: 检测仅依赖双方特征字段与 base 宽高 (不需要 DCT/像素数据),
 * 且特征只读——search/diff 两时刻输入相同, 预计算与 diff 端原判定
 * 逐条一致。base 被逐出时走 reload 打回, 重查成功后 image 完整,
 * 宽高总是可用 (无需给常驻特征副本加宽高字段)。
 *
 * (原 compass_detect_transform, 自 diff_common.c 移入 search 模块)
 */
#include "image_dedup.h"
#include "search_internal.h"

/**
 * transform_feature_point - 特征窗口左上角 (x,y) 的旋转/翻转。
 *
 * 特征窗口是 win×win 的正方形, 变换时以窗口整体为单位:
 *   - rot90: 窗口 [x,x+win)×[y,y+win) → [h-win-y, h-y)×[x, x+win),
 *     新左上角 (h-win-y, x)
 *   - flipH: → (w-win-x, y)
 * flip 仅取 0(无)/1(水平): 垂直翻转 = 顺时针 180° + 水平翻转
 * (D4 对称群全部 8 个元素均可用 4 旋转 × {无, 水平翻转} 表达), 不单独枚举。
 * 输出变换后坐标 (nx,ny) 及变换后图像尺寸 (nw,nh)。
 */
static void transform_feature_point(int x, int y, int w, int h, int win,
                                    int rot, int flip,
                                    int *nx, int *ny, int *nw, int *nh)
{
    int tx = x, ty = y, tw = w, th = h;
    switch (rot) {
        case 1: /* 顺时针90° */
            tx = h - win - y; ty = x; tw = h; th = w;
            break;
        case 2: /* 180° */
            tx = w - win - x; ty = h - win - y;
            break;
        case 3: /* 270° */
            tx = y; ty = w - win - x; tw = h; th = w;
            break;
        default:
            break;
    }
    switch (flip) {
        case 1: /* 水平翻转 */
            tx = tw - win - tx;
            break;
        default:
            break;
    }
    *nx = tx; *ny = ty; *nw = tw; *nh = th;
}

/**
 * best_vote - 从投票集中选出现次数最多的 (ox, oy)
 */
static int best_vote(int16_t *votes_x, int16_t *votes_y, int nv,
                     int16_t *out_ox, int16_t *out_oy)
{
    *out_ox = 0;
    *out_oy = 0;
    if (nv <= 0) return 0;
    int best_idx = 0, best_count = 0;
    for (int i = 0; i < nv && best_count < (nv+1)/2; i++) {
        int count = 0;
        for (int j = 0; j < nv; j++) {
            if (votes_x[i] == votes_x[j] && votes_y[i] == votes_y[j])
                count++;
        }
        if (count > best_count) {
            best_count = count;
            best_idx = i;
        }
    }
    *out_ox = votes_x[best_idx];
    *out_oy = votes_y[best_idx];
    return best_count;
}

int search_transform_detect(const pipe_item_t *cur, const pipe_item_t *base,
                            int *out_rot, int *out_flip,
                            int16_t *out_ox, int16_t *out_oy)
{
    int base_w = base->image->width;
    int base_h = base->image->height;

    int best_votes = 0;
    int best_rot = 0, best_flip = 0;
    int16_t best_ox = 0, best_oy = 0;

    /* D4 对称群共 8 个元素: 4 旋转 × {无, 水平翻转}。垂直翻转 = rot=2 + flip=1,
     * 12 种 (rot, flip) 枚举中垂直翻转一族全部与旋转+水平翻转族等价, 归一化即可。 */
    for (int rot = 0; rot < 4; rot++) {
        for (int flip = 0; flip < 2; flip++) {
            int16_t votes_x[NUM_FEATURES], votes_y[NUM_FEATURES];
            int nv = 0;

            for (int i = 0; i < NUM_FEATURES; i++) {
                if (cur->feat_x[i] < 0 || cur->feat_y[i] < 0) continue;
                if (base->feat_x[i] < 0 || base->feat_y[i] < 0) continue;
                if (!feature_equal(&cur->features[i], &base->features[i])) continue;

                /* 将 base 特征坐标按当前情况变换 (特征窗口左上角语义) */
                int nx, ny, nw, nh;
                transform_feature_point(base->feat_x[i], base->feat_y[i],
                                        base_w, base_h, FEATURE_WIN_SIZE,
                                        rot, flip,
                                        &nx, &ny, &nw, &nh);
                /* offset 语义与 detect_crop_offset (diff 端) 一致:
                 * 特征点相同 → cur 坐标 + offset = base_t 坐标,
                 * 即 offset = base_t - cur = nx - cur_feat。 */
                int16_t ox = (int16_t)(nx - cur->feat_x[i]);
                int16_t oy = (int16_t)(ny - cur->feat_y[i]);
                votes_x[nv] = ox;
                votes_y[nv] = oy;
                nv++;
            }

            int16_t ox, oy;
            int cnt = best_vote(votes_x, votes_y, nv, &ox, &oy);
            if (cnt > best_votes) {
                best_votes = cnt;
                best_rot = rot;
                best_flip = flip;
                best_ox = ox;
                best_oy = oy;
            }
        }
    }

    *out_rot = best_rot;
    *out_flip = best_flip;
    *out_ox = best_ox;
    *out_oy = best_oy;
    return best_votes;
}
