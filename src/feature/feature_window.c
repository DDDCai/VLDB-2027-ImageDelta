/**
 * feature_window.c - Compass aHash 层次化滑动窗口特征提取
 *
 * 将 FEATURE_WIN_SIZE × FEATURE_WIN_SIZE 的窗口划分为 8×8 个子窗口
 * (SUB_WIN = FEATURE_WIN_SIZE/8), 计算过程被显式分为三层,
 * 全部为整数滚动, 每窗口摊销 O(1):
 *
 *   第 1 层: N 矩阵 —— 满密度 SUB_WIN×SUB_WIN 块和
 *     N(x,y) = Σ_{a,b<SUB} quant[x+a][y+b]
 *     先横向滚动算 R'(x,y) = Σ_{a<SUB} quant[x+a][y], 再纵向滚动:
 *     N(x,y) = N(x,y-1) - R'(x,y-1) + R'(x,y+SUB-1)
 *
 *   第 2 层: R 矩阵 —— 一行 8 个相隔 SUB 的子窗口和
 *     R(X,Y) = Σ_{i=0..7} N(X+SUB·i, Y)   (X 为窗口列位置)
 *     横向滚动 (步长 SUB, 每个同余类一条链):
 *     R(X,Y) = R(X-SUB,Y) - N(X-SUB,Y) + N(X+7·SUB,Y)
 *
 *   第 3 层: M —— 窗口内 64 个子窗口和的总和
 *     M(X,Y) = Σ_{j=0..7} R(X, Y+SUB·j)
 *     纵向滚动 (步长 SUB, 每个同余类一条链):
 *     M(X,Y) = M(X,Y-SUB) - R(X,Y-SUB) + R(X,Y+7·SUB)
 *
 *   最后: 每窗口的 64 个 n_i 与全局均值 avg = M/64 比较得到 64-bit
 *   比特矩阵, Compass-aHash 用位掩码 + popcount 完成旋转/翻转自适应的
 *   起点/方向选择与哈希拼装 (生成顺序与旧实现逐位一致)。
 *
 * 执行模型: 仅保留图像级 5 阶段软件流水线 (fp_*) 与常驻流水线
 * (fp_feature_stage_thread), 单线程同步路径已移除。
 * 内部 5 阶段: S1 矩阵 → S2 bits → S3 4角popcount → S4 选起点+方向
 * → S5 拼装 hash; 线性变换选择在外部 select pipe。
 */
#include "feature_common.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _OPENMP
#include <omp.h>
#endif

#define SUB_WIN  (FEATURE_WIN_SIZE / 8)

/* Compass 角落/方向检查区域边长 (网格格数, 8×8 网格上)。
 * k=4 为 8×8 网格的四分之一, 对应 4 个角落 (各 4×4 = 16 格)。
 * 只依赖 8×8 网格本身, 与 SUB_WIN (子窗口像素边长) 无关。
 * k=4 由实验固定: 其它 k 值结果差异过大、无调参价值。
 *
 * 单次检查: 起点/方向都只在 k=4 检查一次,
 * 并列 (起点 4 角或方向相邻两角分不出大小) 即放弃该窗口 (hash=0)。
 * 实测: 单次检查相比多尺度递增/递减速度快很多, 压缩率差别不大。
 *
 * 并列放弃在旋转/翻转下是对称的 (同 k 比较关系保持), 变换不变性严格
 * 成立; 选起点 (S3) 用 4 角的 4×4 方块: 翻转 (水平/垂直) 下角块互相
 * 映射 (TL↔TR、BL↔BR), 满足翻转不变性; 早期"顺时针边"方案因镜像后
 * 顺时针变逆时针、不在任何角的边集合内而破坏不变性, 已弃用。
 * 选方向 = 起点相邻两角的 4×4 块 popcount 比较 (选起点同 k 已算好,
 * 零额外 popcount), 见流水线 S3 (4 角 popcount) + S4 (选起点/方向)。 */
#define COMPASS_CHECK_K 4   /* 固定: 起点/方向单次检查的角块边长 (4×4=16 格) */

_Static_assert(FEATURE_WIN_SIZE % 8 == 0, "FEATURE_WIN_SIZE 必须是 8 的倍数");

/* ============================================================
 *  Compass aHash: 比特矩阵 + 掩码/popcount
 *
 *  bits 位布局: 位 (r*8 + c) 表示第 r 行第 c 列子窗口和 > avg。
 *  起点/方向统计从原先 ~550 次全量比较降为掩码 + popcount。
 * ============================================================ */

/* 4 角 4×4 方块掩码 (k=COMPASS_CHECK_K=4 固定), 位 (r*8+c), 各 16 格:
 *   TL = 行 0-3 每字节低半字节;  TR = 行 0-3 每字节高半字节;
 *   BL = 行 4-7 每字节低半字节;  BR = 行 4-7 每字节高半字节。
 * 因此 TL/TR 只涉及低 32 位、BL/BR 只涉及高 32 位, 各自是 32 位重复的
 * 0x0F0F0F0F / 0xF0F0F0F0——用 32 位 and 立即数即可, 无内存访问:
 *   uint32_t lo = bits, hi = bits >> 32;
 *   popcnt(lo & 0x0F0F0F0F) = TL,  popcnt(lo & 0xF0F0F0F0) = TR,
 *   popcnt(hi & 0x0F0F0F0F) = BL,  popcnt(hi & 0xF0F0F0F0) = BR。
 * 4 角互不重叠且覆盖全部 64 位 (4×16=64), popcount 总和 = 总 1 数。
 * 翻转 (水平/垂直) 下角块互相映射 (TL↔TR、BL↔BR), 满足翻转不变性
 * (早期"顺时针边"方案因镜像后顺时针变逆时针而破坏不变性, 已弃用)。 */
#define CORNER_MASK_LO  0x0F0F0F0Fu  /* 每字节低半字节 (TL/BL) */
#define CORNER_MASK_HI  0xF0F0F0F0u  /* 每字节高半字节 (TR/BR) */

/* 方向判据辅助: [起点角 ci][0=水平相邻角, 1=垂直相邻角]。
 * 起点为 4 角之一, 沿内侧水平/垂直方向延伸 4 格到达的角:
 *   TL(0): 水平→TR(1), 垂直→BL(2);   TR(1): 水平→TL(0), 垂直→BR(3);
 *   BL(2): 水平→BR(3), 垂直→TL(0);   BR(3): 水平→BL(2), 垂直→TR(1)。
 * 方向 = 比较两相邻角的 k×k 块 popcount, 该值在选起点时已算好
 * (流水线 S3 单次检查 k=COMPASS_CHECK_K 下), 方向判定零额外 popcount。
 * 角块在翻转 (水平/垂直) 下互相映射, 方向分类
 * (水平/垂直) 镜像不变, 与选起点同源同构, 保持变换不变性。 */
static const int s_dir_adj[4][2] = {
    {1, 2},  /* TL */
    {0, 3},  /* TR */
    {3, 0},  /* BL */
    {2, 1},  /* BR */
};

/* 扫描顺序表: [起点角 4][第一行方向 2][64]。
 * s_scan_pos[ci][di][i] = 第 i 个 hash 输出位应从 bits 读取的位下标。
 * 起点角 ci 与角落掩码一致 (0=TL,1=TR,2=BL,3=BR);
 * 第一行方向 di: 0=水平, 1=垂直。
 * 起点(4) × 第一行方向(2) = 8 种组合, 行推进方向 (er,ec) 由二者唯一决定,
 * 故扫描顺序可全部预计算, hash 拼装退化为查表循环。 */
static uint8_t s_scan_pos[4][2][64];

/* 行掩码 (BMI2 pext 拼装用): [起点角][方向][行] 的 64 位掩码,
 * 覆盖该行 8 个输出位对应的 bits 位。pext 按位下标升序提取,
 * 若该行扫描顺序为反向 (位下标递减) 则需 s_scan_row_rev=1, 提取后反转字节。 */
static uint64_t s_scan_row_mask[4][2][8];
static uint8_t  s_scan_row_rev[4][2][8];
static uint8_t  s_rev8[256];   /* 8 位反转查表 */

static void build_scan_tables(void)
{
    static const int s_starts[4][2] = { {0,0}, {0,7}, {7,0}, {7,7} };
    for (int ci = 0; ci < 4; ci++) {
        int sr = s_starts[ci][0], sc = s_starts[ci][1];
        for (int di = 0; di < 2; di++) {
            int dr, dc;
            if (di == 0) { dr = 0; dc = (sc < 4) ? +1 : -1; } /* 第一行水平 */
            else         { dr = (sr < 4) ? +1 : -1; dc = 0; } /* 第一行垂直 */
            int er = (dc != 0) ? ((sr < 4) ? +1 : -1) : 0;
            int ec = (dr != 0) ? ((sc < 4) ? +1 : -1) : 0;
            int bit = 0;
            for (int row = 0; row < 8; row++) {
                int rr = sr + row * er;
                int cc = sc + row * ec;
                uint64_t mask = 0;
                int pos_prev = -1, rev = 0;
                for (int col = 0; col < 8; col++) {
                    int pos = rr * 8 + cc;
                    s_scan_pos[ci][di][bit++] = (uint8_t)pos;
                    mask |= 1ULL << pos;
                    if (pos_prev >= 0 && pos < pos_prev) rev = 1;  /* 位下标反向 */
                    pos_prev = pos;
                    rr += dr;
                    cc += dc;
                }
                s_scan_row_mask[ci][di][row] = mask;
                s_scan_row_rev[ci][di][row] = (uint8_t)rev;
            }
        }
    }
    /* 8 位反转表 */
    for (int i = 0; i < 256; i++) {
        uint8_t x = (uint8_t)i, r = 0;
        for (int b = 0; b < 8; b++) { r = (uint8_t)((r << 1) | (x & 1)); x >>= 1; }
        s_rev8[i] = r;
    }
}

/* 起点/方向判定结果 (供主流程与 tie_break 统计共用) */
enum {
    COMPASS_PICK_OK         = 0,  /* 起点、方向均可唯一确定 */
    COMPASS_PICK_TIE_START  = 1,  /* 4 角 popcount 最大值不唯一 */
    COMPASS_PICK_TIE_DIR    = 2,  /* 起点相邻两角 popcount 相等 */
};

