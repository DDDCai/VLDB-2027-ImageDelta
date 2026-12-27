/**
 * feature_common.c - 特征提取模块公共实现
 */
#include "feature_common.h"

/* #pragma 参数不做宏展开, 用 _Pragma + 两层宏实现 "先展开 NUM_FEATURES 再字符串化"。
 * 展开结果: _Pragma("GCC unroll 8"), 使展开份数自动跟随 NUM_FEATURES。 */
#define COMPASS_PRAGMA_HELPER(x) _Pragma(#x)
#define COMPASS_PRAGMA(x)        COMPASS_PRAGMA_HELPER(x)
#define COMPASS_UNROLL_FEATURES  COMPASS_PRAGMA(GCC unroll NUM_FEATURES)

/* 线性变换参数: y = k * x + b (mod 2^64), 共 64 组。
 * 前 16 组为历史参数 (保持不变, 保证既有实验特征逐位一致);
 * 第 17~32 组为第一批扩展;
 * 第 33~64 组为第二批扩展 (由 splitmix64(seed=0x243F6A8885A308D3) 生成,
 * k 取生成值 | 1 保证奇数——奇数模 2^64 可逆, 特征区分度更好)。
 * 新增组一律追加在尾部, NUM_FEATURES ≤ 32 的特征索引不受影响。
 * NUM_FEATURES 上限 64 (见 include/image_dedup.h)。 */
const uint64_t g_lin_k[] = {
    0x76931fac9dab2b37, 0xc248b87d6ae33f9b, 0x62d7183a5d5789e5, 0xb2d6b441e2411dc7, 
    0x09e111c7e1e7acb5, 0xf8cac0bb2fc4c8bd, 0x2ae3baaab9165cc3, 0x58e199cb89f51b13, 
    0x5f7091a5abb0874d, 0xf3e8cb4543a5eb93, 0xb0441e9ca4c2b0fb, 0x3d30875cbf29abd5, 
    0xb1acf38984b35ae9, 0x82809dd4cfe7abc5, 0xc61baa52e053b4c3, 0x643f204ef259d2e9,
    0x8878d3275c1d1d51, 0xe7f97c41cd581269, 0xe801bd1a8cb22c9d, 0xbab313825a1258a7,
    0x9b6780fd5993bba9, 0xb371b6ffd7d72ded, 0xdf643c0cc7c5165d, 0xe435c06fdf4e7fdf,
    0x07b44e7ce53bfec5, 0x8bd16aeea0db18f3, 0xae6479965b3e62fb, 0xcd5abed2905ff5b5,
    0x4b19bbfaafaeae9d, 0xda79bba27a3642e3, 0x7f2e27bce87949a9, 0xf7dbc71c4f1f922b,
    0x2cb0f69f4abea221, 0x93a9bdb51e5d5285, 0xea23449128f3064b, 0x4534183a9817a9a3,
    0xecfadd4d91d6e533, 0x551da43bcaf14a9d, 0x5d90b829d18b8789, 0x12c0effa6de2de9b,
    0x6b66a86e2a0bbf07, 0xaf08cdb219bb7e6f, 0x800b285604529ba9, 0xb0ab1a6c7b1a1333,
    0x0c170cefe1c82ff1, 0x79d65d9d4bf5fbd9, 0xf7cfa03e3858c593, 0xecda85ebdbeb4377,
    0xc6dc0ad52096cdb5, 0x055dba93be096ea7, 0xb699cd922647e32b, 0x20a168a9b29a182d,
    0xb140c25c49b90987, 0xcbed808e1291b969, 0xea661ad8227fba8f, 0x5618c2a2cc10660d,
    0x58bdf1cab941c259, 0xcf5b9386d0922181, 0xb6c0f584c940c96d, 0xdfba8863bc6e41c9,
    0x8879fc0ecaa43633, 0x23b87ad281ce4c67, 0xfe6cfdd6360eafab, 0x887ee6f3b00b01df
};

