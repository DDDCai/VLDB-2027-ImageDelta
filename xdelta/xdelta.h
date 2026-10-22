/**
 * xdelta.h - XDelta 文件级差量压缩工具公共头文件
 *
 * 传统文件差量压缩基线: 以整份文件 (JPEG 字节流) 为压缩单元, 不做任何
 * JPEG 解码。6 级线程流水线:
 *
 *   read   读取文件 (mtime 老→新预扫描排序, 老图先入库充当 base)
 *   odess  gear hash 采样, 产出线性变换候选集 (candidates)
 *   select 线性变换取极大值 → XDELTA_FEA_NUM 个特征 (不组合)
 *   search 特征索引投票, 选票数最高的 base (附差量链层数限制)
 *   xdelta xd3_encode_memory 差量编码; 差量不小于原图则放弃 (反压缩回退)
 *   write  写 .cmp; 回退项硬链接保留原 jpg
 *
 * 特征算法 (gear hash + 线性变换极值) 参考 ../gproute/server/delta/odess,
 * 差量编码使用 xdelta3 库 (third_party/, 内存 API xd3_encode_memory)。
 * 特征索引以单个图像文件为单位: 特征值 → 拥有该特征值的图片文件
 * (不做分块/分窗, 一张图出 XDELTA_FEA_NUM 个特征值)。
 */
#ifndef XDELTA_H
#define XDELTA_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>

/* ============================================================
 *  常量定义
 * ============================================================ */

#define MAX_PATH_LEN      512
#define PIPE_QUEUE_LIMIT   16

/* ---- ODESS 特征参数 (与参考实现一致) ----
 * 滑窗 64 字节 gear hash, 每 4 个采样点取 1 个 (hash & 3 == 0); 每个采样点
 * 生成 XDELTA_FEA_NUM 个线性变换值 (t_j = k_j * hash + b_j), 逐分量取
 * 极大值后即为特征 —— 不做参考实现里 "相邻 3 个分量求和" 的组合, 特征
 * 个数与主项目 compass 当前配置一致 (32)。 */
#define XDELTA_FEA_NUM        32      /* 特征个数 (= 线性变换组数) */
#define XDELTA_ODESS_SAMPLING_MASK  0x3ULL
#define XDELTA_ODESS_INIT_LEN       (8 * (int)sizeof(uint64_t) - 1)  /* 63: 滑窗预热字节数 */

/* ---- 搜索参数 ---- */
/* 命中特征数达到该值才认为找到可靠 base (32 个特征里至少 2 个相同) */
#ifndef XDELTA_MATCH_THRESHOLD
#define XDELTA_MATCH_THRESHOLD  2
#endif
/* 特征索引单桶最大长度: 达到上限后不再向该桶添加文件 (该特征值已无区分度),
 * 保证投票代价有上界 */
#ifndef XDELTA_FEATURE_BUCKET_MAX
#define XDELTA_FEATURE_BUCKET_MAX  64
#endif
/* 差量链最大层数: 未压缩 = 第 1 层, 以第 n 层为 base = 第 n+1 层;
 * 第 M 层的图不再入特征索引 (不允许再被当作 base, 防止链无限增长) */
#ifndef XDELTA_CHAIN_MAX_DEPTH
#define XDELTA_CHAIN_MAX_DEPTH  8
#endif
/* base 原始字节的内存缓存上限 (字节): 仅 xdelta 阶段使用, LRU 淘汰 */
#ifndef XDELTA_BASE_CACHE_MAX
#define XDELTA_BASE_CACHE_MAX  (2ULL * 1024 * 1024 * 1024)
#endif

/* ---- cmp 文件格式 ---- */
#define XDLT_MAGIC       "XDLT"
#define XDLT_MAGIC_LEN    4
#define XDLT_VERSION      1
#define XDLT_TYPE_DELTA   1       /* 载荷为 xdelta3 差量 (对 base 原始字节) */

/* 调试打印开关 */
#ifndef DEBUG_PRINTF
#define DEBUG_PRINTF 1
#endif

#if DEBUG_PRINTF
#define DPRINTF(...) do { printf(__VA_ARGS__); fflush(stdout); } while(0)
#else
#define DPRINTF(...) do { ((void)0); } while(0)
#endif

/* ============================================================
 *  类型定义
 * ============================================================ */

/* 流水线传递的条目 */
typedef struct pipe_item_s {
    char     filepath[MAX_PATH_LEN];
    char     rel_path[MAX_PATH_LEN];   /* 相对 input_dir 的路径 (保留目录结构) */

    /* pipe_read 产出 */
    uint8_t *raw_data;
    size_t   raw_size;
    size_t   orig_size;                /* 原始文件字节数 (== raw_size) */

    /* pipe_odess 产出: 采样得到的 gear hash 候选集 (select 消费后释放) */
    uint64_t *candidates;
    int       cand_count;

    /* pipe_select 产出: 特征 (线性变换极值, 未组合) */
    uint64_t  fea[XDELTA_FEA_NUM];
    int       fea_valid;               /* 0 = 候选不足, 不参与索引/匹配 */

    /* pipe_search 产出 */
    uint32_t  base_id;                 /* 命中 base 的文件 id; UINT32_MAX = 未匹配 */
    char      base_rel_path[MAX_PATH_LEN];  /* base 相对 input_dir 的路径 */
    int       depth;                   /* 差量链层数 (未压缩 = 1) */

    /* pipe_xdelta 产出 */
    uint8_t  *cmp_data;                /* .cmp 完整字节 (头 + 差量载荷) */
    size_t    cmp_len;
    int       is_delta;                /* 1 = cmp_data 有效; 0 = 回退保留原图 */

    char      output_path[MAX_PATH_LEN];
} pipe_item_t;