/**
 * classify_start_dir_from_ones - 由 4 角 popcount 判定起点+方向, 返回判定结果
 * 全部 branchless (比较网络 + cmov + setcc):
 *   选起点 = 4 角中最多者;  选方向 = 起点相邻两角中更多者。
 *   起点 4 角并列 → COMPASS_PICK_TIE_START;
 *   方向两角并列 → COMPASS_PICK_TIE_DIR;
 *   均唯一 → COMPASS_PICK_OK。
 * @ones: 4 角 popcount (TL/TR/BL/BR), 由调用方算好 (单次检查共用, 零额外计算)。
 */
static inline int classify_start_dir_from_ones(const int ones[4],
                                               int *out_ci, int *out_di)
{
    /* 选起点: 找最多 (branchless: 比较网络, 编译为 cmov) */
    int m01 = ones[0] > ones[1] ? ones[0] : ones[1];
    int m23 = ones[2] > ones[3] ? ones[2] : ones[3];
    int max = m01 > m23 ? m01 : m23;
    /* 唯一性 + 角索引 (bit0=列7?, bit1=行7?) */
    int eq0 = (ones[0] == max);
    int eq1 = (ones[1] == max);
    int eq2 = (ones[2] == max);
    int eq3 = (ones[3] == max);
    if (eq0 + eq1 + eq2 + eq3 != 1)
        return COMPASS_PICK_TIE_START;

    int best = eq0 ? 0 : (eq1 ? 1 : (eq2 ? 2 : 3));
    *out_ci = best;

    /* 选方向: 起点相邻两角 popcount 比较, 选"更多者"作为第一行走向。
     * branchless: di 由 oh>ov 决定。 */
    int h_adj = s_dir_adj[best][0];
    int v_adj = s_dir_adj[best][1];
    int oh = ones[h_adj];
    int ov = ones[v_adj];
    *out_di = (oh > ov) ? 0 : 1;  /* 0=水平, 1=垂直 */
    if (oh == ov)
        return COMPASS_PICK_TIE_DIR;
    return COMPASS_PICK_OK;
}

/**
 * pick_start_dir_from_ones - 由 4 角 popcount 判定起点+方向
 * 起点 4 角或方向两角并列均返回 0 (放弃该窗口, hash=0)。
 */
static inline int pick_start_dir_from_ones(const int ones[4], int *out_ci, int *out_di)
{
    return classify_start_dir_from_ones(ones, out_ci, out_di) == COMPASS_PICK_OK;
}

/* 原"合并选起点+方向" (compass_pick_start_dir_bits) 已拆为流水线 S3
 * (4 角 popcount) + S4 (pick_start_dir_from_ones), 语义不变: 单次检查
 * k=4, 4 角 popcount 一次算完, 起点取最多者、方向取相邻两角更多者,
 * 并列放弃 (hash=0)。选"最多"而非"最少"、翻转/旋转不变性的论证见
 * 文件头与 CORNER_MASK_LO/HI 注释。 */

/**
 * assemble_hash_scan - 64 位查表拼装 (基准版, 无条件可用)
 * 第 i 个输出位 = bits 的 s_scan_pos[ci][di][i] 位。
 */
static uint64_t assemble_hash_scan(uint64_t bits, int ci, int di)
{
    const uint8_t *pos = s_scan_pos[ci][di];
    uint64_t h = 0;
    for (int i = 0; i < 64; i++)
        h |= ((bits >> pos[i]) & 1ULL) << i;
    return h;
}

/* hash 拼装分派: SIMD_LEVEL>=1 且 CPU 支持时用 pshufb/pext, 否则查表 */
typedef uint64_t (*assemble_fn_t)(uint64_t bits, int ci, int di);
static assemble_fn_t g_assemble = assemble_hash_scan;

#if SIMD_LEVEL >= 1
#include <x86intrin.h>

/**
 * assemble_hash_pext - BMI2 pext 拼装
 * 每行预计算掩码, _pext_u64 一次提取该行 8 位 (按位下标升序);
 * 若该行扫描为反向 (位下标递减) 则查 s_rev8 反转字节。
 * 8 次 pext + 组装, 替代 64 次查表循环。
 */
__attribute__((target("bmi2")))
static uint64_t assemble_hash_pext(uint64_t bits, int ci, int di)
{
    uint64_t h = 0;
    for (int row = 0; row < 8; row++) {
        uint8_t b = (uint8_t)_pext_u64(bits, s_scan_row_mask[ci][di][row]);
        if (s_scan_row_rev[ci][di][row])
            b = s_rev8[b];
        h |= (uint64_t)b << (row * 8);
    }
    return h;
}

/* ============================================================
 *  pshufb 位转置拼装 (0 pext, 仅需 SSSE3)
 *
 *  观察: 8 种 (ci,di) 扫描下, 输出 h 的每个字节 = 输入 bits 的
 *  某个字节 (整行), 只做行重排 + 可选字节内位反转:
 *    - di=0 (水平): 输出字节 = 某整行, 直接取 bits 的字节;
 *    - di=1 (垂直): 输出字节 = 某整列, 先 8×8 位转置再取字节。
 *  统一实现: 源 16 字节 = [bits 低 8 字节 (8 行原样) | 8 行反转版本],
 *  一条 pshufb 完成"选行 + 反转"。SSSE3 全平台可用, 不依赖 BMI2,
 *  避开 pext 的吞吐/延迟 (AMD 老 uarch 上 pext 为微码, 慢数倍)。
 *  8 种组合的索引模式由扫描规则推导, 测试程序与逐位基准验证一致。
 * ============================================================ */

/* 8×8 位矩阵转置 (SWAR): 位 (r*8+c) → (c*8+r) */
static inline uint64_t transpose8_swar(uint64_t x)
{
    uint64_t t;
    t = (x ^ (x >> 7)) & 0x00AA00AA00AA00AAULL; x = x ^ t ^ (t << 7);
    t = (x ^ (x >> 14)) & 0x0000CCCC0000CCCCULL; x = x ^ t ^ (t << 14);
    t = (x ^ (x >> 28)) & 0x00000000F0F0F0F0ULL; x = x ^ t ^ (t << 28);
    return x;
}

/* 每字节内位反转 (字节顺序不变), 3 层 delta swap */
static inline uint64_t rev8_bytes(uint64_t x)
{
    x = ((x & 0x5555555555555555ULL) << 1) | ((x >> 1) & 0x5555555555555555ULL);
    x = ((x & 0x3333333333333333ULL) << 2) | ((x >> 2) & 0x3333333333333333ULL);
    x = ((x & 0x0F0F0F0F0F0F0F0FULL) << 4) | ((x >> 4) & 0x0F0F0F0F0F0F0F0FULL);
    return x;
}

/* pshufb 索引表 [ci][di]: 16 字节, 低 8 字节 = 输出字节 i 的源字节
 * 下标 (0-7 取原行, 8-15 取反转行), 高 8 字节填 0x80 (pshufb 清零)。
 * 8 种组合只有 4 种索引模式:
 *   ci=0: di0/1 均 A;  ci=1: di0=B, di1=C;  ci=2: di0=C, di1=B;  ci=3: 均 D */
static __m128i s_pshuf_idx[4][2];

static void build_pshuf_idx(void)
{
    static const uint8_t s_pat[4][8] = {
        { 0, 1, 2, 3, 4, 5, 6, 7 },        /* A: 行序原样        */
        { 8, 9,10,11,12,13,14,15 },        /* B: 行序每行反转    */
        { 7, 6, 5, 4, 3, 2, 1, 0 },        /* C: 行逆序原样      */
        {15,14,13,12,11,10, 9, 8 },        /* D: 行逆序每行反转  */
    };
    static const int s_map[4][2] = { {0,0}, {1,2}, {2,1}, {3,3} };
    for (int ci = 0; ci < 4; ci++) {
        for (int di = 0; di < 2; di++) {
            uint8_t b[16];
            const uint8_t *p = s_pat[s_map[ci][di]];
            for (int i = 0; i < 8; i++) b[i] = p[i];
            for (int i = 8; i < 16; i++) b[i] = 0x80;
            s_pshuf_idx[ci][di] = _mm_loadu_si128((const __m128i *)b);
        }
    }
}

__attribute__((target("ssse3")))
static uint64_t assemble_hash_pshufb(uint64_t bits, int ci, int di)
{
    uint64_t b = (di == 1) ? transpose8_swar(bits) : bits;   /* 垂直先转置 */
    uint64_t rb = rev8_bytes(b);                             /* 行反转版   */
    __m128i src = _mm_set_epi64x((long long)rb, (long long)b);
    __m128i out = _mm_shuffle_epi8(src, s_pshuf_idx[ci][di]);
    return (uint64_t)_mm_cvtsi128_si64(out);
}

/* 4-bit 位反转查找表 (用于 SIMD 版 rev8: 低/高 nibble 各查一次) */
static const uint8_t s_nibble_rev_bytes[16] __attribute__((aligned(16))) = {
    0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15,
};

#if SIMD_LEVEL >= 2
/* AVX2 版单向拼装: 用 vpshufb nibble LUT 向量计算 rev8_bytes
 * (替代标量 SWAR), 再做方向 pshufb; 与 SSSE3 版逐位一致. */
__attribute__((target("avx2")))
static uint64_t assemble_hash_pshufb_avx2(uint64_t bits, int ci, int di)
{
    uint64_t b = (di == 1) ? transpose8_swar(bits) : bits;
    __m128i vb = _mm_cvtsi64_si128((long long)b);
    const __m128i lut = _mm_loadu_si128(
        (const __m128i *)s_nibble_rev_bytes);
    const __m128i m0f = _mm_set1_epi8(0x0f);
    __m128i lo = _mm_and_si128(vb, m0f);
    __m128i hi = _mm_and_si128(_mm_srli_epi16(vb, 4), m0f);
    __m128i rlo = _mm_shuffle_epi8(lut, lo);
    __m128i rhi = _mm_shuffle_epi8(lut, hi);
    __m128i vrb = _mm_or_si128(_mm_slli_epi16(rlo, 4), rhi);
    __m128i src = _mm_unpacklo_epi64(vb, vrb);
    __m128i out = _mm_shuffle_epi8(src, s_pshuf_idx[ci][di]);
    return (uint64_t)_mm_cvtsi128_si64(out);
}
#endif /* SIMD_LEVEL >= 2 */

