/**
 * restore.h - 恢复模式接口声明
 */
#ifndef RESTORE_H
#define RESTORE_H

int restore_run(const char *input_dir, const char *output_dir);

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
