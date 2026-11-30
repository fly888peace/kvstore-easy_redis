// eventfd / TCP_KEEPIDLE 等需要 _GNU_SOURCE, 必须在任何 include 之前定义
#define _GNU_SOURCE
#include "kvs_slave.h"
#include "kvs_resp.h"
#include "kvstore.h"

#if ENABLE_SLAVE

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>

#include "kvs_coro.h"

#include <netinet/tcp.h>
#include <errno.h>
#include <sys/eventfd.h>


// 法医统计用: hash 引擎全局实例(定义在 kvs_hash.c)
// 全量同步后打印条目数, 与 master dumped 数对比, 区分"接收/执行阶段丢"与"后续内存腐坏"
#if ENABLE_HASH
extern kvs_hash_t global_hash;
#endif


// ==================== 全局状态 ====================

// 主节点侧: slave 连接列表
static int slave_fds[MAX_SLAVES];
static int slave_count = 0;

// 从节点侧: 角色标志、命令来源标志、主节点连接 fd
static int kvs_slave_enabled = 0;
static int kvs_slave_executing = 0;
static int kvs_slave_master_fd = -1;


// ==================== 增量转发队列(常态) + 专用写协程 ====================
//
// 历史: 最初只在全量同步期间用 backlog 暂存(dump 流与增量流交错的防线),
// 双机实测暴露问题后队列升级为常态:
//   若让 master 上每个客户端协程各自向同一个 slave fd 直接 send 转发,
//   fd 发送缓冲满(EAGAIN)时多个协程会同时挂在该 fd 的写事件上 ——
//   等待/唤醒互相干扰: 轻则事件登记错乱让协程永久挂起(客户端 60s 超时),
//   重则同一 fd 被并发写导致命令流字节交错。
//
// 方案(Redis replication backlog + 独立写协程思路): propagate 只做入队(拷贝),
// 由唯一的 slave_writer 协程消费队列并 send —— 任何时刻至多一个协程
// 在写该 fd, 客户端协程永不因转发而挂起。
// 全量同步期间(s_syncing=1)写协程不动任何 slave fd(dump 协程正在写同一批 fd),
// s_syncing 清 0 后按序补发 —— 原 backlog 的语义完整保留。

static int s_syncing = 0;          // 1 = 有一个从节点正在做全量同步

struct pend_node {
	struct pend_node *next;
	int len;
	char data[];                   // RESP 命令原文(柔性数组)
};
static struct pend_node *s_pend_head = NULL;
static struct pend_node *s_pend_tail = NULL;
static long s_pend_bytes = 0;      // 队列积压字节数(有界, 防 OOM)

// 积压上限: 超过说明从节点消费速度彻底跟不上, 与其无限堆内存,
// 不如断开全部从节点让它们重新全量同步(Redis client-output-buffer-limit 同款取舍)
// 5w 条 HSET 约 2.5MB, 64MB 余量充足
#define KVS_SLAVE_QMAX_BYTES  (64 * 1024 * 1024)

// 暂存一条命令(拷贝一份, 调用方缓冲可立即复用/释放)
// 返回 0 成功, -1 队列超限(调用方应断开所有 slave 触发重同步)
static int pend_push(const char *msg, int len) {
	if (s_pend_bytes > KVS_SLAVE_QMAX_BYTES) {
		LOG_WARN("slave: backlog overflow %ld bytes, drop all slaves for resync", s_pend_bytes);
		return -1;
	}
	struct pend_node *n = (struct pend_node *)malloc(sizeof(struct pend_node) + len);
	if (!n) {
		LOG_WARN("slave: backlog alloc failed, drop %d bytes", len);
		return 0;   // 内存耗尽: 丢一条打告警(与旧版 send 失败同级容错)
	}
	memcpy(n->data, msg, len);
	n->len = len;
	n->next = NULL;
	if (s_pend_tail) s_pend_tail->next = n;
	else              s_pend_head = n;
	s_pend_tail = n;
	s_pend_bytes += len;
	return 0;
}

// 丢弃全部积压(所有从节点断开时调用, 防滞留)
static void pend_drop_all(void) {
	while (s_pend_head) {
		struct pend_node *cur = s_pend_head;
		s_pend_head = cur->next;
		free(cur);
	}
	s_pend_tail = NULL;
	s_pend_bytes = 0;
}


