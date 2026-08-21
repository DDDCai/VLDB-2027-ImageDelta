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
 * 并行: 第 3 层按窗口列 X 并行 (各列无数据依赖, OpenMP 条件编译)。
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

/* Compass 角落/方向检查区域边长范围 (网格格数, 8×8 网格上有效范围 [1,8])。
 * 起点/方向选择: 从 k=4 起步, 并列时扩大到 k=7 (原版循环逻辑)。
 * k=4 为 8×8 网格的四分之一, 对应 4 个角落 (各 4×4 = 16 格)。
 * 只依赖 8×8 网格本身, 与 SUB_WIN (子窗口像素边长) 无关。
 *
 * 注意: 并列回退 (起点/方向无法唯一确定) 会破坏旋转/翻转不变性
 * (实测 ~5% 失败), 这是原版设计的既有残余缺陷, 单次检查会放大到
 * ~40%, 故必须保留 k 循环以最小化并列。
 * 选起点 (S3) 与选方向 (S4) 统一从完整边 k=7 递减到 k=1: k=7 时 4 条
 * 边 (上/右/下/左) 恰好 7 元素且互不重叠 (不含对角点), 打包/重排
 * 可行性好; 完整边 1 数 0..7 范围大, 并列概率低, 绝大多数窗口一次
 * 即唯一; 并列时递减 k 并减掉被移除的远端位 (位检查, 非 popcount)。 */
#define COMPASS_K_MIN      1
#define COMPASS_K_MAX_START 7   /* 起点/方向统一: 从完整边 (7 元素) 递减 */

_Static_assert(FEATURE_WIN_SIZE % 8 == 0, "FEATURE_WIN_SIZE 必须是 8 的倍数");

/* ============================================================
 *  分层耗时统计 (调试用)
 *
 *  编译开关 FEATURE_PROFILE=1 开启 (Makefile: FEATURE_PROFILE)。
 *  说明:
 *   - 同步路径 (compute_window_feature) 为单线程, 全局累计无竞争;
 *   - profile 模式下第 3 层强制串行, 以拆分 M 滚动与 hash 生成;
 *   - 每张图处理完打印一次 breakdown 到 stderr;
 *   - 图像级流水线路径 (fp_*) 子阶段计时无条件启用 (不依赖本开关),
 *     由 exp_stats 的"各Pipe耗时"表格随 feature 行输出。
 * ============================================================ */
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
#include <time.h>

#define FP_MAX_STAGES 16

typedef struct {
    const char *name;
    double sec;
} fp_stage_t;

static fp_stage_t s_fp[FP_MAX_STAGES];
static int   s_fp_n = 0;
static double s_fp_tic = 0.0;

/* 跨图片累计 (feature 阶段结束时打印一次汇总) */
static fp_stage_t s_fp_total[FP_MAX_STAGES];
static int   s_fp_total_n = 0;
static int   s_fp_images = 0;

static inline double fp_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

/* 注册一个计时阶段, 返回其索引 */
static inline int fp_reg(const char *name)
{
    int idx = s_fp_n;
    if (idx < FP_MAX_STAGES) {
        s_fp[idx].name = name;
        s_fp[idx].sec  = 0.0;
        s_fp_n++;
    }
    return idx;
}

static inline void fp_start(int idx)
{
    (void)idx;
    s_fp_tic = fp_now();
}

static inline void fp_stop(int idx)
{
    if (idx < s_fp_n) s_fp[idx].sec += fp_now() - s_fp_tic;
}

/* 每张图结束后累计本图各阶段耗时 (按下标对齐, 各图注册顺序固定) */
static void fp_accumulate(void)
{
    s_fp_images++;
    for (int i = 0; i < s_fp_n; i++) {
        s_fp_total[i].sec += s_fp[i].sec;
        if (!s_fp_total[i].name)
            s_fp_total[i].name = s_fp[i].name;
    }
    s_fp_total_n = s_fp_n;
    s_fp_n = 0;  /* 回卷注册计数, 供下张图复用 */
}

/* 打印全部分阶段累计汇总 (feature 阶段结束时调用一次)。
 * 同时输出到 stderr 和 exp_results 结果文件 (exp_stats_printf)。 */
static void fp_report_total(void)
{
    double total = 0;
    for (int i = 0; i < s_fp_total_n; i++) total += s_fp_total[i].sec;

    fprintf(stderr, "\n[feature_profile] 汇总: %d 张图, 总耗时 %.2f ms (平均 %.2f ms/图)\n",
            s_fp_images, total * 1e3,
            s_fp_images > 0 ? total / s_fp_images * 1e3 : 0.0);
    for (int i = 0; i < s_fp_total_n; i++) {
        fprintf(stderr, "  %-30s %10.3f ms  %6.2f%%\n",
                s_fp_total[i].name, s_fp_total[i].sec * 1e3,
                total > 0 ? s_fp_total[i].sec / total * 100.0 : 0.0);
    }

    exp_stats_printf("\n--- Feature 分层耗时 (FEATURE_PROFILE) ---\n");
    exp_stats_printf("处理图片数:          %d\n", s_fp_images);
    exp_stats_printf("总耗时:              %.2f ms (平均 %.2f ms/图)\n",
                     total * 1e3,
                     s_fp_images > 0 ? total / s_fp_images * 1e3 : 0.0);
    for (int i = 0; i < s_fp_total_n; i++) {
        exp_stats_printf("  %-30s %10.3f ms  %6.2f%%\n",
                         s_fp_total[i].name, s_fp_total[i].sec * 1e3,
                         total > 0 ? s_fp_total[i].sec / total * 100.0 : 0.0);
    }
    exp_stats_printf("\n");

    s_fp_total_n = 0;
    s_fp_images = 0;
}
#endif

