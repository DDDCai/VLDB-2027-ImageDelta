#ifndef DIFF_H
#define DIFF_H

#include "image_dedup.h"
#include "diff_common.h"

/**
 * pipe_diff_init - 初始化差量计算模块
 */
int pipe_diff_init(void);

/**
 * pipe_diff_process - 差量计算入口函数
 *
 * 根据 DIFF_METHOD 编译开关选择差量计算方式:
 *   DIFF_METHOD_PIXEL           (0) - 像素域减法 (uint8_t)
 *   DIFF_METHOD_DCT             (1) - DCT 域 XOR (int16_t)
 *   DIFF_METHOD_PIXEL_SELECTIVE (2) - 选择性像素域差量 (均值判定)
 *   DIFF_METHOD_PIXEL_ENTROPY   (2) - 选择性像素域差量 (熵值判定)
 *   DIFF_METHOD_IMDEDUP         (3) - DCT块去重
 */
int pipe_diff_process(pipe_item_t *item);

/**
 * pipe_diff_cleanup - 清理差量计算模块资源
 */
void pipe_diff_cleanup(void);

#endif /* DIFF_H */
