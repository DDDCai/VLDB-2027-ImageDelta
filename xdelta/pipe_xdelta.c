/**
 * pipe_xdelta.c - Stage 5: xdelta3 差量编码
 *
 * 参考 ../gproute/server/delta/delta.c 的 delta_encode_a_chunk:
 *   xd3_encode_memory(target, base) 生成 VCDIFF 差量; 若差量 (含 .cmp 头)
 *   不小于原文件则放弃压缩, 回退保留原图 (传统差量工具的常规做法, 也是
 *   主项目 search/write 的"反压缩"检查)。
 *
 * base 原始字节的获取: base 是"此前已处理过的文件", 其原始字节始终可以
 * 从输入目录 (xdelta_input_dir()) 按 rel_path 读回 —— 与参考实现每次
 * 从存储中取回 base chunk 的语义一致, 但不构成任何存储依赖。同一 base
 * 常被多个目标引用 (同源多版本), 故加一层按字节数上限的 LRU 缓存,
 * 避免重复读盘 (缓存只被本阶段线程访问, 无锁)。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "xdelta.h"
#include "lru_cache.h"
#include "xd3_wrap.h"

/* ============================================================
 *  base 原始字节缓存 (LRU, 见 lru_cache.h)
 * ============================================================ */

static lru_cache_t *g_cache = NULL;

/* 读整个文件 (调用方 g_free); 失败返回 NULL */
static uint8_t *read_file_all(const char *path, size_t *len_out)
{
    *len_out = 0;

    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;

    fseek(fp, 0, SEEK_END);
    long size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (size <= 0) {
        fclose(fp);
        return NULL;
    }

    uint8_t *data = g_malloc((size_t)size);
    if (!data) {
        fclose(fp);
        return NULL;
    }

    if (fread(data, 1, (size_t)size, fp) != (size_t)size) {
        fclose(fp);
        g_free(data);
        return NULL;
    }
    fclose(fp);

    *len_out = (size_t)size;
    return data;
}

/**
 * base_cache_get - 取 base 原始字节
 *
 * 命中缓存直接返回 (LRU 移到队首); 未命中从输入目录按 rel_path 读入并
 * 尽量入缓存。返回值默认由缓存持有, 调用方不得释放也不得跨轮次使用
 * (LRU 淘汰可能使其失效)——本阶段内立即使用, 满足该约束。
 * 单文件大于缓存上限时不入缓存, 此时 *need_free_out = 1, 由调用方释放。
 */
static uint8_t *base_cache_get(const char *rel_path, size_t *len_out,
                               int *need_free_out)
{
    *len_out = 0;
    *need_free_out = 0;
    if (!rel_path || rel_path[0] == '\0')
        return NULL;

    uint8_t *data = lru_cache_get(g_cache, rel_path, len_out);
    if (data)
        return data;

    /* 未命中: 从输入目录按 rel_path 读入 base 原始字节 */
    const char *indir = xdelta_input_dir();
    char path[MAX_PATH_LEN * 2];
    snprintf(path, sizeof(path), "%s/%s", indir ? indir : ".", rel_path);

    data = read_file_all(path, len_out);
    if (!data)
        return NULL;

    /* 入缓存 (数据大于上限/内存不足时所有权留在调用方) */
    if (lru_cache_put(g_cache, rel_path, data, *len_out) != 0)
        *need_free_out = 1;

    return data;
}

/* ============================================================
 *  阶段接口
 * ============================================================ */

int pipe_xdelta_init(void)
{
    g_cache = lru_cache_new((size_t)XDELTA_BASE_CACHE_MAX);
    if (!g_cache) {
        fprintf(stderr, "[pipe_xdelta] base 缓存初始化失败\n");
        return -1;
    }

    DPRINTF("[pipe_xdelta] 初始化完成 (base 缓存上限 %.2f GB)\n",
            (double)XDELTA_BASE_CACHE_MAX / (1024.0 * 1024.0 * 1024.0));
    return 0;
}

