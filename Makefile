# kvstore-easy_redis 构建
#
# 当前阶段: 引擎 + 内存池 + RESP2 + 协程网络层 + io_uring/mmap 持久化 + 主从同步
# 依赖: gcc、make、liburing-dev(持久化落盘)

CC = gcc

# -rdynamic: 保留动态符号表(后续 eBPF uprobe 需要按符号名解析)
FLAGS = -I ./src/ -luring -rdynamic

SRCS = src/kvstore.c src/kvs_net.c src/kvs_coro.c src/kvs_resp.c \
       src/kvs_disk.c src/kvs_aof.c src/kvs_rdb.c src/kvs_slave.c \
       src/kvs_array.c src/kvs_rbtree.c src/kvs_hash.c src/kvs_skiptable.c \
       src/kvs_mempool.c src/kvs_crc.c src/kvs_config.c src/kvs_log.c

TARGET = kvstore
OBJS = $(SRCS:.c=.o)

# ---- 内存分配器配置(用于内存对比) ----
#   默认          : 编译期 ENABLE_MEMPOOL=1, 分桶内存池
#   MEMPOOL=0     : -DENABLE_MEMPOOL=0 退回 glibc malloc
#   MALLOC=jemalloc: 关内存池 + 链接 -ljemalloc
# 三种配置产出不同二进制名, 便于并存采样
ifeq ($(MALLOC),jemalloc)
  MEMPOOL_FLAG = -DENABLE_MEMPOOL=0
  MALLOC_LIBS = -ljemalloc
  TARGET = kvstore_jemalloc
else ifeq ($(MEMPOOL),0)
  MEMPOOL_FLAG = -DENABLE_MEMPOOL=0
  MALLOC_LIBS =
  TARGET = kvstore_nomem
else
  MEMPOOL_FLAG =
  MALLOC_LIBS =
  TARGET = kvstore
endif

CFLAGS = $(MEMPOOL_FLAG)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(FLAGS) $(MALLOC_LIBS)

# -MMD -MP: 生成 .d 依赖文件, 把"这个 .o 依赖哪些 .h"记下来。
# 不加的话 `%.o: %.c` 只看 .c 的时间戳 —— 改了头文件里的宏, 所有 include 它的 .c
# 都不会重编, 二进制里留着旧值, 表现为"改了代码却不生效"。
# 末尾 -include 把生成的 .d 读回来, 让头文件真正参与依赖判断。
# 用 $< 而不是 $^: .d 把若干 .h 追加成了本目标的依赖, 用 $^ 会把这些 .h
# 也当输入传给 gcc, 报 "cannot specify '-o' with '-c' with multiple files"。
%.o: %.c
	$(CC) $(FLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJS:.o=.d)

clean:
	rm -f $(OBJS) $(OBJS:.o=.d)
	rm -f kvstore kvstore_nomem kvstore_jemalloc

.PHONY: all clean