const uint64_t g_lin_b[] = {
    0x38667b6ed2b2fcab, 0x04abae8676e318b4, 0x02a7d15b30d2d7dd, 0xb78650cc6af82bc3, 
    0xd7aa805b02dd9aa5, 0x23b7374a1323ee6b, 0x516d1b81e5f709c2, 0xc790edaf1c3fa9b0, 
    0xa1dbc6dabc2b5ed2, 0x67244c458752002b, 0x106d6381fad58a7e, 0x193657bde0fe0291, 
    0x20f8379316891f82, 0x8b8d24a049e5b86d, 0x855bcfed56765f9d, 0xa1ac54caeaf9257a,
    0x5e900370293c7a33, 0xdeccb17dfc9616db, 0x43bcc35f832284e1, 0x01fc55859e885d86,
    0x82e69c29f6ea17b2, 0x02e53691adb8f08b, 0x7b9543739047e08e, 0x700c9fd38d58f148,
    0x3291c5e0625a7892, 0xd5d0ad2aa2c68a1b, 0x950aee4a96e2d0ab, 0x85fd9f1e576725d8,
    0xea2725b5b249e343, 0xc2cb6e9735a6e024, 0xdbf98e3cb0320d1b, 0x84fce1b817ecac8a,
    0x2d07395e91d0f75a, 0x9bdd96b1c4ee70f2, 0xfa54930ac83d3782, 0x855ebd7281e70ec5,
    0x1a03aed7c879ec12, 0xc95580ae228bb8c1, 0xf8046fca52b50c87, 0xd7e9b379867b4aa3,
    0x0e214a86e0cb6a8a, 0x68e78791095c43dc, 0x563d44624c246075, 0x5b7ecf34a79adb67,
    0x4c4100de5e0e00be, 0x58941143d90c9a1a, 0xffe21bbfd6c22c1e, 0xa230727b3de84d6f,
    0xf99aa9899993f523, 0xeb434157d6588451, 0x0c511a31c8a53101, 0x87f4f18572370512,
    0x1e4fd7beb4485249, 0xf24e09d097f82028, 0x6e0c8ad3f4b429af, 0xa13ca34028b8d67b,
    0xddb0ff9adac54cca, 0xbbb24983e075f22d, 0xcb86fd235a5765fb, 0x436eb9ce4f504220,
    0x1422585696e2c5e9, 0x48689e8a6234f790, 0xc43cb18753e9c3ba, 0xf0fb679e9f1dae30
};

/* 编译期防御: 表长必须 ≥ NUM_FEATURES, 否则 select 阶段越界访问 */
_Static_assert(sizeof(g_lin_k) / sizeof(g_lin_k[0]) >= NUM_FEATURES &&
               sizeof(g_lin_b) / sizeof(g_lin_b[0]) >= NUM_FEATURES,
               "线性变换参数表长度不足 NUM_FEATURES, 请扩充 g_lin_k/g_lin_b");

/* ============================================================
 *  select 阶段 SIMD 加速 (受全局 SIMD_LEVEL 上限 + 运行时分派控制)
 *
 *  f-lane 布局: 每组 8 个特征的 (k,b) 装入一个 zmm (8×u64 恰满载),
 *  候选 broadcast 后一次完成该组仿射变换 + 无符号 min:
 *    v_tf = v_k * v_c + v_b   (vpmullq, AVX512DQ; mod 2^64 与标量溢出一致)
 *    upd  = v_tf < v_min      (无符号严格小于; v_min 初始 UINT64_MAX)
 *    v_min / v_idx = mask blend (argmin 无分支写回)
 *
 *  两路径语义完全一致: min_tf 初始 UINT64_MAX, 均只以严格 tf < min_tf
 *  更新 (标量版原 min_idx[f]<0 || tf<min_tf[f] 的前置判断已删——曾以
 *  filled 掩码复刻"首候选必接受", 实为防御 tf==UINT64_MAX 的病态
 *  情形, 概率 2^-64/候选不可达, 已统一删除)。50 图全流程 diff 验证
 *  逐位一致。
 *
 *  实测 (1M 候选, 微基准): 标量 5.1ms → AVX512 2.9ms (**1.77 倍**)。
 *  瓶颈是 SKX vpmullq 吞吐 (实测: 依赖链延迟 14 拍 vs 多链吞吐
 *  2.6 拍/条; 每候选 1 条乘法数学上不可省 → ≥2.6 拍/候选的地板)。
 *  曾试过 2 路候选分段累加 + 向量归约拆 v_min 依赖链, 实测无额外
 *  收益, 已回退为单路简单实现。
 *  NUM_FEATURES=8 时 min 状态全程驻 zmm; 更大值 (≤64) 分组处理。
 *  循环融合 (单遍扫 candidates) 保留。运行时检测 avx512f+avx512dq,
 *  不支持回退标量 (结果逐位一致)。
 * ============================================================ */
