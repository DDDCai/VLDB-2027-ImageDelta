/**
 * pipe_odess.c - Stage 2: ODESS 特征候选集 (gear hash 采样)
 *
 * 参考 ../gproute/server/delta/odess/odess.c 的 calculate_super_features:
 *   1. 用 64 字节滑窗 gear hash 扫过整个文件字节流;
 *   2. 采样判据: hash & ODESS_SAMPLING_MASK == 0 (约 1/4 的字节被采到);
 *   3. 采样点进入候选集, 由 select 阶段做线性变换取极值。
 *
 * 本阶段只做 hash 计算与采样 (与线性变换解耦), 候选集为 uint64 数组,
 * 由 select 阶段消费后释放 —— 与主项目 feature/select 两级的切分方式一致。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xdelta.h"

/**
 * gear hash 乱数表 (256 字节的置换乱数), 直接取自参考实现 odess.c 的
 * pre_gear_tab, 保证特征逐位一致。
 */
static const uint64_t g_gear_tab[256] = {
    0xdc377e207d3c5d43ULL, 0x626790b237a4ab52ULL, 0xfad9bf3a472cfe4dULL,
    0xa2a6bc5395bbce52ULL, 0xce0a8e4ef2f3ee3fULL, 0xb4b5b36cf31b4d66ULL,
    0x468f4da9d12660f7ULL, 0x9005e918384c13d0ULL, 0x29ba77f861e74697ULL,
    0x8237cf1734b2c668ULL, 0xee06f9f1df6ced7bULL, 0x142936b9399add6aULL,
    0xcb3c0a27878d6de5ULL, 0x49b827acbe6d77acULL, 0x65903aad1d6c1e9fULL,
    0x7a7c66f221cf20caULL, 0x9a0f5565415a795ULL,  0xbe5a882391e5527eULL,
    0x14d2a06077f8339dULL, 0xcad2bce34bf19652ULL, 0x5541cc588464c621ULL,
    0xc44d981a4aa21e70ULL, 0xb5f4dbb200e75029ULL, 0xa0fc23f2eef70334ULL,
    0xfe36dbfaed334ef3ULL, 0xdd1b785765b2bb6ULL,  0xcc3461a160502f47ULL,
    0x64b1c122c7083b1aULL, 0x388e6a418b6fd359ULL, 0x65809585f16ab490ULL,
    0x3eb1ec4b9577e4c7ULL, 0xd80e411261617dd8ULL, 0x7da08fd8df71e169ULL,
    0xa20af93edb933a86ULL, 0x59fb1b86e1ff5415ULL, 0x5b596e7a23e7af9aULL,
    0x50a905ffc0a402c3ULL, 0x3a8cefabefd9dbbeULL, 0xc9762597ccab4a09ULL,
    0xd8de3774872f3efeULL, 0xc9f1075d9ebc3c51ULL, 0x3b55ac8bfcf8f51eULL,
    0xe4e88fb0fa555bd1ULL, 0xfa725ab5e019900aULL, 0x4be7597f3fcb499dULL,
    0xe108b91410eb4788ULL, 0xb9f7fc4896cbf4c3ULL, 0x8cdaddac2fc852eeULL,
    0x5c1d3439307f3d03ULL, 0x60e5ae5e93c82d50ULL, 0x340d48d6be8c5b09ULL,
    0x9a02c3be5b6c05e8ULL, 0x56014afc31084d83ULL, 0x85b888f604ea56f2ULL,
    0x5cb1a8a10079cb23ULL, 0xc52b57c63ff9a0caULL, 0xf35659fc64e0143ULL,
    0xbdf325035c594f38ULL, 0xd1f8101a35320afdULL, 0xe899458626d703f8ULL,
    0xbf97f530ac049837ULL, 0x895021a6620ae70ULL,  0x948596cd24280401ULL,
    0x471f6accca7627f4ULL, 0x4a129ff1164598bdULL, 0x71405c568bef229eULL,
    0x4fda2755c3737887ULL, 0x909a3cc70ee44b32ULL, 0xd1a8a3c3dc9fd44dULL,
    0x5ebb36a043ede1caULL, 0xf6a89a10d5e68b53ULL, 0xd9bf7a1aaa5016b2ULL,
    0x71030478353d66cbULL, 0x6806d8ba045b5ae0ULL, 0xa7672b4808466f67ULL,
    0xf93e0da0d5011f0aULL, 0xa8aeeeec63465029ULL, 0xe958e539a532a76eULL,
    0xfd8bf78ab9628da1ULL, 0xca1eb1fe8a769e6aULL, 0x2a96875d6c8f9257ULL,
    0x501c523d559d7d12ULL, 0x9b7e72aa3d7f1a65ULL, 0x25554c1d398077aULL,
    0xcdd8af6cd9c471e1ULL, 0x39bea30bd9a49eULL,   0x233b737e0eeee721ULL,
    0xd6d57c6896b14ed4ULL, 0x8dabe80e8c70e265ULL, 0x1b859ed8c291ddbcULL,
    0x6b3385f41e0a598bULL, 0xcf05250d14390e94ULL, 0xc58d5e7d9c8b9f73ULL,
    0x49a5c7a9ba27febcULL, 0x4841a129f0804005ULL, 0xe7ffa313ce3144aULL,
    0x13d8768f158b32cbULL, 0x5d4a2c0fe9cd7afeULL, 0xe5d0ae6ab568df33ULL,
    0xd5e94a4243d9b506ULL, 0xc6dc1d3da6a23d23ULL, 0xf3b4295d0dd364f2ULL,
    0x57750173991256b5ULL, 0x119097313522fa6aULL, 0xbeecd02c90273c43ULL,
    0xef69efdc30e9077eULL, 0xcf28f3bbba364c83ULL, 0xc8b80c742bfdd966ULL,
    0x83f12924c9400e15ULL, 0xa35b3222d11d583eULL, 0x9c9a9d426cde5fddULL,
    0xf298ed021e76023aULL, 0xb9e8b29602ced7f3ULL, 0x853af80c4f919742ULL,
    0x505b7d96bf01b253ULL, 0xa318b2bff19ed50cULL, 0x5308029ce76f358fULL,
    0x9a398f26b33f24aULL,  0x74595977a450ca7bULL, 0x4e8468ce85680390ULL,
    0x2436fba706b7bf67ULL, 0xfc0923f5563e8424ULL, 0x5fcbfacf4f88506bULL,
    0xbe722684e90680f2ULL, 0x1119ab5f71bd737dULL, 0xc739c71894e34ba8ULL,
    0xcd822b0cb4e2e159ULL, 0x67b583610a0410e0ULL, 0xae18b6eb024bdfdbULL,
    0x865951f3e76f5834ULL, 0x18eebfb065ebcb59ULL, 0xd35f0999dd5e5b00ULL,
    0x241ad24ae452fe07ULL, 0x942b4c3c79dd1dbeULL, 0x99b14f06198c22a7ULL,
    0xe2987fcf99376312ULL, 0x844daa9a945c9067ULL, 0xfa234ecf470184dcULL,
    0x6d97ccd39c1eb593ULL, 0x8bf12e40249118d0ULL, 0x923f72bcdb934d2fULL,
    0x69bd5c907fc76c8eULL, 0xe5827868949fc4f3ULL, 0x4f5d13c3d6e20e0aULL,
    0xb3646a9d0111233ULL,  0xf0af68353b17c0c8ULL, 0xc920f56447f90673ULL,
    0x8960c8168641fe16ULL, 0xfee91d454a19219ULL,  0xb25b446e135cf6b2ULL,
    0x761b04f2362314f9ULL, 0xa151afe2fb1ff5beULL, 0x2e973d6af5de4037ULL,
    0x485c4501258ab54cULL, 0xf21bd1e05d869951ULL, 0xd79097aaa1050314ULL,
    0x2b5e8c12e04ff4f9ULL, 0x4e43a881e78d9764ULL, 0x16d02eca685abdabULL,
    0x7913757d06ccfaecULL, 0x513242305e9af1efULL, 0xc847965583801b62ULL,
    0x8862452b0de8c5e5ULL, 0xce5ae051740dea5aULL, 0x1a028ca4bb2875a3ULL,
    0x5680bba4aad7ffa6ULL, 0x324d2adfb43a331bULL, 0xe456b7b1c0301b68ULL,
    0x7801a00c795d859dULL, 0x41bdd48db6ae14aULL,  0x5fa8107e14c841fbULL,
    0xd0e4bdea28bef85cULL, 0x77bdb5eb30614b89ULL, 0xdefa9fd302bbd858ULL,
    0x8a54bfa54688dadULL,  0x682ec11a915f0980ULL, 0xc4af0b1c0ffec719ULL,
    0xf76fd41604e89104ULL, 0xeb01bf3d9ced6817ULL, 0xa87180c091474c6eULL,
    0x351bdb3557277969ULL, 0xee81b4ce09b723aaULL, 0x3bd353a36b05adbULL,
    0x7bcb44892055af78ULL, 0xadfb4e960a0ca951ULL, 0x2273bad9b4ac3d74ULL,
    0xebb4454444aaa94bULL, 0xe686846acad641a8ULL, 0x6a6c096404d1c7a3ULL,
    0x3d857f91fc5f6232ULL, 0x5c63557a89fa3a27ULL, 0x3ee7bc50de6d3e04ULL,
    0x2490253782ef8a57ULL, 0xad4d59ff8fa5f4cULL,  0x1c01a62b4c726533ULL,
    0x9ef66ba35cb5ab2eULL, 0x4c47d62317d71cdfULL, 0x2a40c557d5a3f2a0ULL,
    0xf758338d53442abdULL, 0x1eaefcd073bcdd10ULL, 0xb9833e0eb50e8fd7ULL,
    0x8c966374151a67b6ULL, 0x3edf7efe33cdfd7bULL, 0x5a2c4a1a310be558ULL,
    0x69e43fcb628fbeb7ULL, 0x99bd77ef54c90d36ULL, 0xbab1c4f59f066e65ULL,
    0x797fd05581e14764ULL, 0x75de5603975e3ea9ULL, 0x11ef41165111c73cULL,
    0xb7ddf0821a4031f5ULL, 0x3eec9e62cf45d24cULL, 0xcda86289d51cd2c7ULL,
    0x127483edee743faeULL, 0x4c62baba754703cfULL, 0xcd8d463bb2e9583aULL,
    0xaa38a80cc6c609f3ULL, 0x5f97356ca50a5986ULL, 0x220a1b6bc88caebULL,
    0x20420bdd061f48c4ULL, 0xb0e0c20838c35c57ULL, 0xeddd78004259c3d2ULL,
    0xb7b854be9806aa3bULL, 0xa2256b1fc3bd00feULL, 0x3ea3e4597d23917dULL,
    0xd952cb1a7656852eULL, 0x89e052b4e095f921ULL, 0x4be913d1c4f79a82ULL,
    0x9d36a507aa427257ULL, 0x69b7818b57dbbf8ULL,  0x21102213d2cae2cdULL,
    0x27ec5888afbdb47eULL, 0x4f16a4e8c63e27f9ULL, 0x250a3857af744546ULL,
    0x3e97bbeec0fcabddULL, 0x4b6c65f8ca7fd632ULL, 0xa91fce0f23e1be61ULL,
    0x5050c5a688052206ULL, 0x9e2e3f1a6b85328fULL, 0xe09ec18b956f5feaULL,
    0x4000f41b1b5b25e7ULL, 0x3fbea3faba569084ULL, 0xe471347f40647f65ULL,
    0xda7abaa5f3caf2c8ULL, 0x189201a4940001f9ULL, 0x29e183e37d7da328ULL,
    0xd2ae28418f093e67ULL, 0x8e5cb797039be80eULL, 0x41604277260a071dULL,
    0x11edac1b01696b0eULL, 0x6e27fc4394cebee3ULL, 0xeeffd1b2b382a2c0ULL,
    0x2443385d4c4e195ULL,  0x2ee724f1ad94f68eULL, 0xa4491e380c5cf7bULL,
    0xeb48a728aaf18d2eULL,
};

