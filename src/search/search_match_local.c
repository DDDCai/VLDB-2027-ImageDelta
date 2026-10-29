/**
 * search_match_local.c - search pipe: 局部特征检索 + 几何投票
 *
 * 由 pipe_search_probe 在取 g_search_mutex **之前** 调用:
 * worker 往返是毫秒级, 持锁调用会把 diff/write 一起拖住。search 为单线程,
 * 调用期间没有其他 probe 改变索引可见性, 因此"先匹配后加锁"语义安全。
 *
 * 可见性由 PUBLISH 时机保证: 只有已 settle/commit 的图在 worker 索引里,
 * 与 compass "入库即可被匹配" 一致。
 */
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "image_dedup.h"
#include "localfeat.h"

int search_match_local(pipe_item_t *item, char *best_filepath,
                       size_t best_size, lf_match_t *out)
{
    if (!item || !best_filepath || best_size == 0 || !out) return 0;
    best_filepath[0] = '\0';
    memset(out, 0, sizeof *out);
    return localfeat_query(item->filepath, best_filepath, best_size, out);
}

/* ============================================================
 *  平移精化 (SAD 网格搜索)
 *
 * 为什么需要: XFeat 的关键点在 1/8 分辨率热图上取 argmax 再缩放回原图,
 * 单点坐标有 ±3px 量级的量化抖动 —— 位移中位数只能给出"大致对齐"。
 * 而差量压缩要求逐像素精确对齐 (差 1px 残差就爆炸), 所以这里用两图 Y
 * 平面的 SAD 在 ±LF_REFINE_R 内做整数搜索, 把平移钉到精确像素。
 *
 * 这一步的成本记在局部特征基线账上 (compass 的窗口位置本身就是逐像素
 * 的, 不需要这步)。stride 采样控制代价: 1MP 图约 1~2 ms。
 *
 * D4 (rot!=0 或 flip!=0) 时 offset 位于 base_t 帧 (base_t = T(base)),
 * SAD 必须按 T 把 base_t 坐标映射回 base 像素再取样, 否则精化会把
 * 对齐结果推向噪声极小值 (差量因此崩掉)。
 * ============================================================ */
#define LF_REFINE_R      6
#define LF_REFINE_STRIDE 8

/**
 * base_t_to_base - base_t 帧坐标 -> base 原生像素坐标
 *
 * 与 diff_compass.c 的 compass_transform_point 严格互逆
 * (rot: 顺时针 rot*90 度; flip: 旋转后水平翻转)。
 */
static void base_t_to_base(int x, int y, int w, int h, int rot, int flip,
                           int *bx, int *by)
{
    int nw = (rot == 1 || rot == 3) ? h : w;   /* 变换后宽度 */
    if (flip) x = (nw - 1) - x;
    switch (rot) {
        case 1:  *bx = y;         *by = (h - 1) - x; break;
        case 2:  *bx = (w - 1) - x; *by = (h - 1) - y; break;
        case 3:  *bx = (w - 1) - y; *by = x;         break;
        default: *bx = x;         *by = y;         break;
    }
}

/**
 * sad_at_shift - offset 为 (ox,oy) 时的平均绝对差
 *
 * cur 的像素 (x,y) 对应 base_t 的 (x+ox, y+oy), 再经 T^-1 取 base 像素。
 * rot=0/flip=0 时退化为原来的逐像素平移搜索。
 */
static long sad_at_shift(const uint8_t *cur, int cw, int ch,
                         const uint8_t *base, int bw, int bh,
                         int rot, int flip, int ox, int oy)
{
    int nw = (rot == 1 || rot == 3) ? bh : bw;   /* base_t 宽 */
    int nh = (rot == 1 || rot == 3) ? bw : bh;   /* base_t 高 */

    int x0 = ox < 0 ? -ox : 0;
    int y0 = oy < 0 ? -oy : 0;
    int x1 = cw;
    int y1 = ch;
    if (ox + x1 > nw) x1 = nw - ox;
    if (oy + y1 > nh) y1 = nh - oy;
    if (x1 - x0 < 32 || y1 - y0 < 32) return LONG_MAX;

    long sum = 0;
    long n = 0;
    for (int y = y0; y < y1; y += LF_REFINE_STRIDE) {
        const uint8_t *rc = cur + (size_t)y * cw;
        for (int x = x0; x < x1; x += LF_REFINE_STRIDE) {
            int bx, by;
            base_t_to_base(x + ox, y + oy, bw, bh, rot, flip, &bx, &by);
            sum += abs((int)rc[x] - (int)base[(size_t)by * bw + bx]);
            n++;
        }
    }
    return n > 0 ? sum / n : LONG_MAX;
}

void lf_refine_offset(const image_t *cur, const image_t *base,
                      int rot, int flip, int *ox, int *oy)
{
    if (!cur || !base || !cur->data || !base->data || !ox || !oy) return;

    const int cx = *ox, cy = *oy;
    long best = LONG_MAX;
    int bx = cx, by = cy;

    for (int dy = -LF_REFINE_R; dy <= LF_REFINE_R; dy++) {
        for (int dx = -LF_REFINE_R; dx <= LF_REFINE_R; dx++) {
            long s = sad_at_shift(cur->data, cur->width, cur->height,
                                  base->data, base->width, base->height,
                                  rot, flip, cx + dx, cy + dy);
            if (s < best) { best = s; bx = cx + dx; by = cy + dy; }
        }
    }
    *ox = bx;
    *oy = by;
}