/* ============================================================
 *  Compass aHash: 比特矩阵 + 掩码/popcount
 *
 *  bits 位布局: 位 (r*8 + c) 表示第 r 行第 c 列子窗口和 > avg。
 *  起点/方向统计从原先 ~550 次全量比较降为掩码 + popcount。
 * ============================================================ */

/* 4 个角落 (TL/TR/BL/BR) × k=COMPASS_K_MIN..COMPASS_K_MAX_START 的掩码,
 * feature_window_init 中构建一次。s_corner_mask[corner][k-K_MIN]。
 * 每个角落取"从角点沿顺时针方向走 k 个格子" (k≤7, 即对应一条边):
 *   TL → 上边向右,  TR → 右边向下,  BR → 下边向左,  BL → 左边向上。
 * 与旋转/翻转对称 (旋转后各角的边依次对应)。
 * k=7 为完整边 (不含对角点, 4 条边互不重叠), 选起点从 k=7 递减到
 * k=1, 递减时去掉远端元素, 去掉的单个位位置存于
 * s_corner_dropbit[corner][k-K_MIN] (即从 k+1 缩到 k 时移除的位)。 */
static uint64_t s_corner_mask[4][COMPASS_K_MAX_START - COMPASS_K_MIN + 1];
static uint8_t  s_corner_dropbit[4][COMPASS_K_MAX_START - COMPASS_K_MIN + 1];

static void build_corner_masks(void)
{
    for (int corner = 0; corner < 4; corner++) {
        for (int k = COMPASS_K_MIN; k <= COMPASS_K_MAX_START; k++) {
            uint64_t m = 0;
            switch (corner) {
                case 0: /* TL: 上边向右 */
                    for (int c = 0; c < k; c++) m |= 1ULL << c;
                    break;
                case 1: /* TR: 右边向下 */
                    for (int r = 0; r < k; r++) m |= 1ULL << (r * 8 + 7);
                    break;
                case 2: /* BL: 左边向上 */
                    for (int r = 0; r < k; r++) m |= 1ULL << ((7 - r) * 8);
                    break;
                default: /* BR: 下边向左 */
                    for (int c = 0; c < k; c++) m |= 1ULL << (7 * 8 + (7 - c));
                    break;
            }
            s_corner_mask[corner][k - COMPASS_K_MIN] = m;
        }
        /* 递减辅助: 从 k+1 缩到 k 时移除的远端位 (k=4..MAX_START-1) */
        for (int k = COMPASS_K_MIN; k < COMPASS_K_MAX_START; k++) {
            uint64_t dropped = s_corner_mask[corner][k + 1 - COMPASS_K_MIN]
                             & ~s_corner_mask[corner][k - COMPASS_K_MIN];
            s_corner_dropbit[corner][k - COMPASS_K_MIN] = (uint8_t)__builtin_ctzll(dropped);
        }
    }
}

/* 方向掩码表: [起点角][k-COMPASS_K_MIN]。起点角与 corner 顺序一致
 * (0=TL,1=TR,2=BL,3=BR)。
 * 水平掩码 s_dir_mask_h: 起点所在行沿内侧水平方向延伸 k 格;
 * 垂直掩码 s_dir_mask_v: 起点所在列沿内侧垂直方向延伸 k 格。
 * 掩码只依赖起点与 k, 与比特内容无关, 故全局预计算一次。
 * k=7 为完整行/列 (与选起点同为完整边递减)。
 * s_dir_dropbit_h/v: 从 k+1 缩到 k 时移除的远端位位置。 */
static uint64_t s_dir_mask_h[4][COMPASS_K_MAX_START - COMPASS_K_MIN + 1];
static uint64_t s_dir_mask_v[4][COMPASS_K_MAX_START - COMPASS_K_MIN + 1];
static uint8_t  s_dir_dropbit_h[4][COMPASS_K_MAX_START - COMPASS_K_MIN + 1];
static uint8_t  s_dir_dropbit_v[4][COMPASS_K_MAX_START - COMPASS_K_MIN + 1];

