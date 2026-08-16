/**
 * feature_window.c - 统一滑动窗口哈希框架 (子窗口均值版本)
 *
 * 将 FEATURE_WIN_SIZE × FEATURE_WIN_SIZE 的窗口划分为 8×8 个子窗口,
 * 每个子窗口大小为 SUB_WIN × SUB_WIN 像素, 取子窗口内像素和的均值
 * 作为该子窗口的代表值, 用 8×8 个均值计算 ahash / dhash / gear 哈希。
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

#define PIXEL_WINDOW_DHASH 0
#define PIXEL_WINDOW_AHASH 1
#define PIXEL_WINDOW_GEAR  2
#define PIXEL_WINDOW_COMPASS 3   /* 罗盘 aHash: 旋转/翻转自适应的组合顺序 */

#define PIXEL_WINDOW_HASH_FUNCTION  PIXEL_WINDOW_COMPASS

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
 * slide_sub_sums - 向下滑动一个 SUB_WIN 行 (dhash/gear 用, 不累计和)
 */
static void slide_sub_sums(hash_ctx_t *ctx, const uint8_t *quant,
                            int img_w, int sx, int sy)
{
    int phys = ctx->row_offset;
    for (int c = 0; c < 8; c++)
        ctx->sub_sums[c][phys] = sub_win_sum(quant, img_w, sx, sy, c, 7);
    ctx->row_offset = (phys + 1) & 7;
}

/**
 * slide_sub_sums_sum - 向下滑动一个 SUB_WIN 行 (ahash 用, 返回旧/新行总和)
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
 *  aHash
 * ============================================================ */

void ahash_init(hash_ctx_t *ctx, const uint8_t *quant,
                int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    fill_sub_sums(ctx, quant, img_w, sx, sy);

    uint64_t total = 0;
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            total += sub_sum_at(ctx, c, r);
    ctx->extra = total;

    uint64_t avg = total / 64;
    uint64_t h = 0;
    int bit = 0;
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++) {
            if (sub_sum_at(ctx, c, r) > avg)
                h |= (1ULL << bit);
            bit++;
        }
    ctx->hash = h;
}

void ahash_slide(hash_ctx_t *ctx, const uint8_t *quant,
                 int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    uint64_t old_sum, new_sum;
    slide_sub_sums_sum(ctx, quant, img_w, sx, sy, &old_sum, &new_sum);

    uint64_t total = ctx->extra - old_sum + new_sum;
    ctx->extra = total;

    uint64_t avg = total / 64;
    uint64_t h = 0;
    int bit = 0;
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++) {
            if (sub_sum_at(ctx, c, r) > avg)
                h |= (1ULL << bit);
            bit++;
        }
    ctx->hash = h;
}

/* ============================================================
 *  Compass aHash (罗盘哈希): 旋转/翻转自适应的 aHash 变体
 *
 *  与 ahash 相同: 8×8 子窗口和 + 与全局均值 avg 比较得到 64 个比特。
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
 *  dHash (子窗口均值版)
 *
 *  每行 8 对比较, 第 7 对回绕比较 (c=7 vs c=0), 共 64 位。
 * ============================================================ */

void dhash_init(hash_ctx_t *ctx, const uint8_t *quant,
                int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    fill_sub_sums(ctx, quant, img_w, sx, sy);
    ctx->extra = 0;

    /* 行反向排列: r=0 (最老行) 放在 MSB, 配合 slide 的 hash<<8 自然丢弃 */
    uint64_t h = 0;
    for (int r = 0; r < 8; r++) {
        uint64_t row = 0;
        for (int c = 0; c < 8; c++) {
            int nc = (c + 1) & 7;
            if (sub_sum_at(ctx, c, r) > sub_sum_at(ctx, nc, r))
                row |= (1ULL << c);
        }
        h |= (row << ((7 - r) * 8));
    }
    ctx->hash = h;
}

void dhash_slide(hash_ctx_t *ctx, const uint8_t *quant,
                 int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    slide_sub_sums(ctx, quant, img_w, sx, sy);

    /* 仅重算新入的逻辑末行 (r=7), 旧行比特通过左移 8 位上浮并丢弃最老行 */
    uint64_t row = 0;
    for (int c = 0; c < 8; c++) {
        int nc = (c + 1) & 7;
        if (sub_sum_at(ctx, c, 7) > sub_sum_at(ctx, nc, 7))
            row |= (1ULL << c);
    }
    ctx->hash = (ctx->hash << 8) | row;
}

