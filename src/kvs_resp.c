#include "kvs_resp.h"
#include <fnmatch.h>
#include <unistd.h>
#include <errno.h>

// RESP 模式引擎映射:
//   String (SET/GET/DEL/KEYS/EXISTS) -> array 引擎
//   Hash   (HSET/HGET/HDEL/HEXISTS/HGETALL) -> hash 引擎(组合键)
//   ZSet   (ZADD/ZSCORE/ZREM/ZCARD/ZRANGE) -> skiplist 引擎(组合键)
// rbtree 引擎保留编译但不出命令(学习用途, 无外部命名空间)

extern kvs_array_t global_array;
extern kvs_hash_t global_hash;
extern kvs_skiplist_t global_skiplist;

// 单条命令最大参数个数(定义在 kvs_resp.h, kvs_protocol 的 argv 也要用)

// HGETALL/ZCARD/ZRANGE 前缀扫描时 key 的栈上缓冲上限
// (超长 key 直接报错, 避免放大栈占用)
#define RESP_MAX_KEYLEN 256

// hash/zset 组合键分隔符: 单元分隔符 \x1f, 正常业务 key 不会包含
// (key 若含 \x1f, HGETALL/全量同步的拆分会错位, 本项目可接受)
#define RESP_KEY_SEP '\x1f'

// 拼组合键 "key\x1ffield" 到 buf(cap 至少 klen+flen+2), 返回总长度
static int resp_composite_key(char *buf, const char *key, const char *field) {
	int klen = (int)strlen(key), flen = (int)strlen(field);
	memcpy(buf, key, klen);
	buf[klen] = RESP_KEY_SEP;
	memcpy(buf + klen + 1, field, flen);
	buf[klen + 1 + flen] = '\0';
	return klen + 1 + flen;
}

// 在组合键里找分隔符, 拆回 (key, field)
// key_cap/field_cap 是两个输出缓冲容量, 任一侧超长返回 -1
static int resp_split_composite(const char *ck, char *key, int key_cap, char *field, int field_cap) {
	const char *sep = strchr(ck, RESP_KEY_SEP);
	if (!sep) return -1;
	int klen = (int)(sep - ck);
	int flen = (int)strlen(sep + 1);
	if (klen >= key_cap || flen >= field_cap) return -1;
	memcpy(key, ck, klen); key[klen] = '\0';
	memcpy(field, sep + 1, flen); field[flen] = '\0';
	return klen;
}

// 组合键堆分配(网络 key 可达 64KB, 不放栈上)
// 返回拼好的堆 buffer(长度写入 *out_len), 失败 NULL
static char *resp_make_composite(const char *key, const char *field, int *out_len) {
	int cap = (int)strlen(key) + (int)strlen(field) + 2;
	char *buf = kvs_malloc(cap);
	if (!buf) return NULL;
	*out_len = resp_composite_key(buf, key, field);
	return buf;
}


// ==================== 解析 ====================