#if SIMD_LEVEL >= 3
/* AVX-512 版单向拼装: 与 AVX2 同一算法, 编译为 AVX-512 (EVEX 128-bit) 路径;
 * 单个方向本身只需 128-bit shuffle, 该版本用于保持等级完整/对照. */
__attribute__((target("avx512f,avx512bw,avx512vl,avx512dq")))
static uint64_t assemble_hash_pshufb_avx512(uint64_t bits, int ci, int di)
{
    uint64_t b = (di == 1) ? transpose8_swar(bits) : bits;
    __m128i vb = _mm_cvtsi64_si128((long long)b);
    const __m128i lut = _mm_loadu_si128(
        (const __m128i *)s_nibble_rev_bytes);
    const __m128i m0f = _mm_set1_epi8(0x0f);
    __m128i lo = _mm_and_si128(vb, m0f);
    __m128i hi = _mm_and_si128(_mm_srli_epi16(vb, 4), m0f);
    __m128i rlo = _mm_shuffle_epi8(lut, lo);
    __m128i rhi = _mm_shuffle_epi8(lut, hi);
    __m128i vrb = _mm_or_si128(_mm_slli_epi16(rlo, 4), rhi);
    __m128i src = _mm_unpacklo_epi64(vb, vrb);
    __m128i out = _mm_shuffle_epi8(src, s_pshuf_idx[ci][di]);
    return (uint64_t)_mm_cvtsi128_si64(out);
}
#endif /* SIMD_LEVEL >= 3 */

#if COMPASS_HASH_MODE == 1
#if SIMD_LEVEL >= 3
/* ---- max-8 AVX-512 版 ----
 * 8 个方向 = 4 种字节模式 A/B/C/D 分别作用于 bits (水平) 与
 * transpose8(bits) (垂直). 用一条 AVX512 vpshufb 的 4 个 128-bit lane
 * 同时计算 A/B/C/D 四个方向 (每个 lane 低 64 位 = 一个方向 hash),
 * bits 与转置 bits 两条 pshufb 独立执行; 最后在寄存器内取 8 个 hash 的
 * 无符号最大值. 结果与逐方向调用 g_assemble 取 max 逐位一致. */
static uint8_t s_max8_pshuf_bytes[64] __attribute__((aligned(64)));

static void build_max8_pshuf_table(void)
{
    static const uint8_t pat[4][8] = {
        { 0, 1, 2, 3, 4, 5, 6, 7 },        /* A: 行序原样        */
        { 8, 9,10,11,12,13,14,15 },        /* B: 行序每行反转    */
        { 7, 6, 5, 4, 3, 2, 1, 0 },        /* C: 行逆序原样      */
        {15,14,13,12,11,10, 9, 8 },        /* D: 行逆序每行反转  */
    };
    for (int lane = 0; lane < 4; lane++) {
        uint8_t *b = s_max8_pshuf_bytes + lane * 16;
        for (int i = 0; i < 8; i++) b[i] = pat[lane][i];
        for (int i = 8; i < 16; i++) b[i] = 0x80;
    }
}

__attribute__((target("avx512f,avx512bw,avx512dq")))
static uint64_t assemble_hash_max8_avx512(uint64_t bits)
{
    const __m512i vmask = _mm512_load_si512((const void *)s_max8_pshuf_bytes);
    static const int64_t idx_arr[8] = { 0, 2, 4, 6, 0, 2, 4, 6 };
    const __m512i idx = _mm512_loadu_si512((const void *)idx_arr);
    uint64_t b  = bits;
    uint64_t tb = transpose8_swar(b);
    __m128i sb = _mm_set_epi64x((long long)rev8_bytes(b),  (long long)b);
    __m128i st = _mm_set_epi64x((long long)rev8_bytes(tb), (long long)tb);
    __m512i vh = _mm512_broadcast_i32x4(sb);
    __m512i vt = _mm512_broadcast_i32x4(st);
    __m512i oh = _mm512_shuffle_epi8(vh, vmask);
    __m512i ot = _mm512_shuffle_epi8(vt, vmask);
    __m512i ph = _mm512_permutexvar_epi64(idx, oh);
    __m512i pt = _mm512_permutexvar_epi64(idx, ot);
    __m512i pm = _mm512_max_epu64(ph, pt);
    return _mm512_reduce_max_epu64(pm);
}
#endif /* SIMD_LEVEL >= 3 */

#if SIMD_LEVEL >= 1
/* ---- max-8 SSSE3 版 (与单向 pshufb 同级的 128-bit SIMD) ----
 * 一条 128-bit pshufb 的两组 8 字节输出可分别作为两个方向 hash:
 *   AB 掩码: 低 64 位 = A 模式 (行序原样), 高 64 位 = B 模式 (每行反转)
 *   CD 掩码: 低 64 位 = C 模式 (行逆序),   高 64 位 = D 模式 (行逆序+反转)
 * 对 bits 与 transpose8(bits) 各做 AB/CD 两次 shuffle, 共 4 条 pshufb
 * 覆盖全部 8 个方向, 再在标量上取 8 个 64-bit hash 的最大. */
static __m128i s_max8_ssse3_ab;
static __m128i s_max8_ssse3_cd;

static void build_max8_ssse3_masks(void)
{
    static const uint8_t ab[16] = {
        0, 1, 2, 3, 4, 5, 6, 7,
        8, 9,10,11,12,13,14,15,
    };
    static const uint8_t cd[16] = {
        7, 6, 5, 4, 3, 2, 1, 0,
       15,14,13,12,11,10, 9, 8,
    };
    s_max8_ssse3_ab = _mm_loadu_si128((const __m128i *)ab);
    s_max8_ssse3_cd = _mm_loadu_si128((const __m128i *)cd);
}

__attribute__((target("ssse3")))
static uint64_t assemble_hash_max8_ssse3(uint64_t bits)
{
    uint64_t b  = bits;
    uint64_t tb = transpose8_swar(bits);
    uint64_t rb  = rev8_bytes(b);
    uint64_t rtb = rev8_bytes(tb);
    __m128i src_h = _mm_set_epi64x((long long)rb,  (long long)b);
    __m128i src_v = _mm_set_epi64x((long long)rtb, (long long)tb);
    __m128i h_ab = _mm_shuffle_epi8(src_h, s_max8_ssse3_ab);
    __m128i h_cd = _mm_shuffle_epi8(src_h, s_max8_ssse3_cd);
    __m128i v_ab = _mm_shuffle_epi8(src_v, s_max8_ssse3_ab);
    __m128i v_cd = _mm_shuffle_epi8(src_v, s_max8_ssse3_cd);

    uint64_t hs[8];
    hs[0] = (uint64_t)_mm_cvtsi128_si64(h_ab);
    hs[1] = (uint64_t)_mm_cvtsi128_si64(h_cd);
    hs[2] = (uint64_t)_mm_cvtsi128_si64(v_ab);
    hs[3] = (uint64_t)_mm_cvtsi128_si64(v_cd);
    hs[4] = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(h_ab, h_ab));
    hs[5] = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(h_cd, h_cd));
    hs[6] = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(v_ab, v_ab));
    hs[7] = (uint64_t)_mm_cvtsi128_si64(_mm_unpackhi_epi64(v_cd, v_cd));
    uint64_t best = hs[0];
    for (int i = 1; i < 8; i++)
        if (hs[i] > best) best = hs[i];
    return best;
}

#if SIMD_LEVEL >= 2
/* ---- max-8 AVX2 版 (256-bit, 2×128-bit lane) ----
 * 与单向 AVX2 版同级优化:
 *   1) rev8 用 nibble LUT 向量化 (替代标量 SWAR), 与单向 AVX2 一致;
 *   2) 水平/垂直源装入同一条 256-bit: lane0=[b,rev8(b)], lane1=[tb,rev8(tb)]
 *      (即 4 个方向 A/B 与 A'/B'); 再一条 CD 掩码 pshufb 得 C/D 与 C'/D' → 共 8 方向;
 *   3) 无栈写回: 在寄存器内用 64-bit 无符号比较做 8→4→2→1 归约. */
static __m256i s_max8_avx2_cd;

__attribute__((target("avx2")))
static void build_max8_avx2_masks(void)
{
    static const uint8_t cd[32] __attribute__((aligned(32))) = {
        7, 6, 5, 4, 3, 2, 1, 0,
       15,14,13,12,11,10, 9, 8,
        7, 6, 5, 4, 3, 2, 1, 0,
       15,14,13,12,11,10, 9, 8,
    };
    s_max8_avx2_cd = _mm256_load_si256((const __m256i *)cd);
}

__attribute__((target("avx2")))
static inline __m256i max_epu64_avx2(__m256i a, __m256i b)
{
    /* AVX2 无 vpmaxuq: 先翻符号位再做 signed cmpgt, 得到无符号比较. */
    const __m256i sign = _mm256_set1_epi64x((long long)0x8000000000000000ULL);
    __m256i gt = _mm256_cmpgt_epi64(_mm256_xor_si256(a, sign),
                                    _mm256_xor_si256(b, sign));
    return _mm256_blendv_epi8(b, a, gt);
}

