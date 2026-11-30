// SPDX-License-Identifier: (LGPL-2.1 OR BSD-2-Clause)
//
// kvs_ebpf_agent —— eBPF 实时同步的用户态转发进程
//
// 职责: 读内核 ringbuf 里捕获到的数据变更, 转发给从节点。
//
// 为什么必须有一个独立进程(而不是让 kvstore 自己读 ringbuf):
//   1. eBPF 程序跑在主节点的内核里, ringbuf 是主节点本机的内核对象 ——
//      从节点在另一台主机上, 根本读不到。所以转发进程必须待在主节点机器。
//   2. 独立进程意味着 kvstore 业务代码零改动(只多了一个通知点函数),
//      eBPF 是"外挂探针", 不是侵入式改造 —— 这也是 eBPF 的价值所在。
//
// 运行: sudo ./kvwrite /path/to/kvstore <slave-ip> <slave-port>

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

// kvwrite.h 用 __u32/__u64 等类型, 用户态由 <linux/types.h> 提供
// (不能用 <stdint.h>: 那会让 BPF 侧编译失败, 见 kvwrite.h 里的说明)
#include <linux/types.h>

#include <bpf/libbpf.h>
#include <bpf/bpf.h>

#include "kvwrite.h"
#include "kvwrite.skel.h"

// 与从节点的握手报文。
// !! 必须与 src/kvs_slave.h 的 SYNC_STREAM_MSG 字节级一致 !!
// 作用: 告诉从节点"这条连接上的写命令视同主节点同步来的, 放行",
// 否则从节点的只读闸门会把 agent 转发的写命令全拒掉(-ERR READONLY)。
// 注意 $10: "SYNCSTREAM" 是 10 个字符, 写成 $11 会导致报文错位被拒。
#define AGENT_HELLO		"*1\r\n$10\r\nSYNCSTREAM\r\n"
#define AGENT_HELLO_LEN	21

// 统计打印间隔(秒)
#define STATS_INTERVAL_SEC	5

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) { (void)sig; g_stop = 1; }

// 转发上下文
struct fwd_ctx {
	int      fd;          // 到从节点的连接
	uint64_t forwarded;   // 已转发条数
	uint64_t last_seq;    // 上一条 seq(用于丢件检测)
	int      have_last;
	uint64_t gaps;        // seq 不连续次数
	uint64_t truncated;   // 被截断的条数
	uint64_t send_err;    // 转发发送失败次数
};

static int libbpf_print_fn(enum libbpf_print_level level, const char *format, va_list args)
{
	// 屏蔽 debug 级噪音, 只留 warn/error(避免热路径刷屏拖慢捕获)
	if (level == LIBBPF_DEBUG) return 0;
	return vfprintf(stderr, format, args);
}

// ringbuf 回调: 每收到一条变更事件就转发给从节点
static int handle_event(void *ctx, void *data, size_t size)
{
	struct fwd_ctx *c = (struct fwd_ctx *)ctx;
	struct kvwrite_event *e = (struct kvwrite_event *)data;
	(void)size;

	// 丢件检测: seq 由内核侧严格递增, 不连续 = 中间有事件没进 ringbuf
	if (c->have_last && e->seq != c->last_seq + 1) {
		c->gaps++;
		fprintf(stderr, "[WARN] seq gap: got %llu, expect %llu (missing %llu)\n",
			(unsigned long long)e->seq,
			(unsigned long long)(c->last_seq + 1),
			(unsigned long long)(e->seq - c->last_seq - 1));
	}
	c->last_seq = e->seq;
	c->have_last = 1;
	if (e->orig_len > e->len) c->truncated++;

	if (c->fd >= 0 && e->len > 0) {
		int sent = 0;
		while (sent < (int)e->len) {
			int n = (int)send(c->fd, e->payload + sent, e->len - sent, MSG_NOSIGNAL);
			if (n <= 0) {
				c->send_err++;
				fprintf(stderr, "[ERROR] forward send failed (errno=%d)\n", errno);
				break;
			}
			sent += n;
		}
	}
	c->forwarded++;
	return 0;
}

// 打印统计: 内核侧捕获数 vs 本地转发数, 两者必须对得上
static void print_stats(struct kvwrite_bpf *skel, struct fwd_ctx *c)
{
	uint32_t key = 0;
	struct kvwrite_stats st;
	int fd = bpf_map__fd(skel->maps.stats);

	if (fd < 0) return;
	if (bpf_map_lookup_elem(fd, &key, &st) != 0) return;

	printf("[STAT] captured=%llu lost=%llu truncated=%llu | forwarded=%llu gaps=%llu send_err=%llu\n",
		(unsigned long long)st.captured,
		(unsigned long long)st.lost,
		(unsigned long long)st.truncated,
		(unsigned long long)c->forwarded,
		(unsigned long long)c->gaps,
		(unsigned long long)c->send_err);
	fflush(stdout);

	// 内核侧 reserve 失败 = 变更在源头就丢了, 从节点必然不一致。
	// 这是"不静默失败"的最后一环: 必须让运维看见。
	if (st.lost > 0) {
		fprintf(stderr,
			"[WARN] ringbuf 丢件 %llu 条! 从节点可能已与主节点不一致, 需重新全量同步\n",
			(unsigned long long)st.lost);
	}
}