static void build_dir_masks(void)
{
    static const int s_starts[4][2] = { {0,0}, {0,7}, {7,0}, {7,7} };
    for (int ci = 0; ci < 4; ci++) {
        int sr = s_starts[ci][0], sc = s_starts[ci][1];
        int dh_c = (sc < 4) ? +1 : -1;   /* 水平: 列向内 */
        int dv_r = (sr < 4) ? +1 : -1;   /* 垂直: 行向内 */
        for (int k = COMPASS_K_MIN; k <= COMPASS_K_MAX_START; k++) {
            uint64_t hm = 0, vm = 0;
            for (int i = 0; i < k; i++) {
                hm |= 1ULL << (sr * 8 + sc + i * dh_c);
                vm |= 1ULL << ((sr + i * dv_r) * 8 + sc);
            }
            s_dir_mask_h[ci][k - COMPASS_K_MIN] = hm;
            s_dir_mask_v[ci][k - COMPASS_K_MIN] = vm;
        }
        for (int k = COMPASS_K_MIN; k < COMPASS_K_MAX_START; k++) {
            uint64_t dh = s_dir_mask_h[ci][k + 1 - COMPASS_K_MIN]
                        & ~s_dir_mask_h[ci][k - COMPASS_K_MIN];
            uint64_t dv = s_dir_mask_v[ci][k + 1 - COMPASS_K_MIN]
                        & ~s_dir_mask_v[ci][k - COMPASS_K_MIN];
            s_dir_dropbit_h[ci][k - COMPASS_K_MIN] = (uint8_t)__builtin_ctzll(dh);
            s_dir_dropbit_v[ci][k - COMPASS_K_MIN] = (uint8_t)__builtin_ctzll(dv);
        }
    }
}

/* 扫描顺序表: [起点角 4][第一行方向 2][64]。
 * s_scan_pos[ci][di][i] = 第 i 个 hash 输出位应从 bits 读取的位下标。
 * 起点角 ci 与 s_corner_mask/s_dir_mask 一致 (0=TL,1=TR,2=BL,3=BR);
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

/**
 * compass_pick_start_bits - 选起点: 4 个角落"顺时针 k 个元素"比特 1 最少者
 * (见 build_corner_masks: 每角取从角点沿顺时针方向的一条边)。
 * 从完整边 k=COMPASS_K_MAX_START 递减到 COMPASS_K_MIN: 初始 k=7 做
 * 4 次 popcount (1 数 0..7, 并列概率最低, 绝大多数窗口一次即唯一),
 * 并列时递减 k 并减掉被移除的远端位 (位检查, 非 popcount)。仍并列返回 0
 * (调用方回退默认起点)。递减同样保持旋转/翻转不变性 (同 k 比较关系不变)。
 */
static int compass_pick_start_bits(uint64_t bits, int *out_r, int *out_c)
{
    int ones[4];
    for (int k = COMPASS_K_MAX_START; k >= COMPASS_K_MIN; k--) {
        if (k == COMPASS_K_MAX_START) {
            for (int co = 0; co < 4; co++)
                ones[co] = __builtin_popcountll(bits & s_corner_mask[co][k - COMPASS_K_MIN]);
        } else {
            for (int co = 0; co < 4; co++)
                ones[co] -= (bits >> s_corner_dropbit[co][k - COMPASS_K_MIN]) & 1;
        }
        /* 找最小 (branchless: 比较网络, 编译为 cmov) */
        int m01 = ones[0] < ones[1] ? ones[0] : ones[1];
        int m23 = ones[2] < ones[3] ? ones[2] : ones[3];
        int min = m01 < m23 ? m01 : m23;
        /* 唯一性 + 角索引 (bit0=列7?, bit1=行7?) */
        int eq0 = (ones[0] == min);
        int eq1 = (ones[1] == min);
        int eq2 = (ones[2] == min);
        int eq3 = (ones[3] == min);
        if (eq0 + eq1 + eq2 + eq3 == 1) {
            int best = eq0 ? 0 : (eq1 ? 1 : (eq2 ? 2 : 3));
            *out_r = (best & 2) ? 7 : 0;   /* 0=TL,1=TR,2=BL,3=BR */
            *out_c = (best & 1) ? 7 : 0;
            return 1;
        }
    }
    return 0;  /* k=COMPASS_K_MIN 仍并列, 回退默认 */
}

/**
 * compass_pick_direction_bits - 选第一行方向: 起点两内侧方向比特 1 更少者
 * 与选起点统一: 从完整行/列 k=COMPASS_K_MAX_START 递减到 COMPASS_K_MIN,
 * 初始 k=7 各 1 次 popcount, 并列时递减并减掉远端位 (位检查)。
 * 方向掩码已预计算为全局表 (build_dir_masks)。
 */
static int compass_pick_direction_bits(uint64_t bits, int sr, int sc,
                                       int *out_dr, int *out_dc)
{
    /* 起点必在角落: 角索引 (0=TL,1=TR,2=BL,3=BR), 与 s_dir_mask_* 对齐 */
    int ci = (sr == 7 ? 2 : 0) + (sc == 7 ? 1 : 0);
    int dh_c = (sc < 4) ? +1 : -1;   /* 水平: 列向内 */
    int dv_r = (sr < 4) ? +1 : -1;   /* 垂直: 行向内 */

    int ones_h = 0, ones_v = 0;
    for (int k = COMPASS_K_MAX_START; k >= COMPASS_K_MIN; k--) {
        if (k == COMPASS_K_MAX_START) {
            ones_h = __builtin_popcountll(bits & s_dir_mask_h[ci][k - COMPASS_K_MIN]);
            ones_v = __builtin_popcountll(bits & s_dir_mask_v[ci][k - COMPASS_K_MIN]);
        } else {
            ones_h -= (bits >> s_dir_dropbit_h[ci][k - COMPASS_K_MIN]) & 1;
            ones_v -= (bits >> s_dir_dropbit_v[ci][k - COMPASS_K_MIN]) & 1;
        }
        if (ones_h < ones_v) { *out_dr = 0; *out_dc = dh_c; return 1; }
        if (ones_v < ones_h) { *out_dr = dv_r; *out_dc = 0; return 1; }
    }
    return 0;  /* k=COMPASS_K_MIN 仍并列, 回退默认 */
}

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

