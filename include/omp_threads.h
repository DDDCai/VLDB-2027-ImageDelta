/**
 * omp_threads.h - OpenMP 线程数统一设置
 *
 * 线程数由编译期宏 COMPASS_NTHREADS 统一控制 (在 Makefile 中通过
 * -DCOMPASS_NTHREADS=<n> 传入), 各可执行程序 (image_dedup / pxdedup /
 * recompress / iqa) 在 main() 启动时调用 setup_omp_threads(),
 * 使所有并行区域统一使用该线程数。
 *
 * 语义:
 *   COMPASS_NTHREADS > 0  -> omp_set_num_threads(COMPASS_NTHREADS)
 *   COMPASS_NTHREADS == 0 -> 不干预, 用 OpenMP 默认 (OMP_NUM_THREADS / 逻辑核数)
 *
 * 非 OpenMP 编译时 (_OPENMP 未定义) 为空操作, 各程序均可安全 include。
 * 注意: 显式 num_threads 子句优先于 omp_set_num_threads()。
 */
#ifndef COMPASS_OMP_THREADS_H
#define COMPASS_OMP_THREADS_H

/* Makefile 未传入 -DCOMPASS_NTHREADS 时的兜底: 0 = 不干预 */
#ifndef COMPASS_NTHREADS
#define COMPASS_NTHREADS 0
#endif

#ifdef _OPENMP
#include <omp.h>

static inline void setup_omp_threads(void)
{
#if COMPASS_NTHREADS > 0
    omp_set_num_threads(COMPASS_NTHREADS);
#endif
}
#else
static inline void setup_omp_threads(void) {}
#endif

#endif /* COMPASS_OMP_THREADS_H */