#if SIMD_LEVEL >= 1
#include <immintrin.h>

#if SIMD_LEVEL >= 3
#define SEL_NGRP  ((NUM_FEATURES + 7) / 8)   /* 特征按 8 lane 分组数 */

__attribute__((target("avx512f,avx512dq")))
static void select_features_linear_avx512(const uint64_t *candidates,
                                          int num_candidates,
                                          uint64_t *min_tf_out,
                                          int64_t *min_idx_out)
{
    __m512i  v_min[SEL_NGRP], v_idx[SEL_NGRP];

    for (int g = 0; g < SEL_NGRP; g++) {
        v_min[g]  = _mm512_set1_epi64(UINT64_MAX);   /* UINT64_MAX: 未接受任何候选 */
        v_idx[g]  = _mm512_set1_epi64(-1);   /* 无候选 → 后处理判 <0 */
    }

    for (int i = 0; i < num_candidates; i++) {
        uint64_t c = candidates[i];
#if COMPASS_HASH_MODE == 0
        if (c == 0)
            continue;   /* hash==0 表示无效候选 (compass 放弃窗口), 跳过 */
#endif
        const __m512i v_c = _mm512_set1_epi64((long long)c);
        for (int g = 0; g < SEL_NGRP; g++) {
            const __m512i v_k = _mm512_loadu_si512((const void *)(g_lin_k + g * 8));
            const __m512i v_b = _mm512_loadu_si512((const void *)(g_lin_b + g * 8));
            const __m512i v_tf = _mm512_add_epi64(
                _mm512_mullo_epi64(v_k, v_c), v_b);
            const __mmask8 upd = _mm512_cmplt_epu64_mask(v_tf, v_min[g]);
            v_min[g] = _mm512_mask_mov_epi64(v_min[g], upd, v_tf);
            v_idx[g] = _mm512_mask_mov_epi64(v_idx[g], upd,
                                             _mm512_set1_epi64((long long)i));
        }
    }

    /* lane → 标量: 本地缓冲按 SEL_NGRP*8 分配 (NUM_FEATURES<8 时 store
     * 仍写满 64B, 不能直写调用者长度为 NUM_FEATURES 的数组) */
    uint64_t lmin[SEL_NGRP * 8];
    int64_t  lidx[SEL_NGRP * 8];
    for (int g = 0; g < SEL_NGRP; g++) {
        _mm512_storeu_si512((void *)(lmin + g * 8), v_min[g]);
        _mm512_storeu_si512((void *)(lidx + g * 8), v_idx[g]);
    }
    for (int f = 0; f < NUM_FEATURES; f++) {
        min_tf_out[f]  = lmin[f];
        min_idx_out[f] = lidx[f];
    }
}
#endif /* SIMD_LEVEL >= 3 */

#if SIMD_LEVEL >= 2
/* AVX2: 无 64-bit 整数乘法 vpmullq, 用 32-bit 分块乘法模拟
 *   k*c mod 2^64 = (k_lo*c_lo) + ((k_lo*c_hi + k_hi*c_lo) << 32)
 * 4 个特征一组 (4×u64); 无符号 < 用异或符号位后做有符号 cmpgt 模拟. */
#define SEL_NGRP_AVX2  ((NUM_FEATURES + 3) / 4)