/* hash 拼装分派: FEATURE_SIMD 且 CPU 支持 BMI2 时用 pext (8 行一次提取) */
typedef uint64_t (*assemble_fn_t)(uint64_t bits, int ci, int di);
static assemble_fn_t g_assemble = assemble_hash_scan;

#if defined(FEATURE_SIMD) && FEATURE_SIMD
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
#endif

/**
 * compass_hash_from_bits - 从 64-bit 比特矩阵拼装 Compass-aHash
 *
 * 起点或方向无法唯一确定时返回 0, 表示放弃该窗口 (不参与特征选择;
 * select_features_by_linear_transform 会跳过 hash==0 的候选)。
 * 并列 (起点 4 角或方向 2 选均分不出大小) 在旋转/翻转下是对称的
 * (同 k 比较关系保持), 因此该"放弃"判定本身保持变换不变性。
 */
static uint64_t compass_hash_from_bits(uint64_t bits)
{
    int sr, sc;
    if (!compass_pick_start_bits(bits, &sr, &sc)) {
        return 0;  /* 起点无法唯一确定: 放弃该窗口 */
    }
    int dr, dc;
    if (!compass_pick_direction_bits(bits, sr, sc, &dr, &dc)) {
        return 0;  /* 方向无法唯一确定: 放弃该窗口 */
    }
    /* 起点/方向 → 扫描顺序表, hash 拼装 (查表 或 BMI2 pext) */
    int ci = (sr == 7 ? 2 : 0) + (sc == 7 ? 1 : 0);
    int di = (dr == 0) ? 0 : 1;   /* 第一行: 水平=0, 垂直=1 */
    return g_assemble(bits, ci, di);
}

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
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    int fp_rp = fp_reg("  +- R' 填充");
    int fp_nr = fp_reg("  +- N 纵向滚动");
    fp_start(fp_rp);
#endif
    /* R' 在所有图像行上有效 (横向求和不涉及纵向), 故行数为 data_h */
    const int rows_Rprime = data_h;
    int32_t *Rprime = (int32_t *)malloc((size_t)rows_Rprime * width_N * sizeof(int32_t));
    if (!Rprime) return -1;

    /* 第 1 步: 完整计算 R' 矩阵 */
    for (int y = 0; y < rows_Rprime; y++)
        fill_rprime_row(Rprime + (size_t)y * width_N, quant, data_w, y, width_N);

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_rp);
    fp_start(fp_nr);
#endif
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
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_nr);
#endif

    free(Rprime);  /* R' 使命已完成, 及时释放 */
    return 0;
}

/* ============================================================
 *  相位拆分 (供 bits 阶段顺序 load)
 *
 *  Np[p][y][k] = N[y][p + 8k], p=0..7 (列按 mod 8 分 8 个相位)。
 *  总大小 ≈ N (底层数据只存一次, 仅相位行宽向上取整的少量冗余)。
 *
 *  窗口 (X,Y) 行 r 列 c 的 N 元素:
 *    N[(Y+8r)][X + 8c] = Np[X&7][Y+8r][X>>3 + c]
 *  即 8 列在 Np 中连续 (16 字节), bits 阶段可用顺序 load 代替 gather。
 * ============================================================ */
static void build_N_phase(uint16_t *Np, int phase_w, int rows_N,
                          const uint16_t *N, int width_N)
{
    for (int y = 0; y < rows_N; y++) {
        const uint16_t *src = N + (size_t)y * width_N;
        for (int x = 0; x < width_N; x++) {
            int p = x & 7, k = x >> 3;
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
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    int fp_rs = fp_reg("  +- R 种子列");
    int fp_rr = fp_reg("  +- R 横向滚动");
    fp_start(fp_rs);
#endif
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
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_rs);
    fp_start(fp_rr);
#endif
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
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_rr);
#endif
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
    const int p = X & 7;
    const int k0 = X >> 3;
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
 *  FEATURE_SIMD=1 时 (Makefile: USE_SIMD) 编译进 AVX512 版本,
 *  运行时用 __builtin_cpu_supports 检测 CPU, 支持才启用, 否则回退标量。
 *  后续所有 SIMD 加速都应复用 g_window_bits 这类分派机制,
 *  并统一由 FEATURE_SIMD 宏开关控制。
 * ============================================================ */
typedef uint64_t (*window_bits_fn_t)(const uint16_t *, int, int, int, int, uint32_t);
/* 参数: Np, phase_w, rows_N, X, Y, avg */

static window_bits_fn_t g_window_bits = window_bits_phase_scalar;

#if defined(FEATURE_SIMD) && FEATURE_SIMD
#include <immintrin.h>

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
    const int p = X & 7;
    const int k0 = X >> 3;
    const uint16_t *base = Np
        + ((size_t)p * rows_N + Y) * phase_w + k0;

    __m128i r0 = _mm_loadu_si128((const __m128i *)(base));
    __m128i r1 = _mm_loadu_si128((const __m128i *)(base + 8 * phase_w));
    __m128i r2 = _mm_loadu_si128((const __m128i *)(base + 16 * phase_w));
    __m128i r3 = _mm_loadu_si128((const __m128i *)(base + 24 * phase_w));
    __m128i r4 = _mm_loadu_si128((const __m128i *)(base + 32 * phase_w));
    __m128i r5 = _mm_loadu_si128((const __m128i *)(base + 40 * phase_w));
    __m128i r6 = _mm_loadu_si128((const __m128i *)(base + 48 * phase_w));
    __m128i r7 = _mm_loadu_si128((const __m128i *)(base + 56 * phase_w));

    __m512i lo = _mm512_inserti32x4(_mm512_inserti32x4(_mm512_inserti32x4(
                _mm512_castsi128_si512(r0), r1, 1), r2, 2), r3, 3);
    __m512i hi = _mm512_inserti32x4(_mm512_inserti32x4(_mm512_inserti32x4(
                _mm512_castsi128_si512(r4), r5, 1), r6, 2), r7, 3);

    __m512i avg16 = _mm512_set1_epi16((short)avg);
    __mmask32 m_lo = _mm512_cmp_epu16_mask(lo, avg16, _MM_CMPINT_GT); /* 行 0-3 */
    __mmask32 m_hi = _mm512_cmp_epu16_mask(hi, avg16, _MM_CMPINT_GT); /* 行 4-7 */
    return (uint64_t)(uint32_t)m_lo | ((uint64_t)(uint32_t)m_hi << 32);
}
#endif /* FEATURE_SIMD */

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

