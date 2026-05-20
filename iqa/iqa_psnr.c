/**
 * iqa_psnr.c - PSNR (Peak Signal-to-Noise Ratio) 图像质量评估
 *
 * PSNR = 10 * log10(MAX^2 / MSE)
 * MAX = 255 (8-bit)
 * MSE = Σ(a[i] - b[i])² / N
 */
#include <math.h>
#include <stddef.h>
#include <stdint.h>

double iqa_psnr(const uint8_t *a, const uint8_t *b,
                   int width, int height)
{
    size_t n = (size_t)width * height;
    double mse = 0.0;
    for (size_t i = 0; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        mse += d * d;
    }
    mse /= n;
    if (mse == 0.0)
        return 100.0;  /* 完全相同 */
    return 10.0 * log10(255.0 * 255.0 / mse);
}