int pipe_xdelta_process(pipe_item_t *item)
{
    if (!item) return -1;

    item->is_delta = 0;
    item->cmp_data = NULL;
    item->cmp_len  = 0;

    /* 未匹配: 回退保留原图 */
    if (item->base_id == UINT32_MAX || item->base_rel_path[0] == '\0')
        return 0;

    size_t base_len = 0;
    int    need_free = 0;
    uint8_t *base = base_cache_get(item->base_rel_path, &base_len, &need_free);
    if (!base || base_len == 0) {
        fprintf(stderr, "[pipe_xdelta] 无法读取 base (%s): %s\n",
                item->base_rel_path, item->filepath);
        if (base && need_free) g_free(base);
        item->base_id = UINT32_MAX;
        return 0;
    }

    /* 输出缓冲: 无匹配时差量约为目标大小 + 指令流开销, 留 1.5 倍 + 64KB */
    size_t cap = item->raw_size + item->raw_size / 2 + 65536;
    uint8_t *out = g_malloc(cap);
    if (!out) {
        if (need_free) g_free(base);
        return -1;
    }

    usize_t out_size = (usize_t)cap;
    /* flags: XD3_ADLER32 (编码端写入校验和, 解码端自动校验; 参考实现此处
     * 传的 1 在本版本中并非有效 flag 位, 等价于不加校验和) */
    int ret = xd3_encode_memory(item->raw_data, (usize_t)item->raw_size,
                                base, (usize_t)base_len,
                                out, &out_size, (usize_t)cap,
                                XD3_ADLER32);
    if (need_free)
        g_free(base);

    if (ret != 0) {
        fprintf(stderr, "[pipe_xdelta] 编码失败 (%s): %s\n",
                xd3_strerror(ret), item->filepath);
        g_free(out);
        item->base_id = UINT32_MAX;   /* 视为未匹配, 回退保留原图 */
        return 0;
    }

    size_t payload = (size_t)out_size;
    size_t total   = xdlt_hdr_size(item->base_rel_path) + payload;

    /* 反压缩检查: 差量 (含头) 不小于原图则放弃压缩 */
    if (total >= item->orig_size) {
        DPRINTF("[pipe_xdelta] %s: 差量 %zu (载荷 %zu) >= 原图 %zu, 放弃压缩\n",
                item->filepath, total, payload, item->orig_size);
        g_free(out);
        return 0;
    }

    size_t cmp_len = 0;
    uint8_t *cmp = xdlt_cmp_build(item->base_rel_path, out, payload,
                                  item->orig_size, &cmp_len);
    g_free(out);
    if (!cmp) {
        item->base_id = UINT32_MAX;
        return -1;
    }

    item->cmp_data = cmp;
    item->cmp_len  = cmp_len;
    item->is_delta = 1;

    DPRINTF("[pipe_xdelta] %s → base %s: %zu → %zu bytes (%.1f%%)\n",
            item->filepath, item->base_rel_path,
            item->orig_size, item->cmp_len,
            100.0 * (double)item->cmp_len / (double)item->orig_size);
    return 0;
}

void pipe_xdelta_cleanup(void)
{
    uint64_t hits = 0, misses = 0, evictions = 0;

    if (g_cache) {
        /* 缓存随压缩结束即销毁, 销毁前把统计记入实验结果 */
        lru_cache_stats(g_cache, &hits, &misses, &evictions);
        g_xd_stats.cache_hits      = hits;
        g_xd_stats.cache_misses    = misses;
        g_xd_stats.cache_evictions = evictions;

        lru_cache_free(g_cache);
        g_cache = NULL;
    }

    DPRINTF("[pipe_xdelta] 资源已释放 (缓存命中 %lu, 未命中 %lu, 淘汰 %lu)\n",
            (unsigned long)hits, (unsigned long)misses,
            (unsigned long)evictions);
}