__attribute__((target("avx2")))
static uint64_t assemble_hash_max8_avx2(uint64_t bits)
{
    uint64_t b  = bits;
    uint64_t tb = transpose8_swar(bits);

    /* 两个 128-bit lane 各放 b/tb (低 64 位), 同步做 nibble rev8 */
    __m128i vb = _mm_cvtsi64_si128((long long)b);
    __m128i vt = _mm_cvtsi64_si128((long long)tb);
    __m256i v  = _mm256_inserti128_si256(_mm256_castsi128_si256(vb), vt, 1);
    const __m256i lut = _mm256_broadcastsi128_si256(
        _mm_loadu_si128((const __m128i *)s_nibble_rev_bytes));
    const __m256i m0f = _mm256_set1_epi8(0x0f);
    __m256i lo  = _mm256_and_si256(v, m0f);
    __m256i hi  = _mm256_and_si256(_mm256_srli_epi16(v, 4), m0f);
    __m256i rlo = _mm256_shuffle_epi8(lut, lo);
    __m256i rhi = _mm256_shuffle_epi8(lut, hi);
    __m256i vr  = _mm256_or_si256(_mm256_slli_epi16(rlo, 4), rhi);

    /* src = [b, rev8(b), tb, rev8(tb)] = A/B/A'/B'; CD 掩码再得 C/D/C'/D' */
    __m256i src = _mm256_unpacklo_epi64(v, vr);
    __m256i cd  = _mm256_shuffle_epi8(src, s_max8_avx2_cd);

    /* 8 个 64-bit hash 在寄存器内归约取无符号最大 */
    __m256i m = max_epu64_avx2(src, cd);
    m = max_epu64_avx2(m, _mm256_permute4x64_epi64(m, _MM_SHUFFLE(1, 0, 3, 2)));
    __m128i mlo = _mm256_castsi256_si128(m);
    uint64_t m0 = (uint64_t)_mm_cvtsi128_si64(mlo);
    uint64_t m1 = (uint64_t)_mm_extract_epi64(mlo, 1);
    return m0 > m1 ? m0 : m1;
}
#endif /* SIMD_LEVEL >= 2 */
#endif /* SIMD_LEVEL >= 1 */
#endif /* COMPASS_HASH_MODE == 1 */
#endif /* SIMD_LEVEL >= 1 */

#if COMPASS_HASH_MODE == 1
/* max-8 拼装函数分派: 与单向 g_assemble 同构, 每窗口一次间接调用;
 * feature_window_init 按 CPU 是否支持 AVX512 选择并行版或通用回退版. */
typedef uint64_t (*assemble_max8_fn_t)(uint64_t bits);

static uint64_t assemble_hash_max8_scalar(uint64_t bits)
{
    uint64_t best = 0;
    for (int ci = 0; ci < 4; ci++) {
        for (int di = 0; di < 2; di++) {
            uint64_t h = g_assemble(bits, ci, di);
            if (h > best) best = h;
        }
    }
    return best;
}
static assemble_max8_fn_t g_assemble_max8 = assemble_hash_max8_scalar;
#endif

/* ============================================================
 *  第 1 层: N 矩阵 (满密度 SUB_WIN×SUB_WIN 块和)
 * ============================================================ */

/**
 * fill_rprime_row - 计算一行 R'(x,y) = Σ_{a<SUB} quant[x+a][y] (横向滚动)
 */
static void fill_rprime_row(int32_t *row, const uint8_t *quant,
                            int data_w, int y, int width_N)
{
    const uint8_t *base = quant + (size_t)y * data_w;
    int32_t s = 0;
    for (int a = 0; a < SUB_WIN; a++)
        s += base[a];
    row[0] = s;
    for (int x = 1; x < width_N; x++) {
        s += base[x + SUB_WIN - 1] - base[x - 1];
        row[x] = s;
    }
}

/**
 * build_N - 构建 N 矩阵 (uint16, 行主序 N[y][x])
 *
 * 先完整计算 R' 矩阵 (满密度横向 SUB 像素和), 再纵向滚动出 N:
 *   N(x,y) = N(x,y-1) - R'(x,y-1) + R'(x,y+SUB-1)
 * 计算量与流式方案相同, 层次更清晰; R' 在算完 N 后立即释放。
 * 返回 0 成功, -1 内存不足。
 */
static int build_N(uint16_t *N, const uint8_t *quant, int data_w, int data_h,
                   int width_N, int rows_N)
{
    /* R' 在所有图像行上有效 (横向求和不涉及纵向), 故行数为 data_h */
    const int rows_Rprime = data_h;
    int32_t *Rprime = (int32_t *)malloc((size_t)rows_Rprime * width_N * sizeof(int32_t));
    if (!Rprime) return -1;

    /* 第 1 步: 完整计算 R' 矩阵 */
    for (int y = 0; y < rows_Rprime; y++)
        fill_rprime_row(Rprime + (size_t)y * width_N, quant, data_w, y, width_N);

    /* 第 2 步: 由 R' 纵向滚动出 N */
    /* N 行 0: Σ_{b<SUB} R'(x,b) */
    for (int x = 0; x < width_N; x++) {
        int32_t s = 0;
        for (int b = 0; b < SUB_WIN; b++)
            s += Rprime[(size_t)b * width_N + x];
        N[x] = (uint16_t)s;
    }

    /* N 行 y≥1: N(x,y) = N(x,y-1) - R'(x,y-1) + R'(x,y+SUB-1) */
    for (int y = 1; y < rows_N; y++) {
        const int32_t *prev = Rprime + (size_t)(y - 1) * width_N;
        const int32_t *newr = Rprime + (size_t)(y + SUB_WIN - 1) * width_N;
        const uint16_t *Nprev = N + (size_t)(y - 1) * width_N;
        uint16_t *Ncur = N + (size_t)y * width_N;
        for (int x = 0; x < width_N; x++)
            Ncur[x] = (uint16_t)(Nprev[x] - prev[x] + newr[x]);
    }

    free(Rprime);  /* R' 使命已完成, 及时释放 */
    return 0;
}

/* ============================================================
 *  相位拆分 (供 bits 阶段顺序 load)
 *
 *  Np[p][y][k] = N[y][p + SUB_WIN·k], p=0..SUB_WIN-1
 *  (列按 mod SUB_WIN 分 SUB_WIN 个相位; SUB_WIN 为编译期常量,
 *   GCC 会把 %/ 优化为移位/乘法, 性能与旧版硬编码 8 时一致)。
 *  总大小 ≈ N (底层数据只存一次, 仅相位行宽向上取整的少量冗余)。
 *
 *  窗口 (X,Y) 行 r 列 c 的 N 元素 (窗口 8 列相隔 SUB_WIN):
 *    N[(Y+SUB_WIN·r)][X + SUB_WIN·c] = Np[X%SUB_WIN][Y+SUB_WIN·r][X/SUB_WIN + c]
 *  即 8 列在 Np 中连续 (16 字节), bits 阶段可用顺序 load 代替 gather。
 *  注意: 相位基数必须等于 SUB_WIN (窗口列间隔), 不能写死 8——
 *  否则 FEATURE_WIN_SIZE≠64 时 bits 阶段读错列且越界 (段错误)。
 * ============================================================ */
static void build_N_phase(uint16_t *Np, int phase_w, int rows_N,
                          const uint16_t *N, int width_N)
{
    for (int y = 0; y < rows_N; y++) {
        const uint16_t *src = N + (size_t)y * width_N;
        for (int x = 0; x < width_N; x++) {
            int p = x % SUB_WIN, k = x / SUB_WIN;
            Np[(size_t)p * rows_N * phase_w + (size_t)y * phase_w + k] = src[x];
        }
    }
}

/* ============================================================
 *  第 2 层: R 矩阵 (窗口列 × 全行, 8 个相隔 SUB 的子窗口和)
 * ============================================================ */

/**
 * build_R - 构建 R 矩阵 (int32)
 *
 * R[X][Y]: X 为窗口列位置, Y 为图像行坐标。
 * 注意: 第一维是"窗口列"而非图像行, 内存按 X 连续 (列主序),
 * 存储公式 R + X*rows_R + Y, stride 为 rows_R (图像行数)。
 * 这样布局是为了配合第 3 层 compute_m_column 按窗口列 X 并行,
 * 使每列的 R 值在内存中连续, 避免跨 stride 跳读。
 *
 * 种子列直接算, 之后横向滚动 (步长 SUB, 每个同余类一条链)。
 */
static void build_R(int32_t *R, const uint16_t *N, int width_N,
                    int rows_R, int width_R)
{
    /* 种子列 X = r (r ∈ [0,SUB), 且是有效窗口列) */
    for (int r = 0; r < SUB_WIN && r < width_R; r++) {
        int32_t *Rrow = R + (size_t)r * rows_R;
        for (int Y = 0; Y < rows_R; Y++) {
            const uint16_t *nrow = N + (size_t)Y * width_N;
            int32_t s = 0;
            for (int i = 0; i < 8; i++)
                s += nrow[r + SUB_WIN * i];
            Rrow[Y] = s;
        }
    }
    /* 横向滚动: R(X,Y) = R(X-SUB,Y) - N(X-SUB,Y) + N(X+7·SUB,Y) */
    for (int r = 0; r < SUB_WIN && r < width_R; r++) {
        for (int X = r + SUB_WIN; X < width_R; X += SUB_WIN) {
            const int32_t *Rprev = R + (size_t)(X - SUB_WIN) * rows_R;
            int32_t *Rrow = R + (size_t)X * rows_R;
            for (int Y = 0; Y < rows_R; Y++) {
                const uint16_t *nrow = N + (size_t)Y * width_N;
                Rrow[Y] = Rprev[Y] - nrow[X - SUB_WIN] + nrow[X + 7 * SUB_WIN];
            }
        }
    }
}

/* ============================================================
 *  第 3 层: M + Compass hash
 * ============================================================ */

/**
 * window_bits_phase_scalar - 窗口 (X,Y) 的 64-bit 比特矩阵: n_i > avg
 * 输入为相位拆分布局 Np (见 build_N_phase): 8 列连续, 无需 gather。
 * 位 (r*8 + c) 表示第 r 行第 c 列子窗口和 > avg。
 */
static inline uint64_t window_bits_phase_scalar(const uint16_t *Np, int phase_w,
                                                int rows_N,
                                                int X, int Y, uint32_t avg)
{
    const int p = X % SUB_WIN;
    const int k0 = X / SUB_WIN;
    uint64_t bits = 0;
    for (int r = 0; r < 8; r++) {
        const uint16_t *row = Np
            + ((size_t)p * rows_N + (Y + SUB_WIN * r)) * phase_w + k0;
        for (int c = 0; c < 8; c++) {
            if (row[c] > avg)
                bits |= 1ULL << (r * 8 + c);
        }
    }
    return bits;
}

