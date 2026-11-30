/*
 * 网络层: 1:1 协程模型(每个连接一个协程, 同步写法处理异步 IO)
 *
 * 收发循环直接写成 while + recv/send 的同步形态, 阻塞点由 src/kvs_coro.c 的
 * wrapper(kvs_co_recv / kvs_co_send)承接: 底层 fd 非阻塞, 无数据时把当前协程
 * 挂到该 fd 的等待队列并让出 CPU, 事件到达后从原位置继续执行。
 *
 * 与协议层的关系: 本文件只管"字节流 <-> 一条完整报文", 业务语义全部交给
 * kvs_protocol(msg_handler)。主从同步的两处特殊握手(SYNC / SYNCSTREAM)必须
 * 在网络层识别, 因为后续要接管 fd。
 */

#include "kvs_coro.h"
#include "kvstore.h"
#include "kvs_resp.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <unistd.h>


static msg_handler kvs_handler;

// server 协程参数: 监听 ip + port 打包一个结构堆分配传协程
// (不能传栈上局部变量地址, accept 循环会覆盖局部变量)
struct server_arg {
	char ip[64];
	unsigned short port;
};


static void server_reader(void *arg) {
	int fd = *(int *)arg;
	free(arg);   // 参数是堆分配的 (server 里 malloc), 用完即释放

	// 堆上分配: 累积接收缓冲区、单条消息副本、响应缓冲区
	// 不放栈上(64KB 较大, 且协程栈有限)
	char *buf = (char *)malloc(KV_BUFFER_SIZE);
	char *req = (char *)malloc(KV_BUFFER_SIZE + 1);  // +1: 给末尾 \0 留位置(消息可能填满 buf)
	char *response = (char *)malloc(KV_BUFFER_SIZE);
	if (!buf || !req || !response) {
		if (buf) free(buf);
		if (req) free(req);
		if (response) free(response);
		kvs_co_close(fd);
		return;
	}

	int used = 0;  // buf 中已累积的字节数

	while (1) {

		// 1. recv 追加到 buf 末尾(累积接收, 解决拆包)
		int n = (int)kvs_co_recv(fd, buf + used, KV_BUFFER_SIZE - used, 0);
		if (n > 0) {
			used += n;
		} else if (n == 0) {
			break;  // 对端关闭
		} else {
			break;  // 出错
		}

		// 2. 循环处理 buf 里所有完整消息(应对粘包: 一次 recv 可能含多条)
		while (1) {
			int mlen = resp_message_length(buf, used);
			if (mlen == -1) {
				break;  // 数据不够, 出去继续 recv
			}
			if (mlen == -2) {
				// 协议错误: 清空缓冲区, 继续接(简单容错)
				used = 0;
				break;
			}

			// 复制一条完整消息到 req
			// (kvs_handler 会修改 msg 写 \0 截断, 不能直接在 buf 上改, 否则污染后续消息)
			memcpy(req, buf, mlen);
			req[mlen] = '\0';

#if ENABLE_SLAVE
			// 主节点侧识别从节点: 收到 RESP 报文 *1\r\n$4\r\nSYNC\r\n(14字节) 即切换为该连接做全量同步
			// 必须放网络层: kvs_protocol 没有 fd, 全量推送需要 fd
			if (mlen == 14 && memcmp(req, "*1\r\n$4\r\nSYNC\r\n", 14) == 0) {
				kvs_slave_handle_sync(fd);   // 全量推送(阻塞只影响本协程)

				// fd 生命周期自此移交 kvs_slave 模块: 全量完成后该 fd 是增量转发通道,
				// 必须保持打开, 本协程只释放缓冲直接退出。
				// !! 不能 close(fd) !! 否则 fd 号留在 slave_fds 里,
				// 新客户端连接复用同一 fd 号后, propagate 把写命令回显给该客户端
				// (曾实测: test_10w insert 收到自己的 HSET 帧当响应)。
				// 断开检测: propagate send 失败(EPIPE, remove 时 close) +
				// slave fd 的 TCP keepalive(见 kvs_slave.c)兜住静默断连。
				free(buf);
				free(req);
				free(response);
				return;
			}

			// 从节点侧识别 eBPF agent: agent 是跑在主节点机器上的独立进程,
			// 它转发实时变更时若走普通客户端通道, 写命令会被只读闸门拒绝。
			// 握手后把 fd 交给 kvs_slave_handle_stream, 该连接上的命令视同
			// "主节点同步来的"放行。同样必须在网络层识别(需要 fd)。
			if (mlen == SYNC_STREAM_LEN &&
				memcmp(req, SYNC_STREAM_MSG, SYNC_STREAM_LEN) == 0) {
				// !! 关键: 握手后面很可能粘着若干条命令(agent 发完握手立刻发数据,
				// 两次 send 常被合并成一次 recv)。这些字节必须带进同步流继续解析,
				// 直接 free(buf) 丢掉会静默丢数据(实测丢 5 条)。
				kvs_slave_handle_stream(fd, buf + mlen, used - mlen);
				free(buf);
				free(req);
				free(response);
				return;
			}
#endif

			int slength = kvs_handler(req, mlen, response);
			if (slength > 0) {
				ssize_t sret = kvs_co_send(fd, response, (size_t)slength, 0);
				if (sret < 0) {
					goto done;  // 发送失败, 关闭连接
				}
			}

			// 消费掉这条消息, 把剩余字节挪到 buf 头(应对粘包)
			used -= mlen;
			memmove(buf, buf + mlen, used);
		}

		// 3. 缓冲区满仍凑不齐一条(消息超长或异常), 清空防卡死
		if (used == KV_BUFFER_SIZE && resp_message_length(buf, used) < 0) {
			used = 0;
		}
	}

done:
	free(buf);
	free(req);
	free(response);
	kvs_co_close(fd);
}



