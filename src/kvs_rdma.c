#include "kvs_rdma.h"

#if ENABLE_RDMA

#include "kvstore.h"
#include "kvs_resp.h"
#include "kvs_slave.h"
#include "kvs_crc.h"
#include "kvs_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <arpa/inet.h>

#include <rdma/rdma_cma.h>
#include <infiniband/verbs.h>


// ==================== 会话结构 ====================
//
// 单线程模型 + 全量同步串行: 文件级 static 指向当前会话, 无并发。
// 与 kvs_slave.c 的 s_syncing 闸门配合: 全量期间客户端写命令被拒,
// 不存在两个同步并行, 因此不需要加锁。

// 一个 slot 的大小 = 头 + 净载荷
#define SLOT_SIZE		(KVS_RDMA_HDR_SIZE + KVS_RDMA_CHUNK)

// 主节点等待从节点连上来的超时(ms): 超时即放弃 RDMA 全量, 由上层降级 TCP。
// 这个值必须有限 —— 从节点若没来连(配置不一致/对端挂了), 阻塞式等 CM 事件
// 会把单线程主线程永久卡死, 整个 kvstore 不再响应任何请求。
#define KVS_RDMA_ACCEPT_TIMEOUT_MS	30000

struct rdma_session {
	struct rdma_cm_id		*id;        // 连接标识(建连 + QP 归属)
	struct rdma_event_channel *ec;      // CM 事件通道
	struct rdma_cm_id		*listen_id; // 仅主节点: 监听 id
	struct ibv_pd			*pd;
	struct ibv_cq			*cq;
	struct ibv_mr			*send_mr;
	struct ibv_mr			*recv_mr;
	char					*send_buf;  // QD 个 slot, 一次 reg_mr 整体注册
	char					*recv_buf;
	int						next_slot;
};

static struct rdma_session *g_sess = NULL;

// 在途分片数(credit): 已 post_send 但未收到 CQE 的分片数
static int g_inflight = 0;

// 主节点侧的组装缓冲: 引擎遍历出来的一条条命令先累积这里, 满一片再发
static char *g_chunk = NULL;
static int   g_chunk_used = 0;   // 已累积的净载荷字节数
static uint32_t g_seq = 0;       // 已发出的分片序号
static int   g_send_err = 0;     // 发送出错后置 1, 让 dump_writer 停止空转


// ==================== 工具: 等待 CQE ====================
//
// 为什么是"非阻塞 poll + 微睡眠"而不是忙等:
//   kvstore 是单线程协程, 忙等会 100% 占满 CPU 且完全不响应;
//   usleep(200us) 让出 CPU。全量同步期间主线程确实不处理客户端请求,
//   这与现有 SAVE / REWRITE 的"同步阻塞"行为一致(已知限制),
//   且 s_syncing 闸门已在此期间拒绝客户端写命令。
static int wait_cqe(struct ibv_wc *wc, int want_opcode, int timeout_ms) {
	if (!g_sess || !g_sess->cq) return -1;

	// 每次约 200us, 换算成轮询次数
	int spins = (timeout_ms > 0) ? (timeout_ms * 5) : 1;

	while (spins-- > 0) {
		int n = ibv_poll_cq(g_sess->cq, 1, wc);
		if (n < 0) return -1;                       // CQ 错误
		if (n > 0) {
			if (wc->status != IBV_WC_SUCCESS) {
				LOG_WARN("rdma: wc status %s (opcode=%d)",
					ibv_wc_status_str(wc->status), wc->opcode);
				return -2;                          // 工作完成但失败
			}
			if (want_opcode == 0 || wc->opcode == want_opcode) return 1;
			continue;   // 不是想要的 opcode, 继续收
		}
		usleep(200);
	}
	return 0;   // 超时
}


// ==================== 资源生命周期 ====================
// 逆序释放是内存泄漏审计的重点: MR -> QP -> CQ -> PD -> cm_id

