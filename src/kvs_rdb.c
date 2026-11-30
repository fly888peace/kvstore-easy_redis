#include "kvs_rdb.h"
#include "kvstore.h"
#include "kvs_disk.h"
#include "kvs_crc.h"

#if ENABLE_RDB

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <sys/stat.h>


// 四个引擎的全局实例(定义在各自 .c, 这里 extern 引用以便 dump 遍历)
#if ENABLE_ARRAY
extern kvs_array_t global_array;
#endif
#if ENABLE_RBTREE
extern kvs_rbtree_t global_rbtree;
#endif
#if ENABLE_HASH
extern kvs_hash_t global_hash;
#endif
#if ENABLE_SKIPLIST
extern kvs_skiplist_t global_skiplist;
#endif


// ---- RDB dump(手动触发, SAVE 命令) ----
// 遍历当前四个引擎的数据集, 生成二进制快照, 原子替换旧 rdb
// 单线程同步: dump 期间不处理新命令, 故无需防并发
// 文件格式(8 字节文件头 + 每条记录, 紧凑无分隔符, 靠长度字段定界):
//   [magic:8bytes "KVRDB2\r\n"]   魔数+版本, 载入时识别新格式
//   [engine:1byte][klen:4bytes][key:klen][vlen:4bytes][value:vlen][crc32:4bytes]
// crc32 覆盖"记录体"(自 engine 起、到 value 末字节止), 载入时逐条校验:
//   改内容/改长度/字节错位/尾部截断都会失配 -> 停止加载(坏数据宁可不加载, 同 AOF 策略)
// 非 KVRDB2 头的文件(KVRDB1 旧格式/野文件/介质错放)拒绝加载(防污染引擎)
// 落盘走 io_uring 批量写: 每条记录拼成一个整块缓冲后提交(旧版 5 次 write/条),
// 偏移显式记录在 ctx->off, 完成顺序无关; dump 尾一次收割 + fsync + rename

struct rdb_ctx {
	int fd;
	int engine_id;  // 当前引擎标识, 写入每条记录首字节, load 时据此路由
	off_t off;      // 显式写偏移: 每条记录写完前进(批量写完成顺序无关的保证)
	int err;        // 任一笔提交失败置 1, 后续记录不再提交
};

// foreach 回调: 把 (key, value) 序列化成一条完整记录, 整块提交批量写
// rec 缓冲所有权移交磁盘层(kvs_disk_batch_write 完成前不动它, flush 时统一释放)
static void rdb_cb(const char *key, const char *value, void *arg) {

	struct rdb_ctx *ctx = (struct rdb_ctx *)arg;
	if (ctx->err) return;   // 已出错, 后续记录不再提交(dump 尾统一报错)

	int klen = (int)strlen(key);
	int vlen = (int)strlen(value);

	// [engine:1][klen:4][key][vlen:4][value][crc32:4] 拼进一个堆缓冲
	int body = 1 + (int)sizeof(int) + klen + (int)sizeof(int) + vlen;  // 记录体长度
	int total = body + (int)sizeof(uint32_t);                          // 记录体 + 尾部 CRC32
	char *rec = (char *)kvs_malloc(total);
	if (!rec) {
		ctx->err = 1;
		return;
	}

	char *p = rec;
	*p ++ = (char)ctx->engine_id;                 // 1. 引擎标识
	memcpy(p, &klen, sizeof(int)); p += sizeof(int);  // 2. key 长度(4B, 主机序)
	memcpy(p, key, klen); p += klen;              // 3. key 内容
	memcpy(p, &vlen, sizeof(int)); p += sizeof(int);  // 4. value 长度
	memcpy(p, value, vlen); p += vlen;            // 5. value 内容

	// 6. 记录体 CRC32(覆盖 [engine..value]), 载入逐条比对; 复用 AOF 同款查表实现
	uint32_t crc = kvs_crc32(rec, (size_t)body);
	memcpy(p, &crc, sizeof(crc));

	if (kvs_disk_batch_write(ctx->fd, rec, total, ctx->off) == 0) {
		ctx->off += total;
	} else {
		ctx->err = 1;   // rec 已由磁盘层释放, 偏移不前进
	}
}