/* ============================================================
 *  window_bits 分派 (运行时分派 + 编译期开关)
 *
 *  受全局 SIMD_LEVEL 上限控制 (0=scalar 1=SSSE3 2=AVX2 3=AVX-512),
 *  运行时用 __builtin_cpu_supports 检测 CPU, 支持才启用, 否则回退更低等级。
 *  后续所有 SIMD 加速都应复用 g_window_bits 这类分派机制,
 *  并统一由 SIMD_LEVEL 宏开关控制。
 * ============================================================ */
typedef uint64_t (*window_bits_fn_t)(const uint16_t *, int, int, int, int, uint32_t);
/* 参数: Np, phase_w, rows_N, X, Y, avg */

static window_bits_fn_t g_window_bits = window_bits_phase_scalar;

#if SIMD_LEVEL >= 1
#include <immintrin.h>

#if SIMD_LEVEL >= 1
/* SSSE3/SSE2 版: 每行 8×uint16 (128-bit) 比较, 两行一组 pack 成字节 +
 * pmovmskb 得到 16 位 mask (低 8 位 = 行 r, 高 8 位 = 行 r+1). */
__attribute__((target("ssse3")))
static uint64_t window_bits_phase_ssse3(const uint16_t *Np, int phase_w,
                                        int rows_N,
                                        int X, int Y, uint32_t avg)
{
    const int p = X % SUB_WIN;
    const int k0 = X / SUB_WIN;
    const uint16_t *base = Np
        + ((size_t)p * rows_N + Y) * phase_w + k0;
    const size_t stride = (size_t)SUB_WIN * phase_w;
    const __m128i vsign = _mm_set1_epi16((short)0x8000);
    const __m128i vavg  = _mm_set1_epi16((short)((uint16_t)avg ^ 0x8000u));
    uint64_t result = 0;
    for (int r = 0; r < 8; r += 2) {
        __m128i v0 = _mm_xor_si128(
            _mm_loadu_si128((const __m128i *)(base + (size_t)r * stride)),
            vsign);
        __m128i v1 = _mm_xor_si128(
            _mm_loadu_si128((const __m128i *)(base + (size_t)(r + 1) * stride)),
            vsign);
        __m128i c0 = _mm_cmpgt_epi16(v0, vavg);
        __m128i c1 = _mm_cmpgt_epi16(v1, vavg);
        __m128i pk = _mm_packs_epi16(c0, c1);
        uint32_t mask = (uint32_t)(unsigned)_mm_movemask_epi8(pk);
        result |= (uint64_t)mask << (r * 8);
    }
    return result;
}
#endif /* SIMD_LEVEL >= 1 */

#if SIMD_LEVEL >= 2
/* AVX2 版: 两行合并进一个 ymm (两条 128-bit load + insert), 4 个 ymm
 * 比较完 8 行; packs + movemask 后按字节交换恢复 r0..r3 / r4..r7 顺序. */
__attribute__((target("avx2")))
static uint64_t window_bits_phase_avx2(const uint16_t *Np, int phase_w,
                                       int rows_N,
                                       int X, int Y, uint32_t avg)
{
    const int p = X % SUB_WIN;
    const int k0 = X / SUB_WIN;
    const uint16_t *base = Np
        + ((size_t)p * rows_N + Y) * phase_w + k0;
    const size_t stride = (size_t)SUB_WIN * phase_w;
    const __m256i vsign = _mm256_set1_epi16((short)0x8000);
    const __m256i vavg  = _mm256_set1_epi16((short)((uint16_t)avg ^ 0x8000u));

#define TB_LOAD2(r0, r1) _mm256_inserti128_si256( \
        _mm256_castsi128_si256( \
            _mm_loadu_si128((const __m128i *)(base + (size_t)(r0) * stride))), \
        _mm_loadu_si128((const __m128i *)(base + (size_t)(r1) * stride)), 1)

    __m256i v01 = _mm256_xor_si256(TB_LOAD2(0, 1), vsign);
    __m256i v23 = _mm256_xor_si256(TB_LOAD2(2, 3), vsign);
    __m256i v45 = _mm256_xor_si256(TB_LOAD2(4, 5), vsign);
    __m256i v67 = _mm256_xor_si256(TB_LOAD2(6, 7), vsign);
#undef TB_LOAD2

    __m256i c01 = _mm256_cmpgt_epi16(v01, vavg);
    __m256i c23 = _mm256_cmpgt_epi16(v23, vavg);
    __m256i c45 = _mm256_cmpgt_epi16(v45, vavg);
    __m256i c67 = _mm256_cmpgt_epi16(v67, vavg);

    uint32_t mlo = (uint32_t)_mm256_movemask_epi8(
        _mm256_packs_epi16(c01, c23));
    uint32_t mhi = (uint32_t)_mm256_movemask_epi8(
        _mm256_packs_epi16(c45, c67));
    /* packs 后字节顺序: [r0,r2,r1,r3] / [r4,r6,r5,r7], 交换字节 1/2 */
    mlo = (mlo & 0xFF0000FFu) | ((mlo & 0x0000FF00u) << 8)
        | ((mlo & 0x00FF0000u) >> 8);
    mhi = (mhi & 0xFF0000FFu) | ((mhi & 0x0000FF00u) << 8)
        | ((mhi & 0x00FF0000u) >> 8);
    return (uint64_t)mlo | ((uint64_t)mhi << 32);
}
#endif /* SIMD_LEVEL >= 2 */

#if SIMD_LEVEL >= 3
/**
 * window_bits_phase_avx512 - AVX512 版 (8 次顺序 16B load + 16-bit 比较)
 * 相位布局下每行 8 列连续, 4 行一组装入 zmm, 两次 vpcmpuw 得 64 位 mask。
 * 位 (r*8+c) 与标量版逐位一致。
 */
__attribute__((target("avx512f,avx512bw")))
static uint64_t window_bits_phase_avx512(const uint16_t *Np, int phase_w,
                                         int rows_N,
                                         int X, int Y, uint32_t avg)
{
    const int p = X % SUB_WIN;
    const int k0 = X / SUB_WIN;
    const uint16_t *base = Np
        + ((size_t)p * rows_N + Y) * phase_w + k0;

    __m128i r0 = _mm_loadu_si128((const __m128i *)(base));
    __m128i r1 = _mm_loadu_si128((const __m128i *)(base + SUB_WIN * phase_w));
    __m128i r2 = _mm_loadu_si128((const __m128i *)(base + 2 * SUB_WIN * phase_w));
    __m128i r3 = _mm_loadu_si128((const __m128i *)(base + 3 * SUB_WIN * phase_w));
    __m128i r4 = _mm_loadu_si128((const __m128i *)(base + 4 * SUB_WIN * phase_w));
    __m128i r5 = _mm_loadu_si128((const __m128i *)(base + 5 * SUB_WIN * phase_w));
    __m128i r6 = _mm_loadu_si128((const __m128i *)(base + 6 * SUB_WIN * phase_w));
    __m128i r7 = _mm_loadu_si128((const __m128i *)(base + 7 * SUB_WIN * phase_w));

    __m512i lo = _mm512_inserti32x4(_mm512_inserti32x4(_mm512_inserti32x4(
                _mm512_castsi128_si512(r0), r1, 1), r2, 2), r3, 3);
    __m512i hi = _mm512_inserti32x4(_mm512_inserti32x4(_mm512_inserti32x4(
                _mm512_castsi128_si512(r4), r5, 1), r6, 2), r7, 3);

    __m512i avg16 = _mm512_set1_epi16((short)avg);
    __mmask32 m_lo = _mm512_cmp_epu16_mask(lo, avg16, _MM_CMPINT_GT); /* 行 0-3 */
    __mmask32 m_hi = _mm512_cmp_epu16_mask(hi, avg16, _MM_CMPINT_GT); /* 行 4-7 */
    return (uint64_t)(uint32_t)m_lo | ((uint64_t)(uint32_t)m_hi << 32);
}
#endif /* SIMD_LEVEL >= 3 */
#endif /* SIMD_LEVEL >= 1 */

/**
 * m_col_roll - 计算窗口列 X 的 M 列 (种子行 + 纵向滚动, 步长 SUB,
 *              每个同余类一条链), 结果写入 M_col[0..scan_h)。
 */
static void m_col_roll(int X, const int32_t *R, int rows_R,
                       int scan_h, int32_t *M_col)
{
    const int32_t *Rrow = R + (size_t)X * rows_R;

    for (int r = 0; r < SUB_WIN && r < scan_h; r++) {
        int32_t s = 0;
        for (int j = 0; j < 8; j++)
            s += Rrow[r + SUB_WIN * j];
        M_col[r] = s;
    }
    for (int r = 0; r < SUB_WIN && r < scan_h; r++) {
        for (int k = r + SUB_WIN; k < scan_h; k += SUB_WIN)
            M_col[k] = M_col[k - SUB_WIN] - Rrow[k - SUB_WIN]
                     + Rrow[k + 7 * SUB_WIN];
    }
}

/**
 * m_col_bits - 用窗口列 X 的 M 列生成该列全部窗口的 64-bit 比特矩阵
 * 每窗口: n_i 与 avg 比较 → 比特矩阵, 结果写入 bits_out[Y]。
 */
static void m_col_bits(int X, const uint16_t *Np, int phase_w, int rows_N,
                       int scan_h, const int32_t *M_col, uint64_t *bits_out)
{
    for (int Y = 0; Y < scan_h; Y++) {
        uint32_t avg = (uint32_t)(M_col[Y] / 64);
        bits_out[Y] = g_window_bits(Np, phase_w, rows_N, X, Y, avg);
    }
}

/* ============================================================
 *  Feature init/cleanup (注册到方法表; 含 SIMD 分派)
 * ============================================================ */