// 为已建连的 cm_id 建 PD/CQ/QP/MR
static int sess_setup(struct rdma_cm_id *id) {
	struct rdma_session *s = (struct rdma_session *)calloc(1, sizeof(*s));
	if (!s) return -1;
	s->id = id;

	s->pd = ibv_alloc_pd(id->verbs);
	if (!s->pd) { LOG_ERROR("rdma: ibv_alloc_pd failed"); goto err; }

	// CQ 容量覆盖"在途发送 + 预挂接收", 留 2 倍余量
	s->cq = ibv_create_cq(id->verbs, KVS_RDMA_QD * 2 + 8, NULL, NULL, 0);
	if (!s->cq) { LOG_ERROR("rdma: ibv_create_cq failed"); goto err; }

	struct ibv_qp_init_attr qp_attr;
	memset(&qp_attr, 0, sizeof(qp_attr));
	qp_attr.send_cq = s->cq;
	qp_attr.recv_cq = s->cq;
	qp_attr.qp_type = IBV_QPT_RC;              // 可靠连接: 保序、不丢
	qp_attr.cap.max_send_wr  = KVS_RDMA_QD;
	qp_attr.cap.max_recv_wr  = KVS_RDMA_QD;
	qp_attr.cap.max_send_sge = 1;
	qp_attr.cap.max_recv_sge = 1;

	if (rdma_create_qp(id, s->pd, &qp_attr) != 0) {
		LOG_ERROR("rdma: rdma_create_qp failed");
		goto err;
	}

	// 一次注册整块(QD 个 slot), 用 offset 区分 slot, 只占 1 个 MR
	size_t total = (size_t)SLOT_SIZE * KVS_RDMA_QD;
	s->send_buf = (char *)malloc(total);
	s->recv_buf = (char *)malloc(total);
	if (!s->send_buf || !s->recv_buf) {
		LOG_ERROR("rdma: buffer alloc failed (%zu bytes)", total);
		goto err;
	}

	int access = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE | IBV_ACCESS_REMOTE_READ;
	s->send_mr = ibv_reg_mr(s->pd, s->send_buf, total, access);
	s->recv_mr = ibv_reg_mr(s->pd, s->recv_buf, total, access);
	if (!s->send_mr || !s->recv_mr) {
		LOG_ERROR("rdma: ibv_reg_mr failed (check ulimit -l, RDMA 需 pin 内存)");
		goto err;
	}

	g_sess = s;
	g_inflight = 0;
	LOG_INFO("rdma: session ready (%zu bytes x2 registered)", total);
	return 0;

err:
	kvs_rdma_exit();
	return -1;
}

void kvs_rdma_exit(void) {
	struct rdma_session *s = g_sess;
	if (!s) return;

	// 严格逆序: MR -> QP -> CQ -> PD -> id
	if (s->id && s->id->qp) rdma_destroy_qp(s->id);
	if (s->send_mr) ibv_dereg_mr(s->send_mr);
	if (s->recv_mr) ibv_dereg_mr(s->recv_mr);
	free(s->send_buf);
	free(s->recv_buf);
	if (s->cq)  ibv_destroy_cq(s->cq);
	if (s->pd)  ibv_dealloc_pd(s->pd);
	if (s->id)  rdma_destroy_id(s->id);
	if (s->listen_id) rdma_destroy_id(s->listen_id);
	if (s->ec)  rdma_destroy_event_channel(s->ec);

	free(s);
	g_sess = NULL;
	g_inflight = 0;
	LOG_DEBUG("rdma: session destroyed");
}

int kvs_rdma_available(void) {
	return (g_sess != NULL);
}


// ==================== 接收侧原语 ====================

// 预挂一个接收 WR 到指定 slot
static int post_recv_slot(int slot) {
	struct ibv_sge sge;
	memset(&sge, 0, sizeof(sge));
	sge.addr   = (uintptr_t)(g_sess->recv_buf + (size_t)slot * SLOT_SIZE);
	sge.length = SLOT_SIZE;
	sge.lkey   = g_sess->recv_mr->lkey;

	struct ibv_recv_wr wr, *bad = NULL;
	memset(&wr, 0, sizeof(wr));
	wr.wr_id   = (uintptr_t)slot;
	wr.sg_list = &sge;
	wr.num_sge = 1;

	return ibv_post_recv(g_sess->id->qp, &wr, &bad);
}


// ==================== 发送侧: 分片 + credit 背压 ====================