int kvs_rdb_dump(void) {

	// 1. 开临时文件(O_TRUNC: 每次 dump 从零开始; 无 O_APPEND, 显式偏移落盘)
	int tmp_fd = open(RDB_FILENAME ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (tmp_fd < 0) {
		LOG_ERROR("RDB dump: open tmp failed");
		return -1;
	}

	// 文件头(魔数): 同步写并验满(与 AOF 同款), 失败即放弃本次 dump
	if (kvs_disk_write(tmp_fd, RDB_MAGIC, RDB_MAGIC_LEN, 0) != RDB_MAGIC_LEN) {
		LOG_ERROR("RDB dump: write magic failed");
		close(tmp_fd);
		return -1;
	}

	// 显式偏移从文件头之后起步
	struct rdb_ctx ctx = { .fd = tmp_fd, .off = RDB_MAGIC_LEN, .err = 0 };
	int total = 0;

	// 2. 遍历四个引擎, 各自 engine_id(必须和 load 时 switch 一致, 否则恢复进错引擎)
#if ENABLE_ARRAY
	ctx.engine_id = RDB_ENGINE_ARRAY;
	total += kvs_array_foreach(&global_array, rdb_cb, &ctx);
#endif
#if ENABLE_RBTREE
	ctx.engine_id = RDB_ENGINE_RBTREE;
	total += kvs_rbtree_foreach(&global_rbtree, rdb_cb, &ctx);
#endif
#if ENABLE_HASH
	ctx.engine_id = RDB_ENGINE_HASH;
	total += kvs_hash_foreach(&global_hash, rdb_cb, &ctx);
#endif
#if ENABLE_SKIPLIST
	ctx.engine_id = RDB_ENGINE_SKIPLIST;
	total += kvs_skiplist_foreach(&global_skiplist, rdb_cb, &ctx);
#endif

	// 3. 收割全部批量写(逐笔校验字节数), 失败则放弃替换, 保留旧 rdb
	if (ctx.err || kvs_disk_flush() != 0) {
		LOG_ERROR("RDB dump: write failed, keep old rdb");
		close(tmp_fd);
		return -1;
	}

	// 4. 刷盘 + 关临时文件
	// RDB 不需要常驻 fd 追加: dump 完一次性关闭即可, 后续 SAVE 会重开新 tmp
	kvs_disk_fsync(tmp_fd);
	close(tmp_fd);

	// 5. 原子替换旧 rdb
	if (rename(RDB_FILENAME ".tmp", RDB_FILENAME) < 0) {
		LOG_ERROR("RDB dump: rename failed");
		return -1;
	}

	LOG_INFO("RDB dump: %d keys written", total);
	return 0;
}


// ---- RDB load(启动时恢复) ----
// 整个 rdb 只读映射进内存, 指针遍历每条记录, 按首字节 engine 路由到对应引擎的 set
// 直接调 kvs_xxx_set, 不经过 kvs_protocol, 故不会触发 AOF append
// key/value 从映射区拷到堆缓冲(kvs_xxx_set 内部会 strcmp, 需 C 字符串; 映射区只读)

int kvs_rdb_load(void) {

	// 文件不存在/为空 = 首次启动, 没有快照可恢复
	int fd = -1;
	size_t size = 0;
	char *base = (char *)kvs_disk_mmap(RDB_FILENAME, &fd, &size);
	if (!base) return 0;

	const char *p = base;
	const char *end = base + size;

	// 文件头魔数: 非 KVRDB2 头(野文件/旧格式/介质错放)拒绝加载, 防污染引擎
	if (size < RDB_MAGIC_LEN || memcmp(p, RDB_MAGIC, RDB_MAGIC_LEN) != 0) {
		LOG_WARN("RDB load: unknown format (expect KVRDB2), refuse to load");
		kvs_disk_munmap(base, fd, size);
		return 0;
	}
	p += RDB_MAGIC_LEN;

	int total = 0;

	while (1) {
		// 1. 记录头: [engine:1][klen:4]
		if (p == end) break;   // EOF: 正常读完
		if (end - p < 5) {
			LOG_WARN("RDB load: truncated header, stop");
			break;
		}
		const char *rec = p;   // 记录体起点(engine), CRC32 覆盖范围从这开始
		unsigned char engine = (unsigned char)p[0];
		int klen;
		memcpy(&klen, p + 1, sizeof(int));   // 映射区不保证对齐, memcpy 取值
		p += 5;

		// 2. key 长度合法性: 异常长度 = 文件被改过或损坏
		if (klen < 0 || klen >= KV_BUFFER_SIZE) {
			LOG_WARN("RDB load: bad klen %d, stop", klen);
			break;
		}
		// key 内容 + 后续 vlen 字段须完整
		if (end - p < klen + (int)sizeof(int)) {
			LOG_WARN("RDB load: truncated key, stop");
			break;
		}

		// 3. key 内容(拷堆, 引擎按 C 字符串存)
		char *key = (char *)kvs_malloc(klen + 1);
		if (!key) break;
		memcpy(key, p, klen);
		key[klen] = '\0';
		p += klen;

		// 4. value 长度
		int vlen;
		memcpy(&vlen, p, sizeof(int));
		p += sizeof(int);
		if (vlen < 0 || vlen >= KV_BUFFER_SIZE) {
			LOG_WARN("RDB load: bad vlen %d, stop", vlen);
			kvs_free(key);
			break;
		}

		// 5. value 内容须完整
		if (end - p < vlen) {
			LOG_WARN("RDB load: truncated value, stop");
			kvs_free(key);
			break;
		}

		char *value = (char *)kvs_malloc(vlen + 1);
		if (!value) {
			kvs_free(key);
			break;
		}
		memcpy(value, p, vlen);
		value[vlen] = '\0';
		p += vlen;

		// 6. 记录体 CRC32 校验: 覆盖 [rec, p)(engine..value)
		//    改内容/改长度/字节错位/尾部截断都在这里暴露, 失配即停止加载
		if (end - p < (int)sizeof(uint32_t)) {
			LOG_WARN("RDB load: truncated crc, stop");
			kvs_free(key);
			kvs_free(value);
			break;
		}
		uint32_t crc_stored;
		memcpy(&crc_stored, p, sizeof(crc_stored));
		uint32_t crc = kvs_crc32(rec, (size_t)(p - rec));
		if (crc != crc_stored) {
			LOG_WARN("RDB load: CRC mismatch at entry %d (tampered or corrupted), stop", total + 1);
			kvs_free(key);
			kvs_free(value);
			break;
		}
		p += sizeof(crc_stored);

		// 7. 按引擎标识路由到对应 set
		// 引擎此时是空的, set 应返回 0; 若失败(如 array 满)简化处理: 跳过继续
		switch (engine) {
#if ENABLE_ARRAY
		case RDB_ENGINE_ARRAY:
			kvs_array_set(&global_array, key, value);
			break;
#endif
#if ENABLE_RBTREE
		case RDB_ENGINE_RBTREE:
			kvs_rbtree_set(&global_rbtree, key, value);
			break;
#endif
#if ENABLE_HASH
		case RDB_ENGINE_HASH:
			kvs_hash_set(&global_hash, key, value);
			break;
#endif
#if ENABLE_SKIPLIST
		case RDB_ENGINE_SKIPLIST:
			kvs_skiplist_set(&global_skiplist, key, value);
			break;
#endif
		default:
			LOG_WARN("RDB load: unknown engine %d, skip", engine);
			break;
		}

		// set 内部会 kvs_malloc 拷贝 key/value 到堆, 这里临时 buffer 可释放
		kvs_free(key);
		kvs_free(value);
		total ++;
	}

	kvs_disk_munmap(base, fd, size);
	LOG_INFO("RDB load: %d keys restored", total);
	return 0;
}


#endif
