/**
 * fp_index.h - 全局指纹索引接口声明
 */
#ifndef FP_INDEX_H
#define FP_INDEX_H

#include "pxdedup.h"

void fp_index_init(void);
void fp_index_cleanup(void);

/* 返回 0=找到, -1=未找到. entry_out 指向索引内的 fp_entry_t, 调用者不可释放 */
int  fp_index_lookup(const fp_t *fp, int component, fp_entry_t **entry_out);

/* 注册新指纹条目 */
void fp_index_insert(const fp_t *fp, int component,
                     const char *source_file, int block_x, int block_y,
                     int pixel_w, int pixel_h);

/* 序列化所有条目到 fp_index_*.dat */
int fp_index_serialize(const char *output_dir);

/* 从 fp_index_*.dat 反序列化 */
int fp_index_deserialize(const char *output_dir);

#endif /* FP_INDEX_H */
