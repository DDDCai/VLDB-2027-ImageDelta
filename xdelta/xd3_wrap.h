/**
 * xd3_wrap.h - xdelta3 公共头包装
 *
 * xdelta3.h 内部无条件 #define _POSIX_SOURCE 200112L, 与 glibc features.h
 * 在 -D_DEFAULT_SOURCE 下已展开的定义冲突 (仅一条重定义告警)。先撤销再
 * 包含即可消除噪声, 不影响任何已包含的系统头。
 */
#ifndef XDELTA_XD3_WRAP_H
#define XDELTA_XD3_WRAP_H

#undef _POSIX_SOURCE
#include "xdelta3.h"

#endif /* XDELTA_XD3_WRAP_H */