__attribute__((target("avx2")))
static void select_features_linear_avx2(const uint64_t *candidates,
                                        int num_candidates,
                                        uint64_t *min_tf_out,
                                        int64_t *min_idx_out)
{
    __m256i v_min[SEL_NGRP_AVX2], v_idx[SEL_NGRP_AVX2];
    const __m256i v_sign = _mm256_set1_epi64x((long long)0x8000000000000000ULL);
    const __m256i v_mask32 = _mm256_set1_epi64x((long long)0xffffffffULL);

    for (int g = 0; g < SEL_NGRP_AVX2; g++) {
        v_min[g] = _mm256_set1_epi64x((long long)UINT64_MAX);
        v_idx[g] = _mm256_set1_epi64x(-1);
    }

    for (int i = 0; i < num_candidates; i++) {
        uint64_t c = candidates[i];
#if COMPASS_HASH_MODE == 0
        if (c == 0)
            continue;
#endif
        const __m256i v_c  = _mm256_set1_epi64x((long long)c);
        const __m256i c_lo = _mm256_and_si256(v_c, v_mask32);
        const __m256i c_hi = _mm256_srli_epi64(v_c, 32);
        for (int g = 0; g < SEL_NGRP_AVX2; g++) {
            const __m256i v_k = _mm256_loadu_si256(
                (const __m256i *)(g_lin_k + g * 4));
            const __m256i v_b = _mm256_loadu_si256(
                (const __m256i *)(g_lin_b + g * 4));
            const __m256i k_lo = _mm256_and_si256(v_k, v_mask32);
            const __m256i k_hi = _mm256_srli_epi64(v_k, 32);
            const __m256i p0 = _mm256_mul_epu32(k_lo, c_lo);
            const __m256i p1 = _mm256_mul_epu32(k_lo, c_hi);
            const __m256i p2 = _mm256_mul_epu32(k_hi, c_lo);
            const __m256i mid = _mm256_add_epi64(p1, p2);
            const __m256i prod = _mm256_add_epi64(
                p0, _mm256_slli_epi64(mid, 32));
            const __m256i v_tf = _mm256_add_epi64(prod, v_b);
            /* unsigned v_tf < v_min  <->  (v_min^sign) > (v_tf^sign) signed */
            const __m256i min_x = _mm256_xor_si256(v_min[g], v_sign);
            const __m256i tf_x  = _mm256_xor_si256(v_tf, v_sign);
            const __m256i upd = _mm256_cmpgt_epi64(min_x, tf_x);
            v_min[g] = _mm256_blendv_epi8(v_min[g], v_tf, upd);
            v_idx[g] = _mm256_blendv_epi8(v_idx[g],
                                          _mm256_set1_epi64x((long long)i),
                                          upd);
        }
    }

    uint64_t lmin[SEL_NGRP_AVX2 * 4];
    int64_t  lidx[SEL_NGRP_AVX2 * 4];
    for (int g = 0; g < SEL_NGRP_AVX2; g++) {
        _mm256_storeu_si256((__m256i *)(lmin + g * 4), v_min[g]);
        _mm256_storeu_si256((__m256i *)(lidx + g * 4), v_idx[g]);
    }
    for (int f = 0; f < NUM_FEATURES; f++) {
        min_tf_out[f]  = lmin[f];
        min_idx_out[f] = lidx[f];
    }
}
#endif /* SIMD_LEVEL >= 2 */

#if SIMD_LEVEL >= 1
/* SSSE3/SSE2: 2 个特征一组 (2×u64), 同样用 32-bit 分块模拟 64-bit 乘法;
 * SSE2 无 64-bit pcmpgtq, 用 32-bit 高/低位比较拼出无符号 64-bit a>b mask. */
#define SEL_NGRP_SSSE3  ((NUM_FEATURES + 1) / 2)

__attribute__((target("ssse3")))
static inline __m128i sse_cmpgt_epu64(__m128i a, __m128i b)
{
    const __m128i mask32 = _mm_set1_epi64x((long long)0xffffffffULL);
    const __m128i sign32 = _mm_set1_epi32((int)0x80000000u);
    __m128i a_lo = _mm_and_si128(a, mask32);
    __m128i b_lo = _mm_and_si128(b, mask32);
    __m128i a_hi = _mm_srli_epi64(a, 32);
    __m128i b_hi = _mm_srli_epi64(b, 32);
    __m128i hi_gt = _mm_cmpgt_epi32(_mm_xor_si128(a_hi, sign32),
                                    _mm_xor_si128(b_hi, sign32));
    __m128i hi_eq = _mm_cmpeq_epi32(a_hi, b_hi);
    __m128i lo_gt = _mm_cmpgt_epi32(_mm_xor_si128(a_lo, sign32),
                                    _mm_xor_si128(b_lo, sign32));
    hi_gt = _mm_shuffle_epi32(hi_gt, _MM_SHUFFLE(2, 2, 0, 0));
    hi_eq = _mm_shuffle_epi32(hi_eq, _MM_SHUFFLE(2, 2, 0, 0));
    lo_gt = _mm_shuffle_epi32(lo_gt, _MM_SHUFFLE(2, 2, 0, 0));
    return _mm_or_si128(hi_gt, _mm_and_si128(hi_eq, lo_gt));
}