// ==================== 主节点侧 ====================

// 探测一个 slave 连接是否还活着。
//
// 为什么必须有这个主动探测(而不是只靠 send 失败 / TCP keepalive):
//   1. 从节点"正常退出"会发 FIN, 但从节点的增量是"主节点单向往外发",
//      主节点从不 recv 这些 fd —— 内核对端关闭这件事主节点无从感知;
//   2. TCP keepalive 只对"静默断连"(拔网线/断电)有意义,
//      对已经收到 FIN 的连接不再探测, 所以 keepalive 兜不住正常退出;
//   3. 结果: slave 反复重启, master 的槽位与 fd 会一轮一轮累积
//      (实测 3 轮 RDMA 同步后多出 3 个 socket fd)。
//
// 用 MSG_PEEK|MSG_DONTWAIT 只看不取(不消费数据)。
// !! MSG_DONTWAIT 必须真正生效: slave fd 上正常不会有可读数据(从节点只收不发),
//    若这里把协程挂到该 fd 的"可读"上等, 写协程就再也回不来(队列里的增量永远发不出去)。
//    kvs_co_recv 对 MSG_DONTWAIT 的处理是"EAGAIN 立即返回, 绝不让出 CPU"。
// 返回 1 活着, 0 已死
static int slave_fd_alive(int fd) {
	char b;
	int n = (int)kvs_co_recv(fd, &b, 1, MSG_PEEK | MSG_DONTWAIT);
	if (n == 0) return 0;                                        // 收到 FIN: 对端已关闭
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;   // 暂无数据: 连接正常
		return 0;                                               // ECONNRESET 等: 已死
	}
	return 1;   // 有数据(从节点本不该发数据, 但连接是活的)
}

// 清理掉所有已经死掉的 slave 连接(close fd + 从列表移除)
static void slave_reap_dead(void) {
	int i = 0;
	while (i < slave_count) {
		if (!slave_fd_alive(slave_fds[i])) {
			// remove 内部做"末尾补位 + close", 当前索引会被新元素占据,
			// 所以移除后不能前进 i
			kvs_slave_remove_fd(slave_fds[i]);
		} else {
			i++;
		}
	}
}

// 唯一的转发写协程: 消费发送队列, 广播给所有在线 slave。
// 因为"唯一", 任何时刻至多一个协程在写 slave fd、等它的可写事件,
// 不会出现多个协程争抢同一 fd 写事件的互相干扰。
//
// 空闲等待用 eventfd: 阻塞在 kvs_co_read(wake_fd) 上(无计数时让出 CPU),
// 入队方 write 一个计数唤醒它。
// !! 不能改成"睡一会儿再轮询队列": 单线程调度器下轮询会空转独占 CPU,
//    所有客户端协程被饿死(表现为 CPU 100%、客户端超时)。
static int s_writer_started = 0;
static int s_wake_fd = -1;         // eventfd: 唤醒写协程(读写同一 fd)

// 唤醒写协程: eventfd 计数 +1。
// 这里刻意用裸 write 而不是 kvs_co_write: eventfd 以 EFD_NONBLOCK 创建,
// 计数远未到溢出, write 不会阻塞也不会让出 CPU —— 唤醒方(客户端协程 /
// 全量同步协程)只往里扔一个计数就返回, 事件由内核投递给写协程等的那次 EPOLLIN。
static void writer_wake(void) {
	if (s_wake_fd < 0) return;

	uint64_t one = 1;
	ssize_t n = write(s_wake_fd, &one, sizeof(one));
	(void)n;
}