// 半包判断: 完整请求 = *argc\r\n + argc x ($len\r\n + len字节 + \r\n)
// 按长度跳内容, 内容里含 \r\n / \0 / 空格都无影响
// 返回: >0 完整消息字节数 / -1 数据不够(半包, 等 recv 补) / -2 协议错误
//
// 关键修复(主从全量同步丢数据的根因):
//   recv 结束位置恰好落在"上一个参数的 \r\n 之后、下一个 $ 还没到"时,
//   属于半包(应 -1 等更多数据), 旧代码 p==end 误判 -2 ——
//   调用方(server_reader / slave recv_loop)对 -2 会整缓冲丢弃,
//   一次丢上千条命令(实测 37700 字节 ≈ 725 条, missing 数与此吻合)。
//   同理: '*' 或 '$' 后面数字还没到(p==end 且无数字)也是半包。
//   "已收到字节但不是预期字符"(p<end 且失配)才真正判 -2。
int resp_message_length(const char *msg, int length) {
	if (!msg || length <= 0) return -2;

	const char *p = msg;
	const char *end = msg + length;

	// 1a. inline 命令(如 redis-benchmark -t ping 的 PING): 一行文本, 以 \n 结尾
	//     找不到换行 = 半包(等更多数据); 缓冲满仍无换行 = 协议错误(防卡死)
	if (*p != '*') {
		const char *nl = (const char *)memchr(p, '\n', (size_t)length);
		if (!nl) return (length >= KV_BUFFER_SIZE) ? -2 : -1;
		return (int)(nl - p + 1);              // 含结尾 \n(以及可能的 \r)
	}

	// 1b. 数组头 *argc\r\n
	p ++;
	int argc = 0, has_digit = 0, ndigit = 0;
	while (p < end && *p >= '0' && *p <= '9') {
		if (++ ndigit > 6) return -2;   // 防恶意超长数字串把 int 乘溢出
		argc = argc * 10 + (*p - '0');
		p ++; has_digit = 1;
	}
	if (!has_digit) {
		// '*' 后数字未到: 半包; 已到但非数字: 协议错误
		if (p == end) return -1;
		return -2;
	}
	if (argc <= 0 || argc > RESP_MAX_ARGV) return -2;
	if (p + 2 > end) return -1;                // \r\n 还没收全
	if (p[0] != '\r' || p[1] != '\n') return -2;
	p += 2;

	// 2. 逐个参数: $len\r\n + len字节内容 + \r\n
	int i;
	for (i = 0; i < argc; i++) {
		if (p == end) return -1;        // 下一个参数的 $ 还没到: 半包(旧代码误判 -2)
		if (*p != '$') return -2;
		p ++;
		int len = 0; has_digit = 0, ndigit = 0;
		while (p < end && *p >= '0' && *p <= '9') {
			if (++ ndigit > 6) return -2;   // 防恶意超长数字串把 int 乘溢出
			len = len * 10 + (*p - '0');
			p ++; has_digit = 1;
		}
		if (!has_digit) {
			// '$' 后数字未到: 半包; 已到但非数字: 协议错误
			if (p == end) return -1;
			return -2;
		}
		if (len < 0 || len >= KV_BUFFER_SIZE) return -2;  // 防超大长度
		if (p + 2 > end) return -1;            // 长度行的 \r\n 还没收全
		if (p[0] != '\r' || p[1] != '\n') return -2;
		p += 2;
		if (p + len + 2 > end) return -1;      // 内容 + 尾部 \r\n 还没收全
		p += len;
		if (p[0] != '\r' || p[1] != '\n') return -2;
		p += 2;
	}

	return (int)(p - msg);
}

// 就地拆参数: 扫描逻辑同上, 参数起始指针存 argv, 尾部 \r 原地改写 \0
// 调用前提: 网络层已用 resp_message_length 确认是一条完整消息
int resp_parse_argv(char *msg, int length, char *argv[], int max) {
	if (!msg || length <= 0 || !argv || max <= 0) return -1;

	char *p = msg;
	char *end = msg + length;

	// inline 命令: 按空白分词, 就地改 \0, 去掉行尾 \r\n
	// (只支持 multibulk 的二进制安全场景仍走下面; inline 是兼容 redis-benchmark 等客户端)
	if (*p != '*') {
		char *q = msg + length;
		while (q > msg && (q[-1] == '\n' || q[-1] == '\r')) q --;  // 去行尾
		*q = '\0';
		int argc = 0;
		char *s = msg;
		while (s < q && argc < max) {
			while (s < q && (*s == ' ' || *s == '\t')) s ++;       // 跳空白
			if (s >= q) break;
			argv[argc ++] = s;
			while (s < q && *s != ' ' && *s != '\t') s ++;         // 找词尾
			if (s < q) { *s = '\0'; s ++; }
		}
		return argc;
	}

	p ++;
	int argc = 0, has_digit = 0;
	while (p < end && *p >= '0' && *p <= '9') {
		argc = argc * 10 + (*p - '0');
		p ++; has_digit = 1;
	}
	if (!has_digit || argc <= 0 || argc > max) return -1;
	if (p + 2 > end || p[0] != '\r' || p[1] != '\n') return -1;
	p += 2;

	int i;
	for (i = 0; i < argc; i++) {
		if (p == end || *p != '$') return -1;
		p ++;
		int len = 0; has_digit = 0;
		while (p < end && *p >= '0' && *p <= '9') {
			len = len * 10 + (*p - '0');
			p ++; has_digit = 1;
		}
		if (!has_digit || len < 0 || len >= KV_BUFFER_SIZE) return -1;
		if (p + 2 > end || p[0] != '\r' || p[1] != '\n') return -1;
		p += 2;
		if (p + len + 2 > end) return -1;

		argv[i] = p;             // 参数内容起始
		p += len;
		*p ++ = '\0';            // 覆盖尾部 \r, 参数变成 C 字符串
		p ++;                    // 跳过 \n
	}

	return argc;
}


// ==================== 响应编码 ====================

// +OK\r\n / +PONG\r\n
static int resp_simple(char *out, const char *s) {
	return sprintf(out, "+%s\r\n", s);
}

// -ERR unknown command 'xxx'\r\n
static int resp_error(char *out, const char *m) {
	return sprintf(out, "-ERR %s\r\n", m);
}

// :n\r\n (DEL 删除数 / EXPIRE / TTL)
static int resp_int(char *out, long v) {
	return sprintf(out, ":%ld\r\n", v);
}

// $len\r\n<内容>\r\n  内容按长度 memcpy, 可含任意字节(含\r\n)
static int resp_bulk(char *out, const char *s, int len) {
	int n = sprintf(out, "$%d\r\n", len);
	memcpy(out + n, s, len);
	memcpy(out + n + len, "\r\n", 2);
	return n + len + 2;
}

// $-1\r\n  GET 未命中(Redis 的 null bulk)
static int resp_null_bulk(char *out) {
	return sprintf(out, "$-1\r\n");
}

// *N\r\n  数组头(KEYS 用, 数组头后由调用方逐个追加分项)
static int resp_array_header(char *out, int n) {
	return sprintf(out, "*%d\r\n", n);
}

// ---- 命令序列化(写给 AOF / 主从全量同步, 与请求同格式) ----

// 单个 bulk 参数: $len\r\n内容\r\n
static int resp_bulk_str(char *out, const char *s) {
	return resp_bulk(out, s, (int)strlen(s));
}

// 序列化一条 multibulk 命令: *N\r\n + cmd + 各参数
// args/naargs: cmd 之后的参数; 返回写入字节数, cap 不够返回 -1
int resp_encode_cmd(char *out, int cap, const char *cmd, const char **args, int nargs) {
	int n = snprintf(out, cap, "*%d\r\n", nargs + 1);
	if (n < 0 || n >= cap) return -1;
	n += resp_bulk_str(out + n, cmd);
	if (n >= cap) return -1;
	int i;
	for (i = 0; i < nargs; i++) {
		if (n >= cap) return -1;
		n += resp_bulk_str(out + n, args[i]);
		if (n >= cap) return -1;
	}
	return n;
}


// ==================== 遍历收集(hash/zset 的 key 扫描共用) ====================

// 前缀扫描上下文: 收集 "key\x1f" 前缀的所有组合键, 拆出 field/member
// keys 指针直接指向引擎内的 key(遍历期间只读, 安全)
struct prefix_ctx {
	char key[RESP_MAX_KEYLEN];      // 待匹配的 hash/zset key
	const char *fields[KVS_ARRAY_SIZE];  // 拆出的 field/member
	const char *values[KVS_ARRAY_SIZE];  // 对应 value(zset=score, hash 不用)
	int count;
};

static void prefix_cb(const char *ck, const char *value, void *arg) {
	struct prefix_ctx *ctx = (struct prefix_ctx *)arg;
	if (ctx->count >= KVS_ARRAY_SIZE) return;
	int klen = (int)strlen(ctx->key);
	// 前缀 "key\x1f" 完全匹配才算这个 key 的成员
	if (strncmp(ck, ctx->key, klen) != 0 || ck[klen] != RESP_KEY_SEP) return;
	ctx->fields[ctx->count] = ck + klen + 1;   // 指向分隔符后的 field
	ctx->values[ctx->count] = value;
	ctx->count ++;
}

// skiplist 的 foreach 按 key 字典序遍历, prefix_cb 复用, 前缀扫描结果天然有序


// ==================== 引擎全量导出(AOF rewrite / 主从全量同步共用) ====================

// 组合键拆分用的临时缓冲上限(超长 key 的条目跳过, 不让栈爆炸)
#define RESP_DUMP_KEYLEN 512

// 默认写出器: 裸 write, 主从全量同步用
int resp_dump_write_plain(int fd, const char *buf, int len) {
	// 循环写处理 partial write: 全量同步一次写几百 MB 命令流,
	// socket 发送缓冲可能满导致 write 只写一部分, 不循环写完会丢数据
	// (从节点解析 RESP 流时因缺字节而整体错位, 表现为 field 丢失/value 错位)
	int sent = 0;
	while (sent < len) {
		int n = (int)write(fd, buf + sent, len - sent);
		if (n <= 0) {
			// 写失败(连接断开/EAGAIN 等): 剩余数据无法送达, 中断
			// (从节点侧会因流截断而识别为同步失败)
			if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
				continue;   // 可重试的信号中断/暂时不可写
			}
			break;
		}
		sent += n;
	}
	// 法医: 全量同步的写出被截断 = 从节点流里缺一段 -> 必然引发对端 -2 丢弃
	if (sent < len) {
		LOG_WARN("sync write truncated: %d/%d bytes to fd=%d (errno=%d)",
			sent, len, fd, errno);
	}
	return sent;
}

// dump 上下文: 目标 fd + 写出器(引擎只管遍历序列化, 怎么写由上层决定)
// err: writer 返回 <0 时置 1(各 writer 失败语义统一为负值), 后续条目不再写出,
//      resp_dump_engines 据此返回 -1 —— 调用方(AOF rewrite)可据此放弃替换旧文件
struct dump_ctx {
	int fd;
	resp_dump_writer_t writer;
	int err;
};

// 序列化一条 multibulk 命令, 经 ctx->writer 写出
static void dump_emit(struct dump_ctx *ctx, const char *cmd, const char *a1, const char *a2, const char *a3) {
	if (ctx->err) return;   // 已出错, 后续条目不再写出(同 RDB dump 的 ctx->err 防线)
	const char *args[3] = { a1, a2, a3 };
	int nargs = a3 ? 3 : 2;
	int cap = (int)strlen(cmd) + (int)strlen(a1) + (int)strlen(a2) +
	          (a3 ? (int)strlen(a3) : 0) + 128;
	char *buf = kvs_malloc(cap);   // key/value 可达 64KB, 必须堆分配
	if (!buf) { ctx->err = 1; return; }
	int n = resp_encode_cmd(buf, cap, cmd, args, nargs);
	if (n > 0 && ctx->writer(ctx->fd, buf, n) < 0) ctx->err = 1;
	kvs_free(buf);
}

// String: SET key value
static void dump_array_cb(const char *key, const char *value, void *arg) {
	dump_emit((struct dump_ctx *)arg, "SET", key, value, NULL);
}

// Hash: 组合键 key\x1ffield 拆开, HSET key field value
static void dump_hash_cb(const char *ck, const char *value, void *arg) {
	char key[RESP_DUMP_KEYLEN], field[RESP_DUMP_KEYLEN];
	if (resp_split_composite(ck, key, sizeof(key), field, sizeof(field)) < 0)
		return;  // 无分隔符的脏数据/超长组合键跳过
	dump_emit((struct dump_ctx *)arg, "HSET", key, field, value);
}

// ZSet: 组合键拆开, ZADD key score member(value 是 score)
static void dump_skiplist_cb(const char *ck, const char *value, void *arg) {
	char key[RESP_DUMP_KEYLEN], field[RESP_DUMP_KEYLEN];
	if (resp_split_composite(ck, key, sizeof(key), field, sizeof(field)) < 0)
		return;
	dump_emit((struct dump_ctx *)arg, "ZADD", key, value, field);
}

// 遍历三个引擎, 把全部数据序列化成 RESP 命令流经 writer 写到 fd
// 返回导出的条目总数(rbtree 无外部命令, 不导出); 任一条目写出失败返回 -1
int resp_dump_engines(int fd, resp_dump_writer_t writer) {
	struct dump_ctx ctx = { fd, writer ? writer : resp_dump_write_plain, 0 };
	int total = 0;
	total += kvs_array_foreach(&global_array, dump_array_cb, &ctx);
	total += kvs_hash_foreach(&global_hash, dump_hash_cb, &ctx);
	total += kvs_skiplist_foreach(&global_skiplist, dump_skiplist_cb, &ctx);
	return ctx.err ? -1 : total;
}

// ==================== 命令路由 ====================

// KEYS pattern 的收集上下文: 命中的 key 指针直接指向引擎内的 key(遍历期间只读, 安全)
struct keys_ctx {
	const char *pattern;
	char *keys[KVS_ARRAY_SIZE];
	int count;
};

static void keys_cb(const char *key, const char *value, void *arg) {
	struct keys_ctx *ctx = (struct keys_ctx *)arg;
	(void)value;   // KEYS 只按 pattern 匹配 key, 不用 value
	if (ctx->count >= KVS_ARRAY_SIZE) return;
	if (fnmatch(ctx->pattern, key, 0) == 0) {   // dish_* 这类通配
		ctx->keys[ctx->count ++] = (char *)key;
	}
}

// 判断是否写命令(会改数据, 需要 AOF 落盘 + 主从转发)
// 供 kvs_protocol 使用; 这里按命令名精确匹配
int resp_cmd_is_write(const char *cmd) {
	return strcasecmp(cmd, "SET") == 0 ||
	       strcasecmp(cmd, "DEL") == 0 ||
	       strcasecmp(cmd, "HSET") == 0 ||
	       strcasecmp(cmd, "HDEL") == 0 ||
	       strcasecmp(cmd, "ZADD") == 0 ||
	       strcasecmp(cmd, "ZREM") == 0;
}

// Redis SET 是覆盖语义(不是 KVStore array_set 的 EXIST 拒绝语义):
// 先 mod, 不存在再 set, 两条路都算成功
// 返回 0 成功, -1 失败(array 满/分配失败)
static int resp_array_upsert(const char *key, const char *value) {
	if (kvs_array_mod(&global_array, (char *)key, (char *)value) == 0) return 0;
	return kvs_array_set(&global_array, (char *)key, (char *)value);
}

// hash 引擎 upsert(同覆盖语义)
static int resp_hash_upsert(const char *ck, const char *value) {
	if (kvs_hash_mod(&global_hash, (char *)ck, (char *)value) == 0) return 0;
	return kvs_hash_set(&global_hash, (char *)ck, (char *)value);
}

// skiplist 引擎 upsert(同覆盖语义)
static int resp_skiplist_upsert(const char *ck, const char *score) {
	if (kvs_skiplist_mod(&global_skiplist, (char *)ck, (char *)score) == 0) return 0;
	return kvs_skiplist_set(&global_skiplist, (char *)ck, (char *)score);
}

