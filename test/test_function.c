// ============================================================
// 功能测试: String/Hash/ZSet 命令 + 特殊字符 + 大 value + 持久化命令
// 协议: RESP2 multibulk (与 redis-cli 同协议)
// 用法: ./test_function <ip> <port>
// 输出: 每条用例 PASS/FAIL, 最后汇总
//
// 自带迷你 RESP 客户端: 按响应类型(简单串/错误/整数/bulk/数组)收完整一条,
// bulk 按长度读——value 含 \r\n 也能精确断言(二进制安全)
// ============================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define MAX_RESP_SIZE (64 * 1024)

// ---------- 基础网络工具 ----------

int connect_tcpserver(const char *ip, unsigned short port) {

	int connfd = socket(AF_INET, SOCK_STREAM, 0);
	if (connfd < 0) {
		perror("socket");
		return -1;
	}

	// 5 秒收发超时: 服务端崩溃/挂起时用例快速失败, 不永久阻塞
	struct timeval tv = {5, 0};
	setsockopt(connfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(connfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

	struct sockaddr_in server_addr;
	memset(&server_addr, 0, sizeof(server_addr));
	server_addr.sin_family = AF_INET;
	server_addr.sin_addr.s_addr = inet_addr(ip);
	server_addr.sin_port = htons(port);

	if (connect(connfd, (struct sockaddr*)&server_addr, sizeof(server_addr)) != 0) {
		perror("connect");
		close(connfd);
		return -1;
	}

	return connfd;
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

// 对外: 收一条完整响应到 buf(末尾 \0), 返回总字节数
static int recv_reply(int connfd, char *buf, int size) {
	int off = 0;
	if (recv_reply_rec(connfd, buf, size, &off) < 0) return -1;
	buf[off] = '\0';
	return off;
}

// ---------- 命令/期望构造 ----------

// 拼 multibulk 命令: cmd + 可选参数(a1/a2/a3, NULL 结尾表示没这个参数)
// 例 build_cmd(buf, size, "SET", "k", "v", NULL) -> *3\r\n$3\r\nSET\r\n$1\r\nk\r\n$1\r\nv\r\n
static int build_cmd(char *buf, int size, const char *cmd, const char *a1, const char *a2, const char *a3) {
	const char *args[3] = { a1, a2, a3 };
	int nargs = 3;
	while (nargs > 0 && args[nargs - 1] == NULL) nargs --;

	int off = snprintf(buf, size, "*%d\r\n", nargs + 1);
	off += snprintf(buf + off, size - off, "$%d\r\n%s\r\n", (int)strlen(cmd), cmd);
	int i;
	for (i = 0; i < nargs; i++) {
		off += snprintf(buf + off, size - off, "$%d\r\n%s\r\n", (int)strlen(args[i]), args[i]);
	}
	return off;
}

// 拼期望的 bulk 响应: $len\r\ns\r\n
static int expect_bulk(char *buf, int size, const char *s) {
	return snprintf(buf, size, "$%d\r\n%s\r\n", (int)strlen(s), s);
}

// ---------- 断言 ----------

void testcase(int connfd, const char *msg, const char *pattern, const char *casename, int *pass, int *fail) {

	if (send(connfd, msg, strlen(msg), 0) < 0) {
		printf("==> FAILED -> %s, send error\n", casename);
		(*fail)++;
		return;
	}

	char result[MAX_RESP_SIZE];
	if (recv_reply(connfd, result, sizeof(result)) < 0) {
		printf("==> FAILED -> %s, recv error\n", casename);
		(*fail)++;
		return;
	}

	if (strcmp(result, pattern) == 0) {
		printf("==> PASS   -> %s\n", casename);
		(*pass)++;
	} else {
		printf("==> FAILED -> %s, 期望 '%s' 实际 '%s'\n", casename, pattern, result);
		(*fail)++;
	}
}

// ---------- String (array 引擎) CRUD ----------

void string_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE], expect[MAX_RESP_SIZE];

	build_cmd(cmd, sizeof(cmd), "DEL", "k1", NULL, NULL);
	testcase(connfd, cmd, ":0\r\n", "[string] DEL 初始空表删不存在k1", pass, fail);

	build_cmd(cmd, sizeof(cmd), "SET", "k1", "a", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[string] SET k1=a", pass, fail);

	build_cmd(cmd, sizeof(cmd), "GET", "k1", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "a");
	testcase(connfd, cmd, expect, "[string] GET k1 -> a", pass, fail);

	// Redis SET 覆盖语义: 已存在的 key 再 SET 也是 +OK
	build_cmd(cmd, sizeof(cmd), "SET", "k1", "b", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[string] SET k1=b (覆盖)", pass, fail);

	build_cmd(cmd, sizeof(cmd), "GET", "k1", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "b");
	testcase(connfd, cmd, expect, "[string] GET k1 -> b (覆盖生效)", pass, fail);

	build_cmd(cmd, sizeof(cmd), "EXISTS", "k1", NULL, NULL);
	testcase(connfd, cmd, ":1\r\n", "[string] EXISTS k1 -> 1", pass, fail);

	build_cmd(cmd, sizeof(cmd), "DEL", "k1", NULL, NULL);
	testcase(connfd, cmd, ":1\r\n", "[string] DEL k1", pass, fail);

	build_cmd(cmd, sizeof(cmd), "GET", "k1", NULL, NULL);
	testcase(connfd, cmd, "$-1\r\n", "[string] GET k1(删后) -> null bulk", pass, fail);

	build_cmd(cmd, sizeof(cmd), "EXISTS", "k1", NULL, NULL);
	testcase(connfd, cmd, ":0\r\n", "[string] EXISTS k1(删后) -> 0", pass, fail);

	// 回归: 删不存在后再写/读同 key, 引擎必须仍健康
	build_cmd(cmd, sizeof(cmd), "SET", "k1", "z", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[string] SET k1=z (删不存在后引擎仍健康)", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", "k1", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "z");
	testcase(connfd, cmd, expect, "[string] GET k1 -> z", pass, fail);

	// 多 key DEL: m1/m2 存在, m3 不存在 -> 删掉 2 个
	build_cmd(cmd, sizeof(cmd), "SET", "m1", "1", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[string] SET m1", pass, fail);
	build_cmd(cmd, sizeof(cmd), "SET", "m2", "2", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[string] SET m2", pass, fail);
	build_cmd(cmd, sizeof(cmd), "DEL", "m1", "m2", "m3");
	testcase(connfd, cmd, ":2\r\n", "[string] DEL m1 m2 m3 -> 2", pass, fail);

	// 小写命令: 大小写不敏感
	build_cmd(cmd, sizeof(cmd), "set", "lower", "ok", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[string] 小写 set", pass, fail);

	// PING
	build_cmd(cmd, sizeof(cmd), "PING", NULL, NULL, NULL);
	testcase(connfd, cmd, "+PONG\r\n", "[string] PING -> PONG", pass, fail);
}

// ---------- 特殊字符测试 (key/value 含空格、\r\n、数字开头) ----------

void special_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE], expect[MAX_RESP_SIZE];

	// key/value 含空格
	build_cmd(cmd, sizeof(cmd), "SET", "my key", "hello world", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[special] SET 'my key'='hello world'", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", "my key", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "hello world");
	testcase(connfd, cmd, expect, "[special] GET 'my key' -> hello world", pass, fail);

	// key 数字开头
	build_cmd(cmd, sizeof(cmd), "SET", "123abc", "v1", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[special] SET '123abc'='v1'", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", "123abc", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "v1");
	testcase(connfd, cmd, expect, "[special] GET '123abc' -> v1", pass, fail);

	// key 以空格开头: bulk 按长度定界, 前导空格也是数据
	build_cmd(cmd, sizeof(cmd), "SET", " abc", "sv", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[special] SET ' abc'(前导空格key)", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", " abc", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "sv");
	testcase(connfd, cmd, expect, "[special] GET ' abc' -> sv", pass, fail);

	// value 前后都带空格
	build_cmd(cmd, sizeof(cmd), "SET", "pad", " x ", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[special] SET 'pad'=' x '", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", "pad", NULL, NULL);
	expect_bulk(expect, sizeof(expect), " x ");
	testcase(connfd, cmd, expect, "[special] GET 'pad' -> ' x '", pass, fail);

	// key 含 \r\n: 请求按长度定界, 往返完整
	build_cmd(cmd, sizeof(cmd), "SET", "a\r\nb", "kv", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[special] SET 'a\\r\\nb'(key含CRLF)", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", "a\r\nb", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "kv");
	testcase(connfd, cmd, expect, "[special] GET 'a\\r\\nb' -> kv", pass, fail);

	// value 含 \r\n: bulk 响应按长度定界, 不再是"按行框架"的旧边界
	build_cmd(cmd, sizeof(cmd), "SET", "multi", "line1\r\nline2", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[special] SET multi='line1\\r\\nline2'", pass, fail);
	build_cmd(cmd, sizeof(cmd), "GET", "multi", NULL, NULL);
	expect_bulk(expect, sizeof(expect), "line1\r\nline2");
	testcase(connfd, cmd, expect, "[special] GET multi(value含CRLF, 二进制安全)", pass, fail);
}

// ---------- 大 value 测试 (8KB, 验证 bulk 长度定界 + 缓冲区) ----------

void bigvalue_test(int connfd, int *pass, int *fail) {

	char value[8192];
	memset(value, 'x', sizeof(value) - 1);
	value[sizeof(value) - 1] = '\0';

	char cmd[MAX_RESP_SIZE];
	build_cmd(cmd, sizeof(cmd), "SET", "big", value, NULL);
	testcase(connfd, cmd, "+OK\r\n", "[bigvalue] SET 8191B value", pass, fail);

	// 期望: $8191\r\n + value + \r\n
	char expect[MAX_RESP_SIZE];
	int off = snprintf(expect, sizeof(expect), "$%d\r\n", (int)strlen(value));
	memcpy(expect + off, value, strlen(value));
	off += strlen(value);
	memcpy(expect + off, "\r\n", 2);
	off += 2;
	expect[off] = '\0';

	build_cmd(cmd, sizeof(cmd), "GET", "big", NULL, NULL);
	testcase(connfd, cmd, expect, "[bigvalue] GET 8191B 完整取回", pass, fail);
}

// ---------- Hash (hash 引擎) ----------

void hash_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE], expect[MAX_RESP_SIZE];

	// 初始空表删不存在 field
	build_cmd(cmd, sizeof(cmd), "HDEL", "h1", "f1", NULL);
	testcase(connfd, cmd, ":0\r\n", "[hash] HDEL 初始空表删不存在h1/f1", pass, fail);

	build_cmd(cmd, sizeof(cmd), "HSET", "h1", "f1", "v1");
	testcase(connfd, cmd, ":1\r\n", "[hash] HSET h1 f1=v1", pass, fail);

	build_cmd(cmd, sizeof(cmd), "HGET", "h1", "f1", NULL);
	expect_bulk(expect, sizeof(expect), "v1");
	testcase(connfd, cmd, expect, "[hash] HGET h1 f1 -> v1", pass, fail);

	// 覆盖已存在 field
	build_cmd(cmd, sizeof(cmd), "HSET", "h1", "f1", "v2");
	testcase(connfd, cmd, ":1\r\n", "[hash] HSET h1 f1=v2 (覆盖)", pass, fail);
	build_cmd(cmd, sizeof(cmd), "HGET", "h1", "f1", NULL);
	expect_bulk(expect, sizeof(expect), "v2");
	testcase(connfd, cmd, expect, "[hash] HGET h1 f1 -> v2 (覆盖生效)", pass, fail);

	// field 不含空格但 value 含
	build_cmd(cmd, sizeof(cmd), "HSET", "h2", "name", "hello world");
	testcase(connfd, cmd, ":1\r\n", "[hash] HSET h2 name='hello world'", pass, fail);
	build_cmd(cmd, sizeof(cmd), "HGET", "h2", "name", NULL);
	expect_bulk(expect, sizeof(expect), "hello world");
	testcase(connfd, cmd, expect, "[hash] HGET h2 name -> hello world", pass, fail);

	build_cmd(cmd, sizeof(cmd), "HEXISTS", "h1", "f1", NULL);
	testcase(connfd, cmd, ":1\r\n", "[hash] HEXISTS h1 f1 -> 1", pass, fail);
	build_cmd(cmd, sizeof(cmd), "HEXISTS", "h1", "no", NULL);
	testcase(connfd, cmd, ":0\r\n", "[hash] HEXISTS h1 no -> 0", pass, fail);

	// HGETALL: 单 field 的 key 顺序确定, 精确断言 *2\r\n$f\r\nf\r\n$v\r\nv\r\n
	build_cmd(cmd, sizeof(cmd), "HGETALL", "h2", NULL, NULL);
	testcase(connfd, cmd, "*2\r\n$4\r\nname\r\n$11\r\nhello world\r\n", "[hash] HGETALL h2", pass, fail);

	// 不存在的 key -> 空数组
	build_cmd(cmd, sizeof(cmd), "HGETALL", "h_none", NULL, NULL);
	testcase(connfd, cmd, "*0\r\n", "[hash] HGETALL 不存在key -> 空数组", pass, fail);

	build_cmd(cmd, sizeof(cmd), "HDEL", "h1", "f1", NULL);
	testcase(connfd, cmd, ":1\r\n", "[hash] HDEL h1 f1", pass, fail);
	build_cmd(cmd, sizeof(cmd), "HGET", "h1", "f1", NULL);
	testcase(connfd, cmd, "$-1\r\n", "[hash] HGET h1 f1(删后) -> null bulk", pass, fail);
}

// ---------- ZSet (skiplist 引擎) ----------
// 语义限制: ZRANGE 按 member 字典序(非 score 序)

void zset_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE], expect[MAX_RESP_SIZE];

	build_cmd(cmd, sizeof(cmd), "ZADD", "z1", "10", "a");
	testcase(connfd, cmd, ":1\r\n", "[zset] ZADD z1 10 a", pass, fail);
	build_cmd(cmd, sizeof(cmd), "ZADD", "z1", "20", "b");
	testcase(connfd, cmd, ":1\r\n", "[zset] ZADD z1 20 b", pass, fail);
	build_cmd(cmd, sizeof(cmd), "ZADD", "z1", "30", "c");
	testcase(connfd, cmd, ":1\r\n", "[zset] ZADD z1 30 c", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZSCORE", "z1", "b", NULL);
	expect_bulk(expect, sizeof(expect), "20");
	testcase(connfd, cmd, expect, "[zset] ZSCORE z1 b -> 20", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZSCORE", "z1", "no", NULL);
	testcase(connfd, cmd, "$-1\r\n", "[zset] ZSCORE z1 no -> null", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZCARD", "z1", NULL, NULL);
	testcase(connfd, cmd, ":3\r\n", "[zset] ZCARD z1 -> 3", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZRANGE", "z1", "0", "-1");
	testcase(connfd, cmd, "*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n", "[zset] ZRANGE z1 0 -1 -> a b c", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZRANGE", "z1", "0", "1");
	testcase(connfd, cmd, "*2\r\n$1\r\na\r\n$1\r\nb\r\n", "[zset] ZRANGE z1 0 1 -> a b", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZRANGE", "z1", "-1", "-1");
	testcase(connfd, cmd, "*1\r\n$1\r\nc\r\n", "[zset] ZRANGE z1 -1 -1 -> c (负下标)", pass, fail);

	// 覆盖已有 member 的 score
	build_cmd(cmd, sizeof(cmd), "ZADD", "z1", "99", "a");
	testcase(connfd, cmd, ":1\r\n", "[zset] ZADD z1 99 a (覆盖score)", pass, fail);
	build_cmd(cmd, sizeof(cmd), "ZSCORE", "z1", "a", NULL);
	expect_bulk(expect, sizeof(expect), "99");
	testcase(connfd, cmd, expect, "[zset] ZSCORE z1 a -> 99 (覆盖生效)", pass, fail);

	build_cmd(cmd, sizeof(cmd), "ZREM", "z1", "b", NULL);
	testcase(connfd, cmd, ":1\r\n", "[zset] ZREM z1 b", pass, fail);
	build_cmd(cmd, sizeof(cmd), "ZREM", "z1", "b", NULL);
	testcase(connfd, cmd, ":0\r\n", "[zset] ZREM z1 b (再删) -> 0", pass, fail);
	build_cmd(cmd, sizeof(cmd), "ZCARD", "z1", NULL, NULL);
	testcase(connfd, cmd, ":2\r\n", "[zset] ZCARD z1(删b后) -> 2", pass, fail);
	build_cmd(cmd, sizeof(cmd), "ZRANGE", "z1", "0", "-1");
	testcase(connfd, cmd, "*2\r\n$1\r\na\r\n$1\r\nc\r\n", "[zset] ZRANGE z1 0 -1(删b后) -> a c", pass, fail);
}

// ---------- 持久化命令 ----------

void persist_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE];

	build_cmd(cmd, sizeof(cmd), "SAVE", NULL, NULL, NULL);
	testcase(connfd, cmd, "+OK\r\n", "[persist] SAVE (RDB dump)", pass, fail);

	build_cmd(cmd, sizeof(cmd), "REWRITE", NULL, NULL, NULL);
	testcase(connfd, cmd, "+OK\r\n", "[persist] REWRITE (AOF rewrite)", pass, fail);
}

// ---------- 未知命令测试 ----------
// 未知命令统一 -ERR, 不能崩服务端

void unknown_cmd_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE];

	build_cmd(cmd, sizeof(cmd), "FOO", "k1", NULL, NULL);
	testcase(connfd, cmd, "-ERR unknown command 'FOO'\r\n", "[unknown] FOO k1", pass, fail);

	// XSET 不在命令表: 应回错误, 且不会进 AOF(错误响应)
	build_cmd(cmd, sizeof(cmd), "XSET", "k1", "v", NULL);
	testcase(connfd, cmd, "-ERR unknown command 'XSET'\r\n", "[unknown] XSET k1 v", pass, fail);
}

// ---------- KEYS 测试 ----------

void keys_test(int connfd, int *pass, int *fail) {

	char cmd[MAX_RESP_SIZE];

	build_cmd(cmd, sizeof(cmd), "KEYS", "bench_*", NULL, NULL);
	testcase(connfd, cmd, "*0\r\n", "[keys] KEYS bench_* 空表 -> 空数组", pass, fail);

	build_cmd(cmd, sizeof(cmd), "SET", "dish_1", "noodles", NULL);
	testcase(connfd, cmd, "+OK\r\n", "[keys] SET dish_1", pass, fail);
	build_cmd(cmd, sizeof(cmd), "KEYS", "dish_*", NULL, NULL);
	testcase(connfd, cmd, "*1\r\n$6\r\ndish_1\r\n", "[keys] KEYS dish_* -> dish_1", pass, fail);

	build_cmd(cmd, sizeof(cmd), "DEL", "dish_1", NULL, NULL);
	testcase(connfd, cmd, ":1\r\n", "[keys] 清理 dish_1", pass, fail);
}

// ---------- 主函数 ----------

int main(int argc, char *argv[]) {

	if (argc != 3) {
		printf("用法: %s <ip> <port>\n", argv[0]);
		return -1;
	}

	int connfd = connect_tcpserver(argv[1], atoi(argv[2]));
	if (connfd < 0) {
		printf("连接失败\n");
		return -1;
	}

	int pass = 0, fail = 0;

	printf("========== String(array引擎) 测试 ==========\n");
	string_test(connfd, &pass, &fail);

	printf("\n========== Hash(hash引擎) 测试 ==========\n");
	hash_test(connfd, &pass, &fail);

	printf("\n========== ZSet(skiplist引擎) 测试 ==========\n");
	zset_test(connfd, &pass, &fail);

	printf("\n========== 特殊字符测试 ==========\n");
	special_test(connfd, &pass, &fail);

	printf("\n========== 大 value 测试 ==========\n");
	bigvalue_test(connfd, &pass, &fail);

	printf("\n========== KEYS 测试 ==========\n");
	keys_test(connfd, &pass, &fail);

	printf("\n========== 持久化命令 ==========\n");
	persist_test(connfd, &pass, &fail);

	printf("\n========== 未知命令 ==========\n");
	unknown_cmd_test(connfd, &pass, &fail);

	close(connfd);

	printf("\n========== 结果: %d PASS, %d FAIL ==========\n", pass, fail);
	return fail > 0 ? 1 : 0;
}