static void server(void *arg) {

	struct server_arg *sarg = (struct server_arg *)arg;
	unsigned short port = sarg->port;
	char ip[64];
	snprintf(ip, sizeof(ip), "%s", sarg->ip);
	free(arg);   // 参数是堆分配的 (kvs_net_start 里 malloc), 用完即释放

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) {
		LOG_ERROR("net: socket failed: %s", strerror(errno));
		return;
	}

	// 允许重启后立即重新绑定(避免 TIME_WAIT 期间 "Address already in use")
	int reuse = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

	struct sockaddr_in local, remote;
	local.sin_family = AF_INET;
	local.sin_port = htons(port);
	// 按配置绑定指定地址: "0.0.0.0" 时 inet_addr 恰好返回 INADDR_ANY(全网卡)
	local.sin_addr.s_addr = inet_addr(ip);
	// 检查返回值: 端口被占时 bind/listen 失败, 不能还打 "listening on ..." 误导使用者
	if (bind(fd, (struct sockaddr*)&local, sizeof(struct sockaddr_in)) < 0) {
		LOG_ERROR("net: bind %s:%d failed: %s (port in use?)", ip, port, strerror(errno));
		kvs_co_close(fd);
		return;
	}

	if (listen(fd, 20) < 0) {
		LOG_ERROR("net: listen %s:%d failed: %s", ip, port, strerror(errno));
		kvs_co_close(fd);
		return;
	}

	// 监听 fd 必须非阻塞: kvs_co_accept 靠 EAGAIN 判断"没有新连接"并让出 CPU
	if (kvs_co_set_nonblock(fd) != 0) {
		LOG_ERROR("net: set listen fd nonblock failed: %s", strerror(errno));
		kvs_co_close(fd);
		return;
	}
	LOG_INFO("net: listening on %s:%d", ip, port);

	while (1) {
		socklen_t len = sizeof(struct sockaddr_in);
		int cli_fd = kvs_co_accept(fd, (struct sockaddr*)&remote, &len);
		if (cli_fd < 0) {
			LOG_ERROR("net: accept failed: %s", strerror(errno));
			break;
		}

		// 关闭 Nagle: 回复多为 +OK/+PONG 等小包, pipeline 时若被攒包会与
		// 对端 delayed-ACK 交互, 出现周期性停顿(实测 -P 10 会挂起)。Redis 同样设此开关
		int one = 1;
		setsockopt(cli_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		kvs_co_set_nonblock(cli_fd);

		// 关键: fd 必须堆分配传给协程, 不能传栈上 cli_fd 的地址
		// 否则 accept 循环覆盖 cli_fd, 多个 server_reader 协程读到同一个 fd
		int *pfd = (int *)malloc(sizeof(int));
		if (!pfd) {
			kvs_co_close(cli_fd);
			continue;
		}
		*pfd = cli_fd;

		if (kvs_co_create(server_reader, pfd) != 0) {
			LOG_ERROR("net: create reader coroutine failed, drop fd=%d", cli_fd);
			free(pfd);
			kvs_co_close(cli_fd);
		}
	}

	kvs_co_close(fd);
}


int kvs_net_start(const char *ip, unsigned short port, msg_handler handler) {

	kvs_handler = handler;

	// ip + port 堆分配打包传协程, 不能传栈上局部变量的地址
	struct server_arg *sarg = (struct server_arg *)malloc(sizeof(*sarg));
	if (!sarg) return -1;
	snprintf(sarg->ip, sizeof(sarg->ip), "%s", ip ? ip : "0.0.0.0");
	sarg->port = port;

	if (kvs_co_create(server, sarg) != 0) {
		free(sarg);
		LOG_ERROR("net: create accept coroutine failed");
		return -1;
	}

#if ENABLE_SLAVE
	// 从节点: 多起一个增量接收协程, 持续收主节点转发的写命令
	// 从节点启动时已由 kvs_slave_init 完成全量同步, master_fd 已建立
	if (kvs_slave_is_enabled()) {
		int master_fd = kvs_slave_get_master_fd();
		if (master_fd >= 0) {
			int *pmfd = (int *)malloc(sizeof(int));
			if (pmfd) {
				*pmfd = master_fd;
				if (kvs_co_create(kvs_slave_incr_reader, pmfd) != 0) {
					free(pmfd);
					LOG_ERROR("slave: create incremental reader coroutine failed");
				} else {
					LOG_INFO("slave: incremental replication coroutine started");
				}
			}
		}
	}
#endif

	kvs_co_run();

	return 0;
}
