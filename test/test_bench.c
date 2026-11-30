// ============================================================
// 压力测试: 多线程并发 QPS (RESP2 协议, 与 test_function 同协议)
// 用法: ./test_bench <ip> <port> [threads] [reqs_per_thread]
// 默认: threads=4, reqs=10000
//
// 每线程流程(固定 key bench<tid>, 线程间互不干扰):
//   准备:  DEL bench<tid> 清理残留              -> 期望 :0 或 :1
//   阶段1: 循环 SET bench<tid> x 覆盖           -> 期望 +OK
//   阶段2: 循环 GET bench<tid>                  -> 期望 $1\r\nx\r\n
//   共 2*reqs+2 请求/线程
//
// 自带迷你 RESP 客户端: 按响应类型(+简单串/-错误/:整数/$bulk/*数组)
// 收完整一条, GET 的 bulk 响应按长度读, 不会拆错
//
// socket 带 5 秒收发超时: 服务端中途崩溃时线程快速失败退出, 不会永久挂死
// 输出: 每线程耗时 + 整体墙钟耗时 + 整体 QPS
// ============================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_RESP_SIZE (64 * 1024)

typedef struct {
	int tid;
	const char *ip;
	int port;
	int reqs;
	double time_ms;
	int ok;
} bench_arg;

// ---------- 网络工具 ----------

