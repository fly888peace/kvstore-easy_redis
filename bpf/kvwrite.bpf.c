// SPDX-License-Identifier: GPL-2.0 OR BSD-3-Clause
//
// eBPF 实时同步 —— 内核侧探针
//
// 挂在哪里: kvstore 主节点进程的 kvs_write_notify(msg, len)
// 那个函数的语义就是"数据变更通知点": 进去 = 一条写命令已执行成功、确定要同步。
// 捕获的是"已发生的变更", 不是"客户端发来的请求"。
//
// 为什么不用 socket filter 抓端口:
//   抓到的是客户端请求, 不等于真实变更。被 READONLY 拒绝的、被 SYNCING 拒绝的、
//   DEL 删了 0 个的、协议错误的, 全都会被当成"变更"同步给从库 —— 主从当场分叉。
//
// 注意: eBPF 不能自己发 TCP。数据经 ringbuf 交给用户态 agent 转发(见 kvwrite.c),
// agent 必须跑在主节点机器上 —— 从节点在另一台主机, 读不到这个 ringbuf。

// vmlinux.h 已经包含了内核的 bpf 定义(BPF_REG_*、__MAX_BPF_REG 等枚举),
// 不能再 include <linux/bpf.h> —— 会报枚举重定义。这是 bootstrap 的标准写法。
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

// kvwrite.h 里用的是 __u32/__u64 等类型, 由上面的 vmlinux.h 提供
#include "kvwrite.h"

char LICENSE[] SEC("license") = "Dual BSD/GPL";

// 变更事件通道: 1MB 环形缓冲
struct {
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 1024 * 1024);
} events SEC(".maps");

// 统计map: 单元素数组(不需要 per-CPU, 变更本身是串行的)
struct {
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, uint32_t);
	__type(value, struct kvwrite_stats);
} stats SEC(".maps");


SEC("uprobe")
int BPF_KPROBE(kvwrite_notify, const char *msg, int len)
{
	uint32_t key = 0;
	struct kvwrite_stats *st = bpf_map_lookup_elem(&stats, &key);
	if (!st) return 0;

	if (!msg || len <= 0) return 0;

	struct kvwrite_event *e;
	e = bpf_ringbuf_reserve(&events, sizeof(*e), 0);
	if (!e) {
		// ringbuf 满了。这里必须计数, 绝不能直接 return 0 静默丢弃:
		// 那等于"这条数据变更从同步链路里凭空消失", 主从会悄悄分叉。
		// 计数后 agent 侧能看到 lost 增长并告警。
		st->lost++;
		return 0;
	}

	// !! 长度处理的终极解法 —— 踩坑实录(验证器 "R2 min value is negative" 拒载):
	//   尝试1 三元/if(n<0)n=0: clang 把约束优化掉, r2 回填 pt_regs 原始标量
	//   尝试2 & 0x7fffffff mask: mask 结果只用于比较, 合流后范围丢失
	//   尝试3 asm volatile("+r") 屏障: clang 10 的 BPF 后端直接无视
	//   解法: 把长度写进 ringbuf 事件再 volatile 读回来。
	//   volatile 阻止 clang 前向传播(store 不敢删); 而"从内存 load 的 u32"
	//   经 zext 后验证器天然可证 min=0 —— 这条路不依赖编译器的优化行为,
	//   是数据流层面重新"出生"的一个全新标量。
	*(volatile __u32 *)&e->orig_len = (__u32)len;
	__u32 n = *(volatile __u32 *)&e->orig_len;
	if (n > KVWRITE_MAX_PAYLOAD) n = KVWRITE_MAX_PAYLOAD;

	// 读用户态内存必须用 bpf_probe_read_user(带 _user 后缀)。
	// 用 bpf_probe_read 会按内核地址空间去解这个指针, 读到的是垃圾。
	if (bpf_probe_read_user(e->payload, n, msg) != 0) {
		bpf_ringbuf_discard(e, 0);
		return 0;
	}

	if (n < (__u32)len) st->truncated++;

	// seq 取号: 用"普通读改写"而不是 __sync_fetch_and_add 的返回值。
	// !! 踩坑记录: clang -target bpf 对 "使用原子加返回值" 会生成带返回值的
	// XADD 指令, BPF 后端直接报 "Invalid usage of the XADD return value"
	// 编译崩溃。这里普通 ++ 是安全的: kvstore 是单线程进程, uprobe 串行触发,
	// 同一时刻只有一个执行流在改这个计数器。
	e->seq      = st->captured;
	st->captured++;
	e->len      = (__u32)n;
	e->orig_len = (__u32)len;
	e->pid      = bpf_get_current_pid_tgid() >> 32;

	bpf_ringbuf_submit(e, 0);
	return 0;
}
