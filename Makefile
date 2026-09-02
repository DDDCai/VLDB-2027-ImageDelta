CC = gcc
# libjpeg-turbo 统一固定使用 SIMD 版 (不受 USE_SIMD 控制, 恒为加速版)
JPEG_TURBO_DIR = libjpeg-turbo-1.5.2/install-simd
CFLAGS = -Wall -Wextra -std=c11 -O3 -mpopcnt -D_DEFAULT_SOURCE -Iinclude -I$(JPEG_TURBO_DIR)/include $(shell pkg-config --cflags glib-2.0) -MMD -MP
LDFLAGS = -L$(JPEG_TURBO_DIR)/lib -Wl,-rpath,'$$ORIGIN/../$(JPEG_TURBO_DIR)/lib' -ljpeg -lz -lm -lzstd $(shell pkg-config --libs glib-2.0)

PROJECT_ROOT ?= $(shell pwd)

# ============================================================
#  总方法开关 (替代原来的 FEATURE_METHOD / DIFF_METHOD / COMPRESS_METHOD)
#  可选值:
#    3  = METHOD_IMDEDUP          (DCT块去重 + zstd)
#    10 = METHOD_COMPASS          (旋转/翻转自适应: 特征投票检测变换,
#                                  再走 adaptive 双路径 DCT_SUB/SIGNED_QUANT)
#  注意: ID 编号与历史版本一致, 其余旧实验方法已删除。
# ============================================================
METHOD ?= 10

# 特征提取参数
QUANT_DIV ?= 1
FEATURE_WIN_SIZE ?= 64
SEARCH_MATCH_THRESHOLD ?= 2
# 每张图提取的特征个数 (1..16, 见 image_dedup.h 注释; 改变后需重跑压缩)
NUM_FEATURES ?= 8

# 差量链最大层数 M (§7.7): 未压缩 = 第 1 层, 以第 n 层为 base = 第 n+1 层;
# 第 M 层的图不入特征索引 (不允许再被当作 base)
CHAIN_MAX_DEPTH ?= 8

# 选择性差量参数
SELECTIVE_THRESHOLD_FACTOR ?= 1
SELECTIVE_ENTROPY_THRESHOLD ?= 0.1 # useless
SELECTIVE_SUBGRID_SIZE ?= 32
DELTA_QUANT_DIV ?= 10

# 特征窗口计算并行化 (OpenMP, 按窗口列并行; 0=关闭, 1=开启)
USE_OPENMP ?= 0

# OpenMP 线程数 (编译期宏, 经 -DCOMPASS_NTHREADS 传入; 0=不干预, 用 OpenMP 默认)
COMPASS_NTHREADS ?= 16

# 特征计算 SIMD 加速 (统一开关: 0=全部标量 1=启用 SIMD 路径)
# 编译进 AVX512 版本, 运行时检测 CPU, 不支持自动回退标量
USE_SIMD ?= 1

# Debug 开关
DEBUG_DIFF_DISTRIBUTION ?= 0
DEBUG_SECTION_SIZE ?= 0
DEBUG_PRINTF ?= 0

CFLAGS += -DMETHOD=$(METHOD) \
            -DDEBUG_DIFF_DISTRIBUTION=$(DEBUG_DIFF_DISTRIBUTION) \
            -DDEBUG_SECTION_SIZE=$(DEBUG_SECTION_SIZE) \
            -DDEBUG_PRINTF=$(DEBUG_PRINTF) \
            -DSELECTIVE_THRESHOLD_FACTOR=$(SELECTIVE_THRESHOLD_FACTOR) \
            -DSELECTIVE_ENTROPY_THRESHOLD=$(SELECTIVE_ENTROPY_THRESHOLD) \
            -DSELECTIVE_SUBGRID_SIZE=$(SELECTIVE_SUBGRID_SIZE) \
            -DDELTA_QUANT_DIV=$(DELTA_QUANT_DIV) \
            -DQUANT_DIV=$(QUANT_DIV) \
            -DFEATURE_WIN_SIZE=$(FEATURE_WIN_SIZE) \
            -DSEARCH_MATCH_THRESHOLD=$(SEARCH_MATCH_THRESHOLD) \
            -DNUM_FEATURES=$(NUM_FEATURES) \
            -DCHAIN_MAX_DEPTH=$(CHAIN_MAX_DEPTH) \
            -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" $(if $(ITEM_TABLE_MAX_MEMORY),-DITEM_TABLE_MAX_MEMORY=$(ITEM_TABLE_MAX_MEMORY))

ifeq ($(USE_OPENMP),1)
CFLAGS += -fopenmp -DCOMPASS_NTHREADS=$(COMPASS_NTHREADS)
LDFLAGS += -fopenmp
endif

# USE_SIMD 仅控制项目自身特征计算的 SIMD 路径 (libjpeg 恒使用 SIMD 版)
ifeq ($(USE_SIMD),1)
CFLAGS += -DFEATURE_SIMD=1
endif

SRC_DIR = src
OBJ_DIR = obj
BIN_DIR = bin