__attribute__((target("ssse3")))
static void select_features_linear_ssse3(const uint64_t *candidates,
                                         int num_candidates,
                                         uint64_t *min_tf_out,
                                         int64_t *min_idx_out)
{
    __m128i v_min[SEL_NGRP_SSSE3], v_idx[SEL_NGRP_SSSE3];
    const __m128i mask32 = _mm_set1_epi64x((long long)0xffffffffULL);

    for (int g = 0; g < SEL_NGRP_SSSE3; g++) {
        v_min[g] = _mm_set1_epi64x((long long)UINT64_MAX);
        v_idx[g] = _mm_set1_epi64x(-1);
    }

    for (int i = 0; i < num_candidates; i++) {
        uint64_t c = candidates[i];
#if COMPASS_HASH_MODE == 0
        if (c == 0)
            continue;
#endif
        const __m128i v_c  = _mm_set1_epi64x((long long)c);
        const __m128i c_lo = _mm_and_si128(v_c, mask32);
        const __m128i c_hi = _mm_srli_epi64(v_c, 32);
        for (int g = 0; g < SEL_NGRP_SSSE3; g++) {
            const __m128i v_k = _mm_loadu_si128(
                (const __m128i *)(g_lin_k + g * 2));
            const __m128i v_b = _mm_loadu_si128(
                (const __m128i *)(g_lin_b + g * 2));
            const __m128i k_lo = _mm_and_si128(v_k, mask32);
            const __m128i k_hi = _mm_srli_epi64(v_k, 32);
            const __m128i p0 = _mm_mul_epu32(k_lo, c_lo);
            const __m128i p1 = _mm_mul_epu32(k_lo, c_hi);
            const __m128i p2 = _mm_mul_epu32(k_hi, c_lo);
            const __m128i mid = _mm_add_epi64(p1, p2);
            const __m128i prod = _mm_add_epi64(
                p0, _mm_slli_epi64(mid, 32));
            const __m128i v_tf = _mm_add_epi64(prod, v_b);
            const __m128i upd = sse_cmpgt_epu64(v_min[g], v_tf);
            v_min[g] = _mm_or_si128(_mm_andnot_si128(upd, v_min[g]),
                                    _mm_and_si128(upd, v_tf));
            v_idx[g] = _mm_or_si128(_mm_andnot_si128(upd, v_idx[g]),
                                    _mm_and_si128(
                                        upd, _mm_set1_epi64x((long long)i)));
        }
    }

    uint64_t lmin[SEL_NGRP_SSSE3 * 2];
    int64_t  lidx[SEL_NGRP_SSSE3 * 2];
    for (int g = 0; g < SEL_NGRP_SSSE3; g++) {
        _mm_storeu_si128((__m128i *)(lmin + g * 2), v_min[g]);
        _mm_storeu_si128((__m128i *)(lidx + g * 2), v_idx[g]);
    }
    for (int f = 0; f < NUM_FEATURES; f++) {
        min_tf_out[f]  = lmin[f];
        min_idx_out[f] = lidx[f];
    }
}
#endif /* SIMD_LEVEL >= 1 */
#endif /* SIMD_LEVEL >= 1 */

/* ---- 标量基准路径: 循环融合单遍扫描 (SIMD_LEVEL=0 或 CPU 不支持时) ----
 * min_tf 初始 UINT64_MAX (调用方置 -1), 严格 tf < min_tf 才更新:
 * 与 AVX512 路径语义完全一致 (含 tf==UINT64_MAX 边界, 见向量版注释)。 */
