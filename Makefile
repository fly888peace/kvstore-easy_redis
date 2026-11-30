# kvstore-lite 构建
#
# 默认构建: 四种存储引擎 + RESP2 协议 + io_uring/mmap 持久化 + 主从同步(TCP 通道)
# 默认依赖: gcc、make、liburing-dev(持久化)
#
# 可选开关:
#   make RDMA=1         追加 RDMA 全量同步通道(需要 rdma-core: libibverbs-dev librdmacm-dev)
#   make MEMPOOL=0      关掉分桶内存池, 退回 glibc malloc(产出 kvstore_nomem)
#   make MALLOC=jemalloc 关内存池 + 链接 jemalloc(产出 kvstore_jemalloc)
#
# eBPF 实时同步是独立目录, 不参与本 Makefile:
#   make -C bpf LIBBPF_BOOTSTRAP=/path/to/libbpf-bootstrap

CC = gcc

# -rdynamic: 保留动态符号表, eBPF uprobe 需要按符号名解析 kvs_write_notify
FLAGS = -I ./src/ -lpthread -luring -rdynamic
SRCS = src/kvstore.c src/kvs_net.c src/kvs_coro.c \
       src/kvs_disk.c src/kvs_array.c src/kvs_rbtree.c src/kvs_hash.c src/kvs_skiptable.c \
       src/kvs_mempool.c src/kvs_crc.c src/kvs_aof.c src/kvs_rdb.c \
       src/kvs_slave.c src/kvs_resp.c src/kvs_config.c src/kvs_log.c src/kvs_rdma.c

TESTFUNC_SRCS = test/test_function.c
TESTBENCH_SRCS = test/test_bench.c
TEST10W_SRCS = test/test_10w.c
TESTHIREDIS_SRCS = test/test_hiredis.c
TESTRDB_SRCS = test/test_rdb.c
TESTAOF_SRCS = test/test_aof.c
TESTSLAVE_SRCS = test/test_slave.c
TESTMEM_SRCS = test/test_mem.c
TESTRDMA_SRCS = test/test_rdma.c
TESTEBPF_SRCS = test/test_ebpf.c

TESTFUNC = test_function
TESTBENCH = test_bench
TEST10W = test_10w
TESTHIREDIS = test_hiredis
TESTRDB = test_rdb
TESTAOF = test_aof
TESTSLAVE = test_slave
TESTMEM = test_mem
TESTRDMA = test_rdma
TESTEBPF = test_ebpf

# ---- RDMA 通道(默认关闭) ----
RDMA ?= 0
ifeq ($(RDMA),1)
  RDMA_FLAGS = -DENABLE_RDMA=1
  RDMA_LIBS  = -libverbs -lrdmacm
else
  RDMA_FLAGS = -DENABLE_RDMA=0
  RDMA_LIBS  =
endif

# ---- 内存分配器三配置(无内存池/内存池/jemalloc 内存对比) ----
# 默认          : 编译期 ENABLE_MEMPOOL=1, 分桶内存池
# MEMPOOL=0     : -DENABLE_MEMPOOL=0 退回 glibc malloc
# MALLOC=jemalloc: 关内存池 + 链接 -ljemalloc
# 三种配置产出不同二进制名(kvstore / kvstore_nomem / kvstore_jemalloc), 便于并存采样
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

CFLAGS = $(MEMPOOL_FLAG) $(RDMA_FLAGS)
LIBS = $(MALLOC_LIBS) $(RDMA_LIBS)

OBJS = $(SRCS:.c=.o)

all: $(TARGET) $(TESTFUNC) $(TESTBENCH) $(TEST10W) $(TESTHIREDIS) $(TESTRDB) $(TESTAOF) $(TESTSLAVE) $(TESTMEM) $(TESTRDMA) $(TESTEBPF)

$(TARGET): $(OBJS)
	$(CC) -o $@ $^ $(FLAGS) $(LIBS)

$(TESTFUNC): $(TESTFUNC_SRCS)
	$(CC) -o $@ $^

$(TESTBENCH): $(TESTBENCH_SRCS)
	$(CC) -o $@ $^ -lpthread

$(TEST10W): $(TEST10W_SRCS)
	$(CC) -O2 -o $@ $^

# ---- 手动单元测试(服务进程由人手动启停, 不用 sh 脚本) ----
# 公共客户端工具头: 网络收发 + RESP2 流水线装载/校验 + "下一步·手动操作"提示
test/test_common.h:
	@test -f $@ || { echo "missing test/test_common.h"; exit 1; }

$(TESTRDB): $(TESTRDB_SRCS) test/test_common.h
	$(CC) -O2 -o $@ $^

$(TESTAOF): $(TESTAOF_SRCS) test/test_common.h
	$(CC) -O2 -o $@ $^

$(TESTSLAVE): $(TESTSLAVE_SRCS) test/test_common.h
	$(CC) -O2 -o $@ $^

$(TESTMEM): $(TESTMEM_SRCS) test/test_common.h
	$(CC) -O2 -o $@ $^ -lpthread

# RDMA 全量同步 / eBPF 实时同步 两个通道专属用例(复用 test_common.h)
$(TESTRDMA): $(TESTRDMA_SRCS) test/test_common.h
	$(CC) -O2 -o $@ $^

$(TESTEBPF): $(TESTEBPF_SRCS) test/test_common.h
	$(CC) -O2 -o $@ $^

# hiredis 客户端测试: 依赖头文件存在才编译(未装 libhiredis-dev 时跳过不报错)
$(TESTHIREDIS): $(TESTHIREDIS_SRCS)
	@if [ -f /usr/local/include/hiredis/hiredis.h ] || [ -f /usr/include/hiredis/hiredis.h ]; then \
		$(CC) -O2 -o $@ $^ -L/usr/local/lib -lhiredis; \
	else \
		echo "hiredis.h not found, skip test_hiredis (apt install libhiredis-dev)"; \
	fi

# -MMD -MP: 生成 .d 依赖文件, 把"这个 .o 依赖哪些 .h"记下来。
# 不加的话 `%.o: %.c` 只看 .c 的时间戳 —— 改了头文件里的宏, 所有 include 它的 .c
# 都不会重编, 二进制里留着旧值, 表现为"改了代码却不生效"。
# 末尾 -include 把生成的 .d 读回来, 让头文件真正参与依赖判断。
# 用 $< 而不是 $^: .d 把若干 .h 追加成了本目标的依赖, 用 $^ 会把这些 .h
# 也当输入传给 gcc, 报 "cannot specify '-o' with '-c' with multiple files"。
%.o: %.c
	$(CC) $(FLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

-include $(OBJS:.o=.d)

# eBPF 实时同步: 独立目录构建(需要 libbpf-bootstrap 源码路径)
bpf:
	@if [ -z "$(LIBBPF_BOOTSTRAP)" ]; then \
		echo "usage: make bpf LIBBPF_BOOTSTRAP=/path/to/libbpf-bootstrap"; \
		exit 1; \
	fi
	$(MAKE) -C bpf LIBBPF_BOOTSTRAP=$(LIBBPF_BOOTSTRAP)

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(TESTFUNC) $(TESTBENCH) $(TEST10W) $(TESTHIREDIS)
	rm -f $(TESTRDB) $(TESTAOF) $(TESTSLAVE) $(TESTMEM) $(TESTRDMA) $(TESTEBPF)
	rm -f kvstore kvstore_nomem kvstore_jemalloc
	rm -f kvstore.aof kvstore.aof.tmp kvstore.rdb kvstore.rdb.tmp
	rm -f mem_report*.html
	-$(MAKE) -C bpf clean

.PHONY: all clean bpf