SRCS = $(SRC_DIR)/main.c \
       $(SRC_DIR)/method_registry.c \
       $(SRC_DIR)/pipeline.c \
       $(SRC_DIR)/pipe_read.c \
       $(SRC_DIR)/pipe_decode.c \
       $(SRC_DIR)/pipe_feature.c \
       $(SRC_DIR)/pipe_select.c \
       $(SRC_DIR)/pipe_search.c \
       $(SRC_DIR)/search/search_item_table.c \
       $(SRC_DIR)/search/search_index.c \
       $(SRC_DIR)/search/search_reload.c \
       $(SRC_DIR)/search/search_transform.c \
       $(SRC_DIR)/pipe_diff.c \
       $(SRC_DIR)/pipe_compress.c \
       $(SRC_DIR)/pipe_write.c \
       $(SRC_DIR)/restore.c \
       $(SRC_DIR)/common/image.c \
       $(SRC_DIR)/common/image_utils.c \
       $(SRC_DIR)/common/utils.c \
       $(SRC_DIR)/common/exp_stats.c \
       $(SRC_DIR)/common/selective_common.c \
       $(SRC_DIR)/feature/feature_common.c \
       $(SRC_DIR)/feature/feature_window.c \
       $(SRC_DIR)/feature/feature_imdedup.c \
       $(SRC_DIR)/diff/diff_common.c \
       $(SRC_DIR)/diff/diff_selective.c \
       $(SRC_DIR)/diff/diff_adaptive.c \
       $(SRC_DIR)/diff/diff_imdedup.c \
       $(SRC_DIR)/diff/diff_compass.c \
       $(SRC_DIR)/compress/compress_common.c \
       $(SRC_DIR)/compress/compress_format.c \
       $(SRC_DIR)/compress/compress_imdedup.c \
       $(SRC_DIR)/compress/compress_adaptive.c \
       $(SRC_DIR)/restore/restore_common.c \
       $(SRC_DIR)/restore/restore_imdedup.c \
       $(SRC_DIR)/restore/restore_adaptive.c \
       $(SRC_DIR)/restore/restore_compass.c

OBJS = $(patsubst $(SRC_DIR)/%.c, $(OBJ_DIR)/%.o, $(SRCS))
TARGET = $(BIN_DIR)/image_dedup

# 注: IQA 工具由 iqa/iqa.sh 负责编译, 不在此 Makefile 构建

.PHONY: all clean clangd iqa
all: dirs $(TARGET)

# 显式拦截: 避免命中 make 内置的 "%: %.sh" 隐式规则
iqa:
	@echo "IQA 工具请使用 iqa/iqa.sh 编译 (例如: bash iqa.sh -i <dir> -o <dir> -m psnr)"
	@exit 1

dirs:
	mkdir -p $(OBJ_DIR) $(BIN_DIR) $(OBJ_DIR)/diff $(OBJ_DIR)/compress $(OBJ_DIR)/feature $(OBJ_DIR)/restore $(OBJ_DIR)/common $(OBJ_DIR)/search

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

$(OBJ_DIR)/%.o: $(SRC_DIR)/%.c
	$(CC) $(CFLAGS) -c -o $@ $<

# 引入头文件依赖 (由 -MMD -MP 生成 .d 文件), 改头文件时自动重编译依赖源文件
-include $(OBJS:.o=.d)

# 从当前 CFLAGS 生成 clangd 配置文件 (.clangd), 使用绝对路径
clangd:
	@{ \
	  echo "CompileFlags:"; \
	  echo "  Add:"; \
	  echo "    - -x"; \
	  echo "    - c"; \
	  echo "    - -Wall"; \
	  echo "    - -Wextra"; \
	  echo "    - -std=c11"; \
	  echo "    - -O3"; \
	  echo "    - -D_DEFAULT_SOURCE"; \
	  echo "    - -I$(PROJECT_ROOT)/include"; \
	  echo "    - -I$(PROJECT_ROOT)/$(JPEG_TURBO_DIR)/include"; \
	  pkg-config --cflags glib-2.0 2>/dev/null | tr ' ' '\n' | while read -r flag; do \
	    [ -n "$$flag" ] && echo "    - $$flag"; \
	  done; \
	  echo "    - -DMETHOD=$(METHOD)"; \
	  echo "    - -DDEBUG_DIFF_DISTRIBUTION=$(DEBUG_DIFF_DISTRIBUTION)"; \
	  echo "    - -DDEBUG_SECTION_SIZE=$(DEBUG_SECTION_SIZE)"; \
	  echo "    - -DDEBUG_PRINTF=$(DEBUG_PRINTF)"; \
	  echo "    - -DSELECTIVE_THRESHOLD_FACTOR=$(SELECTIVE_THRESHOLD_FACTOR)"; \
	  echo "    - -DSELECTIVE_ENTROPY_THRESHOLD=$(SELECTIVE_ENTROPY_THRESHOLD)"; \
	  echo "    - -DSELECTIVE_SUBGRID_SIZE=$(SELECTIVE_SUBGRID_SIZE)"; \
	  echo "    - -DDELTA_QUANT_DIV=$(DELTA_QUANT_DIV)"; \
	  echo "    - -DQUANT_DIV=$(QUANT_DIV)"; \
	  echo "    - -DFEATURE_WIN_SIZE=$(FEATURE_WIN_SIZE)"; \
	  echo "    - -DSEARCH_MATCH_THRESHOLD=$(SEARCH_MATCH_THRESHOLD)"; \
	  echo "    - -DNUM_FEATURES=$(NUM_FEATURES)"; \
	  echo "    - -DCHAIN_MAX_DEPTH=$(CHAIN_MAX_DEPTH)"; \
	  echo "    - -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\""; \
	  echo "    - -DCOMPASS_NTHREADS=$(COMPASS_NTHREADS)"; \
	} > .clangd

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