static void select_features_scalar(const uint64_t *candidates, int num_candidates,
                                   uint64_t *min_tf, int64_t *min_idx)
{
    for (int i = 0; i < num_candidates; i++) {
        uint64_t c = candidates[i];
#if COMPASS_HASH_MODE == 0
        if (c == 0)
            continue;   /* hash==0 表示无效候选 (compass 放弃窗口), 跳过 */
#endif
        /* NUM_FEATURES 是编译期宏常量 (include/image_dedup.h, 当前=8):
         * 强制完全展开, 各特征 min 状态寄存器化, 64-bit 乘法可 ILP 并行。
         * 展开份数经 COMPASS_UNROLL_FEATURES 自动跟随 NUM_FEATURES。 */
#if defined(__GNUC__) && (__GNUC__ * 100 + __GNUC_MINOR__) >= 800
        COMPASS_UNROLL_FEATURES
#endif
        for (int f = 0; f < NUM_FEATURES; f++) {
            uint64_t tf = affine_transform(c, g_lin_k[f], g_lin_b[f]);
            if (tf < min_tf[f]) {
                min_tf[f]  = tf;
                min_idx[f] = i;
            }
        }
    }
}

void select_features_by_linear_transform(const uint64_t *candidates,
                                         int num_candidates,
                                         feature_t features[NUM_FEATURES],
                                         int scan_w, int scan_h,
                                         int col_major,
                                         int16_t feat_x[NUM_FEATURES],
                                         int16_t feat_y[NUM_FEATURES])
{
    /* min 状态由标量/AVX512 两路径统一填充:
     * min_tf 初始 UINT64_MAX (即 -1) 承担"未接受任何候选"语义,
     * 两路径都只以严格 tf < min_tf 更新, 语义完全一致
     * (含 tf==UINT64_MAX 边界, 见向量版注释)。 */
    uint64_t min_tf[NUM_FEATURES];
    int64_t  min_idx[NUM_FEATURES];
    for (int f = 0; f < NUM_FEATURES; f++) {
        min_tf[f]  = UINT64_MAX;
        min_idx[f] = -1;   /* 全候选无效 → 后处理置零特征/坐标 -1 */
    }

    /* 按全局 SIMD_LEVEL 上限 + 实际 CPU 支持情况分派:
     * AVX512 -> AVX2 -> 标量 (SSSE3 级 select 暂用标量, 无 64-bit
     * 比较/乘法指令优势). */
#if SIMD_LEVEL >= 3
    if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq")) {
        select_features_linear_avx512(candidates, num_candidates, min_tf, min_idx);
    } else
#endif
#if SIMD_LEVEL >= 2
    if (__builtin_cpu_supports("avx2")) {
        select_features_linear_avx2(candidates, num_candidates, min_tf, min_idx);
    } else
#endif
#if SIMD_LEVEL >= 1
    if (__builtin_cpu_supports("ssse3")) {
        select_features_linear_ssse3(candidates, num_candidates, min_tf, min_idx);
    } else
#endif
    {
        select_features_scalar(candidates, num_candidates, min_tf, min_idx);
    }

    for (int f = 0; f < NUM_FEATURES; f++) {
        if (min_idx[f] < 0) {
            /* 全部候选无效: 该特征置零, 坐标置 -1 */
            memset(&features[f], 0, sizeof(feature_t));
            if (feat_x && feat_y) {
                feat_x[f] = -1;
                feat_y[f] = -1;
            }
            continue;
        }
        uint64_to_feature(min_tf[f], &features[f]);
        if (feat_x && feat_y) {
            if (col_major) {
                feat_x[f] = (int16_t)((int)min_idx[f] / scan_h);
                feat_y[f] = (int16_t)((int)min_idx[f] % scan_h);
            } else {
                feat_x[f] = (int16_t)((int)min_idx[f] % scan_w);
                feat_y[f] = (int16_t)((int)min_idx[f] / scan_w);
            }
        }
    }
}

#undef COMPASS_UNROLL_FEATURES
#undef COMPASS_PRAGMA
#undef COMPASS_PRAGMA_HELPER