/**
 * m_col_compass - 由一列的 64-bit 比特矩阵拼装 Compass hash
 */
static void m_col_compass(int scan_h, const uint64_t *bits_in, uint64_t *cand)
{
    for (int Y = 0; Y < scan_h; Y++)
        cand[Y] = compass_hash_from_bits(bits_in[Y]);
}



/* ============================================================
 *  统一滑动窗口特征提取 (层次化实现)
 * ============================================================ */

int compute_window_feature(const uint8_t *quant, int data_w, int data_h,
                          feature_t features[NUM_FEATURES],
                          int win_w, int win_h,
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

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    int fp_n   = fp_reg("build_N");
    int fp_r   = fp_reg("build_R");
    int fp_mr  = fp_reg("M 列滚动");
    int fp_bs  = fp_reg("bits 生成 (window_bits)");
    int fp_cp  = fp_reg("compass (起点/方向+拼装)");
    int fp_sel = fp_reg("select_features");
#endif

    const int scan_w = data_w - win_w + 1;
    const int scan_h = data_h - win_h + 1;
    const int num_candidates = scan_w * scan_h;
    const int width_N = data_w - SUB_WIN + 1;  /* N/R' 列数 */
    const int rows_N  = data_h - SUB_WIN + 1;  /* N/R 行数 */
    const int width_R = scan_w;                /* R 列数 (窗口列位置) */
    const int rows_R  = rows_N;

    uint64_t *candidates = (uint64_t *)malloc((size_t)num_candidates * sizeof(uint64_t));
    if (!candidates) return -1;

    /* ---- 第 1 层: N 矩阵 ---- */
    /* 末尾 +16 字节 padding: AVX512 的 32-bit gather 从 uint16 数组读 4 字节
     * (低 16 位为 n_i, 高 16 位为下一元素), 需保证末元素后 2 字节可读 */
    uint16_t *N = (uint16_t *)malloc((size_t)width_N * rows_N * sizeof(uint16_t) + 16);
    if (!N) { free(candidates); return -1; }
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_start(fp_n);
#endif
    if (build_N(N, quant, data_w, data_h, width_N, rows_N) < 0) {
        free(N); free(candidates); return -1;
    }
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_n);
#endif

    /* ---- 第 2 层: R 矩阵 ---- */
    int32_t *R = (int32_t *)malloc((size_t)width_R * rows_R * sizeof(int32_t));
    if (!R) { free(N); free(candidates); return -1; }
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_start(fp_r);
#endif
    build_R(R, N, width_N, rows_R, width_R);
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_r);
#endif

    /* ---- 第 3 层: M 矩阵 (串行, 完整计算所有窗口的 64 子窗口和总和) ----
     * M 布局: M[X*scan_h + Y], 列主序, 与 candidates 一致, 便于并行列连续读。 */
    int32_t *M = (int32_t *)malloc((size_t)scan_w * scan_h * sizeof(int32_t));
    if (!M) { free(R); free(N); free(candidates); return -1; }

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_start(fp_mr);
#endif
    for (int X = 0; X < scan_w; X++)
        m_col_roll(X, R, rows_R, scan_h, M + (size_t)X * scan_h);
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_mr);
#endif

    /* ---- 第 4 层: bits 生成 + Compass hash (按窗口列并行) ----
     * M 计算非瓶颈, 不进 OpenMP; 仅并行 bits/compass。 */
    int nthreads = 1;
#ifdef _OPENMP
    nthreads = omp_get_max_threads();
