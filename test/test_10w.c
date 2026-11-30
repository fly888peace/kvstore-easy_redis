// ============================================================
// 万级数据插入/校验工具(10w 持久化演示 / 主从 5w+5w 演示共用)
// 协议: RESP2 multibulk, 与 redis-cli 同协议
//
// 用法:
//   ./test_10w <ip> <port> insert <count>   # 插入 count 条(HSET)
//   ./test_10w <ip> <port> verify <count>   # 逐条校验(HGET), 全对 exit 0
//   ./test_10w <ip> <port> del <count>      # 删除 count 条(HDEL, 配合 insert 做内存回收观察)
//
// 数据模型(确定性生成, 重启/同步后可精确校验):
//   HSET h10w f_%06d v_%06d   (i = 0..count-1)
//   用 hash 引擎承载: 链地址法无条目上限(array 引擎有 1024 上限)
//
// 吞吐关键: pipeline 批量收发——每批 500 条命令拼帧一次 send,
// 服务端粘包处理逐条执行逐条回包, 客户端收满 500 个响应再发下一批,
// 避免单请求 RTT 开销(万级数据量的可行性前提)
//
// 输出节制: 每万条一行进度 + 最终汇总, 无逐条噪声打印
// 退出码: 0 成功(verify 全对), 非 0 失败
// ============================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define BATCH 500                 // 每批命令条数(约 30KB, 远小于服务端 64KB 缓冲)
#define SEND_BUF (512 * 1024)     // 客户端发送缓冲(一批拼帧用)
#define HASH_KEY "h10w"

// ---------- 基础网络 ----------