// 路由主体: 入参是已拆好的 argv(kvs_protocol 也直接调这层, 避免二次解析)
// strcasecmp: redis-cli 可能发小写命令, 大小写不敏感更稳
static int resp_route_argv(char *argv[], int argc, char *response) {
	const char *cmd = argv[0];

	// ---- 握手/探测类(空实现, 骗过客户端连接初始化) ----

	if (strcasecmp(cmd, "PING") == 0) {
		return resp_simple(response, "PONG");
	}
	if (strcasecmp(cmd, "SELECT") == 0) {       // database:10 → 单库空实现
		return resp_simple(response, "OK");
	}
	if (strcasecmp(cmd, "COMMAND") == 0) {      // 客户端能力探测 → 空数组
		return resp_array_header(response, 0);
	}
	if (strcasecmp(cmd, "CLIENT") == 0) {       // SETNAME/GETNAME 之类
		return resp_simple(response, "OK");
	}
	if (strcasecmp(cmd, "HELLO") == 0) {        // RESP3 协商 → 报错, 客户端自动降级 RESP2
		return resp_error(response, "unknown command 'HELLO'");
	}
	if (strcasecmp(cmd, "EXPIRE") == 0) {       // 无 TTL, 假装成功(缓存场景可接受)
		return resp_int(response, 1);
	}
	if (strcasecmp(cmd, "TTL") == 0) {
		return resp_int(response, -1);          // -1 = 永不过期
	}
	if (strcasecmp(cmd, "CONFIG") == 0) {
		// redis-benchmark 初始化发 CONFIG GET save 探测持久化周期;
		// 返回 ["save", ""](空周期) 让压测工具正常启动, 消除 fetch CONFIG 报错
		if (argc >= 2 && strcasecmp(argv[1], "GET") == 0) {
			int n = resp_array_header(response, 2);
			n += resp_bulk_str(response + n, "save");
			n += resp_bulk_str(response + n, "");
			return n;
		}
		return resp_array_header(response, 0);
	}
	if (strcasecmp(cmd, "DBSIZE") == 0) {       // redis-benchmark 部分模式探测
		return resp_int(response, 0);
	}

	// ---- 管理类 ----

	// 问题⑤: SAVE/REWRITE 不在 resp_cmd_is_write 名单里, 绕过只读闸门,
	// 从节点执行会在本机生成 rdb/aof 快照, 而从节点重启又不加载它们(孤儿文件)
#if ENABLE_SLAVE
	if (strcasecmp(cmd, "SAVE") == 0 || strcasecmp(cmd, "REWRITE") == 0) {
		if (kvs_slave_is_enabled())
			return resp_error(response, "READONLY You can't save against a read only replica.");
	}
#endif

	if (strcasecmp(cmd, "SAVE") == 0) {         // RDB 快照落盘
#if ENABLE_RDB
		// 运行期开关(rdb-enabled no): 代码在但功能关, 明确告知客户端
		if (!g_config.rdb_enabled) return resp_error(response, "RDB is disabled by config");
		return kvs_rdb_dump() == 0 ? resp_simple(response, "OK")
		                           : resp_error(response, "rdb dump failed");
#else
		return resp_error(response, "RDB disabled");
#endif
	}
	if (strcasecmp(cmd, "REWRITE") == 0) {      // AOF 重写压缩
#if ENABLE_AOF
		if (!g_config.aof_enabled) return resp_error(response, "AOF is disabled by config");
		return kvs_aof_rewrite() == 0 ? resp_simple(response, "OK")
		                              : resp_error(response, "aof rewrite failed");
#else
		return resp_error(response, "AOF disabled");
#endif
	}

	// ---- String: array 引擎 ----

	if (strcasecmp(cmd, "SET") == 0) {
		if (argc != 3) return resp_error(response, "wrong number of arguments for 'SET'");
		if (resp_array_upsert(argv[1], argv[2]) != 0) {
			return resp_error(response, "cache full or alloc failed");
		}
		return resp_simple(response, "OK");
	}

	if (strcasecmp(cmd, "GET") == 0) {
		if (argc != 2) return resp_error(response, "wrong number of arguments for 'GET'");
		char *v = kvs_array_get(&global_array, argv[1]);
		if (v == NULL) return resp_null_bulk(response);
		int vlen = (int)strlen(v);
		if (vlen + 16 > KV_BUFFER_SIZE) {   // 防御: bulk 头尾+响应不能超 response 缓冲
			return resp_error(response, "value too large");
		}
		return resp_bulk(response, v, vlen);
	}

	if (strcasecmp(cmd, "DEL") == 0) {
		if (argc < 2) return resp_error(response, "wrong number of arguments for 'DEL'");
		int deleted = 0, i;
		for (i = 1; i < argc; i++) {            // DEL k1 k2 k3... 批量删除
			if (kvs_array_del(&global_array, argv[i]) == 0) deleted ++;
		}
		return resp_int(response, deleted);
	}

	if (strcasecmp(cmd, "EXISTS") == 0) {
		if (argc != 2) return resp_error(response, "wrong number of arguments for 'EXISTS'");
		return resp_int(response,
			kvs_array_exist(&global_array, argv[1]) == 0 ? 1 : 0);
	}

	if (strcasecmp(cmd, "KEYS") == 0) {
		if (argc != 2) return resp_error(response, "wrong number of arguments for 'KEYS'");
		struct keys_ctx ctx = { .pattern = argv[1], .count = 0 };
		kvs_array_foreach(&global_array, keys_cb, &ctx);
		// response 是网络层固定 64KB 缓冲, key 多时全量拼装会写穿堆
		// 先数出装得下的个数(数组头最长 7B, 预留 16B), 装不下的截断,
		// 保证 *N 头与实际输出个数一致(截断优于崩溃)
		int avail = KV_BUFFER_SIZE - 16;
		int fit = 0, i;
		for (i = 0; i < ctx.count; i++) {
			int klen = (int)strlen(ctx.keys[i]);
			if (avail < klen + 10) break;   // $len\r\n(最长8) + key + \r\n(2)
			avail -= klen + 10;
			fit ++;
		}
		// *N\r\n + N x ($len\r\nkey\r\n)
		int n = resp_array_header(response, fit);
		for (i = 0; i < fit; i++) {
			n += resp_bulk(response + n, ctx.keys[i], (int)strlen(ctx.keys[i]));
		}
		return n;
	}

	// ---- Hash: hash 引擎, 组合键 key\x1ffield ----

	if (strcasecmp(cmd, "HSET") == 0) {
		if (argc != 4) return resp_error(response, "wrong number of arguments for 'HSET'");
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[2], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		int ret = resp_hash_upsert(ck, argv[3]);
		kvs_free(ck);
		if (ret != 0) return resp_error(response, "hash full or alloc failed");
		return resp_int(response, 1);
	}

	if (strcasecmp(cmd, "HGET") == 0) {
		if (argc != 3) return resp_error(response, "wrong number of arguments for 'HGET'");
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[2], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		char *v = kvs_hash_get(&global_hash, ck);
		kvs_free(ck);
		if (v == NULL) return resp_null_bulk(response);
		int vlen = (int)strlen(v);
		if (vlen + 16 > KV_BUFFER_SIZE) return resp_error(response, "value too large");
		return resp_bulk(response, v, vlen);
	}

	if (strcasecmp(cmd, "HDEL") == 0) {
		if (argc != 3) return resp_error(response, "wrong number of arguments for 'HDEL'");
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[2], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		int ret = kvs_hash_del(&global_hash, ck);
		kvs_free(ck);
		return resp_int(response, ret == 0 ? 1 : 0);
	}

	if (strcasecmp(cmd, "HEXISTS") == 0) {
		if (argc != 3) return resp_error(response, "wrong number of arguments for 'HEXISTS'");
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[2], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		int ret = kvs_hash_exist(&global_hash, ck);
		kvs_free(ck);
		return resp_int(response, ret == 0 ? 1 : 0);
	}

	if (strcasecmp(cmd, "HGETALL") == 0) {
		if (argc != 2) return resp_error(response, "wrong number of arguments for 'HGETALL'");
		if ((int)strlen(argv[1]) >= RESP_MAX_KEYLEN)
			return resp_error(response, "key too long");
		struct prefix_ctx ctx;
		memset(&ctx, 0, sizeof(ctx));
		strcpy(ctx.key, argv[1]);
		kvs_hash_foreach(&global_hash, prefix_cb, &ctx);
		// response 64KB 上限, 按对(field+value)估算装得下的个数, 截断保证 *N 一致
		int avail = KV_BUFFER_SIZE - 16;
		int fit = 0, i;
		for (i = 0; i < ctx.count; i++) {
			int need = (int)strlen(ctx.fields[i]) + (int)strlen(ctx.values[i]) + 20;
			if (avail < need) break;
			avail -= need;
			fit ++;
		}
		// *N\r\n + N x (field bulk + value bulk), N = 2 x fit
		int n = resp_array_header(response, fit * 2);
		for (i = 0; i < fit; i++) {
			n += resp_bulk(response + n, ctx.fields[i], (int)strlen(ctx.fields[i]));
			n += resp_bulk(response + n, ctx.values[i], (int)strlen(ctx.values[i]));
		}
		return n;
	}

	// ---- ZSet: skiplist 引擎, 组合键 key\x1fmember, value=score ----
	// 语义限制: skiplist 按 key(组合键)字典序, ZRANGE 返回按 member 排序, 非 score 序

	if (strcasecmp(cmd, "ZADD") == 0) {
		if (argc != 4) return resp_error(response, "wrong number of arguments for 'ZADD'");
		// 参数序: ZADD key score member
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[3], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		int ret = resp_skiplist_upsert(ck, argv[2]);
		kvs_free(ck);
		if (ret != 0) return resp_error(response, "skiplist alloc failed");
		return resp_int(response, 1);
	}

	if (strcasecmp(cmd, "ZSCORE") == 0) {
		if (argc != 3) return resp_error(response, "wrong number of arguments for 'ZSCORE'");
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[2], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		char *v = kvs_skiplist_get(&global_skiplist, ck);
		kvs_free(ck);
		if (v == NULL) return resp_null_bulk(response);
		return resp_bulk(response, v, (int)strlen(v));
	}

	if (strcasecmp(cmd, "ZREM") == 0) {
		if (argc != 3) return resp_error(response, "wrong number of arguments for 'ZREM'");
		int ck_len;
		char *ck = resp_make_composite(argv[1], argv[2], &ck_len);
		if (!ck) return resp_error(response, "alloc failed");
		int ret = kvs_skiplist_del(&global_skiplist, ck);
		kvs_free(ck);
		return resp_int(response, ret == 0 ? 1 : 0);
	}

	if (strcasecmp(cmd, "ZCARD") == 0) {
		if (argc != 2) return resp_error(response, "wrong number of arguments for 'ZCARD'");
		if ((int)strlen(argv[1]) >= RESP_MAX_KEYLEN)
			return resp_error(response, "key too long");
		struct prefix_ctx ctx;
		memset(&ctx, 0, sizeof(ctx));
		strcpy(ctx.key, argv[1]);
		kvs_skiplist_foreach(&global_skiplist, prefix_cb, &ctx);
		return resp_int(response, ctx.count);
	}

	if (strcasecmp(cmd, "ZRANGE") == 0) {
		if (argc < 4) return resp_error(response, "wrong number of arguments for 'ZRANGE'");
		if ((int)strlen(argv[1]) >= RESP_MAX_KEYLEN)
			return resp_error(response, "key too long");
		long start = atol(argv[2]), stop = atol(argv[3]);
		struct prefix_ctx ctx;
		memset(&ctx, 0, sizeof(ctx));
		strcpy(ctx.key, argv[1]);
		kvs_skiplist_foreach(&global_skiplist, prefix_cb, &ctx);
		// 负下标转正(Redis 语义: -1 = 最后一个)
		if (start < 0) start = ctx.count + start;
		if (stop < 0) stop = ctx.count + stop;
		if (start < 0) start = 0;
		if (stop >= ctx.count) stop = ctx.count - 1;
		if (start > stop || ctx.count == 0) return resp_array_header(response, 0);
		// 64KB 上限截断, 同 KEYS
		int avail = KV_BUFFER_SIZE - 16;
		int n = -1, i, emitted = 0;
		// 先数装得下的个数, 再输出, 保证 *N 头一致
		for (i = start; i <= stop; i++) {
			int need = (int)strlen(ctx.fields[i]) + 10;
			if (avail < need) break;
			avail -= need;
			emitted ++;
		}
		n = resp_array_header(response, emitted);
		for (i = 0; i < emitted; i++) {
			n += resp_bulk(response + n, ctx.fields[start + i], (int)strlen(ctx.fields[start + i]));
		}
		return n;
	}

	// 未知命令统一 -ERR(Redis 客户端对此的容错路径是标准的)
	char err[64];
	snprintf(err, sizeof(err), "unknown command '%s'", cmd);
	return resp_error(response, err);
}

// 对外入口: 解析 multibulk 报文 + 路由(供 AOF 回放等只需"解析+执行"的场合)
int resp_route(char *msg, int length, char *response) {
	if (!msg || length <= 0 || !response) return -1;

	char *argv[RESP_MAX_ARGV] = {0};
	int argc = resp_parse_argv(msg, length, argv, RESP_MAX_ARGV);
	if (argc <= 0) return resp_error(response, "protocol error");

	return resp_route_argv(argv, argc, response);
}

// 解析 + 路由的拆分入口(供 kvs_protocol: 解析一次拿 argv 做闸门/AOF 判定, 再路由)
// 返回 argc, 失败 -1
int resp_parse_route(char *msg, int length, char *argv[], int max, char *response, int *out_len) {
	if (!msg || length <= 0 || !response) return -1;
	int argc = resp_parse_argv(msg, length, argv, max);
	if (argc <= 0) {
		*out_len = resp_error(response, "protocol error");
		return -1;
	}
	*out_len = resp_route_argv(argv, argc, response);
	return argc;
}