// 把一片数据发出去(data 长度 len, flags 可带 LAST)
static int send_chunk(const char *data, int len, uint32_t flags) {
	if (!g_sess || g_send_err) return -1;

	// credit 背压: 在途分片达到上限, 必须等一个 CQE 回收 slot。
	// 不等 CQE 就 memset 复用同一块 send_buffer 会让在途数据被下一片覆盖(串数据)。
	if (g_inflight >= KVS_RDMA_QD) {
		struct ibv_wc wc;
		if (wait_cqe(&wc, IBV_WC_SEND, KVS_RDMA_TIMEOUT_MS) != 1) {
			LOG_ERROR("rdma: wait send cqe failed/timeout");
			g_send_err = 1;
			return -1;
		}
		g_inflight--;
	}

	int slot = g_sess->next_slot;
	g_sess->next_slot = (g_sess->next_slot + 1) % KVS_RDMA_QD;

	char *buf = g_sess->send_buf + (size_t)slot * SLOT_SIZE;
	struct kvs_rdma_chunk_hdr *h = (struct kvs_rdma_chunk_hdr *)buf;
	h->magic = KVS_RDMA_MAGIC;
	h->seq   = g_seq++;
	h->total = 0;                       // 总数在最后一片回填(流式 dump 无法预知)
	h->len   = (uint32_t)len;
	h->crc32 = kvs_crc32(data, len);
	h->flags = flags;
	if (len > 0) memcpy(buf + KVS_RDMA_HDR_SIZE, data, len);

	struct ibv_sge sge;
	memset(&sge, 0, sizeof(sge));
	sge.addr   = (uintptr_t)buf;
	sge.length = KVS_RDMA_HDR_SIZE + len;   // 头 + 实际载荷
	sge.lkey   = g_sess->send_mr->lkey;

	struct ibv_send_wr wr, *bad = NULL;
	memset(&wr, 0, sizeof(wr));
	wr.wr_id      = (uintptr_t)slot;
	wr.opcode     = IBV_WR_SEND;
	wr.send_flags = IBV_SEND_SIGNALED;      // 每片都要 CQE, 否则 credit 收不回来
	wr.sg_list    = &sge;
	wr.num_sge    = 1;

	if (ibv_post_send(g_sess->id->qp, &wr, &bad) != 0) {
		LOG_ERROR("rdma: ibv_post_send failed (chunk seq=%u len=%d)", h->seq, len);
		g_send_err = 1;
		return -1;
	}
	g_inflight++;
	return 0;
}

// 把组装缓冲里累积的数据发出去(flags 可带 LAST)
static int chunk_flush(uint32_t flags) {
	if (g_chunk_used <= 0 && !(flags & KVS_RDMA_FLAG_LAST)) return 0;
	if (send_chunk(g_chunk, g_chunk_used, flags) < 0) return -1;
	g_chunk_used = 0;
	return 0;
}

// dump 写出器: 喂给 resp_dump_engines(-1, kvs_rdma_dump_writer)
// 引擎每遍历出一条 RESP 命令就调一次; 这里累积成分片, 满一片发一片。
// 一条命令跨分片是允许的 —— 从节点按字节流用 resp_message_length 解析,
// 分片只是传输单位, 不是命令边界。
int kvs_rdma_dump_writer(int fd, const char *buf, int len) {
	(void)fd;               // RDMA 不走 fd
	if (!g_sess || g_send_err || !buf || len <= 0) return -1;

	while (len > 0) {
		int avail = KVS_RDMA_CHUNK - g_chunk_used;
		int n = (len < avail) ? len : avail;
		memcpy(g_chunk + g_chunk_used, buf, n);
		g_chunk_used += n;
		buf += n;
		len -= n;

		if (g_chunk_used >= KVS_RDMA_CHUNK) {
			if (chunk_flush(0) < 0) return -1;
		}
	}
	return 0;
}


// ==================== 主节点侧 ====================

// 等一个指定的 CM 事件(带超时)
//
// 为什么必须带超时: rdma_get_cm_event 是阻塞的, 而主节点是单线程协程 ——
// 若从节点没来连(配置不一致/对端挂了/走的是 TCP 模式), 阻塞等待会把整个
// kvstore 主线程永久卡死。用 poll 监听 event channel 的 fd 实现可超时等待,
// 超时后上层可降级 TCP。
// 返回 0 拿到目标事件, -1 出错, -2 超时
static int wait_cm_event_timed(struct rdma_event_channel *ec,
                               enum rdma_cm_event_type want,
                               struct rdma_cm_event **out, int timeout_ms) {
	// 设非阻塞: 配合 poll, 避免 poll 说有数据但被别的线程取走时卡在 get_cm_event
	int fl = fcntl(ec->fd, F_GETFL);
	if (fl >= 0) fcntl(ec->fd, F_SETFL, fl | O_NONBLOCK);

	int left = timeout_ms;
	while (left > 0) {
		struct pollfd pfd;
		pfd.fd = ec->fd;
		pfd.events = POLLIN;
		pfd.revents = 0;

		int r = poll(&pfd, 1, (left > 100) ? 100 : left);
		if (r > 0) {
			if (rdma_get_cm_event(ec, out) == 0) {
				if ((*out)->event == want) return 0;
				// 非目标事件(如多余的 CONNECT_REQUEST): 确认掉继续等
				LOG_DEBUG("rdma: skip cm event %d", (*out)->event);
				rdma_ack_cm_event(*out);
				*out = NULL;
			}
		} else if (r < 0 && errno != EINTR) {
			return -1;
		}
		left -= 100;
	}
	return -2;   // 超时
}

