/**
 * fea_index.c - 特征索引 (特征值 → 图片文件) + 文件登记表
 *
 * 结构:
 *   g_files : 图片文件登记表 (append-only), id = 下标, 存 rel_path/depth/orig_size;
 *   g_index : GHashTable<uint64 特征值 → GPtrArray<uint32 文件 id>>。
 *
 * 索引以单个图像文件为单位: 一张图把它的 XDELTA_FEA_NUM (32) 个特征值
 * 各插入一个桶 (文件内重复值只插一次), 于是每个特征值指向"拥有该特征值
 * 的图片文件"。search 阶段对当前文件的每个特征查一次桶并给桶内文件各计
 * 一票, 票数最高者即 base —— 与主项目 src/search 的投票选 base 一致。
 *
 * 桶长上限 XDELTA_FEATURE_BUCKET_MAX: 达到上限后不再向该桶添加文件。
 * 这类特征值已被大量文件共享 (如纯色/渐变背景), 无区分度, 继续堆积只会
 * 让投票退化为 O(桶长); 先到先得, 结果确定。
 *
 * 索引只在压缩期使用 (恢复端从 .cmp 头的 base 路径递归取 base, 不需要
 * 特征索引), 故不落盘, 仅统计其内存占用估算供实验对比。
 *
 * 并发: 只有 search 阶段线程访问本模块, 无锁。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xdelta.h"

/* 文件登记项 */
typedef struct {
    char  *rel_path;
    int    depth;
    size_t orig_size;
} fea_file_t;

static GPtrArray  *g_files  = NULL;   /* fea_file_t* (id = 下标) */
static GHashTable *g_index  = NULL;   /* uint64* → GPtrArray<uint32 id> */
static uint32_t    g_bucket_count = 0;
static uint32_t    g_entry_count  = 0;

static void fea_file_free(gpointer data)
{
    fea_file_t *f = (fea_file_t *)data;
    if (!f) return;
    g_free(f->rel_path);
    g_free(f);
}

static void fea_bucket_free(gpointer data)
{
    GPtrArray *b = (GPtrArray *)data;
    if (b) g_ptr_array_free(b, TRUE);
}

void fea_index_init(void)
{
    g_files       = g_ptr_array_new_with_free_func(fea_file_free);
    g_index       = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                          g_free, fea_bucket_free);
    g_bucket_count = 0;
    g_entry_count  = 0;

    DPRINTF("[fea_index] 初始化完成 (桶长上限 %d)\n", XDELTA_FEATURE_BUCKET_MAX);
}

void fea_index_cleanup(void)
{
    if (g_index) {
        g_hash_table_destroy(g_index);
        g_index = NULL;
    }
    if (g_files) {
        g_ptr_array_free(g_files, TRUE);
        g_files = NULL;
    }
    g_bucket_count = 0;
    g_entry_count  = 0;

    DPRINTF("[fea_index] 资源已释放\n");
}

/* 向某特征值的桶添加一个文件 id; 桶满或已存在则跳过 */
static void fea_bucket_add(uint64_t fea, uint32_t id)
{
    GPtrArray *bucket = (GPtrArray *)g_hash_table_lookup(g_index, &fea);

    if (!bucket) {
        bucket = g_ptr_array_new();
        uint64_t *key = g_malloc(sizeof(uint64_t));
        if (!key) {
            g_ptr_array_free(bucket, TRUE);
            return;
        }
        *key = fea;
        g_hash_table_insert(g_index, key, bucket);
        g_bucket_count++;
    }

    if (bucket->len >= XDELTA_FEATURE_BUCKET_MAX)
        return;   /* 该特征值已无区分度, 不再添加 */

    g_ptr_array_add(bucket, GUINT_TO_POINTER(id));
    g_entry_count++;
}

uint32_t fea_index_add(const char *rel_path, int depth, size_t orig_size,
                       const uint64_t fea[XDELTA_FEA_NUM])
{
    if (!rel_path || !fea) return UINT32_MAX;

    fea_file_t *f = g_new0(fea_file_t, 1);
    if (!f) return UINT32_MAX;
    f->rel_path  = g_strdup(rel_path);
    f->depth     = depth;
    f->orig_size = orig_size;
    if (!f->rel_path) {
        g_free(f);
        return UINT32_MAX;
    }

    g_ptr_array_add(g_files, f);
    uint32_t id = (uint32_t)(g_files->len - 1);

    /* 文件内特征值去重 (相同值只插入一次, 避免自我重复计票) */
    uint64_t uniq[XDELTA_FEA_NUM];
    int nu = 0;
    for (int i = 0; i < XDELTA_FEA_NUM; i++) {
        int dup = 0;
        for (int j = 0; j < nu; j++) {
            if (uniq[j] == fea[i]) { dup = 1; break; }
        }
        if (dup) continue;
        uniq[nu++] = fea[i];
        fea_bucket_add(fea[i], id);
    }

    return id;
}

