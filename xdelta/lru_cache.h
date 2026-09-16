/**
 * lru_cache.h - 按字节数限额的 LRU 缓存 (字符串键 → 内存块)
 *
 * 两处使用:
 *   1. pipe_xdelta.c: base 原始字节缓存 (避免同一 base 反复读盘);
 *   2. restore.c    : 已恢复文件字节缓存 (差量链中同一 base 可能被多个
 *                     文件引用, 避免重复递归解码)。
 *
 * 淘汰策略: 插入后若总字节数超限, 从队尾 (最久未使用) 逐个摘除, 直到
 * 回到限额内 (至少保留最近一条)。单条数据大于整个上限时拒绝入缓存,
 * 此时数据所有权仍属调用方。
 *
 * 线程约束: 非线程安全 —— 两个使用点各自只有单线程访问 (xdelta 阶段
 * 线程 / restore 主线程), 无锁。
 */
#ifndef XDELTA_LRU_CACHE_H
#define XDELTA_LRU_CACHE_H

#include <stddef.h>
#include <stdint.h>
#include <glib.h>

typedef struct lru_cache_s lru_cache_t;

/* 创建缓存; max_bytes = 0 表示不缓存 (全部直接返回给调用方) */
lru_cache_t *lru_cache_new(size_t max_bytes);
void         lru_cache_free(lru_cache_t *c);

/* 查: 命中返回数据指针 (长度写入 *len_out) 并标记为最近使用; 未命中返回 NULL */
uint8_t *lru_cache_get(lru_cache_t *c, const char *key, size_t *len_out);

/**
 * 存: 数据所有权移交缓存 (淘汰/销毁时 g_free)。
 * 返回 0 = 已入缓存; -1 = 数据大于上限或内存不足, 数据仍属调用方。
 * 键已存在时调用方需先自行 get/处理 (本函数不做替换)。
 */
int lru_cache_put(lru_cache_t *c, const char *key, uint8_t *data, size_t len);

void lru_cache_stats(const lru_cache_t *c, uint64_t *hits, uint64_t *misses,
                     uint64_t *evictions);

#endif /* XDELTA_LRU_CACHE_H */