/* 管道阶段 */
typedef int  (*pipe_func_t)(pipe_item_t *item);

typedef struct {
    const char  *name;
    pipe_func_t  process;
} pipe_stage_t;

typedef struct {
    pipe_stage_t *stages;
    int           count;
    const char   *input_dir;
    const char   *output_dir;
    GAsyncQueue **queues;
    GThread     **threads;
} pipeline_t;

/* 把 rel_path 的扩展名替换为 ext (ext 含 '.') 写入 out:
 * 压缩端产出路径 = 输出目录 + 本函数结果 (.cmp / .jpg);
 * 恢复端据此定位 base 的落盘形态 (先 .cmp 后 .jpg) 与输出路径。 */
static inline void path_replace_ext(const char *rel, const char *ext,
                                    char *out, size_t cap)
{
    size_t blen = rel ? strlen(rel) : 0;
    const char *dot = rel ? strrchr(rel, '.') : NULL;
    if (dot) blen = (size_t)(dot - rel);
    size_t extlen = strlen(ext);
    if (cap == 0) return;
    if (blen > cap - 1) blen = cap - 1;
    if (blen + extlen + 1 > cap) extlen = cap - blen - 1;
    if (blen) memcpy(out, rel, blen);
    memcpy(out + blen, ext, extlen);
    out[blen + extlen] = '\0';
}

/* ============================================================
 *  公共函数声明
 * ============================================================ */

/* pipeline.c */
pipe_item_t *pipe_item_create(void);
void         pipe_item_destroy(pipe_item_t *item);
pipeline_t  *pipeline_create(const char *input_dir, const char *output_dir);
int          pipeline_run(pipeline_t *pl);
void         pipeline_destroy(pipeline_t *pl);
int          ensure_dir_exists(const char *dir_path);
const char  *xdelta_input_dir(void);   /* 供 xdelta/restore 定位 base 原始文件 */

/* pipe_read.c */
int  pipe_read_init(const char *input_dir);
int  pipe_read_process(pipe_item_t *item);
void pipe_read_cleanup(void);

/* pipe_odess.c */
int  pipe_odess_init(void);
int  pipe_odess_process(pipe_item_t *item);
void pipe_odess_cleanup(void);

/* pipe_select.c */
int  pipe_select_init(void);
int  pipe_select_process(pipe_item_t *item);
void pipe_select_cleanup(void);

/* fea_index.c: 特征索引 (特征值 → 图片文件 id 列表, 以单个图像文件为单位) */
void      fea_index_init(void);
void      fea_index_cleanup(void);
uint32_t  fea_index_add(const char *rel_path, int depth, size_t orig_size,
                        const uint64_t fea[XDELTA_FEA_NUM]);
int       fea_index_vote(const uint64_t fea[XDELTA_FEA_NUM],
                         uint32_t *best_id_out, int *best_votes_out);
const char *fea_index_rel_path(uint32_t id);
int          fea_index_depth(uint32_t id);
uint32_t     fea_index_entry_count(void);   /* 桶内条目总数 (统计用) */
uint32_t     fea_index_bucket_count(void);  /* 非空桶数 (统计用) */
uint64_t     fea_index_bytes_estimate(void);

/* pipe_search.c */
int  pipe_search_init(void);
int  pipe_search_process(pipe_item_t *item);
void pipe_search_cleanup(void);

/* pipe_xdelta.c: base 缓存 + xd3 差量编码 */
int  pipe_xdelta_init(void);
int  pipe_xdelta_process(pipe_item_t *item);
void pipe_xdelta_cleanup(void);

/* pipe_write.c */
int  pipe_write_init(const char *output_dir);
int  pipe_write_process(pipe_item_t *item);
void pipe_write_cleanup(void);

/* xdelta_format.c: .cmp 文件格式读写 */
typedef struct {
    uint16_t version;
    uint8_t  type;
    uint64_t orig_size;
    char     base_rel_path[MAX_PATH_LEN];
    const uint8_t *payload;
    size_t   payload_len;
} xdlt_cmp_t;

size_t   xdlt_hdr_size(const char *base_rel_path);
uint8_t *xdlt_cmp_build(const char *base_rel_path, const uint8_t *payload,
                        size_t payload_len, size_t orig_size,
                        size_t *out_len);
int      xdlt_cmp_parse(const uint8_t *buf, size_t len, xdlt_cmp_t *out);

/* restore.c */
/* 目录模式: 恢复输出目录下全部 .cmp (回退保留的原图直接进恢复目录) */
int restore_run(const char *input_dir, const char *output_dir);
/* 单图模式 (供 bench_restore_xdelta 用): 只恢复 rel_cmp 这一个文件;
 * 其 base 链上的文件只在内存中递归解开, 不落盘 —— "中间被引用文件不恢复" */
int restore_run_single(const char *rel_cmp, const char *input_dir,
                       const char *output_dir);

/* 单图内存模式: 只恢复 rel_cmp 这一个文件并返回还原后的 JPEG 字节
 * (g_malloc, 调用方 g_free), 不写任何文件。供 bench 的
 * "恢复出 jpg 后立即解码为像素" 口径使用 (恢复止于像素, 不落盘)。 */
int restore_run_single_mem(const char *rel_cmp, const char *input_dir,
                           uint8_t **out_data, size_t *out_len);
/* base 链跳数 (引用文件数): 1 = base 为未压缩原图, 2 = base 自身也是差量
 * ...; -1 = 读取/解析失败 */
int restore_count_chain(const char *rel_cmp, const char *input_dir);

/* 实验统计模块 (独立于本项目类型, 可单独被 bench 复用) */
#include "exp_stats.h"

#endif /* XDELTA_H */