int pipe_odess_init(void)
{
    DPRINTF("[pipe_odess] 初始化完成 (gear hash 滑窗 64B, 采样 1/%d)\n",
            1 << 2);
    return 0;
}

int pipe_odess_process(pipe_item_t *item)
{
    if (!item || !item->raw_data)
        return -1;

    const uint8_t *data = item->raw_data;
    const size_t   size = item->raw_size;

    /* 候选上限 = 文件字节数 (最坏情况每字节都被采到); 按经验采样率
     * 1/4 预分配, 不足时翻倍扩容 */
    size_t cap = size / 4 + 64;
    if (cap > size) cap = size;
    item->candidates = g_malloc(cap * sizeof(uint64_t));
    if (!item->candidates) {
        item->cand_count = 0;
        return -1;
    }

    int      n = 0;
    uint64_t h = 0;
    size_t   i = 0;

    /* 滑窗预热: 处理前 63 字节 (与参考实现 init_gear 一致) */
    size_t init_len = XDELTA_ODESS_INIT_LEN;
    for (; i < init_len && i < size; i++)
        h = (h << 1) + g_gear_tab[data[i]];

    for (; i < size; i++) {
        h = (h << 1) + g_gear_tab[data[i]];

        if ((h & XDELTA_ODESS_SAMPLING_MASK) == 0) {
            if ((size_t)n == cap) {
                cap *= 2;
                uint64_t *nc = g_realloc(item->candidates, cap * sizeof(uint64_t));
                if (!nc)
                    break;   /* 内存不足: 用已采到的候选继续 */
                item->candidates = nc;
            }
            item->candidates[n++] = h;
        }
    }

    item->cand_count = n;

    DPRINTF("[pipe_odess] %s: %zu 字节 → %d 个候选\n",
            item->filepath, size, n);
    return 0;
}

void pipe_odess_cleanup(void)
{
    DPRINTF("[pipe_odess] 资源已释放\n");
}
