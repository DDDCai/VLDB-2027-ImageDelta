/**
 * xd3_wrap.h - xdelta3 公共头包装 (主项目侧)
 *
 * 与 xdelta/xd3_wrap.h 同款处理: xdelta3.h 内部无条件
 * #define _POSIX_SOURCE 200112L, 与 glibc features.h 在 -D_DEFAULT_SOURCE
 * 下已展开的定义冲突 (仅一条重定义告警)。先撤销再包含即可消除噪声。
 *
 * 注意: xdelta3.h 会引入 "config.h" (由 -Ixdelta/third_party 解析),
 * 且自身包含多个系统头——本头必须放在所有系统头之后包含。
 */
#ifndef IMAGE_DEDUP_XD3_WRAP_H
#define IMAGE_DEDUP_XD3_WRAP_H

#undef _POSIX_SOURCE
#include "xdelta3.h"

#endif /* IMAGE_DEDUP_XD3_WRAP_H */
