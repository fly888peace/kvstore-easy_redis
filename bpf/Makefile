# SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
#
# eBPF 实时同步探针(kvwrite)构建
#
# 骨架来自 libbpf-bootstrap 的 examples/c/Makefile, 精简掉 vmlinux.h 依赖
# —— 本程序不访问任何内核结构体, 只需要 bpf_helpers 读用户态报文。

OUTPUT := .output
CLANG ?= clang
CC ?= gcc

# libbpf-bootstrap 源码路径(需要其 libbpf/src、bpftool/src 与 vmlinux.h), 由使用方传入:
#   make LIBBPF_BOOTSTRAP=/path/to/libbpf-bootstrap
LIBBPF_BOOTSTRAP ?=
LIBBPF_SRC := $(LIBBPF_BOOTSTRAP)/libbpf/src
BPFTOOL_SRC := $(LIBBPF_BOOTSTRAP)/bpftool/src
LIBBPF_OBJ := $(abspath $(OUTPUT)/libbpf.a)
BPFTOOL_OUTPUT ?= $(abspath $(OUTPUT)/bpftool)
BPFTOOL ?= $(BPFTOOL_OUTPUT)/bootstrap/bpftool

ARCH ?= $(shell uname -m | sed 's/x86_64/x86/' \
			 | sed 's/arm.*/arm/' \
			 | sed 's/aarch64/arm64/' \
			 | sed 's/ppc64le/powerpc/' \
			 | sed 's/mips.*/mips/' \
			 | sed 's/riscv64/riscv/' \
			 | sed 's/loongarch64/loongarch/')

# vmlinux.h: 提供 __u32/__u64 等定宽类型(见 kvwrite.h 里不能用 stdint.h 的说明)
VMLINUX := $(LIBBPF_BOOTSTRAP)/vmlinux.h/include/$(ARCH)/vmlinux.h

# 用 libbpf 自带的 UAPI 头文件, 避免依赖系统安装的(可能缺失或过旧)
INCLUDES := -I$(OUTPUT) -I$(LIBBPF_BOOTSTRAP)/libbpf/include/uapi -I$(dir $(VMLINUX))
CFLAGS := -g -Wall
ALL_LDFLAGS := $(LDFLAGS) $(EXTRA_LDFLAGS)

APPS = kvwrite

# clang 编译 BPF 时, 目标架构相关的系统头文件(asm/types.h 等)需要显式补上
CLANG_BPF_SYS_INCLUDES ?= $(shell $(CLANG) -v -E - </dev/null 2>&1 \
	| sed -n '/<...> search starts here:/,/End of search list./{ s| \(/.*\)|-idirafter \1|p }')

ifeq ($(V),1)
	Q =
	msg =
else
	Q = @
	msg = @printf '  %-8s %s%s\n'					\
		      "$(1)"						\
		      "$(patsubst $(abspath $(OUTPUT))/%,%,$(2))"	\
		      "$(if $(3), $(3))";
	MAKEFLAGS += --no-print-directory
endif

.PHONY: all clean check_bootstrap
check_bootstrap:
	@test -n "$(LIBBPF_BOOTSTRAP)" || { \
		echo "usage: make LIBBPF_BOOTSTRAP=/path/to/libbpf-bootstrap"; exit 1; }

all: check_bootstrap $(APPS)

clean:
	$(call msg,CLEAN)
	$(Q)rm -rf $(OUTPUT) $(APPS)

$(OUTPUT) $(OUTPUT)/libbpf $(BPFTOOL_OUTPUT):
	$(call msg,MKDIR,$@)
	$(Q)mkdir -p $@

# 编译 libbpf 静态库
$(LIBBPF_OBJ): | $(OUTPUT)/libbpf
	$(call msg,LIB,$@)
	$(Q)$(MAKE) -C $(LIBBPF_SRC) BUILD_STATIC_ONLY=1		      \
		    OBJDIR=$(dir $@)/libbpf DESTDIR=$(dir $@)		      \
		    INCLUDEDIR= LIBDIR= UAPIDIR=			      \
		    install

# 编译 bpftool(用于 gen skeleton)
$(BPFTOOL): | $(BPFTOOL_OUTPUT)
	$(call msg,BPFTOOL,$@)
	$(Q)$(MAKE) ARCH= CROSS_COMPILE= OUTPUT=$(BPFTOOL_OUTPUT)/ -C $(BPFTOOL_SRC) bootstrap

# 编译 BPF 字节码: clang -target bpf 产出 .o, 再经 bpftool gen object 规整
$(OUTPUT)/%.bpf.o: %.bpf.c $(wildcard %.h) $(LIBBPF_OBJ) $(VMLINUX) | $(OUTPUT) $(BPFTOOL)
	$(call msg,BPF,$@)
	$(Q)$(CLANG) -g -O2 -target bpf -D__TARGET_ARCH_$(ARCH)		      \
		     $(INCLUDES) $(CLANG_BPF_SYS_INCLUDES)		      \
		     -c $(filter %.c,$^) -o $(patsubst %.bpf.o,%.tmp.bpf.o,$@)
	$(Q)$(BPFTOOL) gen object $@ $(patsubst %.bpf.o,%.tmp.bpf.o,$@)

# 生成 skeleton 头文件(用户态通过它操作 BPF 程序与 map)
$(OUTPUT)/%.skel.h: $(OUTPUT)/%.bpf.o | $(OUTPUT) $(BPFTOOL)
	$(call msg,GEN-SKEL,$@)
	$(Q)$(BPFTOOL) gen skeleton $< > $@

# 用户态程序依赖 skeleton
$(patsubst %,$(OUTPUT)/%.o,$(APPS)): %.o: %.skel.h

$(OUTPUT)/%.o: %.c $(wildcard %.h) | $(OUTPUT)
	$(call msg,CC,$@)
	$(Q)$(CC) $(CFLAGS) $(INCLUDES) -c $(filter %.c,$^) -o $@

$(APPS): %: $(OUTPUT)/%.o $(LIBBPF_OBJ) | $(OUTPUT)
	$(call msg,BINARY,$@)
	$(Q)$(CC) $(CFLAGS) $^ $(ALL_LDFLAGS) -lelf -lz -o $@

# delete failed targets
.DELETE_ON_ERROR:

# keep intermediate (.skel.h, .bpf.o, etc) targets
.SECONDARY:
