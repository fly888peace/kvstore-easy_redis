// ============================================================
// hiredis 客户端兼容测试(第13条: redis-cli/hiredis/redis-benchmark 操作 kvstore)
// 用法: ./test_hiredis <ip> <port>
// 覆盖: String/Hash/ZSet CRUD + 特殊字符(空格/\r\n) + 批量 pipeline
// 输出: 每条 PASS/FAIL, 最后汇总
// ============================================================

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <hiredis/hiredis.h>

static int g_pass = 0, g_fail = 0;

static void check(const char *desc, int ok) {
	if (ok) { g_pass++; printf("  [PASS] %s\n", desc); }
	else    { g_fail++; printf("  [FAIL] %s\n", desc); }
}

// 断言 reply 是状态回复且内容等于 expected(如 "OK")
static int is_status(redisReply *r, const char *expected) {
	return r && r->type == REDIS_REPLY_STATUS && strcmp(r->str, expected) == 0;
}

// 断言 reply 是 bulk 且内容等于 expected
static int is_bulk(redisReply *r, const char *expected) {
	return r && r->type == REDIS_REPLY_STRING && strcmp(r->str, expected) == 0;
}

static void test_basic(redisContext *c) {
	redisReply *r;

	printf("== String (SET/GET/DEL) ==\n");
	r = redisCommand(c, "SET k1 hello");
	check("SET k1 hello", is_status(r, "OK")); freeReplyObject(r);

	r = redisCommand(c, "GET k1");
	check("GET k1 == hello", is_bulk(r, "hello")); freeReplyObject(r);

	r = redisCommand(c, "DEL k1");
	check("DEL k1 == 1", r && r->type == REDIS_REPLY_INTEGER && r->integer == 1); freeReplyObject(r);

	r = redisCommand(c, "GET k1");
	check("GET k1 不存在 -> null", r && r->type == REDIS_REPLY_NIL); freeReplyObject(r);

	printf("== Hash (HSET/HGET) ==\n");
	r = redisCommand(c, "HSET h1 f1 v1");
	check("HSET h1 f1 v1", r && r->type == REDIS_REPLY_INTEGER && r->integer == 1); freeReplyObject(r);

	r = redisCommand(c, "HGET h1 f1");
	check("HGET h1 f1 == v1", is_bulk(r, "v1")); freeReplyObject(r);

	printf("== ZSet (ZADD/ZSCORE) ==\n");
	r = redisCommand(c, "ZADD z1 100 member1");
	check("ZADD z1 100 member1", r && r->type == REDIS_REPLY_INTEGER && r->integer == 1); freeReplyObject(r);

	r = redisCommand(c, "ZSCORE z1 member1");
	check("ZSCORE z1 member1 == 100", is_bulk(r, "100")); freeReplyObject(r);
}

static void test_special_chars(redisContext *c) {
	redisReply *r;

	printf("== 特殊字符(二进制安全, bulk 按长度定界) ==\n");

	// 含空格的 key/value
	r = redisCommand(c, "SET %s %s", "my key", "hello world");
	check("SET 'my key' 'hello world'", is_status(r, "OK")); freeReplyObject(r);

	r = redisCommand(c, "GET %s", "my key");
	check("GET 'my key' == 'hello world'", is_bulk(r, "hello world")); freeReplyObject(r);

	// 含 \r\n 的 value(二进制安全的关键验证点)
	const char *crlf = "line1\r\nline2";
	r = redisCommand(c, "SET crlf_key %b", crlf, strlen(crlf));
	check("SET 含 \\r\\n 的 value", is_status(r, "OK")); freeReplyObject(r);

	r = redisCommand(c, "GET crlf_key");
	check("GET 含 \\r\\n 的 value 原样返回",
		r && r->type == REDIS_REPLY_STRING && r->len == (int)strlen(crlf) &&
		memcmp(r->str, crlf, strlen(crlf)) == 0);
	freeReplyObject(r);
}

static void test_pipeline(redisContext *c) {
	redisReply *r;

	printf("== 批量 pipeline(粘包处理) ==\n");

	// 一次发 100 条 SET(不开读), 再统一收 100 条响应
	const int N = 100;
	for (int i = 0; i < N; i++) {
		redisAppendCommand(c, "SET pk_%d %d", i, i);
	}
	int ok = 0;
	for (int i = 0; i < N; i++) {
		redisGetReply(c, (void **)&r);
		if (is_status(r, "OK")) ok++;
		freeReplyObject(r);
	}
	check("pipeline 100 条 SET 全部 OK", ok == N);

	// 批量 GET 校验
	for (int i = 0; i < N; i++) {
		redisAppendCommand(c, "GET pk_%d", i);
	}
	ok = 0;
	for (int i = 0; i < N; i++) {
		char expect[16];
		snprintf(expect, sizeof(expect), "%d", i);
		redisGetReply(c, (void **)&r);
		if (is_bulk(r, expect)) ok++;
		freeReplyObject(r);
	}
	check("pipeline 100 条 GET 值全部正确", ok == N);
}

int main(int argc, char *argv[]) {
	if (argc != 3) {
		printf("usage: %s <ip> <port>\n", argv[0]);
		return 1;
	}

	redisContext *c = redisConnect(argv[1], atoi(argv[2]));
	if (c == NULL || c->err) {
		printf("connect %s:%s failed: %s\n", argv[1], argv[2],
			c ? c->errstr : "no context");
		if (c) redisFree(c);
		return 1;
	}

	printf("hiredis 客户端兼容测试 (连接 %s:%s)\n", argv[1], argv[2]);
	test_basic(c);
	test_special_chars(c);
	test_pipeline(c);

	redisFree(c);

	printf("\n========== 结果: %d PASS, %d FAIL ==========\n", g_pass, g_fail);
	return g_fail == 0 ? 0 : 1;
}
