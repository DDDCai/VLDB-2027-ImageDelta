/**
 * iqa_ssim.c - SSIM (Structural Similarity Index) 图像质量评估
 *
 * 实现在 8×8 窗口上计算 SSIM, 使用盒式滤波器 (滑动平均).
 *
 * SSIM(x, y) = (2·μx·μy + C1) · (2·σxy + C2)
 *              ─────────────────────────────────
 *              (μx² + μy² + C1) · (σx² + σy² + C2)
 *
 * C1 = (K1·L)², C2 = (K2·L)²
 * K1 = 0.01, K2 = 0.03, L = 255
 *
 * 参考: Wang et al., "Image Quality Assessment: From Error Visibility
 *       to Structural Similarity", IEEE TIP 2004.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SSIM_K1  0.01
#define SSIM_K2  0.03
#define SSIM_L   255.0
#define SSIM_WIN 8

static const double C1 = (SSIM_K1 * SSIM_L) * (SSIM_K1 * SSIM_L);
static const double C2 = (SSIM_K2 * SSIM_L) * (SSIM_K2 * SSIM_L);

/**
 * compute_means - 在 width×height 上计算 K×K 窗口均值
 *   输出 mu_x, mu_y (调用者分配 width*height 大小)
 *
 * 使用盒式滤波: 先按行累积, 再按列累积, O(N) 时间.
 */
static void compute_means(const uint8_t *a, const uint8_t *b,
                           int w, int h, int K,
                           double *mu_x, double *mu_y)
{
    int half = K / 2;

    /* 行累积 */
    double *row_sum_x = calloc((size_t)w * h, sizeof(double));
    double *row_sum_y = calloc((size_t)w * h, sizeof(double));
    if (!row_sum_x || !row_sum_y) { free(row_sum_x); free(row_sum_y); return; }

    for (int y = 0; y < h; y++) {
        double sum_x = 0.0, sum_y = 0.0;
        for (int x = 0; x < w + half; x++) {
            if (x < w) { sum_x += a[y * w + x]; sum_y += b[y * w + x]; }
            if (x >= K) { sum_x -= a[y * w + (x - K)]; sum_y -= b[y * w + (x - K)]; }
            if (x >= half && x < w + half) {
                int cx = x - half;
                if (cx < 0) cx = 0; else if (cx >= w) cx = w - 1;
                row_sum_x[y * w + cx] = sum_x;
                row_sum_y[y * w + cx] = sum_y;
            }
        }
    }

    /* 列累积 */
    int win_area = K * K;
    for (int x = 0; x < w; x++) {
        double col_x = 0.0, col_y = 0.0;
        for (int yy = 0; yy < h + half; yy++) {
            int y = yy < h ? yy : h - 1;
            if (yy < h) { col_x += row_sum_x[y * w + x]; col_y += row_sum_y[y * w + x]; }
            if (yy >= K) {
                int py = yy - K;
                if (py >= 0 && py < h) {
                    col_x -= row_sum_x[py * w + x];
                    col_y -= row_sum_y[py * w + x];
                }
            }
            if (yy >= half && yy < h + half) {
                int cy = yy - half;
                if (cy < 0) cy = 0; else if (cy >= h) cy = h - 1;
                mu_x[cy * w + x] = col_x / win_area;
                mu_y[cy * w + x] = col_y / win_area;
            }
        }
    }

    free(row_sum_x);
    free(row_sum_y);
}

double iqa_ssim(const uint8_t *a, const uint8_t *b,
                   int width, int height)
{
    int w = width, h = height;
    int K = SSIM_WIN;
    if (w < K || h < K) K = w < h ? w : h;  /* fallback for tiny images */
    if (K < 2) K = 2;

    size_t n = (size_t)w * h;
    double *mu_x = calloc(n, sizeof(double));
    double *mu_y = calloc(n, sizeof(double));
    if (!mu_x || !mu_y) { free(mu_x); free(mu_y); return 0.0; }

    compute_means(a, b, w, h, K, mu_x, mu_y);

    double ssim_sum = 0.0;
    int    count    = 0;

    /* 对每个像素计算窗口 SSIM */
    int half = K / 2;

    /* 每个点的 sigma_x², sigma_y², sigma_xy 也用窗口均值计算 */
    /* 重新用盒式滤波计算 E[x²], E[y²], E[xy] */

    /* --- 行累积: x², y², xy --- */
    double *row_xx = calloc(n, sizeof(double));
    double *row_yy = calloc(n, sizeof(double));
    double *row_xy = calloc(n, sizeof(double));
    if (!row_xx || !row_yy || !row_xy) {
        free(row_xx); free(row_yy); free(row_xy);
        free(mu_x); free(mu_y);
        return 0.0;
    }

    for (int y = 0; y < h; y++) {
        double sxx = 0.0, syy = 0.0, sxy = 0.0;
        for (int x = 0; x < w + half; x++) {
            if (x < w) {
                double va = a[y * w + x], vb = b[y * w + x];
                sxx += va * va; syy += vb * vb; sxy += va * vb;
            }
            if (x >= K) {
                int px = x - K;
                double va = a[y * w + px], vb = b[y * w + px];
                sxx -= va * va; syy -= vb * vb; sxy -= va * vb;
            }
            if (x >= half && x < w + half) {
                int cx = x - half;
                if (cx < 0) cx = 0; else if (cx >= w) cx = w - 1;
                row_xx[y * w + cx] = sxx;
                row_yy[y * w + cx] = syy;
                row_xy[y * w + cx] = sxy;
            }
        }
    }

    /* 列累积并计算 SSIM */
    int win_area = K * K;
    for (int x = 0; x < w; x++) {
        double cxx = 0.0, cyy = 0.0, cxy = 0.0;
        for (int yy = 0; yy < h + half; yy++) {
            int y = yy < h ? yy : h - 1;
            if (yy < h) { cxx += row_xx[y * w + x]; cyy += row_yy[y * w + x]; cxy += row_xy[y * w + x]; }
            if (yy >= K) {
                int py = yy - K;
                if (py >= 0 && py < h) {
                    cxx -= row_xx[py * w + x];
                    cyy -= row_yy[py * w + x];
                    cxy -= row_xy[py * w + x];
                }
            }
            if (yy >= half && yy < h + half) {
                int cy = yy - half;
                if (cy < 0) cy = 0; else if (cy >= h) cy = h - 1;
                size_t idx = (size_t)cy * w + x;

                double e_xx = cxx / win_area;
                double e_yy = cyy / win_area;
                double e_xy = cxy / win_area;

                double mx = mu_x[idx], my = mu_y[idx];
                double vx = e_xx - mx * mx;
                double vy = e_yy - my * my;
                double vxy = e_xy - mx * my;

                /* 数值安全: clamp 方差到 0 */
                if (vx < 0.0) vx = 0.0;
                if (vy < 0.0) vy = 0.0;

                double num = (2.0 * mx * my + C1) * (2.0 * vxy + C2);
                double den = (mx * mx + my * my + C1) * (vx + vy + C2);
                ssim_sum += num / den;
                count++;
            }
        }
    }

    free(mu_x); free(mu_y);
    free(row_xx); free(row_yy); free(row_xy);

    return count > 0 ? ssim_sum / count : 1.0;
}