static void slave_writer(void *arg) {
	(void)arg;
	uint64_t val;
	while (1) {
		// 等唤醒(协程 read: 无计数时让出 CPU)。
		// 唤醒点: propagate 入队后 / handle_sync 全量结束交棒时
		ssize_t n = kvs_co_read(s_wake_fd, &val, sizeof(val));
		(void)n;   // 读出计数并清零

		// drain 队列。syncing 期间不碰任何 slave fd(dump 协程在写),
		// 回去等 handle_sync 交棒时的再唤醒
		while (!s_syncing && s_pend_head) {
			// pop 一条。send 可能 yield: 期间 propagate 在其他协程里只往
			// 尾部追加, 头部消费/尾部追加互不干扰(单线程协程模型)
			struct pend_node *cur = s_pend_head;
			s_pend_head = cur->next;
			if (!s_pend_head) s_pend_tail = NULL;
			s_pend_bytes -= cur->len;

			// 广播; 先 PEEK 探测再 send: 对端已发 FIN 时内核对 send 仍可能
			// 先接受少量数据(假成功), 主动探测能立刻发现并回收
			int i = 0;
			while (i < slave_count) {
				int fd = slave_fds[i];
				int alive = slave_fd_alive(fd);
				int ret = alive ? (int)kvs_co_send(fd, cur->data, (size_t)cur->len, MSG_NOSIGNAL) : -1;
				if (ret < 0) {
					kvs_slave_remove_fd(fd);
				} else {
					i++;
				}
			}
			free(cur);
		}
	}
}

int kvs_slave_add_fd(int fd) {
	// 先清死连接: 否则反复重启从节点会把 MAX_SLAVES 个槽位慢慢占满
	slave_reap_dead();

	if (slave_count >= MAX_SLAVES) {
		LOG_WARN("slave: list full, reject fd=%d", fd);
		return -1;
	}
	slave_fds[slave_count++] = fd;

	// 首个从节点上线: 建唤醒管道 + 启动常驻转发写协程(此后进程生命周期内不退出)
	// 在协程上下文里 create 是安全的 —— 与 kvs_net.c 的 accept 循环同款用法
	if (!s_writer_started) {
		s_wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
		if (s_wake_fd >= 0) {
			if (kvs_co_create(slave_writer, NULL) == 0) {
				s_writer_started = 1;
				LOG_INFO("slave: writer coroutine started (wake fd=%d)", s_wake_fd);
			} else {
				LOG_ERROR("slave: create writer coroutine failed");
				close(s_wake_fd);
				s_wake_fd = -1;
			}
		}
	}

	LOG_INFO("slave: connected fd=%d, total=%d", fd, slave_count);
	return 0;
}

int kvs_slave_remove_fd(int fd) {
	int i;
	for (i = 0; i < slave_count; i++) {
		if (slave_fds[i] == fd) {
			// 末尾元素补位, 保持数组紧凑
			slave_fds[i] = slave_fds[slave_count - 1];
			slave_count--;
			// 关闭 fd: 所有调用点(propagate/pend_flush 的 send 失败)都是连接已死,
			// 不关则 fd 泄漏。SYNC 连接的 close 责任也在这里
			// (kvs_net.c 的 server_reader 在 handle_sync 后不再 close, 见其注释)
			kvs_co_close(fd);
			LOG_INFO("slave: disconnected fd=%d, total=%d", fd, slave_count);
			// 最后一个从节点也走了: 丢弃积压(下个从节点重连后做的是全量
			// dump, 快照已含这些数据; 留着只会白发一遍 + 白占内存)
			if (slave_count == 0) pend_drop_all();
			return 0;
		}
	}
	return -1;
}

// 给 fd 开 TCP keepalive(问题②⑥): 静默断连(拔网线/断电, 无 FIN/RST)的 slave
// 原来只能靠下一条写命令 send 失败才被发现, 空闲 master 上槽位永久泄漏。
// keepalive 探测失败由内核把 fd 标记为错误, 配合写失败路径完成清理。
static void slave_set_keepalive(int fd) {
	int on = 1;
	// 15s 空闲后每 5s 探测, 3 次失败判死 => 最迟 30s 回收"静默断连"的连接。
	// (原来是 60/10/3, 最迟 90s; 缩短是因为槽位只有 MAX_SLAVES=8 个,
	//  滞留窗口越小越不容易被占满。主动 PEEK 探测已覆盖"正常退出"场景)
	int idle = 15, intvl = 5, cnt = 3;
	setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE,  &idle,  sizeof(idle));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
	setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT,   &cnt,   sizeof(cnt));
}

