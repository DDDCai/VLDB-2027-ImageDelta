/**
 * localfeat.h - 局部特征基线 (XFeat / SIFT) 的 worker 客户端
 *
 * 职责边界:
 *   feature pipe : localfeat_extract()  在线提特征 (不做离线缓存)
 *   search  pipe : localfeat_query()    在线检索 + 几何投票, 必须在
 *                  g_search_mutex 之外调用 (worker 往返是毫秒级)
 *   publish/remove: 与 compass 的索引可见性语义对齐, 由 search_index.c 挂钩
 *
 * 换提取器 (xfeat -> sift) 只改运行时参数, C 侧零改动: 描述子维度由
 * worker 在 EXTRACT 应答里回传, C 侧从不解释描述子内容。
 */
#ifndef LOCALFEAT_H
#define LOCALFEAT_H

#include <stddef.h>
#include <stdint.h>

#include "image_dedup.h"

/* worker 配置 (main.c 解析 CLI 后写入, localfeat_init 消费) */
typedef struct {
    const char *extractor;   /* xfeat | sift */
    const char *index;       /* exact | hnsw */
    int   topk;              /* 每图关键点数 */
    int   k;                 /* 每描述子近邻数 */
    int   verify_top;        /* 进入几何投票的候选图数 */
    float ratio;             /* ratio test 阈值 */
    int   min_votes;         /* 接受匹配所需最小票数 */
    float tol;               /* 平移一致性容差 (像素) */
    int   d4;                /* D4 (旋转/翻转) 枚举: 1=开 (恒等失败才枚举), 0=关 */
    const char *python;      /* 解释器路径 (NULL = 用 env LF_PYTHON) */
    const char *device;      /* auto|cpu|cuda|cuda:N (auto = 有 GPU 就用; SIFT 忽略) */
} localfeat_cfg_t;

/* 全局配置 (main.c 写) */
extern localfeat_cfg_t g_localfeat_cfg;

/* worker 是否启用 (当前方法带 match_fn 时为 1) */
int  localfeat_enabled(void);

/* 启动/关闭 worker 线程与子进程; 失败返回 -1 (fail fast) */
int  localfeat_init(void);
void localfeat_cleanup(void);

/* 三平面 YCbCr (不上采样) 送 worker: 转 RGB 后提特征并暂存。
 * 返回关键点数 (>=0), -1 = 失败 (调用方按"无特征"处理, 不中断流水线) */
int  localfeat_extract(const char *path, const image_t *img);

/* 索引可见性 (由 search_index.c 在 publish/remove 处调用) */
void localfeat_publish(const char *path);
void localfeat_unpublish(const char *path);

/* 检索 + 几何投票。命中返回票数并填写 base/out, 未命中返回 0。
 * 要求: 在 g_search_mutex 之外调用。 */
int  localfeat_query(const char *path, char *base_out, size_t base_size,
                     lf_match_t *out);

/* 汇总 worker 侧统计 (extract/query 耗时、向量数、RSS) */
void localfeat_report(void);

/* 平移精化: 用两图 Y 平面做 SAD 整数搜索, 把 worker 给的粗偏移
 * (±3px 关键点量化抖动) 钉到精确像素。成本计入本基线。
 * rot/flip 为 C 侧变换 (base_t = T(base)), 非恒等时 SAD 在 base_t 帧
 * 里按 T^-1 取样 (见 search_match_local.c)。 */
void lf_refine_offset(const image_t *cur, const image_t *base,
                      int rot, int flip, int *ox, int *oy);

#endif /* LOCALFEAT_H */