#endif
    uint64_t *bits_cols = (uint64_t *)malloc((size_t)nthreads * scan_h * sizeof(uint64_t));
    if (!bits_cols) { free(M); free(R); free(N); free(candidates); return -1; }

    /* 相位拆分布局: 供 bits 顺序 load (总大小 ≈ N) */
    const int phase_w = (width_N + 7) / 8;
    uint16_t *Np = (uint16_t *)malloc((size_t)8 * rows_N * phase_w * 2 + 16);
    if (!Np) { free(bits_cols); free(M); free(R); free(N); free(candidates); return -1; }
    build_N_phase(Np, phase_w, rows_N, N, width_N);

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    /* profile: bits/compass 串行, 差分拆分 (T1=bits, T2=bits+compass) */
    fp_start(fp_bs);
    for (int X = 0; X < scan_w; X++)
        m_col_bits(X, Np, phase_w, rows_N, scan_h, M + (size_t)X * scan_h, bits_cols);
    fp_stop(fp_bs);

    fp_start(fp_cp);
    for (int X = 0; X < scan_w; X++) {
        m_col_bits(X, Np, phase_w, rows_N, scan_h, M + (size_t)X * scan_h, bits_cols);
        m_col_compass(scan_h, bits_cols, candidates + (size_t)X * scan_h);
    }
    fp_stop(fp_cp);
    s_fp[fp_cp].sec -= s_fp[fp_bs].sec;   /* compass = T2 - T1 */
    if (s_fp[fp_cp].sec < 0) s_fp[fp_cp].sec = 0;
#else
#ifdef _OPENMP
    #pragma omp parallel
    {
        int tid = omp_get_thread_num();
        uint64_t *bits_buf = bits_cols + (size_t)tid * scan_h;
        #pragma omp for schedule(dynamic)
        for (int X = 0; X < scan_w; X++) {
            const int32_t *M_col = M + (size_t)X * scan_h;
            m_col_bits(X, Np, phase_w, rows_N, scan_h, M_col, bits_buf);
            m_col_compass(scan_h, bits_buf, candidates + (size_t)X * scan_h);
        }
    }
#else
    for (int X = 0; X < scan_w; X++) {
        const int32_t *M_col = M + (size_t)X * scan_h;
        m_col_bits(X, Np, phase_w, rows_N, scan_h, M_col, bits_cols);
        m_col_compass(scan_h, bits_cols, candidates + (size_t)X * scan_h);
    }
#endif
#endif

    free(Np);
    free(bits_cols);
    free(M);
    free(R);
    free(N);

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_start(fp_sel);
#endif
    select_features_by_linear_transform(candidates, num_candidates, features,
                                         scan_w, scan_h, 1 /* col_major */,
                                         feat_x, feat_y);
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_sel);
    fp_accumulate();  /* 只累计本图, 不打印 */
#endif

    free(candidates);
    return 0;
}

/* ============================================================
 *  PIXEL_WINDOW 特定包装函数
 * ============================================================ */

int compute_pixel_window_feature(const image_t *img,
                                 feature_t features[NUM_FEATURES],
                                 int win_w, int win_h,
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

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    int fp_q = fp_reg("quant (像素量化)");
    fp_start(fp_q);
#endif
    for (size_t i = 0; i < npixels; i++)
        quant[i] = y_data[i] / QUANT_DIV;
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_q);
#endif

    int rc = compute_window_feature(quant, img_w, img_h, features,
                                      win_w, win_h, method_name, feat_x, feat_y);

    free(quant);
    return rc;
}

/* ============================================================
 *  DCT_WINDOW 特定包装函数
 * ============================================================ */

int compute_dct_window_feature(const dct_coeff_t *dct,
                               feature_t features[NUM_FEATURES],
                               int win_w, int win_h,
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

#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    int fp_q = fp_reg("quant (DC 量化)");
    fp_start(fp_q);
#endif
    for (size_t i = 0; i < num_blocks; i++) {
        int16_t dc = y_coeffs[i * 64];
        quant[i] = (uint8_t)((dc / QUANT_DIV + 128) & 0xFF);
    }
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_stop(fp_q);
#endif

    int rc = compute_window_feature(quant, blocks_w, blocks_h, features,
                                      win_w, win_h, method_name, feat_x, feat_y);

    free(quant);
    return rc;
}

/* ============================================================
 *  Feature init/cleanup/process (注册到方法表)
 * ============================================================ */

int feature_window_init(void)
{
    build_corner_masks();
    build_dir_masks();
    build_scan_tables();
#if defined(FEATURE_SIMD) && FEATURE_SIMD
    if (__builtin_cpu_supports("avx512bw")) {
        g_window_bits = window_bits_phase_avx512;
        DPRINTF("[feature] SIMD: 启用 AVX512 window_bits (相位布局)\n");
    } else {
        DPRINTF("[feature] SIMD: CPU 不支持 AVX512BW, 回退标量\n");
    }
    if (__builtin_cpu_supports("bmi2")) {
        g_assemble = assemble_hash_pext;
        DPRINTF("[feature] SIMD: 启用 BMI2 hash 拼装\n");
    } else {
        DPRINTF("[feature] SIMD: CPU 不支持 BMI2, 回退查表拼装\n");
    }
#endif
    DPRINTF("[feature] 初始化完成 (方法: compass_ahash, 窗口=%dx%d, SUB_WIN=%d, QUANT_DIV=%d)\n",
           FEATURE_WIN_SIZE, FEATURE_WIN_SIZE, SUB_WIN, QUANT_DIV);
    return 0;
}
void feature_window_cleanup(void)
{
#if defined(FEATURE_PROFILE) && FEATURE_PROFILE
    fp_report_total();  /* feature 阶段结束: 打印全部图的总汇总 */
#endif
}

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