// 全量同步: 序列化复用 resp_dump_engines(String→SET / Hash→HSET / ZSet→ZADD)
// 与 AOF rewrite 同一份代码, 但写出器不同: 同步走裸 RESP 流(socket 按流解析),
// AOF rewrite 走帧化+CRC(文件需逐条校验)
void kvs_slave_handle_sync(int fd) {

	if (kvs_slave_add_fd(fd) != 0) {
		kvs_co_close(fd);
		return;
	}
	slave_set_keepalive(fd);

	// 问题①: 同步期间写命令不再直接 propagate(会与 dump 流交错 + 遍历 UAF),
	// 改为暂存 backlog 队列, SYNC_DONE 之后按序补发
	s_syncing = 1;

	// 全量(已有数据)走哪条通道: sync-mode rdma 走 RDMA, 否则走已验证的 TCP 基线。
	// 无论走哪条, 这个 TCP fd 都留在 slave 列表里 ——
	//   RDMA 只负责搬全量, 后续的实时增量转发仍然走这条 TCP。
	int dumped = -1;
	int via_rdma = 0;

#if ENABLE_RDMA
	if (g_config.sync_mode == KVS_SYNC_RDMA) {
		dumped = kvs_rdma_master_serve(g_config.ip, g_config.rdma_port);
		if (dumped >= 0) {
			via_rdma = 1;   // 分片自带 LAST 标记, 不需要 TCP 的 SYNC_DONE_MARK
		} else {
			// 降级: 无 RDMA 设备 / 等从节点超时 / 传输校验失败, 都退回 TCP 重来一次。
			// 宁可慢也不能丢同步 —— 这是"新增路径叠加而非替换"的意义。
			LOG_WARN("slave: rdma full sync failed, fall back to tcp");
		}
	}
#endif

	if (!via_rdma) {
		// 遍历引擎, RESP 命令流推给从节点
		dumped = resp_dump_engines(fd, resp_dump_write_plain);

		// 全量结束标记
		kvs_co_send(fd, SYNC_DONE_MARK, strlen(SYNC_DONE_MARK), MSG_NOSIGNAL);
	}

	// 全量流结束, 交棒给写协程:
	// s_syncing 清 0 后 slave_writer 才被允许写这些 fd(dump 期间它在等唤醒),
	// dump 期间积压的命令由队列按序补发 —— 顺序仍是 dump 流 → SYNC_DONE → 积压
	// 注意: 清 0 之后到本函数 return 之间没有 yield 点(LOG_INFO/writer_wake 不切协程),
	// 写协程不可能插进来与 dump 流交错
	s_syncing = 0;
	writer_wake();   // 叫醒写协程补发 dump 期间积压的命令

	LOG_INFO("slave: full sync done fd=%d, dumped %d entries via %s",
		fd, dumped, via_rdma ? "rdma" : "tcp");
}

// 增量转发: 只入队, 由 slave_writer 协程异步发送。
// 绝不在调用方(客户端)协程里直接 send —— 见文件头部"增量转发队列"的动机说明:
// 多个客户端协程同时 send 同一个 slave fd 会互相干扰写事件/字节流
// (挂起或命令交错, 双机实测踩到过)。
// 全量同步期间同样入队(写协程在 s_syncing 期间休眠, 不与 dump 流交错)。
int kvs_slave_propagate(const char *msg, int len) {
	if (slave_count == 0) return 0;

	if (pend_push(msg, len) != 0) {
		// 积压超限: 从节点消费速度彻底跟不上, 断开全部触发重同步
		// (remove 会 close fd; 从节点重连后重新全量 dump, 数据不丢)
		while (slave_count > 0) {
			kvs_slave_remove_fd(slave_fds[0]);
		}
		pend_drop_all();
	} else {
		writer_wake();   // 入队成功, 叫醒写协程
	}
	return 0;
}


// ==================== 从节点侧 ====================

void kvs_slave_set_enabled(int enabled) {
	kvs_slave_enabled = enabled;
}

int kvs_slave_is_enabled(void) {
	return kvs_slave_enabled;
}

void kvs_slave_set_executing(int v) {
	kvs_slave_executing = v;
}

int kvs_slave_is_executing(void) {
	return kvs_slave_executing;
}

// 是否有从节点正在全量同步(kvs_protocol 据此拒绝客户端写命令, 见下)
// backlog 队列只解决了"转发交错", 写命令本地执行仍会修改 dump 正在遍历的
// 引擎结构(节点释放 → foreach UAF), 必须在执行侧也设闸
int kvs_slave_is_syncing(void) {
	return s_syncing;
}