int kvs_rdma_master_serve(const char *ip, int port) {
	struct rdma_cm_event *event = NULL;
	struct sockaddr_in addr;
	int dumped = -1;

	g_send_err = 0;
	g_seq = 0;
	g_chunk_used = 0;
	g_chunk = (char *)malloc(SLOT_SIZE);
	if (!g_chunk) { LOG_ERROR("rdma: chunk buffer alloc failed"); return -1; }

	struct rdma_event_channel *ec = rdma_create_event_channel();
	if (!ec) { LOG_ERROR("rdma: rdma_create_event_channel failed"); goto out; }

	struct rdma_cm_id *listen_id = NULL;
	if (rdma_create_id(ec, &listen_id, NULL, RDMA_PS_TCP) != 0) {
		LOG_ERROR("rdma: rdma_create_id failed");
		rdma_destroy_event_channel(ec);
		goto out;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (ip && ip[0] != '\0' && strcmp(ip, "0.0.0.0") != 0) {
		inet_pton(AF_INET, ip, &addr.sin_addr);
	} else {
		addr.sin_addr.s_addr = INADDR_ANY;
	}

	if (rdma_bind_addr(listen_id, (struct sockaddr *)&addr) != 0) {
		LOG_ERROR("rdma: rdma_bind_addr %s:%d failed", ip ? ip : "0.0.0.0", port);
		rdma_destroy_id(listen_id);
		rdma_destroy_event_channel(ec);
		goto out;
	}
	if (rdma_listen(listen_id, 1) != 0) {
		LOG_ERROR("rdma: rdma_listen failed");
		rdma_destroy_id(listen_id);
		rdma_destroy_event_channel(ec);
		goto out;
	}
	LOG_INFO("rdma: master listening on %s:%d, waiting for slave full sync",
		ip ? ip : "0.0.0.0", port);

	// 等从节点连上来(必须带超时 —— 对端没来不能把单线程主线程永久卡死)
	int cr = wait_cm_event_timed(ec, RDMA_CM_EVENT_CONNECT_REQUEST, &event,
	                             KVS_RDMA_ACCEPT_TIMEOUT_MS);
	if (cr != 0) {
		LOG_WARN("rdma: wait CONNECT_REQUEST %s (%dms), 上层应降级 TCP",
			(cr == -2) ? "timeout" : "failed", KVS_RDMA_ACCEPT_TIMEOUT_MS);
		rdma_destroy_id(listen_id);
		rdma_destroy_event_channel(ec);
		goto out;
	}
	struct rdma_cm_id *conn_id = event->id;
	rdma_ack_cm_event(event);
	event = NULL;

	// 建 QP/MR 后再 accept(资源就绪才收连接)
	if (sess_setup(conn_id) != 0) {
		LOG_ERROR("rdma: sess_setup failed");
		rdma_destroy_id(conn_id);
		rdma_destroy_id(listen_id);
		rdma_destroy_event_channel(ec);
		goto out;
	}
	// 把监听侧资源挂进会话, 保证 exit 时一起回收
	g_sess->ec = ec;
	g_sess->listen_id = listen_id;

	struct rdma_conn_param conn_param;
	memset(&conn_param, 0, sizeof(conn_param));
	if (rdma_accept(conn_id, &conn_param) != 0) {
		LOG_ERROR("rdma: rdma_accept failed");
		goto out;
	}

	if (wait_cm_event_timed(ec, RDMA_CM_EVENT_ESTABLISHED, &event,
	                        KVS_RDMA_TIMEOUT_MS) != 0) {
		LOG_ERROR("rdma: wait ESTABLISHED failed/timeout");
		goto out;
	}
	rdma_ack_cm_event(event);
	event = NULL;
	LOG_INFO("rdma: slave connected, start full sync dump");

	// 遍历引擎, 序列化成 RESP 命令流, 经 RDMA 分片推给从节点
	dumped = resp_dump_engines(-1, kvs_rdma_dump_writer);

	// 收尾: 冲刷剩余数据并打 LAST 标记(无结束标记就只能靠对端断开, 不可靠)
	if (!g_send_err) {
		chunk_flush(KVS_RDMA_FLAG_LAST);
		// 等所有在途分片完成, 否则从节点可能还没收完我们就把资源撤了
		while (g_inflight > 0) {
			struct ibv_wc wc;
			if (wait_cqe(&wc, IBV_WC_SEND, KVS_RDMA_TIMEOUT_MS) != 1) break;
			g_inflight--;
		}
		LOG_INFO("rdma: full sync done, dumped %d entries in %u chunks", dumped, g_seq);
	} else {
		dumped = -1;
		LOG_ERROR("rdma: full sync aborted (send error)");
	}

out:
	if (event) rdma_ack_cm_event(event);
	free(g_chunk);
	g_chunk = NULL;
	kvs_rdma_exit();
	return dumped;
}


// ==================== 从节点侧 ====================

// 从节点接收缓冲: 累积跨分片的半包(与 kvs_slave_recv_loop 同一套思路)
#define RDMA_ACC_SIZE	(KV_BUFFER_SIZE * 2)

int kvs_rdma_slave_sync(const char *master_ip, int port) {
	struct rdma_cm_event *event = NULL;
	struct sockaddr_in addr;
	int imported = -1;

	struct rdma_event_channel *ec = rdma_create_event_channel();
	if (!ec) { LOG_ERROR("rdma: rdma_create_event_channel failed"); return -1; }

	struct rdma_cm_id *id = NULL;
	if (rdma_create_id(ec, &id, NULL, RDMA_PS_TCP) != 0) {
		LOG_ERROR("rdma: rdma_create_id failed");
		rdma_destroy_event_channel(ec);
		return -1;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	if (inet_pton(AF_INET, master_ip, &addr.sin_addr) <= 0) {
		LOG_ERROR("rdma: bad master ip %s", master_ip);
		rdma_destroy_id(id);
		rdma_destroy_event_channel(ec);
		return -1;
	}

	if (rdma_resolve_addr(id, NULL, (struct sockaddr *)&addr, 3000) != 0) {
		LOG_ERROR("rdma: rdma_resolve_addr %s:%d failed", master_ip, port);
		rdma_destroy_id(id);
		rdma_destroy_event_channel(ec);
		return -1;
	}

	// 建连状态机: ADDR_RESOLVED -> resolve_route -> ROUTE_RESOLVED -> 建资源 -> connect
	int established = 0;
	while (rdma_get_cm_event(ec, &event) == 0) {
		if (event->event == RDMA_CM_EVENT_ADDR_RESOLVED) {
			if (rdma_resolve_route(id, 3000) != 0) {
				LOG_ERROR("rdma: rdma_resolve_route failed");
				rdma_ack_cm_event(event);
				break;
			}
		} else if (event->event == RDMA_CM_EVENT_ROUTE_RESOLVED) {
			if (sess_setup(id) != 0) {
				LOG_ERROR("rdma: sess_setup failed");
				rdma_ack_cm_event(event);
				break;
			}
			g_sess->ec = ec;   // 挂进会话, exit 时统一回收
			if (rdma_connect(id, NULL) != 0) {
				LOG_ERROR("rdma: rdma_connect failed");
				rdma_ack_cm_event(event);
				break;
			}
		} else if (event->event == RDMA_CM_EVENT_ESTABLISHED) {
			rdma_ack_cm_event(event);
			established = 1;
			break;
		} else if (event->event == RDMA_CM_EVENT_CONNECT_ERROR) {
			LOG_ERROR("rdma: connect error");
			rdma_ack_cm_event(event);
			break;
		}
		rdma_ack_cm_event(event);
	}

	if (!established) {
		LOG_ERROR("rdma: slave connect to %s:%d failed", master_ip, port);
		kvs_rdma_exit();
		return -1;
	}
	LOG_INFO("rdma: connected to master %s:%d, receiving full sync", master_ip, port);

	// 预挂 QD 个接收 WR(接收槽位靠 here 循环补挂)
	int i;
	for (i = 0; i < KVS_RDMA_QD; i++) {
		if (post_recv_slot(i) != 0) {
			LOG_ERROR("rdma: post_recv slot %d failed", i);
			kvs_rdma_exit();
			return -1;
		}
	}

	char *acc = (char *)malloc(RDMA_ACC_SIZE);   // 累积缓冲(处理跨片半包)
	char *req = (char *)malloc(KV_BUFFER_SIZE + 1);
	char *resp = (char *)malloc(KV_BUFFER_SIZE);
	if (!acc || !req || !resp) {
		LOG_ERROR("rdma: slave buffer alloc failed");
		free(acc); free(req); free(resp);
		kvs_rdma_exit();
		return -1;
	}

	int used = 0;        // acc 中已累积字节数
	int done = 0;
	uint32_t expect_seq = 0;
	imported = 0;

	while (!done) {
		struct ibv_wc wc;
		int r = wait_cqe(&wc, IBV_WC_RECV, KVS_RDMA_TIMEOUT_MS);
		if (r != 1) {
			LOG_ERROR("rdma: recv wait failed (r=%d)", r);
			imported = -1;
			break;
		}

		int slot = (int)wc.wr_id;
		char *buf = g_sess->recv_buf + (size_t)slot * SLOT_SIZE;

		if (wc.byte_len < KVS_RDMA_HDR_SIZE) {
			LOG_WARN("rdma: chunk too short (%u bytes), drop", wc.byte_len);
			post_recv_slot(slot);
			continue;
		}

		struct kvs_rdma_chunk_hdr h;
		memcpy(&h, buf, sizeof(h));

		// 三重校验: 魔数(防版本/字节序/布局错位) + 序号(防丢片乱序) + CRC(防内容损坏)
		if (h.magic != KVS_RDMA_MAGIC) {
			LOG_ERROR("rdma: bad chunk magic 0x%x (seq=%u), abort", h.magic, h.seq);
			imported = -1;
			break;
		}
		if (h.seq != expect_seq) {
			LOG_ERROR("rdma: chunk out of order: got seq=%u, expect=%u (RC 应保序, 说明有 bug)",
				h.seq, expect_seq);
			imported = -1;
			break;
		}
		expect_seq++;

		uint32_t payload_len = h.len;
		if (payload_len > KVS_RDMA_CHUNK ||
		    (int)(KVS_RDMA_HDR_SIZE + payload_len) > wc.byte_len) {
			LOG_ERROR("rdma: chunk len %u inconsistent with wc.byte_len %u",
				payload_len, wc.byte_len);
			imported = -1;
			break;
		}
		uint32_t crc = kvs_crc32(buf + KVS_RDMA_HDR_SIZE, payload_len);
		if (crc != h.crc32) {
			LOG_ERROR("rdma: chunk crc mismatch (seq=%u): got 0x%x, want 0x%x",
				h.seq, crc, h.crc32);
			imported = -1;
			break;
		}

		// 追加到累积缓冲并尽量解析执行(跨分片半包留到下片)
		char *payload = buf + KVS_RDMA_HDR_SIZE;
		int off = 0;
		while (off < (int)payload_len) {
			int space = RDMA_ACC_SIZE - used;
			int n = (payload_len - off < space) ? (payload_len - off) : space;
			memcpy(acc + used, payload + off, n);
			used += n;
			off += n;

			// 解析 acc 里的完整命令
			int pos = 0;
			while (pos < used) {
				int mlen = resp_message_length(acc + pos, used - pos);
				if (mlen <= 0) break;      // -1 半包 / -2 协议错误, 都等更多数据
				memcpy(req, acc + pos, mlen);
				req[mlen] = '\0';
				// 标记"同步来源"绕过只读闸门(单线程同步段, 标志安全)
				kvs_slave_set_executing(1);
				kvs_protocol(req, mlen, resp);
				kvs_slave_set_executing(0);
				imported++;
				pos += mlen;
			}
			if (pos > 0) {
				memmove(acc, acc + pos, used - pos);
				used -= pos;
			}
		}

		if (h.flags & KVS_RDMA_FLAG_LAST) done = 1;

		// 补挂该 slot, 继续收
		post_recv_slot(slot);
	}

	if (imported >= 0) {
		LOG_INFO("rdma: full sync received, executed %d cmds in %u chunks",
			imported, expect_seq);
	}

	free(acc); free(req); free(resp);
	kvs_rdma_exit();
	return imported;
}

#endif /* ENABLE_RDMA */