int connect_tcpserver(const char *ip, unsigned short port) {

	int connfd = socket(AF_INET, SOCK_STREAM, 0);
	if (connfd < 0) return -1;

	// 5 秒收发超时: 压测中服务端崩掉时 recv 返回错误, 线程走 fail 分支而不是永久阻塞
	struct timeval tv = {5, 0};
	setsockopt(connfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(connfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in server_addr;
	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_family = AF_INET;
	server_addr.sin_addr.s_addr = inet_addr(ip);
	server_addr.sin_port = htons(port);

	if (connect(connfd, (struct sockaddr*)&server_addr, sizeof(server_addr)) != 0) {
		close(connfd);
		return -1;
	}

	return connfd;
}

// 发送全部字节 (处理部分发送)
int send_all(int connfd, const char *buf, int len) {

	int sent = 0;
	while (sent < len) {
		int n = send(connfd, buf + sent, len - sent, 0);
		if (n <= 0) return -1;
		sent += n;
	}
	return 0;
}

// 循环 recv 收 n 字节(处理拆包)
static int recv_n(int connfd, char *buf, int n) {
	int used = 0;
	while (used < n) {
		int r = recv(connfd, buf + used, n - used, 0);
		if (r <= 0) return -1;
		used += r;
	}
	return used;
}

// 读一行: 直到 '\n' (返回总字节数, 含 \n)
static int recv_line(int connfd, char *buf, int size) {
	int used = 0;
	while (used < size - 1) {
		char c;
		if (recv_n(connfd, &c, 1) < 0) return -1;
		buf[used ++] = c;
		if (c == '\n') break;
	}
	buf[used] = '\0';
	return used;
}

// 递归读一条完整 RESP 响应, 原样拼到 buf+*off
// 支持: +简单串 / -错误 / :整数 / $bulk / *数组
static int recv_reply_rec(int connfd, char *buf, int size, int *off) {

	char type;
	if (recv_n(connfd, &type, 1) < 0) return -1;
	buf[(*off) ++] = type;

	char line[64];
	int n = recv_line(connfd, line, sizeof(line));
	if (n < 0) return -1;
	memcpy(buf + *off, line, n);
	*off += n;

	if (type == '+' || type == '-' || type == ':') return 0;

	if (type == '$') {
		int len = atoi(line);
		if (len <= 0) return 0;              // $-1(null) 或 $0
		if (*off + len + 2 > size) return -1;
		if (recv_n(connfd, buf + *off, len + 2) < 0) return -1;  // 内容+\r\n
		*off += len + 2;
		return 0;
	}

	if (type == '*') {
		int count = atoi(line);
		int i;
		for (i = 0; i < count; i++) {
			if (recv_reply_rec(connfd, buf, size, off) < 0) return -1;
		}
		return 0;
	}

	return -1;  // 未知类型
}

// 收一条完整响应到 buf(末尾 \0), 返回总字节数
static int recv_reply(int connfd, char *buf, int size) {
	int off = 0;
	if (recv_reply_rec(connfd, buf, size, &off) < 0) return -1;
	buf[off] = '\0';
	return off;
}

// 拼 multibulk 命令: *N\r\n$len\r\n内容\r\n...  (最多 2 个参数, 压测命令够用)
static int build_cmd(char *buf, int size, const char *cmd, const char *a1, const char *a2) {
	int nargs = a2 ? 2 : 1;
	int off = snprintf(buf, size, "*%d\r\n", nargs + 1);
	off += snprintf(buf + off, size - off, "$%d\r\n%s\r\n", (int)strlen(cmd), cmd);
	if (a1) off += snprintf(buf + off, size - off, "$%d\r\n%s\r\n", (int)strlen(a1), a1);
	if (a2) off += snprintf(buf + off, size - off, "$%d\r\n%s\r\n", (int)strlen(a2), a2);
	return off;
}

// ---------- 压测工作线程 ----------

void *worker(void *arg) {

	bench_arg *ba = (bench_arg *)arg;

	int connfd = connect_tcpserver(ba->ip, ba->port);
	if (connfd < 0) {
		printf("  线程%d: connect 失败\n", ba->tid);
		ba->ok = 0;
		return NULL;
	}

	struct timeval tv0, tv1;
	gettimeofday(&tv0, NULL);

	char key[64];
	snprintf(key, sizeof(key), "bench%d", ba->tid);

	// 压测热路径命令内容固定, 预构造一次, 循环里直接 send, 不再每次 snprintf
	char del_cmd[MAX_RESP_SIZE], set_cmd[MAX_RESP_SIZE], get_cmd[MAX_RESP_SIZE];
	char resp[MAX_RESP_SIZE];
	int del_len = build_cmd(del_cmd, sizeof(del_cmd), "DEL", key, NULL);
	int set_len = build_cmd(set_cmd, sizeof(set_cmd), "SET", key, "x");
	int get_len = build_cmd(get_cmd, sizeof(get_cmd), "GET", key, NULL);

	// 0. 清理可能残留的旧 key (存在或不存在都算成功: :1 或 :0)
	if (send_all(connfd, del_cmd, del_len) < 0) goto fail;
	if (recv_reply(connfd, resp, sizeof(resp)) < 0) goto fail;

	// 1. SET 建立基线 (必须 +OK, 之后才能压)
	if (send_all(connfd, set_cmd, set_len) < 0) goto fail;
	if (recv_reply(connfd, resp, sizeof(resp)) < 0) goto fail;
	if (strcmp(resp, "+OK\r\n") != 0) {
		printf("  线程%d: SET 期望 +OK 实际 '%s'\n", ba->tid, resp);
		goto fail;
	}

	// 阶段1: 循环 SET 覆盖 (RESP 的 SET 是 Redis 覆盖语义, 永远 +OK, 无残留问题)
	for (int i = 0; i < ba->reqs; i++) {
		if (send_all(connfd, set_cmd, set_len) < 0) goto fail;
		if (recv_reply(connfd, resp, sizeof(resp)) < 0) goto fail;
		if (strcmp(resp, "+OK\r\n") != 0) {
			printf("  线程%d: SET 期望 +OK 实际 '%s'\n", ba->tid, resp);
			goto fail;
		}
	}

	// 阶段2: GET (固定 key, 期望 bulk $1\r\nx\r\n)
	for (int i = 0; i < ba->reqs; i++) {
		if (send_all(connfd, get_cmd, get_len) < 0) goto fail;
		if (recv_reply(connfd, resp, sizeof(resp)) < 0) goto fail;
		if (strcmp(resp, "$1\r\nx\r\n") != 0) {
			printf("  线程%d: GET 期望 $1\\r\\nx\\r\\n 实际 '%s'\n", ba->tid, resp);
			goto fail;
		}
	}

	gettimeofday(&tv1, NULL);
	ba->time_ms = (tv1.tv_sec - tv0.tv_sec) * 1000.0 + (tv1.tv_usec - tv0.tv_usec) / 1000.0;
	ba->ok = 1;
	close(connfd);
	return NULL;

fail:
	ba->ok = 0;
	close(connfd);
	return NULL;
}

// ---------- 主函数 ----------

int main(int argc, char *argv[]) {

	if (argc < 3) {
		printf("用法: %s <ip> <port> [threads] [reqs_per_thread]\n", argv[0]);
		return -1;
	}

	const char *ip = argv[1];
	int port = atoi(argv[2]);
	int threads = (argc >= 4) ? atoi(argv[3]) : 4;
	int reqs = (argc >= 5) ? atoi(argv[4]) : 10000;

	if (threads <= 0) threads = 1;
	if (reqs <= 0) reqs = 1;

	printf("===== 并发压测: ip=%s port=%d threads=%d reqs/thread=%d (总请求 %lld) =====\n",
	       ip, port, threads, reqs, (long long)threads * reqs * 2);

	pthread_t *tids = (pthread_t*)malloc(sizeof(pthread_t) * threads);
	bench_arg *args = (bench_arg*)malloc(sizeof(bench_arg) * threads);

	struct timeval t0, t1;
	gettimeofday(&t0, NULL);

	for (int i = 0; i < threads; i++) {
		args[i].tid = i;
		args[i].ip = ip;
		args[i].port = port;
		args[i].reqs = reqs;
		pthread_create(&tids[i], NULL, worker, &args[i]);
	}

	int ok_cnt = 0;
	double max_time = 0;
	for (int i = 0; i < threads; i++) {
		pthread_join(tids[i], NULL);
		if (args[i].ok) {
			ok_cnt++;
			if (args[i].time_ms > max_time) max_time = args[i].time_ms;
		}
		printf("  线程%d: %s, 耗时 %.2f ms, 单线程QPS %.0f\n",
		       i, args[i].ok ? "OK" : "FAIL", args[i].time_ms,
		       args[i].ok ? (2.0 * reqs) / args[i].time_ms * 1000 : 0);
	}

	gettimeofday(&t1, NULL);
	double wall_ms = (t1.tv_sec - t0.tv_sec) * 1000.0 + (t1.tv_usec - t0.tv_usec) / 1000.0;

	long long total_req = (long long)threads * reqs * 2;
	double qps = total_req * 1000.0 / wall_ms;

	printf("\n===== 结果 =====\n");
	printf("成功线程: %d/%d\n", ok_cnt, threads);
	printf("墙钟耗时: %.2f ms\n", wall_ms);
	printf("最慢线程: %.2f ms\n", max_time);
	printf("总请求: %lld\n", total_req);
	printf("整体 QPS: %.0f\n", qps);

	free(tids);
	free(args);

	return ok_cnt == threads ? 0 : 1;
}