int kvs_slave_get_master_fd(void) {
	return kvs_slave_master_fd;
}

// 接收循环(全量/增量/agent流 共用): 累积接收 + 半包解析 + 执行同步来的命令
// full_mode: 1=全量阶段(检测 SYNC_DONE_MARK 结束标记), 0=增量阶段(直到断开)
//
// init/init_len: 进入本循环前"已经收到但还没处理"的字节。
// 为什么需要它: 网络层识别 SYNC_STREAM 握手时, 握手很可能与紧随其后的
// 若干条命令粘在同一次 recv 里。若识别完直接 return, 同批剩余字节就丢了
// (实测丢 5 条)。传进来接着解析, 一条都不丢。
// 返回 0 正常结束, -1 出错
static int kvs_slave_recv_loop(int fd, int full_mode, const char *init, int init_len) {
	// 堆上分配: 64KB 不放协程栈, 复用 kvs_net.c server_reader 的做法
	char *buf = (char *)malloc(KV_BUFFER_SIZE);
	char *req = (char *)malloc(KV_BUFFER_SIZE + 1);
	char *response = (char *)malloc(KV_BUFFER_SIZE);
	if (!buf || !req || !response) {
		if (buf) free(buf);
		if (req) free(req);
		if (response) free(response);
		return -1;
	}

	int used = 0;   // buf 里已累积字节数
	int have_pending = 0;   // 1 = buf 里已有待处理数据, 本轮跳过 recv
	int done = 0;   // 全量阶段收到 SYNC_DONE 标记
	long executed = 0;  // 法医统计: 实际执行(进 kvs_protocol)的命令条数
	int proto_err = 0; // 法医统计: -2 协议错误次数(每次 = 整缓冲丢弃, 数据丢失第一嫌疑)

	// 预置初始数据(握手同批收到的后续命令)
	if (init && init_len > 0) {
		int n = (init_len < KV_BUFFER_SIZE) ? init_len : KV_BUFFER_SIZE;
		memcpy(buf, init, n);
		used = n;
		have_pending = 1;
	}

	while (1) {
		// 1. 累积接收(若 buf 里已有预置数据, 先把它处理掉)
		if (!have_pending) {
			int n = (int)kvs_co_recv(fd, buf + used, KV_BUFFER_SIZE - used, 0);
			if (n <= 0) break;   // 断开或出错
			used += n;
		}
		have_pending = 0;

		// 2. 尽量多地解析完整消息
		int pos = 0;
		while (pos < used) {
			if (full_mode) {
				// 全量阶段: 先检测结束标记(完整到达才匹配, 半截等下次 recv 补全)
				size_t mark_len = strlen(SYNC_DONE_MARK);
				if (used - pos >= (int)mark_len &&
				    memcmp(buf + pos, SYNC_DONE_MARK, mark_len) == 0) {
					pos += (int)mark_len;
					done = 1;
					break;
				}
			}

			int mlen = resp_message_length(buf + pos, used - pos);
			if (mlen == -1) break;   // 半包, 出去继续 recv
			if (mlen == -2) {        // 协议错误, 清空简单容错
				// 修复: 全量阶段的结束标记若被 TCP 分段("+SYNC_D" 半截),
				// 会被当协议错误清掉, 剩余半截永远配不成对 -> done 置不了 1 -> 全量同步卡死。
				// 是标记前缀则按半包处理: 保留这截字节, 出去继续 recv 等剩余标记到齐
				if (full_mode) {
					size_t ml = strlen(SYNC_DONE_MARK);
					int rem = used - pos;
					int is_pref = (rem > 0 && (size_t)rem < ml);
					int k;
					for (k = 0; is_pref && k < rem; k++) {
						if (buf[pos + k] != SYNC_DONE_MARK[k]) is_pref = 0;
					}
					if (is_pref) break;   // 走下面的 memmove 保留, 不丢弃
				}
				// 法医: -2 = 一次"整缓冲丢弃"(最多 ~1400 条命令), 是丢失的第一嫌疑现场
				// hexdump 错位位置附近字节, 判读:
				//   半截命令/乱码  -> 流被 master 写截断或字节错位
				//   完好 *N\r\n$.. -> 解析器自身有洞
				proto_err ++;
				// 现场打印走 LOG_DEBUG(受 loglevel 过滤): 默认 info/quiet 下静默,
				// 排查时把 loglevel 调成 debug 才输出——避免请求路径上的裸 printf
				// 绕过日志级别(逐字节打印 + fflush, 是刷屏与拖慢的隐患)
				if (proto_err <= 3) {
					int lo = pos > 16 ? pos - 16 : 0;
					int hi = (used < pos + 48) ? used : pos + 48;
					char hex[256], txt[80];
					int j, hn = 0, tn = 0;
					for (j = lo; j < hi && hn < (int)sizeof(hex) - 4; j++)
						hn += snprintf(hex + hn, sizeof(hex) - hn, "%02x ", (unsigned char)buf[j]);
					for (j = lo; j < hi && tn < (int)sizeof(txt) - 1; j++) {
						char c = buf[j];
						txt[tn++] = (c >= 32 && c < 127) ? c : '.';
					}
					hex[hn] = '\0';
					txt[tn] = '\0';
					LOG_DEBUG("=== RECV -2 #%d: fd=%d pos=%d used=%d === hex: %s | text: %s",
						proto_err, fd, pos, used, hex, txt);
				}
				used = 0;
				pos = 0;
				break;
			}

			// 复制到独立 buffer 再执行(kvs_protocol 会写 \0 截断)
			memcpy(req, buf + pos, mlen);
			req[mlen] = '\0';

			// 标记"同步来源"后执行: 绕过只读闸门
			// 单线程协程模型: kvs_protocol 纯 CPU 执行不切换协程, 标志安全
			kvs_slave_executing = 1;
			kvs_protocol(req, mlen, response);
			kvs_slave_executing = 0;
			executed ++;

			pos += mlen;
		}

		if (done) break;

		// 3. 消费掉已处理字节, 剩余挪到头部
		memmove(buf, buf + pos, used - pos);
		used -= pos;

		// 4. 缓冲满仍凑不齐一条, 防死循环
		if (used == KV_BUFFER_SIZE && pos == 0) break;
	}

	free(buf);
	free(req);
	free(response);
	// 法医统计: 与主节点 dumped 条数对比 ——
	//   proto_err > 0 : 丢在 -2 整缓冲丢弃(看上面 hexdump 定位错位形态)
	//   proto_err == 0 但 executed < dumped : 丢在 master 侧(写截断/dump 跳条目)
	LOG_INFO("slave: recv_loop fd=%d executed %ld cmds, proto_err %d (full_mode=%d)",
		fd, executed, proto_err, full_mode);
	return done ? 0 : -1;
}