int feature_window_init(void)
{
    build_scan_tables();

    /* window_bits: 按全局 SIMD_LEVEL 上限 + 实际 CPU 支持分派
     * (AVX512 -> AVX2 -> SSSE3 -> 标量). */
    g_window_bits = window_bits_phase_scalar;
    if (0) { }
#if SIMD_LEVEL >= 3
    else if (__builtin_cpu_supports("avx512f") &&
             __builtin_cpu_supports("avx512bw")) {
        g_window_bits = window_bits_phase_avx512;
        DPRINTF("[feature] SIMD: 启用 AVX512 window_bits\n");
    }
#endif
#if SIMD_LEVEL >= 2
    else if (__builtin_cpu_supports("avx2")) {
        g_window_bits = window_bits_phase_avx2;
        DPRINTF("[feature] SIMD: 启用 AVX2 window_bits\n");
    }
#endif
#if SIMD_LEVEL >= 1
    else if (__builtin_cpu_supports("ssse3")) {
        g_window_bits = window_bits_phase_ssse3;
        DPRINTF("[feature] SIMD: 启用 SSSE3 window_bits\n");
    }
#endif
    else {
        DPRINTF("[feature] SIMD: window_bits 回退标量\n");
    }

    /* 单向 hash 拼装: SSSE3 pshufb 在 SSSE3/AVX2/AVX-512 等级下均可用
     * (单个方向只用 128-bit shuffle, 更高位宽无收益); 无 SSSE3 时回退
     * BMI2 pext 或查表. */
#if SIMD_LEVEL >= 1
    build_pshuf_idx();
    if (0) { }
#if SIMD_LEVEL >= 3
    else if (__builtin_cpu_supports("avx512f") &&
             __builtin_cpu_supports("avx512bw") &&
             __builtin_cpu_supports("avx512vl")) {
        g_assemble = assemble_hash_pshufb_avx512;
        DPRINTF("[feature] SIMD: 启用 AVX512 单向 hash 拼装\n");
    }
#endif
#if SIMD_LEVEL >= 2
    else if (__builtin_cpu_supports("avx2")) {
        g_assemble = assemble_hash_pshufb_avx2;
        DPRINTF("[feature] SIMD: 启用 AVX2 单向 hash 拼装\n");
    }
#endif
    else if (__builtin_cpu_supports("ssse3")) {
        g_assemble = assemble_hash_pshufb;
        DPRINTF("[feature] SIMD: 启用 SSSE3 单向 hash 拼装\n");
    } else if (__builtin_cpu_supports("bmi2")) {
        g_assemble = assemble_hash_pext;
        DPRINTF("[feature] SIMD: 启用 BMI2 hash 拼装 (回退)\n");
    } else {
        DPRINTF("[feature] SIMD: 回退查表 hash 拼装\n");
    }
#endif

#if COMPASS_HASH_MODE == 1
    /* max-8 拼装: 统一受 SIMD_LEVEL 上限 + CPU 支持约束
     * (AVX512 -> AVX2 -> SSSE3 -> 标量). */
    if (0) { }
#if SIMD_LEVEL >= 3
    else if (__builtin_cpu_supports("avx512f") &&
             __builtin_cpu_supports("avx512bw") &&
             __builtin_cpu_supports("avx512dq")) {
        build_max8_pshuf_table();
        g_assemble_max8 = assemble_hash_max8_avx512;
        DPRINTF("[feature] SIMD: 启用 AVX512 max-8 拼装\n");
    }
#endif
#if SIMD_LEVEL >= 2
    else if (__builtin_cpu_supports("avx2")) {
        build_max8_avx2_masks();
        g_assemble_max8 = assemble_hash_max8_avx2;
        DPRINTF("[feature] SIMD: 启用 AVX2 max-8 拼装\n");
    }
#endif
#if SIMD_LEVEL >= 1
    else if (__builtin_cpu_supports("ssse3")) {
        build_max8_ssse3_masks();
        g_assemble_max8 = assemble_hash_max8_ssse3;
        DPRINTF("[feature] SIMD: 启用 SSSE3 max-8 拼装\n");
    }
#endif
    else {
        DPRINTF("[feature] max-8: 回退标量拼装\n");
    }
#endif

    DPRINTF("[feature] 初始化完成 (方法: compass_ahash, 窗口=%dx%d, SUB_WIN=%d, QUANT_DIV=%d)\n",
           FEATURE_WIN_SIZE, FEATURE_WIN_SIZE, SUB_WIN, QUANT_DIV);
    return 0;
}

void feature_window_cleanup(void)
{
}

/* ============================================================
 *  图像级 5 阶段软件流水线 (研究原型)
 *
 *  将单图的特征计算拆成 5 个逻辑阶段, 每个阶段一个线程、
 *  一个队列, 不同图片在阶段间重叠流动 (吞吐 = 1/最慢阶段):
 *
 *     S1: R'→N→R→M 矩阵构建   (输出 N, M)
 *     S2: bits 组合            (输出 bits 矩阵)
 *     S3: 4 角 popcount        (输出 ones 表: 每窗口 TL/TR/BL/BR)
 *     S4: 选起点+方向          (输出 start/dir 表, 复用 S3 的 popcount)
 *     S5: 拼装 hash            (输出 candidates)
 *     S6: 线性变换选择         (外部 select pipe, 输出 8 特征)
 *
 *  S3/S4 由原单阶段 S3 (选起点+方向) 拆分而来: 实测 (103220 真实图)
 *  popcount:pick ≈ 32:68, 拆分后原 S3 74.7s 降为 max(S3 23.3, S4 49.7),
 *  feature 内部新瓶颈为 S5 (59.6s)。
 *
 *  队列为有界 (背压), FIFO 天然保序; SENTINEL 哨兵传播结束。
 *  阶段内部暂为单线程 (用户可选后续加 OpenMP)。
 *
 *  子阶段计时由各阶段线程本地累计、退出时写各自槽, 无竞争,
 *  最终由 exp_stats 的"各Pipe耗时"表格输出 (见 exp_stats_subpipe_record)。
 * ============================================================ */

/* ---- 有界异步队列 (背压, 复用 pipeline.c 模式) ----
 * 队列元素 fp_work_t 携带 N/M 矩阵、bits 表等大块中间数据 (每像素
 * 数字节, 单元素可达 MB 级), 内存成本远高于 pipe_item_t, 故队列深度
 * 取主管道 PIPE_QUEUE_LIMIT 的 1/16 以控制单条流水线在途内存。
 * 由主宏派生: 只需维护 image_dedup.h 中一个常量, 不会漏改。 */
#define FP_QUEUE_LIMIT  (PIPE_QUEUE_LIMIT / 16)

typedef struct {
    GAsyncQueue *q;
    GMutex       mutex;
    GCond        not_full;
    gint         size;
} fp_queue_t;

static fp_queue_t *fp_queue_new(void)
{
    fp_queue_t *pq = g_new0(fp_queue_t, 1);
    pq->q = g_async_queue_new();
    g_mutex_init(&pq->mutex);
    g_cond_init(&pq->not_full);
    pq->size = 0;
    return pq;
}

static void fp_queue_push(fp_queue_t *pq, gpointer data)
{
    g_mutex_lock(&pq->mutex);
    while (pq->size >= FP_QUEUE_LIMIT)
        g_cond_wait(&pq->not_full, &pq->mutex);
    g_async_queue_push(pq->q, data);
    pq->size++;
    g_mutex_unlock(&pq->mutex);
}

static gpointer fp_queue_pop(fp_queue_t *pq)
{
    gpointer data = g_async_queue_pop(pq->q);   /* 空时阻塞 */
    g_mutex_lock(&pq->mutex);
    pq->size--;
    g_cond_signal(&pq->not_full);
    g_mutex_unlock(&pq->mutex);
    return data;
}

/* 非阻塞 pop: 空返回 NULL; 必须维护 size 计数并 signal,
 * 否则生产者会在 size 达到 FP_QUEUE_LIMIT 后永久阻塞 (死锁)。 */
static gpointer fp_queue_try_pop(fp_queue_t *pq)
{
    gpointer data = g_async_queue_try_pop(pq->q);
    if (!data) return NULL;
    g_mutex_lock(&pq->mutex);
    pq->size--;
    g_cond_signal(&pq->not_full);
    g_mutex_unlock(&pq->mutex);
    return data;
}

static void fp_queue_free(fp_queue_t *pq)
{
    if (!pq) return;
    g_async_queue_unref(pq->q);
    g_mutex_clear(&pq->mutex);
    g_cond_clear(&pq->not_full);
    g_free(pq);
}

/* NULL 哨兵 (g_async_queue 不允许 NULL, 用非 NULL 指针) */
static const intptr_t FP_SENTINEL_VALUE = 0;
#define FP_SENTINEL ((gpointer)&FP_SENTINEL_VALUE)

/* ---- 工作单元: 一张图 + 各阶段中间数据 ---- */
typedef struct {
    /* 输入: Y 平面像素 */
    const uint8_t *y_data;
    int img_w, img_h;

    /* 关联的 pipe_item (图像级流水线接入用; batch 版为 NULL) */
    pipe_item_t *item;

    /* 尺寸 (S1 填充) */
    int scan_w, scan_h;
    int width_N, rows_N;

    /* S1: N/Np/M;  S2: bits;  S3: ones;  S4: start+dir;  S5: candidates */
    uint16_t *N;        /* 原布局, 供 R/M 构建 */
    uint16_t *Np;       /* 相位拆分布局, 供 bits 顺序 load */
    int       phase_w;
    int32_t  *M;
    uint64_t *bits;
    int32_t  *ones;     /* S3: 每窗口 4 角 popcount (TL/TR/BL/BR), S4 读后释放 */
    int8_t   *start;    /* 角索引 0-3, -1=放弃 */
    int8_t   *dir;      /* 0=水平, 1=垂直, -1=放弃 */
    uint64_t *candidates;

    /* S6: 输出 (外部 select) */
    feature_t features[NUM_FEATURES];
    int16_t feat_x[NUM_FEATURES];
    int16_t feat_y[NUM_FEATURES];
} fp_work_t;

/* ---- 5 个阶段 ---- */