int main(int argc, char **argv)
{
	struct kvwrite_bpf *skel = NULL;
	struct ring_buffer *rb = NULL;
	struct fwd_ctx ctx;
	int slave_fd = -1;
	int err = 0;

	memset(&ctx, 0, sizeof(ctx));
	ctx.fd = -1;

	if (argc != 4) {
		fprintf(stderr, "Usage: sudo %s <kvstore-binary> <slave-ip> <slave-port>\n", argv[0]);
		return 1;
	}
	const char *binary     = argv[1];   // 被挂 uprobe 的 kvstore 二进制绝对路径
	const char *slave_ip   = argv[2];
	int         slave_port = atoi(argv[3]);

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	libbpf_set_print(libbpf_print_fn);

	// BPF 加载需要锁定内存(旧内核); 5.11+ 走 cgroup 计费, 设了也无害
	struct rlimit rlim = { RLIM_INFINITY, RLIM_INFINITY };
	setrlimit(RLIMIT_MEMLOCK, &rlim);

	// ---- 1. 连从节点并发握手 ----
	slave_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (slave_fd < 0) {
		fprintf(stderr, "socket failed: %s\n", strerror(errno));
		return 1;
	}

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(slave_port);
	if (inet_pton(AF_INET, slave_ip, &addr.sin_addr) <= 0) {
		fprintf(stderr, "bad slave ip: %s\n", slave_ip);
		close(slave_fd);
		return 1;
	}

	if (connect(slave_fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "connect slave %s:%d failed: %s\n",
			slave_ip, slave_port, strerror(errno));
		close(slave_fd);
		return 1;
	}

	// 关 Nagle: 增量是慢速小命令流, 攒包会引入额外延迟
	int one = 1;
	setsockopt(slave_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

	if (send(slave_fd, AGENT_HELLO, AGENT_HELLO_LEN, 0) != AGENT_HELLO_LEN) {
		fprintf(stderr, "send hello to slave failed: %s\n", strerror(errno));
		close(slave_fd);
		return 1;
	}
	ctx.fd = slave_fd;
	printf("agent: connected to slave %s:%d (stream mode)\n", slave_ip, slave_port);

	// ---- 2. 打开并加载 BPF 程序 ----
	skel = kvwrite_bpf__open();
	if (!skel) {
		fprintf(stderr, "failed to open BPF skeleton\n");
		err = 1;
		goto cleanup;
	}

	err = kvwrite_bpf__load(skel);
	if (err) {
		fprintf(stderr, "failed to load and verify BPF skeleton: %d\n", err);
		goto cleanup;
	}

	// ---- 3. 挂 uprobe ----
	LIBBPF_OPTS(bpf_uprobe_opts, uprobe_opts);
	uprobe_opts.func_name = "kvs_write_notify";   // 数据变更通知点
	uprobe_opts.retprobe  = false;

	// pid = -1: 挂到"任意进程"(包括未来启动的)只要它用这个二进制。
	// 这样 agent 可以先启动、kvstore 后启动, 顺序不敏感。
	skel->links.kvwrite_notify = bpf_program__attach_uprobe_opts(
		skel->progs.kvwrite_notify, -1, binary, 0, &uprobe_opts);
	if (!skel->links.kvwrite_notify) {
		err = -errno;
		fprintf(stderr, "failed to attach uprobe on %s:kvs_write_notify (errno=%d)\n",
			binary, errno);
		fprintf(stderr, "  检查: 1) 二进制是否被 strip  2) 符号名是否拼对  3) 是否用 sudo 运行\n");
		goto cleanup;
	}
	printf("agent: uprobe attached on %s:kvs_write_notify, forwarding realtime changes\n",
		binary);

	// ---- 4. ringbuf 轮询转发 ----
	rb = ring_buffer__new(bpf_map__fd(skel->maps.events), handle_event, &ctx, NULL);
	if (!rb) {
		fprintf(stderr, "failed to create ring buffer\n");
		err = 1;
		goto cleanup;
	}

	time_t last = time(NULL);
	while (!g_stop) {
		int r = ring_buffer__poll(rb, 200);   // 200ms 一轮, 便于响应信号
		if (r < 0 && r != -EINTR) {
			fprintf(stderr, "ring_buffer__poll error: %d\n", r);
			break;
		}
		time_t now = time(NULL);
		if (now - last >= STATS_INTERVAL_SEC) {
			print_stats(skel, &ctx);
			last = now;
		}
	}

	printf("\nagent: stopping, final stats:\n");
	print_stats(skel, &ctx);

cleanup:
	// 顺序: 先停 ringbuf 消费, 再销毁 skeleton(其内部会 detach uprobe), 最后关 socket
	if (rb) ring_buffer__free(rb);
	if (skel) kvwrite_bpf__destroy(skel);
	if (slave_fd >= 0) close(slave_fd);
	return err < 0 ? 1 : err;
}