int kvs_slave_init(const char *master_ip, int master_port, int *master_fd) {

	// 1. connect 主节点
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return -1;

	struct sockaddr_in master_addr;
	memset(&master_addr, 0, sizeof(master_addr));
	master_addr.sin_family = AF_INET;
	master_addr.sin_port = htons(master_port);
	if (inet_pton(AF_INET, master_ip, &master_addr.sin_addr) <= 0) {
		LOG_ERROR("slave: bad master ip %s", master_ip);
		kvs_co_close(fd);
		return -1;
	}

	// 建连本身用阻塞 socket(此时调度器还没启动), 连上后再切成非阻塞
	if (connect(fd, (struct sockaddr *)&master_addr, sizeof(master_addr)) < 0) {
		LOG_ERROR("slave: connect master %s:%d failed", master_ip, master_port);
		kvs_co_close(fd);
		return -1;
	}
	LOG_INFO("slave: connected to master %s:%d", master_ip, master_port);

	// 关闭 Nagle: 增量转发是慢速小命令流, 攒包会引入额外延迟
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	// 交给协程 wrapper 之前必须非阻塞, 否则 EAGAIN 永远不会出现, 也就没有协程切换
	kvs_co_set_nonblock(fd);

	// 2. 发 SYNC 请求全量同步(RESP multibulk 帧, 主节点网络层按字节匹配识别)
	//    帧为 *1\r\n$4\r\nSYNC\r\n 共 14 字节, 必须发完整(含尾部 \r\n)否则主节点判半包
	//    RDMA 模式下这条 SYNC 只是"触发器": 主节点据此进入 RDMA 监听,
	//    真正的全量数据不走这条 TCP(增量转发才用它)
	//    此刻调度器尚未启动, kvs_co_send 自动退化为 poll + write 的同步写法
	kvs_co_send(fd, "*1\r\n$4\r\nSYNC\r\n", 14, MSG_NOSIGNAL);

	// 3. 全量接收执行(从节点引擎此时为空, 收到的写命令直接恢复数据)
	int full_ok = 0;

#if ENABLE_RDMA
	if (g_config.sync_mode == KVS_SYNC_RDMA) {
		// 启动竞态: 主节点是"收到 SYNC 之后"才开始 RDMA 监听的,
		// 从节点可能连得太早被拒。重试几次覆盖这个窗口;
		// 全部失败则降级 TCP(与主节点侧的降级对称, 保证同步不丢)。
		int retry;
		for (retry = 0; retry < KVS_RDMA_CONNECT_RETRY; retry++) {
			int n = kvs_rdma_slave_sync(master_ip, g_config.rdma_port);
			if (n >= 0) {
				full_ok = 1;
				LOG_INFO("slave: full sync via rdma, %d entries imported", n);
				break;
			}
			LOG_WARN("slave: rdma full sync attempt %d/%d failed, retry in 1s",
				retry + 1, KVS_RDMA_CONNECT_RETRY);
			sleep(1);
		}
		if (!full_ok) {
			LOG_WARN("slave: rdma full sync failed after %d attempts, fall back to tcp",
				KVS_RDMA_CONNECT_RETRY);
		}
	}
#endif

	if (!full_ok) {
		if (kvs_slave_recv_loop(fd, 1, NULL, 0) != 0) {
			LOG_ERROR("slave: full sync failed");
			kvs_co_close(fd);
			return -1;
		}
		LOG_INFO("slave: full sync done (tcp)");
	}
#if ENABLE_HASH
	// 法医统计: 全量灌完后的引擎条目数(期望 == master dumped 数)
	// 若此处已少于 dumped, 说明丢在接收/执行阶段, 而非后续内存腐坏
	LOG_INFO("slave: hash count after full sync = %d", global_hash.count);
#endif

	// 4. 保存主节点 fd, 供增量协程持续接收
	kvs_slave_master_fd = fd;
	if (master_fd) *master_fd = fd;
	return 0;
}