/* ============================================================
 *  Gear 哈希 (子窗口均值版)
 *
 *  每个子窗口均值量化到 uint8_t 后输入 gear 哈希。
 * ============================================================ */

static const uint64_t g_gear_table[256] = {
    0xdc377e207d3c5d43, 0x626790b237a4ab52, 0xfad9bf3a472cfe4d, 0xa2a6bc5395bbce52,
    0xce0a8e4ef2f3ee3f, 0xb4b5b36cf31b4d66, 0x468f4da9d12660f7, 0x9005e918384c13d0,
    0x29ba77f861e74697, 0x8237cf1734b2c668, 0xee06f9f1df6ced7b, 0x142936b9399add6a,
    0xcb3c0a27878d6de5, 0x49b827acbe6d77ac, 0x65903aad1d6c1e9f, 0x7a7c66f221cf20ca,
    0x09a0f5565415a795, 0xbe5a882391e5527e, 0x14d2a06077f8339d, 0xcad2bce34bf19652,
    0x5541cc588464c621, 0xc44d981a4aa21e70, 0xb5f4dbb200e75029, 0xa0fc23f2eef70334,
    0xfe36dbfaed334ef3, 0x0dd1b785765b2bb6, 0xcc3461a160502f47, 0x64b1c122c7083b1a,
    0x388e6a418b6fd359, 0x65809585f16ab490, 0x3eb1ec4b9577e4c7, 0xd80e411261617dd8,
    0x7da08fd8df71e169, 0xa20af93edb933a86, 0x59fb1b86e1ff5415, 0x5b596e7a23e7af9a,
    0x50a905ffc0a402c3, 0x3a8cefabefd9dbbe, 0xc9762597ccab4a09, 0xd8de3774872f3efe,
    0xc9f1075d9ebc3c51, 0x3b55ac8bfcf8f51e, 0xe4e88fb0fa555bd1, 0xfa725ab5e019900a,
    0x4be7597f3fcb499d, 0xe108b91410eb4788, 0xb9f7fc4896cbf4c3, 0x8cdaddac2fc852ee,
    0x5c1d3439307f3d03, 0x60e5ae5e93c82d50, 0x340d48d6be8c5b09, 0x9a02c3be5b6c05e8,
    0x56014afc31084d83, 0x85b888f604ea56f2, 0x5cb1a8a10079cb23, 0xc52b57c63ff9a0ca,
    0x0f35659fc64e0143, 0xbdf325035c594f38, 0xd1f8101a35320afd, 0xe899458626d703f8,
    0xbf97f530ac049837, 0x0895021a6620ae70, 0x948596cd24280401, 0x471f6accca7627f4,
    0x4a129ff1164598bd, 0x71405c568bef229e, 0x4fda2755c3737887, 0x909a3cc70ee44b32,
    0xd1a8a3c3dc9fd44d, 0x5ebb36a043ede1ca, 0xf6a89a10d5e68b53, 0xd9bf7a1aaa5016b2,
    0x71030478353d66cb, 0x6806d8ba045b5ae0, 0xa7672b4808466f67, 0xf93e0da0d5011f0a,
    0xa8aeeeec63465029, 0xe958e539a532a76e, 0xfd8bf78ab9628da1, 0xca1eb1fe8a769e6a,
    0x2a96875d6c8f9257, 0x501c523d559d7d12, 0x9b7e72aa3d7f1a65, 0x025554c1d398077a,
    0xcdd8af6cd9c471e1, 0x0039bea30bd9a49e, 0x233b737e0eeee721, 0xd6d57c6896b14ed4,
    0x8dabe80e8c70e265, 0x1b859ed8c291ddbc, 0x6b3385f41e0a598b, 0xcf05250d14390e94,
    0xc58d5e7d9c8b9f73, 0x49a5c7a9ba27febc, 0x4841a129f0804005, 0x0e7ffa313ce3144a,
    0x13d8768f158b32cb, 0x5d4a2c0fe9cd7afe, 0xe5d0ae6ab568df33, 0xd5e94a4243d9b506,
    0xc6dc1d3da6a23d23, 0xf3b4295d0dd364f2, 0x57750173991256b5, 0x119097313522fa6a,
    0xbeecd02c90273c43, 0xef69efdc30e9077e, 0xcf28f3bbba364c83, 0xc8b80c742bfdd966,
    0x83f12924c9400e15, 0xa35b3222d11d583e, 0x9c9a9d426cde5fdd, 0xf298ed021e76023a,
    0xb9e8b29602ced7f3, 0x853af80c4f919742, 0x505b7d96bf01b253, 0xa318b2bff19ed50c,
    0x5308029ce76f358f, 0x09a398f26b33f24a, 0x74595977a450ca7b, 0x4e8468ce85680390,
    0x2436fba706b7bf67, 0xfc0923f5563e8424, 0x5fcbfacf4f88506b, 0xbe722684e90680f2,
    0x1119ab5f71bd737d, 0xc739c71894e34ba8, 0xcd822b0cb4e2e159, 0x67b583610a0410e0,
    0xae18b6eb024bdfdb, 0x865951f3e76f5834, 0x18eebfb065ebcb59, 0xd35f0999dd5e5b00,
    0x241ad24ae452fe07, 0x942b4c3c79dd1dbe, 0x99b14f06198c22a7, 0xe2987fcf99376312,
    0x844daa9a945c9067, 0xfa234ecf470184dc, 0x6d97ccd39c1eb593, 0x8bf12e40249118d0,
    0x923f72bcdb934d2f, 0x69bd5c907fc76c8e, 0xe5827868949fc4f3, 0x4f5d13c3d6e20e0a,
    0x0b3646a9d0111233, 0xf0af68353b17c0c8, 0xc920f56447f90673, 0x8960c8168641fe16,
    0x0fee91d454a19219, 0xb25b446e135cf6b2, 0x761b04f2362314f9, 0xa151afe2fb1ff5be,
    0x2e973d6af5de4037, 0x485c4501258ab54c, 0xf21bd1e05d869951, 0xd79097aaa1050314,
    0x2b5e8c12e04ff4f9, 0x4e43a881e78d9764, 0x16d02eca685abdab, 0x7913757d06ccfaec,
    0x513242305e9af1ef, 0xc847965583801b62, 0x8862452b0de8c5e5, 0xce5ae051740dea5a,
    0x1a028ca4bb2875a3, 0x5680bba4aad7ffa6, 0x324d2adfb43a331b, 0xe456b7b1c0301b68,
    0x7801a00c795d859d, 0x041bdd48db6ae14a, 0x5fa8107e14c841fb, 0xd0e4bdea28bef85c,
    0x77bdb5eb30614b89, 0xdefa9fd302bbd858, 0x08a54bfa54688dad, 0x682ec11a915f0980,
    0xc4af0b1c0ffec719, 0xf76fd41604e89104, 0xeb01bf3d9ced6817, 0xa87180c091474c6e,
    0x351bdb3557277969, 0xee81b4ce09b723aa, 0x03bd353a36b05adb, 0x7bcb44892055af78,
    0xadfb4e960a0ca951, 0x2273bad9b4ac3d74, 0xebb4454444aaa94b, 0xe686846acad641a8,
    0x6a6c096404d1c7a3, 0x3d857f91fc5f6232, 0x5c63557a89fa3a27, 0x3ee7bc50de6d3e04,
    0x2490253782ef8a57, 0x0ad4d59ff8fa5f4c, 0x1c01a62b4c726533, 0x9ef66ba35cb5ab2e,
    0x4c47d62317d71cdf, 0x2a40c557d5a3f2a0, 0xf758338d53442abd, 0x1eaefcd073bcdd10,
    0xb9833e0eb50e8fd7, 0x8c966374151a67b6, 0x3edf7efe33cdfd7b, 0x5a2c4a1a310be558,
    0x69e43fcb628fbeb7, 0x99bd77ef54c90d36, 0xbab1c4f59f066e65, 0x797fd05581e14764,
    0x75de5603975e3ea9, 0x11ef41165111c73c, 0xb7ddf0821a4031f5, 0x3eec9e62cf45d24c,
    0xcda86289d51cd2c7, 0x127483edee743fae, 0x4c62baba754703cf, 0xcd8d463bb2e9583a,
    0xaa38a80cc6c609f3, 0x5f97356ca50a5986, 0x0220a1b6bc88caeb, 0x20420bdd061f48c4,
    0xb0e0c20838c35c57, 0xeddd78004259c3d2, 0xb7b854be9806aa3b, 0xa2256b1fc3bd00fe,
    0x3ea3e4597d23917d, 0xd952cb1a7656852e, 0x89e052b4e095f921, 0x4be913d1c4f79a82,
    0x9d36a507aa427257, 0x069b7818b57dbbf8, 0x21102213d2cae2cd, 0x27ec5888afbdb47e,
    0x4f16a4e8c63e27f9, 0x250a3857af744546, 0x3e97bbeec0fcabdd, 0x4b6c65f8ca7fd632,
    0xa91fce0f23e1be61, 0x5050c5a688052206, 0x9e2e3f1a6b85328f, 0xe09ec18b956f5fea,
    0x4000f41b1b5b25e7, 0x3fbea3faba569084, 0xe471347f40647f65, 0xda7abaa5f3caf2c8,
    0x189201a4940001f9, 0x29e183e37d7da328, 0xd2ae28418f093e67, 0x8e5cb797039be80e,
    0x41604277260a071d, 0x11edac1b01696b0e, 0x6e27fc4394cebee3, 0xeeffd1b2b382a2c0,
    0x02443385d4c4e195, 0x2ee724f1ad94f68e, 0x0a4491e380c5cf7b, 0xeb48a728aaf18d2e
};

