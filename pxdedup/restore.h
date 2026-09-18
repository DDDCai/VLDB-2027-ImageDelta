/**
 * restore.h - 恢复模式接口声明
 */
#ifndef RESTORE_H
#define RESTORE_H

#include "pxdedup.h"

int restore_run(const char *input_dir, const char *output_dir);

/* bench_abs_delta_pxdedup 统计钩子 (restore.c 定义, 默认 NULL): 非空时
 * 每个 cmp 恢复成功后, 在重编码为输出 JPEG 之前回调一次, 传参为重编码
 * 前的内存还原像素 (kept_jpeg 整帧解码 + non-kept 源块回填后的三平面
 * image_t) 与 rel 路径。钩子只读, 不取得所有权。 */
extern void (*restore_stats_hook)(const char *rel_path, const image_t *img);

/* 恢复图 JPEG 编码落盘开关 (restore.c 定义, 默认 1 = 常规恢复语义;
 * bench_abs_delta_pxdedup 置 0: 恢复只产出内存像素供统计, 跳过重编码与
 * 落盘 —— 统计口径本就是重编码前像素, 编码写盘纯属开销) */
extern int g_restore_write_top;

/* bench_restore_pxdedup 专用:
 * 单图恢复入口 (指纹索引的加载/释放由调用方负责, 与 restore_run
 * 的目录模式语义一致)。cmp_path 为相对 input_dir 的路径。 */
int restore_run_single(const char *cmp_path, const char *input_dir,
                       const char *output_dir);

/* bench_restore_pxdedup 专用:
 * 统计一个 cmp 通过指纹引用的其他文件数量 (按 source_file 去重,
 * 含回退为原图的 jpg 源)。需调用方已 fp_index_init +
 * fp_index_deserialize; cmp 解析失败返回 -1。 */
int restore_count_refs(const char *cmp_path, const char *input_dir);

#endif /* RESTORE_H */