// eBPF agent 同步流: 持续收 agent 转发过来的实时变更并执行。
//
// 为什么必须单独开一条连接通道:
//   agent 是独立进程, 从节点不知道它是"自己人"。若走普通客户端通道,
//   它发来的写命令会被只读闸门拒掉(-ERR READONLY)。所以 agent 连上后先发
//   SYNC_STREAM_MSG 握手, 网络层据此把 fd 交给这里, 之后该连接上的命令
//   都当作"主节点同步来的"放行。
//
// 复用 kvs_slave_recv_loop: 半包/粘包、executing 闸门、法医统计全部沿用,
// 与主节点增量转发是同一套语义 —— 只是数据来源换了。
void kvs_slave_handle_stream(int fd, const char *init, int init_len) {
	LOG_INFO("slave: ebpf agent stream attached fd=%d (carry %d pending bytes)",
		fd, init_len);

	// full_mode=0: 没有 SYNC_DONE 结束标记, 一直收到连接断开为止。
	// init/init_len: 握手同批收到的后续命令(不能丢, 见 recv_loop 注释)
	kvs_slave_recv_loop(fd, 0, init, init_len);

	LOG_INFO("slave: ebpf agent stream closed fd=%d", fd);
	kvs_co_close(fd);
}


void kvs_slave_incr_reader(void *arg) {
	int fd = *(int *)arg;
	free(arg);   // 参数是堆分配的 (kvs_net_start 里 malloc), 用完即释放

	// 增量阶段: 持续 recv 主节点转发的写命令并执行, 断开才退出
	kvs_slave_recv_loop(fd, 0, NULL, 0);
	LOG_INFO("slave: master connection closed, stop replicating");

	kvs_co_close(fd);
	kvs_slave_master_fd = -1;
}


#endif