static inline uint64_t gear_slide_one(uint64_t h, uint8_t byte)
{
    return (h << 1) + g_gear_table[byte];
}

void gear_init(hash_ctx_t *ctx, const uint8_t *quant,
               int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    fill_sub_sums(ctx, quant, img_w, sx, sy);
    ctx->extra = 0;

    uint64_t h = 0;
    for (int r = 0; r < 8; r++)
        for (int c = 0; c < 8; c++)
            h = gear_slide_one(h, (uint8_t)(sub_sum_at(ctx, c, r) / (SUB_WIN * SUB_WIN)));
    ctx->hash = h;
}

void gear_slide(hash_ctx_t *ctx, const uint8_t *quant,
                int img_w, int sx, int sy, int win_w, int win_h)
{
    (void)win_w; (void)win_h;
    slide_sub_sums(ctx, quant, img_w, sx, sy);

    uint64_t h = ctx->hash;
    for (int c = 0; c < 8; c++)
        h = gear_slide_one(h, (uint8_t)(sub_sum_at(ctx, c, 7) / (SUB_WIN * SUB_WIN)));
    ctx->hash = h;
}

/* ============================================================
 *  哈希函数表
 * ============================================================ */

struct {
    char *name;
    void (*init) (hash_ctx_t *ctx, const uint8_t *quant, int img_w, int sx, int sy, int win_w, int win_h);
    void (*slide)(hash_ctx_t *ctx, const uint8_t *quant, int img_w, int sx, int sy, int win_w, int win_h);
} pixel_win_hash[] = {
    [PIXEL_WINDOW_DHASH] = {
        .name = "dHash",
        .init = dhash_init,
        .slide = dhash_slide,
    },
    [PIXEL_WINDOW_AHASH] = {
        .name = "aHash",
        .init = ahash_init,
        .slide = ahash_slide,
    },
    [PIXEL_WINDOW_GEAR] = {
        .name = "Gear",
        .init = gear_init,
        .slide = gear_slide,
    },
    [PIXEL_WINDOW_COMPASS] = {
        .name = "Compass-aHash",
        .init = compass_ahash_init,
        .slide = compass_ahash_slide,
    },
};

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
    DPRINTF("[feature] 初始化完成 (方法: pixel_ahash, 窗口=%dx%d, SUB_WIN=%d, QUANT_DIV=%d)\n",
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

    int rc = compute_pixel_window_feature(item->image, item->features,
                                         win_w, win_h,
                                         pixel_win_hash[PIXEL_WINDOW_HASH_FUNCTION].init,
                                         pixel_win_hash[PIXEL_WINDOW_HASH_FUNCTION].slide,
                                         pixel_win_hash[PIXEL_WINDOW_HASH_FUNCTION].name,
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