/* S1: quant → N → R → M 全矩阵 */
static void fp_s1_matrix(fp_work_t *w)
{
    size_t npix = (size_t)w->img_w * w->img_h;
    w->scan_w = w->img_w - FEATURE_WIN_SIZE + 1;
    w->scan_h = w->img_h - FEATURE_WIN_SIZE + 1;
    w->width_N = w->img_w - SUB_WIN + 1;
    w->rows_N  = w->img_h - SUB_WIN + 1;

    if (w->scan_w <= 0 || w->scan_h <= 0) {
        /* 小图 (< 64×64): 特征置零、坐标 -1, 直接写回 item
         * (无 candidates, select pipe 会跳过, 不覆盖此处结果)。 */
        w->scan_w = w->scan_h = 0;
        for (int i = 0; i < NUM_FEATURES; i++) {
            memset(&w->features[i], 0, sizeof(feature_t));
            w->feat_x[i] = -1;
            w->feat_y[i] = -1;
        }
        if (w->item) {
            memcpy(w->item->features, w->features, sizeof(feature_t) * NUM_FEATURES);
            memcpy(w->item->feat_x, w->feat_x, sizeof(int16_t) * NUM_FEATURES);
            memcpy(w->item->feat_y, w->feat_y, sizeof(int16_t) * NUM_FEATURES);
        }
        return;
    }

    uint8_t *quant = (uint8_t *)malloc(npix);
    for (size_t i = 0; i < npix; i++)
        quant[i] = w->y_data[i] / QUANT_DIV;

    w->N = (uint16_t *)malloc((size_t)w->width_N * w->rows_N * 2 + 16);
    build_N(w->N, quant, w->img_w, w->img_h, w->width_N, w->rows_N);
    free(quant);

    /* 相位拆分 (总大小 ≈ N): bits 阶段顺序 load 用 */
    w->phase_w = (w->width_N + SUB_WIN - 1) / SUB_WIN;
    w->Np = (uint16_t *)malloc((size_t)SUB_WIN * w->rows_N * w->phase_w * 2 + 16);
    build_N_phase(w->Np, w->phase_w, w->rows_N, w->N, w->width_N);

    int32_t *R = (int32_t *)malloc((size_t)w->scan_w * w->rows_N * 4);
    build_R(R, w->N, w->width_N, w->rows_N, w->scan_w);

    w->M = (int32_t *)malloc((size_t)w->scan_w * w->scan_h * 4);
    for (int X = 0; X < w->scan_w; X++)
        m_col_roll(X, R, w->rows_N, w->scan_h,
                   w->M + (size_t)X * w->scan_h);
    free(R);
}

/* S2: bits 组合 (逐列) */
static void fp_s2_bits(fp_work_t *w)
{
    w->bits = (uint64_t *)malloc((size_t)w->scan_w * w->scan_h * 8);
    /* bits 布局与 m_col_bits 输出同为列主序 (X*scan_h+Y), 直接写目标,
     * 省去中转缓冲 + 每列一次 memcpy。 */
    for (int X = 0; X < w->scan_w; X++) {
        m_col_bits(X, w->Np, w->phase_w, w->rows_N, w->scan_h,
                   w->M + (size_t)X * w->scan_h,
                   w->bits + (size_t)X * w->scan_h);
    }
}

/* S3: 4 角 popcount (逐窗口) —— 由原 S3 (选起点+方向) 拆分而来
 * 每窗口 4 次 popcnt (32 位 and 立即数, 零内存访问), 结果写 ones 表:
 *   ones[4i+0..3] = TL/TR/BL/BR 的 4×4 块比特 1 数。
 * S4 选起点与选方向都只读这批值 (方向零额外 popcount)。
 * 实测拆分比例 popcount:pick ≈ 32:68 (103220 真实图), 见文件头注释。 */
static void fp_s3_popcount(fp_work_t *w)
{
    size_t n = (size_t)w->scan_w * w->scan_h;
    w->ones = (int32_t *)malloc(n * 4 * sizeof(int32_t));
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (size_t i = 0; i < n; i++) {
        uint64_t bits = w->bits[i];
        uint32_t lo = (uint32_t)bits;
        uint32_t hi = (uint32_t)(bits >> 32);
        int32_t *o = w->ones + 4 * i;
        o[0] = __builtin_popcountll(lo & CORNER_MASK_LO); /* TL */
        o[1] = __builtin_popcountll(lo & CORNER_MASK_HI); /* TR */
        o[2] = __builtin_popcountll(hi & CORNER_MASK_LO); /* BL */
        o[3] = __builtin_popcountll(hi & CORNER_MASK_HI); /* BR */
    }
}

/* S4: 选起点 + 选方向 (逐窗口, 纯判定, 零 popcount)
 * 读 S3 的 ones 表 (起点 = 4 角最多者; 方向 = 起点相邻两角更多者),
 * 并列放弃 (hash=0)。用后释放 ones (只读方, 减轻在途内存)。
 * max-8 模式不使用 S3/S4 (由 fp_noop 跳过)。 */
#if COMPASS_HASH_MODE == 0
static void fp_s4_pick(fp_work_t *w)
{
    size_t n = (size_t)w->scan_w * w->scan_h;
    w->start = (int8_t *)malloc(n);
    w->dir   = (int8_t *)malloc(n);
#ifdef _OPENMP
    #pragma omp parallel for schedule(static)
#endif
    for (size_t i = 0; i < n; i++) {
        int ci, di;
        if (pick_start_dir_from_ones(w->ones + 4 * i, &ci, &di)) {
            w->start[i] = (int8_t)ci;
            w->dir[i]   = (int8_t)di;
        } else {
            w->start[i] = -1;   /* 起点或方向无法确定 → 该窗口 hash=0 */
            w->dir[i]   = -1;
        }
    }
    free(w->ones);
    w->ones = NULL;
}
#else
static void fp_noop(fp_work_t *w)
{
    (void)w;
}
#endif

/* S5: 拼装 hash (逐窗口, 原 S4 顺延) */
static void fp_s5_assemble(fp_work_t *w)
{
    size_t n = (size_t)w->scan_w * w->scan_h;
    w->candidates = (uint64_t *)malloc(n * 8);
#if COMPASS_HASH_MODE == 1
    /* max-8: 与单向 g_assemble 同构, 每窗口间接调用一次 (AVX512/回退在
     * feature_window_init 按 CPU 支持情况选择) */
    for (size_t i = 0; i < n; i++)
        w->candidates[i] = g_assemble_max8(w->bits[i]);
#else
    for (size_t i = 0; i < n; i++) {
        if (w->start[i] < 0 || w->dir[i] < 0) {
            w->candidates[i] = 0;   /* 放弃窗口 */
            continue;
        }
        w->candidates[i] = g_assemble(w->bits[i], w->start[i], w->dir[i]);
    }
#endif
}

/**
 * compute_window_tie_stats - 统计单张图的 Compass 窗口 tie-breaking 情况
 *
 * 复用特征提取的 S1 矩阵 / S2 bits / S3 4 角 popcount 与同一个
 * classify_start_dir_from_ones 判定, 只额外计数不改主流程行为:
 *   total_windows  = scan_w * scan_h (图像 < 64×64 时无窗口, 全 0)
 *   kept_windows   = 起点与方向均可唯一确定
 *   start_tie_windows = 4 角 popcount 最大值并列 (放弃)
 *   dir_tie_windows   = 起点相邻两角 popcount 并列 (放弃)
 * 调用前请先调用 feature_window_init() (幂等); 函数本身不修改全局状态,
 * 可被多个线程并发调用。
 */
int compute_window_tie_stats(const image_t *img, feature_tie_stats_t *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!img || !img->data || img->width <= 0 || img->height <= 0)
        return -1;

    fp_work_t w;
    memset(&w, 0, sizeof(w));
    w.y_data = img->data;
    w.img_w  = img->width;
    w.img_h  = img->height;

    fp_s1_matrix(&w);
    if (w.scan_w > 0 && w.scan_h > 0) {
        fp_s2_bits(&w);
        fp_s3_popcount(&w);
        size_t n = (size_t)w.scan_w * w.scan_h;
        out->total_windows = (uint64_t)n;
        for (size_t i = 0; i < n; i++) {
            int ci, di;
            int rc = classify_start_dir_from_ones(w.ones + 4 * i, &ci, &di);
            if (rc == COMPASS_PICK_OK)
                out->kept_windows++;
            else if (rc == COMPASS_PICK_TIE_START)
                out->start_tie_windows++;
            else
                out->dir_tie_windows++;
        }
    }
    free(w.N);
    free(w.Np);
    free(w.M);
    free(w.bits);
    free(w.ones);
    return 0;
}

/* 中间数据释放 + candidates 所有权转移:
 * 内部流水线结束 (S5) 后, 把 candidates 转移给 item (由外部 select
 * pipe 统一做线性变换选择), 并释放其余中间数据。 */
static void fp_work_finish(fp_work_t *w)
{
    if (w->item) {
        w->item->candidates     = w->candidates;
        w->item->cand_count     = w->scan_w * w->scan_h;
        w->item->cand_scan_w    = w->scan_w;
        w->item->cand_scan_h    = w->scan_h;
        w->item->cand_col_major = 1;   /* window: 列主序 */
        w->candidates = NULL;          /* 所有权转移, 不在此释放 */
    }
    free(w->candidates);               /* batch 版 (item==NULL): 就地选择后释放 */
    free(w->N);
    free(w->Np);
    free(w->M);
    free(w->bits);
    free(w->ones);                     /* S4 已释放, 此处仅兜底 (free(NULL) 安全) */
    free(w->start);
    free(w->dir);
    w->N = NULL;
    w->Np = NULL;
    w->M = NULL;
    w->bits = NULL;
    w->ones = NULL;
    w->start = NULL;
    w->dir = NULL;
}

/* 图像级 5 阶段流水线子阶段计时 (无条件启用):
 * 各阶段由唯一线程处理, 线程本地累计、退出时写一次自己的槽
 * (下标=阶段号), 无竞争; 结果由 exp_stats 的"各Pipe耗时"输出。 */
static double s_fp_pipe_sec[5];

/* ---- 阶段线程 ---- */
typedef void (*fp_proc_fn)(fp_work_t *);

