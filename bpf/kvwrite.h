#ifndef __KVWRITE_H__
#define __KVWRITE_H__

// eBPF 实时同步: 内核侧探针与用户态 agent 共用的事件结构
//
// 数据流:
//   kvstore(master) --uprobe--> [本 BPF 程序] --ringbuf--> kvs_ebpf_agent --> kvstore(slave)
//
// 类型来源: 本头文件刻意不 include 任何东西 —— BPF 侧与用户态的类型来源不同
// (BPF 侧来自 vmlinux.h, 用户态来自 <linux/types.h>), 由调用方先 include 再引本文件。
//
// 不能用 <stdint.h>: clang -target bpf 编译时会去 /usr/include 拿 glibc 的
// stdint.h, 而 features.h 判定出 32 位环境去找 gnu/stubs-32.h, 直接报错。
// 这是踩过的坑, 不要改回去。
#define KVWRITE_MAX_PAYLOAD	4096

struct kvwrite_event {
	// 单调递增序号。agent 侧据此检测丢件:
	// 若收到 seq=100 后直接来了 seq=103, 说明 101/102 在内核侧就没进 ringbuf。
	// 没有它, "主从数据对不上"会变成无法定位的玄学问题。
	__u64 seq;

	__u32 len;       // 本事件携带的报文字节数
	__u32 orig_len;  // 原始报文长度(> len 表示被截断)
	__u32 pid;       // 触发变更的进程 pid
	__u8  payload[KVWRITE_MAX_PAYLOAD];
};

// 统计: 必须把"丢了多少"显式暴露出来。
// 静默丢弃是最糟的失败模式 —— 主从数据悄悄分叉, 没人知道。
struct kvwrite_stats {
	__u64 captured;   // 捕获到的数据变更数
	__u64 lost;       // ringbuf reserve 失败的条数(= 丢掉的变更数)
	__u64 truncated;  // 超过单条上限被截断的条数
};

#endif