/* ============================================================
 *  图像级 6 阶段软件流水线 (研究原型)
 *
 *  将单图的特征计算拆成 6 个逻辑阶段, 每个阶段一个线程、
 *  一个队列, 不同图片在阶段间重叠流动 (吞吐 = 1/最慢阶段):
 *
 *     S1: R'→N→R→M 矩阵构建   (输出 N, M)
 *     S2: bits 组合            (输出 bits 矩阵)
 *     S3: 选起点               (输出 start 表)
 *     S4: 选方向               (输出 dir 表)
 *     S5: 拼装 hash            (输出 candidates)
 *     S6: 线性变换选择         (输出 8 特征, 释放中间数据)
 *
 *  队列为有界 (背压), FIFO 天然保序; SENTINEL 哨兵传播结束。
 *  阶段内部暂为单线程 (用户可选后续加 OpenMP)。
 *
 *  注意: 与现有同步路径 (compute_window_feature) 结果逐位一致。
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

    /* S1: N/Np/M;  S2: bits;  S3: start;  S4: dir;  S5: candidates */
    uint16_t *N;        /* 原布局, 供 R/M 构建 */
    uint16_t *Np;       /* 相位拆分布局, 供 bits 顺序 load */
    int       phase_w;
    int32_t  *M;
    uint64_t *bits;
    int8_t   *start;    /* 角索引 0-3, -1=放弃 */
    int8_t   *dir;      /* 0=水平, 1=垂直, -1=放弃 */
    uint64_t *candidates;

    /* S6: 输出 */
    feature_t features[NUM_FEATURES];
    int16_t feat_x[NUM_FEATURES];
    int16_t feat_y[NUM_FEATURES];
} fp_work_t;

/* ---- 6 个阶段 ---- */