/* 投票项: 文件 id 及其累计票数 */
typedef struct {
    uint32_t id;
    int      votes;
} vote_ent_t;

/**
 * fea_index_vote - 对 fea[] 的每个特征查桶并累计票数, 选出最优 base
 *
 * 选优规则 (依次比较): 票数多 → 差量链层数小 → 原始文件大 → id 小。
 * 层数小保证链不增长过快; 同票同层时偏好大文件 (通常质量更高, 差异
 * 更接近量化噪声, 差量更可压); id 小保证确定性。
 *
 * 返回命中 base 的 id (UINT32_MAX = 无命中), *best_votes_out = 最高票数。
 */
int fea_index_vote(const uint64_t fea[XDELTA_FEA_NUM],
                   uint32_t *best_id_out, int *best_votes_out)
{
    /* 候选池上界 = 特征数 × 桶长上限; 只有 search 阶段线程访问, 用静态缓冲
     * 避免每个文件都分配/释放 */
    static vote_ent_t vbuf[XDELTA_FEA_NUM * XDELTA_FEATURE_BUCKET_MAX];
    const int vcap = (int)(sizeof(vbuf) / sizeof(vbuf[0]));

    int nv = 0;

    for (int f = 0; f < XDELTA_FEA_NUM; f++) {
        GPtrArray *bucket = (GPtrArray *)g_hash_table_lookup(g_index, &fea[f]);
        if (!bucket) continue;

        for (guint i = 0; i < bucket->len; i++) {
            uint32_t id = GPOINTER_TO_UINT(g_ptr_array_index(bucket, i));

            int k = 0;
            while (k < nv && vbuf[k].id != id) k++;
            if (k == nv) {
                if (nv >= vcap) continue;   /* 池满: 只可能发生在配置被改大时 */
                vbuf[nv].id = id;
                vbuf[nv].votes = 0;
                nv++;
            }
            vbuf[k].votes++;
        }
    }

    *best_id_out    = UINT32_MAX;
    *best_votes_out = 0;
    if (nv <= 0) return -1;

    int best = 0;
    for (int i = 1; i < nv; i++) {
        const vote_ent_t *a = &vbuf[i];
        const vote_ent_t *b = &vbuf[best];
        const fea_file_t *fa = g_ptr_array_index(g_files, a->id);
        const fea_file_t *fb = g_ptr_array_index(g_files, b->id);

        if (a->votes != b->votes) {
            if (a->votes > b->votes) best = i;
            continue;
        }
        if (fa->depth != fb->depth) {
            if (fa->depth < fb->depth) best = i;    /* 层数小优先 */
            continue;
        }
        if (fa->orig_size != fb->orig_size) {
            if (fa->orig_size > fb->orig_size) best = i;   /* 原始文件大优先 */
            continue;
        }
        if (a->id < b->id) best = i;               /* id 小优先 (确定性) */
    }

    *best_id_out    = vbuf[best].id;
    *best_votes_out = vbuf[best].votes;
    return 0;
}

const char *fea_index_rel_path(uint32_t id)
{
    if (!g_files || id >= g_files->len) return NULL;
    const fea_file_t *f = g_ptr_array_index(g_files, id);
    return f ? f->rel_path : NULL;
}

int fea_index_depth(uint32_t id)
{
    if (!g_files || id >= g_files->len) return 1;
    const fea_file_t *f = g_ptr_array_index(g_files, id);
    return f ? f->depth : 1;
}

uint32_t fea_index_entry_count(void)
{
    return g_entry_count;
}

uint32_t fea_index_bucket_count(void)
{
    return g_bucket_count;
}

/* 索引内存占用估算 (供实验对比; 恢复端不需要该索引):
 *   每桶: GHashTable 节点 ≈ 32B + key 8B + GPtrArray 结构 ≈ 16B;
 *   每条目: GPtrArray 内的指针 8B;
 *   每文件: 登记项 ≈ sizeof(fea_file_t) + 路径长度。 */
uint64_t fea_index_bytes_estimate(void)
{
    uint64_t bytes = 0;
    bytes += (uint64_t)g_bucket_count * (32 + 8 + 16);
    bytes += (uint64_t)g_entry_count * 8;
    if (g_files) {
        for (guint i = 0; i < g_files->len; i++) {
            const fea_file_t *f = g_ptr_array_index(g_files, i);
            if (f && f->rel_path)
                bytes += sizeof(fea_file_t) + strlen(f->rel_path) + 1;
        }
    }
    return bytes;
}
