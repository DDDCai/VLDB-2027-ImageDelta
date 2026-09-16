/**
 * pipe_select.c - Stage 3: 线性变换极值 → 特征
 *
 * 参考 ../gproute/server/delta/odess/odess.c 的 calculate_super_features:
 *   1. 对每个候选 gear hash, 计算 XDELTA_FEA_NUM 个线性变换值
 *      t_j = LT_k[j] * hash + LT_b[j] (mod 2^64);
 *   2. 逐分量取极大值: fea[j] = max over 候选 (t_j)。
 *
 * 与参考实现的区别 (按需求): 不做 "相邻 3 个分量求和" 的组合, 每个
 * 线性变换的极值本身就是一个特征, 共 32 个 —— 与主项目 compass 当前的
 * 特征个数配置一致。
 *
 * 极大值语义 (参考实现语义): 变换后的峰值对字节流局部变化不敏感,
 * 共享大段字节的两个文件会有较多分量取到同一峰值。
 */
#include <string.h>
#include "xdelta.h"

/* 线性变换参数 (k, b): 取参考实现 LT_k / LT_b 的前 32 组 (与特征一一对应) */
static const uint64_t g_lt_k[XDELTA_FEA_NUM] = {
    0x8c966374151a67b6ULL, 0x3edf7efe33cdfd7bULL, 0x5a2c4a1a310be558ULL,
    0x69e43fcb628fbeb7ULL, 0x99bd77ef54c90d36ULL, 0xbab1c4f59f066e65ULL,
    0x20420bdd061f48c4ULL, 0xb0e0c20838c35c57ULL, 0xeddd78004259c3d2ULL,
    0xf298ed021e76023aULL, 0xb9e8b29602ced7f3ULL, 0x853af80c4f919742ULL,
    0x505b7d96bf01b253ULL, 0xa318b2bff19ed50cULL, 0x5308029ce76f358fULL,
    0x09a398f26b33f24aULL, 0x74595977a450ca7bULL, 0x4e8468ce85680390ULL,
    0x2436fba706b7bf67ULL, 0xfc0923f5563e8424ULL, 0x5fcbfacf4f88506bULL,
    0xb7b854be9806aa3bULL, 0xa2256b1fc3bd00feULL, 0x3ea3e4597d23917dULL,
    0xd952cb1a7656852eULL, 0x89e052b4e095f921ULL, 0x4be913d1c4f79a82ULL,
    0x9d36a507aa427257ULL, 0x069b7818b57dbbf8ULL, 0x21102213d2cae2cdULL,
    0x27ec5888afbdb47eULL, 0x4f16a4e8c63e27f9ULL,
};

static const uint64_t g_lt_b[XDELTA_FEA_NUM] = {
    0xcdd8af6cd9c471e1ULL, 0x0039bea30bd9a49eULL, 0x233b737e0eeee721ULL,
    0xd6d57c6896b14ed4ULL, 0x8dabe80e8c70e265ULL, 0x1b859ed8c291ddbcULL,
    0x6b3385f41e0a598bULL, 0xcf05250d14390e94ULL, 0xc58d5e7d9c8b9f73ULL,
    0x49a5c7a9ba27febcULL, 0x4841a129f0804005ULL, 0x0e7ffa313ce3144aULL,
    0x13d8768f158b32cbULL, 0x5d4a2c0fe9cd7afeULL, 0xe5d0ae6ab568df33ULL,
    0xdc377e207d3c5d43ULL, 0x626790b237a4ab52ULL, 0xfad9bf3a472cfe4dULL,
    0xd952cb1a7656852eULL, 0x89e052b4e095f921ULL, 0x4be913d1c4f79a82ULL,
    0x9d36a507aa427257ULL, 0x069b7818b57dbbf8ULL, 0x21102213d2cae2cdULL,
    0x27ec5888afbdb47eULL, 0x4f16a4e8c63e27f9ULL, 0x250a3857af744546ULL,
    0x3e97bbeec0fcabddULL, 0x4b6c65f8ca7fd632ULL, 0xa91fce0f23e1be61ULL,
    0x5050c5a688052206ULL, 0x9e2e3f1a6b85328fULL,
};

/* 编译期防御: 参数表长必须覆盖全部特征 */
_Static_assert(sizeof(g_lt_k) / sizeof(g_lt_k[0]) == XDELTA_FEA_NUM &&
               sizeof(g_lt_b) / sizeof(g_lt_b[0]) == XDELTA_FEA_NUM,
               "线性变换参数表长度必须等于 XDELTA_FEA_NUM");

int pipe_select_init(void)
{
    DPRINTF("[pipe_select] 初始化完成 (%d 个线性变换极值特征, 不组合)\n",
            XDELTA_FEA_NUM);
    return 0;
}

int pipe_select_process(pipe_item_t *item)
{
    if (!item) return -1;

    /* 候选为空 (文件过短) : 特征无效, 不参与索引/匹配 */
    if (!item->candidates || item->cand_count <= 0) {
        memset(item->fea, 0, sizeof(item->fea));
        item->fea_valid = 0;
        g_free(item->candidates);
        item->candidates = NULL;
        item->cand_count = 0;
        return 0;
    }

    const uint64_t *cand = item->candidates;
    const int       n    = item->cand_count;

    memset(item->fea, 0, sizeof(item->fea));

    int used = 0;
    for (int i = 0; i < n; i++) {
        const uint64_t c = cand[i];
        if (c == 0)
            continue;   /* hash==0 视为无效候选 (与主项目 select 语义一致) */
        used = 1;

        /* 分量循环完全展开: k/b 为编译期常量, 直接作为立即数参与运算 */
#if defined(__GNUC__) && (__GNUC__ * 100 + __GNUC_MINOR__) >= 800
#pragma GCC unroll 32
#endif
        for (int j = 0; j < XDELTA_FEA_NUM; j++) {
            const uint64_t t = g_lt_k[j] * c + g_lt_b[j];
            if (t > item->fea[j])
                item->fea[j] = t;
        }
    }

    item->fea_valid = used;

    g_free(item->candidates);
    item->candidates = NULL;
    item->cand_count = 0;

    if (used) {
        DPRINTF("[pipe_select] %s: fea[0..3] = %016lx %016lx %016lx %016lx (%d 个特征)\n",
                item->filepath,
                (unsigned long)item->fea[0], (unsigned long)item->fea[1],
                (unsigned long)item->fea[2], (unsigned long)item->fea[3],
                XDELTA_FEA_NUM);
    } else {
        DPRINTF("[pipe_select] %s: 无有效候选, 特征无效\n", item->filepath);
    }
    return 0;
}

void pipe_select_cleanup(void)
{
    DPRINTF("[pipe_select] 资源已释放\n");
}
