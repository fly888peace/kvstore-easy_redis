#ifndef __TEST_COMMON_H__
#define __TEST_COMMON_H__

// ============================================================
// 测试公共工具: 新版手动单元测试(test_rdb/test_aof/test_slave/test_mem)共用
//   - 网络收发 + RESP2 流水线装载/校验(与 test_10w 同套路, BATCH 500)
//   - "下一步·手动操作"提示块: 服务进程启停由人执行, 程序只管数据与校验
//   - 输出纪律: 进度每 1w 一行 + 最终汇总, 无逐条噪声
// 数据模型(与 test_10w 一致, 确定性生成, 重启/同步后可精确校验):
//   HSET h10w f_%06d v_%06d   (i = base .. base+count-1)
// ============================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define TC_BATCH        500              // 每批命令条数(约 30KB, 远小于服务端 64KB 缓冲)
#define TC_SEND_BUF     (512 * 1024)     // 一批拼帧用发送缓冲
#define TC_HASH_KEY     "h10w"
#define TC_PROBE_CNT    64               // wait-sync 抽样探针 key 数

// ---------- 基础网络(与 test_10w.c 同实现) ----------

static int tc_connect(const char *ip, unsigned short port) {
	int connfd = socket(AF_INET, SOCK_STREAM, 0);
	if (connfd < 0) {
		perror("socket");
		return -1;
	}

	struct timeval tv = {60, 0};   // 60s 收发超时: 万级批量中途的调度抖动不至于误伤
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

static int tc_recv_n(int fd, char *buf, int n) {
	int used = 0;
	while (used < n) {
		int r = recv(fd, buf + used, n - used, 0);
		if (r <= 0) return -1;
		used += r;
	}
	return used;
}

// 读一行(到 '\n', 含), 行内容去掉 \r\n
static int tc_recv_line(int fd, char *buf, int size) {
	int used = 0;
	while (used < size - 1) {
		char c;
		if (tc_recv_n(fd, &c, 1) < 0) return -1;
		if (c == '\n') break;
		buf[used++] = c;
	}
	buf[used] = '\0';
	return used;
}

static int tc_send_all(int fd, const char *buf, int len) {
	int sent = 0;
	while (sent < len) {
		int n = send(fd, buf + sent, len - sent, 0);
		if (n <= 0) return -1;
		sent += n;
	}
	return sent;
}

static double tc_now_sec(void) {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec + tv.tv_usec / 1000000.0;
}

// ---------- 命令帧构造 ----------

static void tc_gen_field(char *buf, int size, int idx) { snprintf(buf, size, "f_%06d", idx); }
static void tc_gen_value(char *buf, int size, int idx) { snprintf(buf, size, "v_%06d", idx); }

static int tc_build_hset(char *buf, int cap, int idx) {
	char field[32], value[32];
	tc_gen_field(field, sizeof(field), idx);
	tc_gen_value(value, sizeof(value), idx);
	return snprintf(buf, cap, "*4\r\n$4\r\nHSET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
		(int)strlen(TC_HASH_KEY), TC_HASH_KEY, (int)strlen(field), field, (int)strlen(value), value);
}

static int tc_build_hdel(char *buf, int cap, int idx) {
	char field[32];
	tc_gen_field(field, sizeof(field), idx);
	return snprintf(buf, cap, "*3\r\n$4\r\nHDEL\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
		(int)strlen(TC_HASH_KEY), TC_HASH_KEY, (int)strlen(field), field);
}

static int tc_build_hget(char *buf, int cap, int idx) {
	char field[32];
	tc_gen_field(field, sizeof(field), idx);
	return snprintf(buf, cap, "*3\r\n$4\r\nHGET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n",
		(int)strlen(TC_HASH_KEY), TC_HASH_KEY, (int)strlen(field), field);
}

// ---------- 流水线装载 / 校验(每 1w 一行进度, 汇总一行) ----------

// 插入 count 条(field 序号 = base + i), 返回 0 成功
static int tc_insert(int fd, int count, int base) {
	char *buf = (char *)malloc(TC_SEND_BUF);
	char line[128];
	if (!buf) return -1;

	double t0 = tc_now_sec();
	int i = 0, ok = 0, fail = 0;

	while (i < count) {
		int n = (count - i) < TC_BATCH ? (count - i) : TC_BATCH;
		int len = 0;
		for (int k = 0; k < n; k++)
			len += tc_build_hset(buf + len, TC_SEND_BUF - len, base + i + k);
		if (tc_send_all(fd, buf, len) < 0) {
			printf("  send failed at %d\n", i);
			free(buf);
			return -1;
		}
		for (int k = 0; k < n; k++) {
			if (tc_recv_line(fd, line, sizeof(line)) < 0) {
				printf("  recv failed at %d\n", i + k);
				free(buf);
				return -1;
			}
			if (line[0] == ':' && atoi(line + 1) == 1) ok++;
			else fail++;
		}
		i += n;
		if (i % 10000 == 0) {
			printf("  inserted %d / %d (%.1fs)\n", i, count, tc_now_sec() - t0);
			fflush(stdout);
		}
	}

	printf("  insert done: %d ok, %d failed, %.1fs (%.0f ops/s)\n",
		ok, fail, tc_now_sec() - t0, ok / (tc_now_sec() - t0 > 0 ? tc_now_sec() - t0 : 1));
	free(buf);
	return (fail == 0 && ok == count) ? 0 : -1;
}

// 删除 count 条, 返回 0 成功
static int tc_del(int fd, int count, int base) {
	char *buf = (char *)malloc(TC_SEND_BUF);
	char line[128];
	if (!buf) return -1;

	double t0 = tc_now_sec();
	int i = 0, ok = 0, miss = 0;

	while (i < count) {
		int n = (count - i) < TC_BATCH ? (count - i) : TC_BATCH;
		int len = 0;
		for (int k = 0; k < n; k++)
			len += tc_build_hdel(buf + len, TC_SEND_BUF - len, base + i + k);
		if (tc_send_all(fd, buf, len) < 0) {
			printf("  send failed at %d\n", i);
			free(buf);
			return -1;
		}
		for (int k = 0; k < n; k++) {
			if (tc_recv_line(fd, line, sizeof(line)) < 0) {
				printf("  recv failed at %d\n", i + k);
				free(buf);
				return -1;
			}
			if (line[0] == ':' && atoi(line + 1) == 1) ok++;
			else miss++;   // :0 = 不存在(重复删/删错范围)
		}
		i += n;
		if (i % 10000 == 0) {
			printf("  deleted %d / %d (%.1fs)\n", i, count, tc_now_sec() - t0);
			fflush(stdout);
		}
	}

	printf("  del done: %d deleted, %d not-exist, %.1fs (%.0f ops/s)\n",
		ok, miss, tc_now_sec() - t0, ok / (tc_now_sec() - t0 > 0 ? tc_now_sec() - t0 : 1));
	free(buf);
	return (ok == count) ? 0 : -1;
}

// 逐条 HGET 校验, 全对返回 0
static int tc_verify(int fd, int count, int base) {
	char *buf = (char *)malloc(TC_SEND_BUF);
	char *val = (char *)malloc(4096);
	char line[128];
	if (!buf || !val) { free(buf); free(val); return -1; }

	double t0 = tc_now_sec();
	int i = 0, miss = 0, mismatch = 0;

	while (i < count) {
		int n = (count - i) < TC_BATCH ? (count - i) : TC_BATCH;
		int len = 0;
		for (int k = 0; k < n; k++)
			len += tc_build_hget(buf + len, TC_SEND_BUF - len, base + i + k);
		if (tc_send_all(fd, buf, len) < 0) {
			printf("  send failed at %d\n", i);
			free(buf); free(val);
			return -1;
		}

		for (int k = 0; k < n; k++) {
			char type;
			if (tc_recv_n(fd, &type, 1) < 0) {
				printf("  recv failed at %d\n", i + k);
				free(buf); free(val);
				return -1;
			}
			int l = tc_recv_line(fd, line, sizeof(line));
			(void)l;

			if (type != '$') { mismatch++; continue; }
			int vlen = atoi(line);
			if (vlen < 0) {   // $-1: key 不存在
				miss++;
				if (miss <= 5) printf("  verify %d: MISSING (null bulk)\n", base + i + k);
				continue;
			}
			if (tc_recv_n(fd, val, vlen + 2) < 0) {
				printf("  recv body failed at %d\n", i + k);
				free(buf); free(val);
				return -1;
			}
			val[vlen] = '\0';

			char expect[32];
			tc_gen_value(expect, sizeof(expect), base + i + k);
			if (strcmp(val, expect) != 0) {
				mismatch++;
				if (mismatch <= 5) printf("  verify %d: value '%s' != expect '%s'\n", base + i + k, val, expect);
			}
		}
		i += n;
		if (i % 10000 == 0) {
			printf("  verified %d / %d (%.1fs)\n", i, count, tc_now_sec() - t0);
			fflush(stdout);
		}
	}

	int ret = (miss == 0 && mismatch == 0) ? 0 : -1;
	printf("  verify done: %d checked, %d missing, %d mismatched, %.1fs | RESULT: %s (%d/%d)\n",
		count, miss, mismatch, tc_now_sec() - t0,
		ret == 0 ? "CONSISTENT" : "INCONSISTENT", count - miss - mismatch, count);
	free(buf); free(val);
	return ret;
}

// 发送单条简单命令(如 SAVE), 应答一行存入 reply, 返回行长(<=0 失败)
static int tc_send_cmd_line(int fd, const char *resp_frame, char *reply, int rsize) {
	if (tc_send_all(fd, resp_frame, strlen(resp_frame)) < 0) return -1;
	return tc_recv_line(fd, reply, rsize);
}

// 抽样探针: 在 [base, base+count) 均匀取 TC_PROBE_CNT 个 key 逐个 HGET,
// 返回命中的 key 数(用于 wait-sync 轮询, DBSIZE 是桩不能用来数条数)
static int tc_probe_keys(int fd, int count, int base) {
	char *buf = (char *)malloc(TC_SEND_BUF);
	char line[128];
	char type;
	int hit = 0;
	int probes = count < TC_PROBE_CNT ? count : TC_PROBE_CNT;
	if (!buf) return -1;

	int len = 0;
	for (int k = 0; k < probes; k++) {
		int idx = base + (int)((long)count * k / probes);
		len += tc_build_hget(buf + len, TC_SEND_BUF - len, idx);
	}
	if (tc_send_all(fd, buf, len) < 0) { free(buf); return -1; }

	char val[256];   // 探针 value body(数据模型里固定 8B, 留足余量)
	for (int k = 0; k < probes; k++) {
		if (tc_recv_n(fd, &type, 1) < 0 || tc_recv_line(fd, line, sizeof(line)) < 0) {
			free(buf);
			return -1;
		}
		if (type == '$' && atoi(line) > 0) {
			int vlen = atoi(line);
			if (vlen + 2 > (int)sizeof(val)) {   // 数据模型里 value 固定 8B, 超长即流已错位
				printf("  probe: bulk %d too long, stream misaligned\n", vlen);
				free(buf);
				return -1;
			}
			if (tc_recv_n(fd, val, vlen + 2) < 0) {
				free(buf);
				return -1;
			}
			hit++;
		}
		// $-1(不存在)无 body; 其他类型按行读已消费完
	}
	free(buf);
	return hit;
}

// ---------- "下一步·手动操作"提示块 ----------

// 打印提示块开头(后续每行命令用 printf 直接给出, 便于复制粘贴)
static void tc_manual_header(const char *what) {
	printf("\n================ 下一步·手动操作(%s) ================\n", what);
}

static void tc_manual_footer(void) {
	printf("====================================================================\n\n");
}

#endif // __TEST_COMMON_H__
