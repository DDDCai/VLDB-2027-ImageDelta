# xdelta - 传统文件级差量压缩工具 (独立子项目)
#
# 依赖:
#   - glib-2.0 (GAsyncQueue / GThread / GHashTable)
#   - third_party/: xdelta3 3.1.1 的 xdelta3.h + config.h + libxdelta.a
#     (构建产物取自 ~/gproute/server/delta/xdelta, 仅需内存 API;
#      libxdelta.a 依赖 liblzma)
#
# 用法:
#   make            # 生成 bin/xdelta
#   make DEBUG_PRINTF=1
#   make XDELTA_MATCH_THRESHOLD=3 XDELTA_CHAIN_MAX_DEPTH=4 ...

CC = gcc
PROJECT_ROOT = $(abspath ..)

DEBUG_PRINTF ?= 0

# ---- 实验参数 (编译期宏, 见 xdelta.h; 改参数后 make 会自动重编) ----
XDELTA_MATCH_THRESHOLD   ?= 2
XDELTA_FEATURE_BUCKET_MAX ?= 64
XDELTA_CHAIN_MAX_DEPTH   ?= 8
# base 原始字节缓存上限 (字节, 默认 2 GiB)
XDELTA_BASE_CACHE_MAX    ?= 2147483648

# xdelta3 库目录 (含 xdelta3.h / config.h / libxdelta.a)
XDELTA_DIR ?= third_party

CFLAGS = -Wall -Wextra -std=c11 -O3 -D_DEFAULT_SOURCE \
         -I. -I$(XDELTA_DIR) \
         -DPROJECT_ROOT_DIR=\"$(PROJECT_ROOT)\" \
         -DDEBUG_PRINTF=$(DEBUG_PRINTF) \
         -DXDELTA_MATCH_THRESHOLD=$(XDELTA_MATCH_THRESHOLD) \
         -DXDELTA_FEATURE_BUCKET_MAX=$(XDELTA_FEATURE_BUCKET_MAX) \
         -DXDELTA_CHAIN_MAX_DEPTH=$(XDELTA_CHAIN_MAX_DEPTH) \
         -DXDELTA_BASE_CACHE_MAX=$(XDELTA_BASE_CACHE_MAX) \
         $(shell pkg-config --cflags glib-2.0)

LDFLAGS = -L$(XDELTA_DIR) -lxdelta -llzma -lm -lpthread \
          $(shell pkg-config --libs glib-2.0)

BIN_DIR = bin
OBJ_DIR = obj

SRCS = main.c \
       pipeline.c \
       pipe_read.c \
       pipe_odess.c \
       pipe_select.c \
       fea_index.c \
       pipe_search.c \
       pipe_xdelta.c \
       pipe_write.c \
       lru_cache.c \
       xdelta_format.c \
       restore.c \
       exp_stats.c

OBJS = $(SRCS:%.c=$(OBJ_DIR)/%.o)
TARGET = $(BIN_DIR)/xdelta

# 编译配置戳: make 不跟踪 -D 宏变化, 参数改动后需整体重编
BUILD_FLAGS_STAMP = $(OBJ_DIR)/.build_flags

.PHONY: all dirs clean
.DEFAULT_GOAL := all

all: dirs $(TARGET)

dirs:
	@mkdir -p $(OBJ_DIR) $(BIN_DIR)

.PHONY: FORCE
FORCE:

$(BUILD_FLAGS_STAMP): FORCE Makefile xdelta.h | dirs
	@printf '%s\n' '$(DEBUG_PRINTF) $(XDELTA_MATCH_THRESHOLD) $(XDELTA_FEATURE_BUCKET_MAX) $(XDELTA_CHAIN_MAX_DEPTH) $(XDELTA_BASE_CACHE_MAX) $(XDELTA_DIR)' > $@.tmp
	@cmp -s $@.tmp $@ || mv $@.tmp $@
	@rm -f $@.tmp

$(OBJS): $(BUILD_FLAGS_STAMP)

$(OBJ_DIR)/%.o: %.c xdelta.h exp_stats.h | dirs
	$(CC) $(CFLAGS) -c -o $@ $<

$(TARGET): $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)
	@echo "[OK] $(TARGET) built"

clean:
	rm -rf $(OBJ_DIR) $(BIN_DIR)