/* S1: quant → N → R → M 全矩阵 */
static void fp_s1_matrix(fp_work_t *w)
{
    size_t npix = (size_t)w->img_w * w->img_h;
    w->scan_w = w->img_w - FEATURE_WIN_SIZE + 1;
    w->scan_h = w->img_h - FEATURE_WIN_SIZE + 1;
    w->width_N = w->img_w - SUB_WIN + 1;
    w->rows_N  = w->img_h - SUB_WIN + 1;

    uint8_t *quant = (uint8_t *)malloc(npix);
    for (size_t i = 0; i < npix; i++)
        quant[i] = w->y_data[i] / QUANT_DIV;

    w->N = (uint16_t *)malloc((size_t)w->width_N * w->rows_N * 2 + 16);
    build_N(w->N, quant, w->img_w, w->img_h, w->width_N, w->rows_N);
    free(quant);

    /* 相位拆分 (总大小 ≈ N): bits 阶段顺序 load 用 */
    w->phase_w = (w->width_N + 7) / 8;
    w->Np = (uint16_t *)malloc((size_t)8 * w->rows_N * w->phase_w * 2 + 16);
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

/* S3: 选起点 (逐窗口) */
static void fp_s3_start(fp_work_t *w)
{
    size_t n = (size_t)w->scan_w * w->scan_h;
    w->start = (int8_t *)malloc(n);
    for (size_t i = 0; i < n; i++) {
        int sr, sc;
        if (compass_pick_start_bits(w->bits[i], &sr, &sc))
            w->start[i] = (int8_t)((sr == 7 ? 2 : 0) + (sc == 7 ? 1 : 0));
        else
            w->start[i] = -1;   /* 起点无法确定 → 该窗口 hash=0 */
    }
}

/* S4: 选方向 (逐窗口, 依赖起点) */
static void fp_s4_dir(fp_work_t *w)
{
    size_t n = (size_t)w->scan_w * w->scan_h;
    w->dir = (int8_t *)malloc(n);
    for (size_t i = 0; i < n; i++) {
        if (w->start[i] < 0) { w->dir[i] = -1; continue; }
        int ci = w->start[i];
        int sr = (ci & 2) ? 7 : 0;
        int sc = (ci & 1) ? 7 : 0;
        int dr, dc;
        if (compass_pick_direction_bits(w->bits[i], sr, sc, &dr, &dc))
            w->dir[i] = (int8_t)((dr == 0) ? 0 : 1);
        else
            w->dir[i] = -1;   /* 方向无法确定 → 该窗口 hash=0 */
    }
}

/* S5: 拼装 hash (逐窗口) */
static void fp_s5_assemble(fp_work_t *w)
{
    size_t n = (size_t)w->scan_w * w->scan_h;
    w->candidates = (uint64_t *)malloc(n * 8);
    for (size_t i = 0; i < n; i++) {
        if (w->start[i] < 0 || w->dir[i] < 0) {
            w->candidates[i] = 0;   /* 放弃窗口 */
            continue;
        }
        w->candidates[i] = g_assemble(w->bits[i], w->start[i], w->dir[i]);
    }
}

/* S6: 线性变换选择 + 释放中间数据 */
static void fp_s6_select(fp_work_t *w)
{
    select_features_by_linear_transform(w->candidates,
                                        w->scan_w * w->scan_h,
                                        w->features,
                                        w->scan_w, w->scan_h, 1 /* col_major */,
                                        w->feat_x, w->feat_y);
    if (w->item) {
        memcpy(w->item->features, w->features, sizeof(feature_t) * NUM_FEATURES);
        memcpy(w->item->feat_x, w->feat_x, sizeof(int16_t) * NUM_FEATURES);
        memcpy(w->item->feat_y, w->feat_y, sizeof(int16_t) * NUM_FEATURES);
    }
    free(w->N);
    free(w->Np);
    free(w->M);
    free(w->bits);
    free(w->start);
    free(w->dir);
    free(w->candidates);
    w->N = NULL;
    w->Np = NULL;
    w->M = NULL;
    w->bits = NULL;
    w->start = NULL;
    w->dir = NULL;
    w->candidates = NULL;
}

/* 图像级 6 阶段流水线子阶段计时 (无条件启用):
 * 各阶段由唯一线程处理, 线程本地累计、退出时写一次自己的槽
 * (下标=阶段号), 无竞争; 结果由 exp_stats 的"各Pipe耗时"输出。 */
static double s_fp_pipe_sec[6];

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
 * compute_window_feature_pipeline - 图像级 6 阶段流水线批量处理
 *
 * @imgs:    输入图像数组 (取 Y 平面)
 * @n:       图像数量
 * @feats_out: [n][NUM_FEATURES] 输出特征
 * @fx_out / @fy_out: 可选 [n][NUM_FEATURES] 特征坐标 (可为 NULL)
 *
 * 结果与逐张调用 compute_pixel_window_feature 逐位一致 (FIFO 保序)。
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

    fp_queue_t *q[7];
    for (int i = 0; i < 7; i++)
        q[i] = fp_queue_new();

    static const fp_proc_fn procs[6] = {
        fp_s1_matrix, fp_s2_bits, fp_s3_start,
        fp_s4_dir,    fp_s5_assemble, fp_s6_select
    };
    fp_stage_arg_t args[6];
    GThread *th[6];
    for (int s = 0; s < 6; s++) {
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

    /* 收集结果 (FIFO 保序) */
    for (int i = 0; i < n; i++) {
        gpointer data = fp_queue_pop(q[6]);
        fp_work_t *w = (fp_work_t *)data;
        memcpy(feats_out[i], w->features, sizeof(feature_t) * NUM_FEATURES);
        if (fx_out)
            memcpy(fx_out[i], w->feat_x, sizeof(int16_t) * NUM_FEATURES);
        if (fy_out)
            memcpy(fy_out[i], w->feat_y, sizeof(int16_t) * NUM_FEATURES);
        g_free(w);
    }
    (void)fp_queue_pop(q[6]);   /* 哨兵 */

    for (int s = 0; s < 6; s++)
        g_thread_join(th[s]);
    for (int i = 0; i < 7; i++)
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

static fp_queue_t *s_fp_q[7];
static GThread *s_fp_th[6];
static gint s_fp_submitted = 0;
static pipe_item_t *s_fp_collected = NULL;

static void fp_pipeline_start(void)
{
    feature_window_init();
    /* 只统计本次常驻流水线 (清零, 避免混入 batch/上次残留) */
    for (int i = 0; i < 6; i++) s_fp_pipe_sec[i] = 0.0;
    for (int i = 0; i < 7; i++)
        s_fp_q[i] = fp_queue_new();
    static const fp_proc_fn procs[6] = {
        fp_s1_matrix, fp_s2_bits, fp_s3_start,
        fp_s4_dir,    fp_s5_assemble, fp_s6_select
    };
    fp_stage_arg_t args[6];
    for (int s = 0; s < 6; s++) {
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
    for (int s = 0; s < 6; s++)
        g_thread_join(s_fp_th[s]);
    for (int i = 0; i < 7; i++)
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
    gpointer data = fp_queue_pop(s_fp_q[6]);
    fp_work_t *w = (fp_work_t *)data;
    pipe_item_t *item = w->item;
    g_free(w);
    s_fp_submitted--;
    return item;
}

static gboolean fp_pipeline_try_collect(void)
{
    gpointer data = fp_queue_try_pop(s_fp_q[6]);
    if (!data) return FALSE;
    fp_work_t *w = (fp_work_t *)data;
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

    /* feature 阶段墙钟: 首 item 入队 → 末 item 出队。
     * 用墙钟而非 per-item 停留时间累加, 与其它单线程阶段的
     * CPU 耗时同量纲 (per-item 累加会把流水线在途停留叠加虚高)。 */
    uint32_t feat_count = 0;
    uint64_t feat_t0 = (uint64_t)g_get_monotonic_time();

    for (;;) {
        pipe_item_t *item = (pipe_item_t *)pipe_queue_pop(in_q);
        if (item == PIPELINE_SENTINEL)
            break;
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

    exp_stats_pipe_record(idx, (uint64_t)g_get_monotonic_time() - feat_t0, feat_count);

    fp_pipeline_stop();
    /* join 完成后 6 阶段累计已就绪, 写入 exp_stats 子阶段统计 */
    exp_stats_subpipe_record(s_fp_pipe_sec, feat_count);
    DPRINTF("[pipeline] 阶段 %d (feature-pipe) 结束\n", idx);
    return NULL;
}