typedef struct {
    fp_queue_t *in_q;
    fp_queue_t *out_q;
    fp_proc_fn  proc;
    int         stage_idx;   /* 0..5, 子阶段计时槽 */
} fp_stage_arg_t;

static gpointer fp_stage_thread(gpointer p)
{
    fp_stage_arg_t *arg = (fp_stage_arg_t *)p;
    double acc = 0.0;   /* 本线程本地累计, 退出时写一次自己的槽 */
    for (;;) {
        gpointer data = fp_queue_pop(arg->in_q);
        if (data == FP_SENTINEL) {
            fp_queue_push(arg->out_q, FP_SENTINEL);
            break;
        }
        double t0 = (double)g_get_monotonic_time() * 1e-6;
        arg->proc((fp_work_t *)data);
        acc += (double)g_get_monotonic_time() * 1e-6 - t0;
        fp_queue_push(arg->out_q, data);
    }
    s_fp_pipe_sec[arg->stage_idx] = acc;
    return NULL;
}

/**
 * compute_window_feature_pipeline - 图像级 5 阶段流水线批量处理
 *
 * @imgs:    输入图像数组 (取 Y 平面)
 * @n:       图像数量
 * @feats_out: [n][NUM_FEATURES] 输出特征
 * @fx_out / @fy_out: 可选 [n][NUM_FEATURES] 特征坐标 (可为 NULL)
 *
 * 内部流水线只到 S5 (candidates), 线性变换选择在收集时就地完成
 * (batch 入口不经过外部 select pipe, 逻辑与之逐位一致)。
 * 吞吐 = 1/最慢阶段, 与输入图像数无关 (流水线稳态)。
 */
int compute_window_feature_pipeline(const image_t *const *imgs, int n,
                                    feature_t feats_out[][NUM_FEATURES],
                                    int16_t fx_out[][NUM_FEATURES],
                                    int16_t fy_out[][NUM_FEATURES])
{
    if (!imgs || n <= 0) return -1;

    /* 掩码表 + SIMD 分派 (feature_window_init 幂等) */
    feature_window_init();

    fp_queue_t *q[6];
    for (int i = 0; i < 6; i++)
        q[i] = fp_queue_new();

    static const fp_proc_fn procs[5] = {
        fp_s1_matrix, fp_s2_bits,
#if COMPASS_HASH_MODE == 1
        fp_noop, fp_noop,
#else
        fp_s3_popcount, fp_s4_pick,
#endif
        fp_s5_assemble
    };
    fp_stage_arg_t args[5];
    GThread *th[5];
    for (int s = 0; s < 5; s++) {
        args[s].in_q  = q[s];
        args[s].out_q = q[s + 1];
        args[s].proc  = procs[s];
        args[s].stage_idx = s;
        th[s] = g_thread_new("fp_stage", fp_stage_thread, &args[s]);
    }

    /* 投递所有图 + 哨兵 */
    for (int i = 0; i < n; i++) {
        fp_work_t *w = g_new0(fp_work_t, 1);
        w->y_data = imgs[i]->data;
        w->img_w  = imgs[i]->width;
        w->img_h  = imgs[i]->height;
        fp_queue_push(q[0], w);
    }
    fp_queue_push(q[0], FP_SENTINEL);

    /* 收集结果 (FIFO 保序): 就地做线性变换选择 + 释放中间数据 */
    for (int i = 0; i < n; i++) {
        gpointer data = fp_queue_pop(q[5]);
        fp_work_t *w = (fp_work_t *)data;
        select_features_by_linear_transform(w->candidates,
                                            w->scan_w * w->scan_h,
                                            w->features,
                                            w->scan_w, w->scan_h, 1 /* col_major */,
                                            w->feat_x, w->feat_y);
        memcpy(feats_out[i], w->features, sizeof(feature_t) * NUM_FEATURES);
        if (fx_out)
            memcpy(fx_out[i], w->feat_x, sizeof(int16_t) * NUM_FEATURES);
        if (fy_out)
            memcpy(fy_out[i], w->feat_y, sizeof(int16_t) * NUM_FEATURES);
        fp_work_finish(w);
        g_free(w);
    }
    (void)fp_queue_pop(q[5]);   /* 哨兵 */

    for (int s = 0; s < 5; s++)
        g_thread_join(th[s]);
    for (int i = 0; i < 6; i++)
        fp_queue_free(q[i]);
    return 0;
}

/* ============================================================
 *  常驻图像级流水线 (接入 pipeline 的 feature 阶段)
 *
 *  feature 阶段专用线程 fp_feature_stage_thread:
 *    - 从上游队列 pop item → 投递内部流水线 (背压);
 *    - 结果就绪即收集并 push 下游 (保持下游流动);
 *    - 收到哨兵 → flush 剩余 → 传哨兵 → 停流水线。
 *  submitted 计数仅由本线程 (生产者/消费者同一线程) 访问, 无竞争。
 * ============================================================ */

static fp_queue_t *s_fp_q[6];
static GThread *s_fp_th[5];
static gint s_fp_submitted = 0;
static pipe_item_t *s_fp_collected = NULL;

static void fp_pipeline_start(void)
{
    feature_window_init();
    /* 只统计本次常驻流水线 (清零, 避免混入 batch/上次残留) */
    for (int i = 0; i < 5; i++) s_fp_pipe_sec[i] = 0.0;
    for (int i = 0; i < 6; i++)
        s_fp_q[i] = fp_queue_new();
    static const fp_proc_fn procs[5] = {
        fp_s1_matrix, fp_s2_bits,
#if COMPASS_HASH_MODE == 1
        fp_noop, fp_noop,
#else
        fp_s3_popcount, fp_s4_pick,
#endif
        fp_s5_assemble
    };
    fp_stage_arg_t args[5];
    for (int s = 0; s < 5; s++) {
        args[s].in_q  = s_fp_q[s];
        args[s].out_q = s_fp_q[s + 1];
        args[s].proc  = procs[s];
        args[s].stage_idx = s;
        s_fp_th[s] = g_thread_new("fp_stage", fp_stage_thread, &args[s]);
    }
}

static void fp_pipeline_stop(void)
{
    fp_queue_push(s_fp_q[0], FP_SENTINEL);
    for (int s = 0; s < 5; s++)
        g_thread_join(s_fp_th[s]);
    for (int i = 0; i < 6; i++)
        fp_queue_free(s_fp_q[i]);
}

static void fp_pipeline_submit(pipe_item_t *item)
{
    fp_work_t *w = g_new0(fp_work_t, 1);
    w->item   = item;
    w->y_data = item->image->data;
    w->img_w  = item->image->width;
    w->img_h  = item->image->height;
    fp_queue_push(s_fp_q[0], w);
    s_fp_submitted++;
}

static pipe_item_t *fp_pipeline_collect(void)
{
    gpointer data = fp_queue_pop(s_fp_q[5]);
    fp_work_t *w = (fp_work_t *)data;
    pipe_item_t *item = w->item;
    fp_work_finish(w);   /* candidates 转移给 item, 释放其余中间数据 */
    g_free(w);
    s_fp_submitted--;
    return item;
}

static gboolean fp_pipeline_try_collect(void)
{
    gpointer data = fp_queue_try_pop(s_fp_q[5]);
    if (!data) return FALSE;
    fp_work_t *w = (fp_work_t *)data;
    fp_work_finish(w);   /* candidates 转移给 item, 释放其余中间数据 */
    s_fp_collected = w->item;
    g_free(w);
    s_fp_submitted--;
    return TRUE;
}

/**
 * fp_feature_stage_thread - feature 阶段专用线程 (图像级流水线)
 * 由 pipeline.c 的 pipe_stage_t.thread_func 注册。
 */
gpointer fp_feature_stage_thread(gpointer arg)
{
    pipe_thread_arg_t *ta = (pipe_thread_arg_t *)arg;
    pipeline_t *pl = ta->pl;
    int idx = ta->stage_idx;
    pipe_queue_t *in_q  = pl->queues[idx];
    pipe_queue_t *out_q = pl->queues[idx + 1];

    DPRINTF("[pipeline] 阶段 %d (feature-pipe) 启动\n", idx);
    fp_pipeline_start();

    /* feature 主行不记耗时: 阶段线程存活墙钟 ≈ 流水线总时长, 无区分度。
     * 实际计算量由 S1~S5 子阶段统计 (内部 5 阶段并行, per-item 停留
     * 累加会虚高), feat_count 供子阶段统计的 Item 列使用。 */
    uint32_t feat_count = 0;

    for (;;) {
        pipe_item_t *item = (pipe_item_t *)pipe_queue_pop(in_q);
        if (item == PIPELINE_SENTINEL)
            break;
        /* reload 打回机制的透传: DRAIN 标记与 reload item 不进内部流水线
         * (reload cur 特征已在, reload base 由 search 恢复特征)。
         * DRAIN 是屏障: 须先 flush 内部流水线 (保序), 否则 MARK 会越过
         * 尚未完成的 item 先到 search, search 收敛退出后这些 item
         * 将无人消费而丢失。 */
        if (item == RELOAD_DRAIN_MARK) {
            while (s_fp_submitted > 0)
                pipe_queue_push(out_q, fp_pipeline_collect());
            pipe_queue_push(out_q, item);
            continue;
        }
        if (item->reload_state != RELOAD_NONE) {
            pipe_queue_push(out_q, item);
            continue;
        }
        feat_count++;
        fp_pipeline_submit(item);
        /* 背压: 结果就绪就先收集, 保持下游流动 */
        while (fp_pipeline_try_collect())
            pipe_queue_push(out_q, s_fp_collected);
    }

    /* 哨兵: flush 所有已投递的 item, 保序输出 */
    while (s_fp_submitted > 0)
        pipe_queue_push(out_q, fp_pipeline_collect());
    pipe_queue_push(out_q, PIPELINE_SENTINEL);

    fp_pipeline_stop();
    /* join 完成后 5 阶段累计已就绪, 写入 exp_stats 子阶段统计 */
    exp_stats_subpipe_record(s_fp_pipe_sec, feat_count);
    DPRINTF("[pipeline] 阶段 %d (feature-pipe) 结束\n", idx);
    return NULL;
}