static int connect_tcpserver(const char *ip, unsigned short port) {
	int connfd = socket(AF_INET, SOCK_STREAM, 0);
	if (connfd < 0) {
		perror("socket");
		return -1;
	}

	// 60s 收发超时: 万级批量中途的调度抖动不至于误伤
	struct timeval tv = {60, 0};
	setsockopt(connfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(connfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(port);
	addr.sin_addr.s_addr = inet_addr(ip);

	if (connect(connfd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
		perror("connect");
		close(connfd);
		return -1;
	}
	return connfd;
}

static int recv_n(int fd, char *buf, int n) {
	int used = 0;
	while (used < n) {
		int r = recv(fd, buf + used, n - used, 0);
		if (r <= 0) return -1;
		used += r;
	}
	return used;
}

// 读一行(到 '\n', 含), 返回长度; 行内容去掉 \r\n 存入 buf
static int recv_line(int fd, char *buf, int size) {
	int used = 0;
	while (used < size - 1) {
		char c;
		if (recv_n(fd, &c, 1) < 0) return -1;
		if (c == '\n') break;
		buf[used++] = c;
	}
	buf[used] = '\0';
	return used;
}

static int send_all(int fd, const char *buf, int len) {
	int sent = 0;
	while (sent < len) {
		int n = send(fd, buf + sent, len - sent, 0);
		if (n <= 0) return -1;
		sent += n;
	}
	return sent;
}

// ---------- 命令帧构造 ----------

// field/value 确定性生成: f_000123 / v_000123
static void gen_field(char *buf, int size, int idx) { snprintf(buf, size, "f_%06d", idx); }
static void gen_value(char *buf, int size, int idx) { snprintf(buf, size, "v_%06d", idx); }

// HSET h10w f_xxx v_xxx -> 返回帧长
static int build_hset(char *buf, int cap, int idx) {
	char field[32], value[32];
	gen_field(field, sizeof(field), idx);
	gen_value(value, sizeof(value), idx);
	return snprintf(buf, cap,
		"*4\r\n$4\r\nHSET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
		(int)strlen(HASH_KEY), HASH_KEY, (int)strlen(field), field, (int)strlen(value), value);
}

// HGET h10w f_xxx -> 返回帧长
static int build_hget(char *buf, int cap, int idx) {
	char field[32];
	gen_field(field, sizeof(field), idx);
	return snprintf(buf, cap,
		"*3\r\n$4\r\nHGET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
		(int)strlen(HASH_KEY), HASH_KEY, (int)strlen(field), field);
}

// HDEL h10w f_xxx -> 返回帧长
static int build_hdel(char *buf, int cap, int idx) {
	char field[32];
	gen_field(field, sizeof(field), idx);
	return snprintf(buf, cap,
		"*3\r\n$4\r\nHDEL\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
		(int)strlen(HASH_KEY), HASH_KEY, (int)strlen(field), field);
}

// ---------- insert / verify ----------

static double now_sec(void) {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1000000.0;
}

static int do_insert(int fd, int count, int base) {
	char *buf = (char *)malloc(SEND_BUF);
	char line[128];
	if (!buf) return -1;

	double t0 = now_sec();
	int i = 0, ok = 0, fail = 0, aborted = 0;

	while (i < count && !aborted) {
		// 拼一批(field 序号 = base + i, 两批数据不互相覆盖)
		int n = (count - i) < BATCH ? (count - i) : BATCH;
		int len = 0;
		for (int k = 0; k < n; k++) {
			len += build_hset(buf + len, SEND_BUF - len, base + i + k);
		}
		if (send_all(fd, buf, len) < 0) {
			printf("send failed at %d\n", i);
			aborted = 1;
			break;
		}

		// 收 n 个整数响应(HSET 成功回 :1\r\n)
		for (int k = 0; k < n; k++) {
			if (recv_line(fd, line, sizeof(line)) < 0) {
				printf("recv failed at %d\n", i + k);
				aborted = 1;
				break;
			}
			if (line[0] == ':' && atoi(line + 1) == 1) {
				ok++;
			} else {
				fail++;
				printf("insert %d: unexpected reply '%s'\n", base + i + k, line);
				if (fail > 10) { aborted = 1; break; }   // 响应错位, 快速失败
			}
		}
		if (aborted) break;
		i += n;

		if (i % 10000 == 0) {
			printf("  inserted %d / %d (%.1fs)\n", i, count, now_sec() - t0);
			fflush(stdout);
		}
	}

	double dt = now_sec() - t0;
	printf("insert done: %d ok, %d failed (expect %d), %.1fs (%.0f ops/s)\n",
		ok, fail, count, dt, ok / (dt > 0 ? dt : 1));
	free(buf);
	return (fail == 0 && ok == count) ? 0 : -1;
}

// 删除 count 条(HDEL): 与 insert 相同的确定性 field 序列, 用于内存回收观察
// 应答 :1=删除成功, :0=field 本不存在
static int do_del(int fd, int count, int base) {
	char *buf = (char *)malloc(SEND_BUF);
	char line[128];
	if (!buf) return -1;

	double t0 = now_sec();
	int i = 0, ok = 0, miss = 0, aborted = 0;

	while (i < count && !aborted) {
		int n = (count - i) < BATCH ? (count - i) : BATCH;
		int len = 0;
		for (int k = 0; k < n; k++) {
			len += build_hdel(buf + len, SEND_BUF - len, base + i + k);
		}
		if (send_all(fd, buf, len) < 0) {
			printf("send failed at %d\n", i);
			aborted = 1;
			break;
		}

		for (int k = 0; k < n; k++) {
			if (recv_line(fd, line, sizeof(line)) < 0) {
				printf("recv failed at %d\n", i + k);
				aborted = 1;
				break;
			}
			if (line[0] == ':' && atoi(line + 1) == 1) {
				ok++;
			} else {
				miss++;   // :0 = field 不存在
				if (miss <= 5) printf("del %d: not exist ('%s')\n", base + i + k, line);
				if (miss > 10) { aborted = 1; break; }   // 大面积不存在, 快速失败
			}
		}
		if (aborted) break;
		i += n;

		if (i % 10000 == 0) {
			printf("  deleted %d / %d (%.1fs)\n", i, count, now_sec() - t0);
			fflush(stdout);
		}
	}

	double dt = now_sec() - t0;
	printf("del done: %d deleted, %d not-exist (expect %d), %.1fs (%.0f ops/s)\n",
		ok, miss, count, dt, ok / (dt > 0 ? dt : 1));
	free(buf);
	return (ok == count) ? 0 : -1;
}

static int do_verify(int fd, int count, int base) {
	char *buf = (char *)malloc(SEND_BUF);
	char *val = (char *)malloc(4096);
	char line[128];
	if (!buf || !val) { free(buf); free(val); return -1; }

	double t0 = now_sec();
	int i = 0, miss = 0, mismatch = 0;

	while (i < count) {
		int n = (count - i) < BATCH ? (count - i) : BATCH;
		int len = 0;
		for (int k = 0; k < n; k++) {
			len += build_hget(buf + len, SEND_BUF - len, i + k);
		}
		if (send_all(fd, buf, len) < 0) { printf("send failed at %d\n", i); break; }

		for (int k = 0; k < n; k++) {
			char type;
			if (recv_n(fd, &type, 1) < 0) { printf("recv failed at %d\n", i + k); return -1; }
			int l = recv_line(fd, line, sizeof(line));
			(void)l;

			if (type != '$') { printf("verify %d: bad reply type '%c'\n", i + k, type); mismatch++; continue; }
			int vlen = atoi(line);
			if (vlen < 0) {   // $-1: key 不存在
				miss++;
				if (miss <= 5) printf("verify %d: MISSING (null bulk)\n", i + k);
				continue;
			}
			if (recv_n(fd, val, vlen + 2) < 0) { printf("recv body failed at %d\n", i + k); return -1; }
			val[vlen] = '\0';

			char expect[32];
			gen_value(expect, sizeof(expect), i + k);
			if (strcmp(val, expect) != 0) {
				mismatch++;
				if (mismatch <= 5) printf("verify %d: value '%s' != expect '%s'\n", i + k, val, expect);
			}
		}
		i += n;

		if (i % 10000 == 0) {
			printf("  verified %d / %d (%.1fs)\n", i, count, now_sec() - t0);
			fflush(stdout);
		}
	}

	double dt = now_sec() - t0;
	printf("verify done: %d checked, %d missing, %d mismatched, %.1fs (%.0f ops/s)\n",
		i, miss, mismatch, dt, i / (dt > 0 ? dt : 1));
	if (miss == 0 && mismatch == 0) {
		printf("RESULT: CONSISTENT (%d/%d)\n", count, count);
	} else {
		printf("RESULT: INCONSISTENT (expect %d, missing %d, mismatch %d)\n", count, miss, mismatch);
	}
	free(buf);
	free(val);
	return (miss == 0 && mismatch == 0) ? 0 : -1;
}

int main(int argc, char *argv[]) {
	if (argc != 5 && argc != 6) {
		printf("usage: %s <ip> <port> insert|del|verify <count> [base]\n", argv[0]);
		return 1;
	}

	const char *ip = argv[1];
	int port = atoi(argv[2]);
	const char *mode = argv[3];
	int count = atoi(argv[4]);
	int base = (argc == 6) ? atoi(argv[5]) : 0;   // field 序号起始偏移(两批数据不互相覆盖)
	if (port <= 0 || count <= 0 || base < 0 ||
	    (strcmp(mode, "insert") != 0 && strcmp(mode, "verify") != 0 && strcmp(mode, "del") != 0)) {
		printf("usage: %s <ip> <port> insert|del|verify <count> [base]\n", argv[0]);
		return 1;
	}

	int fd = connect_tcpserver(ip, (unsigned short)port);
	if (fd < 0) {
		printf("connect %s:%d failed\n", ip, port);
		return 1;
	}

	int ret;
	if (strcmp(mode, "insert") == 0) {
		ret = do_insert(fd, count, base);
	} else if (strcmp(mode, "del") == 0) {
		ret = do_del(fd, count, base);
	} else {
		ret = do_verify(fd, count, base);
	}

	close(fd);
	return ret == 0 ? 0 : 1;
}
