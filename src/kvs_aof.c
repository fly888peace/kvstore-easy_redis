#include "kvs_aof.h"
#include "kvs_resp.h"
#include "kvstore.h"
#include "kvs_crc.h"
#include "kvs_disk.h"

#if ENABLE_AOF

#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>


// ==================== 文件格式 ====================
//
// 文件头(8 字节): "KVAOF1\r\n"   魔数+版本, 载入时识别新格式
//
// 每条记录(帧):
//   [payload_len:4B][crc32:4B][payload: payload_len 字节, RESP 原文]
//
//   - 长度/CRC 为主机序(同 RDB 约定, 本机读写)
//   - crc32 覆盖 [payload_len 的 4 字节 + payload]: 改长度、改内容、条目错位都会失配
//   - 载入时逐条校验, 失配即停止回放: 被篡改/损坏的数据宁可不加载
//     (与 Redis 对损坏 AOF 拒载的策略一致)
//   - 整帧一次 io_uring 写: 写入中断只会产生尾部截断帧, 会被长度/CRC 发现,
//     不会产生"看起来合法"的半条数据
//
// 仅支持 KVAOF1 帧格式; 非 KVAOF1 头的文件视为损坏/未知格式拒绝加载

#define AOF_MAGIC		"KVAOF1\r\n"
#define AOF_MAGIC_LEN	8


// aof 文件描述符，kvs_aof_init 后有效
static int aof_fd = -1;

// 显式写偏移(单线程维护): init/rewrite 后 = 文件大小, 每帧追加成功后前进
// 落盘统一走 io_uring 显式偏移, 不依赖文件位置/O_APPEND
static off_t aof_off = 0;

// 回放标志: 1=正在回放(此时 kvs_aof_append 跳过，防死循环)
//           0=正常运行(append 生效)
static int aof_loading = 0;

// 上次 load 解析到的最后一个好帧的末尾(绝对文件偏移)
// -1 = 本次未解析(文件不存在/为空/非 KVAOF1 头), init 不据此截断
// 用途: load 在截断/损坏帧处停止后, init 必须把坏尾巴截掉再续写 ——
// 否则新帧追加在坏帧之后, 下次 load 仍停在同一坏帧, 恢复后的新写入永久丢失
static off_t s_load_good_end = -1;


// 帧化一条记录并经 io_uring 写到 fd 的 off 处
// 同步语义: 提交 SQE + 等 CQE, 返回后 frame 已释放(AOF 帧序影响回放, 必须逐笔等完成)
// 返回写入字节数(= 8 + len), <0 失败
static int aof_write_frame_at(int fd, const char *payload, int len, off_t off) {
	if (fd < 0 || !payload || len <= 0) return -1;

	uint32_t plen = (uint32_t)len;
	uint32_t crc = kvs_crc32_update(0, &plen, sizeof(plen));  // 长度字段进 CRC
	crc = kvs_crc32_update(crc, payload, (size_t)len);        // 载荷进 CRC

	// 头(8B) + 载荷拼成整帧再写: key/value 可达 64KB, 必须堆分配
	int total = (int)(sizeof(plen) + sizeof(crc)) + len;
	char *frame = (char *)kvs_malloc(total);
	if (!frame) return -1;

	memcpy(frame, &plen, sizeof(plen));
	memcpy(frame + sizeof(plen), &crc, sizeof(crc));
	memcpy(frame + sizeof(plen) + sizeof(crc), payload, len);

	int n = kvs_disk_write(fd, frame, total, off);
	kvs_free(frame);
	return n;
}


// rewrite 期间的写出器(适配 resp_dump_writer_t 接口): 帧化写到临时文件当前偏移
// writer 接口没有偏移参数, 用模块静态 s_rewrite_off 跟踪(单线程, 无并发)
static off_t s_rewrite_off = 0;

static int aof_rewrite_writer(int fd, const char *buf, int len) {
	int n = aof_write_frame_at(fd, buf, len, s_rewrite_off);
	if (n > 0) s_rewrite_off += n;
	return n;
}


int kvs_aof_init(void) {

	if (aof_fd < 0) {
		// 不用 O_APPEND: 落盘统一显式偏移(aof_off 自维护)
		aof_fd = open(AOF_FILENAME, O_WRONLY | O_CREAT, 0644);
		if (aof_fd < 0) return -1;
	}

	struct stat st;
	if (fstat(aof_fd, &st) < 0) return -1;

	if (st.st_size == 0) {
		// 新建/空文件: 补写文件头
		if (kvs_disk_write(aof_fd, AOF_MAGIC, AOF_MAGIC_LEN, 0) != AOF_MAGIC_LEN)
			return -1;
		aof_off = AOF_MAGIC_LEN;
	} else {
		// 已有数据: 偏移回到文件尾(无论是本次打开还是 rewrite 重开的)
		aof_off = st.st_size;

		// 上次 load 在截断/损坏帧处停止: 先截掉坏尾巴再续写
		// (Redis aof-load-truncated 同款策略: 坏帧之后的位置不可达, 续写前必须清掉)
		if (s_load_good_end >= 0 && s_load_good_end < st.st_size) {
			if (ftruncate(aof_fd, s_load_good_end) == 0) {
				LOG_WARN("AOF init: drop corrupt tail, %lld -> %lld bytes",
					(long long)st.st_size, (long long)s_load_good_end);
				aof_off = s_load_good_end;
			} else {
				LOG_ERROR("AOF init: ftruncate failed, tail frames unreachable");
			}
		}
	}

	return 0;
}

void kvs_aof_close(void) {
	if (aof_fd >= 0) {
		// 关闭前强制刷盘，保证退出时数据落盘
		kvs_disk_fsync(aof_fd);
		close(aof_fd);
		aof_fd = -1;
	}
}

int kvs_aof_is_loading(void) {
	return aof_loading;
}

int kvs_aof_append(const char *msg, int len) {
	// 回放期间不追加，否则会把回放的命令又写回 aof(死循环/膨胀)
	if (aof_loading) return 0;
	if (aof_fd < 0 || msg == NULL || len <= 0) return -1;

	// 基础版策略: 只 write 进 page cache，不主动 fsync
	// 进程崩溃不丢(page cache 还在)，断电可能丢最近写入
	int n = aof_write_frame_at(aof_fd, msg, len, aof_off);
	if (n != 8 + len) {
		LOG_ERROR("AOF append: io_uring write failed (%d)", n);
		return -1;
	}
	aof_off += n;
	return 0;
}


// ---- 新格式载入: 在只读映射区上逐帧走 + CRC 校验 + 回放 ----
// base 是映射区起点(用于把好帧末尾换算成绝对文件偏移);
// p..end 是文件头之后的映射区间; 返回回放成功的条数
// 任何校验失配立即停止(篡改/损坏不静默跳过),
// 停止位置通过 s_load_good_end 留给 init 截断坏尾巴
static int aof_load_framed(const char *base, const char *p, const char *end) {

	// 回放副本: 映射区只读(PROT_READ), 而 resp 解析要在报文尾部原地写 \0
	char *payload = (char *)kvs_malloc(KV_BUFFER_SIZE + 1);
	// 回放时 kvs_protocol 的响应缓冲: GET 类命令会把 64KB 级 value 拷进来
	char *response = (char *)kvs_malloc(KV_BUFFER_SIZE + 16);
	if (!payload || !response) {
		if (payload) kvs_free(payload);
		if (response) kvs_free(response);
		return -1;
	}

	int replayed = 0, entry_no = 0;
	const char *good = p;   // 最后一个校验通过帧的末尾(失败 break 时保持不动)

	while (1) {
		// 1. 帧头 8B: [payload_len:4][crc32:4](映射区不保证对齐, memcpy 取值)
		if (p == end) break;   // 干净读完: 正常结束
		if (end - p < 8) {
			LOG_WARN("AOF load: truncated header at entry %d, stop", entry_no + 1);
			break;   // 尾部截断(如写一半断电)
		}
		uint32_t plen, crc_stored;
		memcpy(&plen, p, 4);
		memcpy(&crc_stored, p + 4, 4);
		p += 8;
		entry_no ++;

		// 2. 长度合法性: 单条消息须 < KV_BUFFER_SIZE(与网络层同一限制)
		//    异常长度 = 文件被改过或损坏, 不能拿去回放
		if (plen == 0 || plen >= KV_BUFFER_SIZE) {
			LOG_WARN("AOF load: bad length %u at entry %d (tampered?), stop", plen, entry_no);
			break;
		}

		// 3. 载荷完整性
		if (end - p < (long)plen) {
			LOG_WARN("AOF load: truncated payload at entry %d, stop", entry_no);
			break;
		}

		// 4. CRC 校验: 覆盖 [长度字段 + 载荷]
		//    改内容、改长度、字节错位在这里全部暴露
		uint32_t crc = kvs_crc32_update(0, &plen, sizeof(plen));
		crc = kvs_crc32_update(crc, p, plen);
		if (crc != crc_stored) {
			LOG_WARN("AOF load: CRC mismatch at entry %d (tampered or corrupted), stop", entry_no);
			break;
		}

		// 5. 校验通过, 拷到可写副本再回放
		// kvs_protocol 内部会调 kvs_aof_append，但因 aof_loading=1 会被跳过
		memcpy(payload, p, plen);
		payload[plen] = '\0';
		kvs_protocol(payload, (int)plen, response);
		replayed ++;
		p += plen;
		good = p;
	}

	s_load_good_end = good - base;   // 留给 kvs_aof_init 截断坏尾巴
	LOG_INFO("AOF load: %d entries replayed", replayed);
	kvs_free(payload);
	kvs_free(response);
	return replayed;
}


// ---- AOF 载入(仅 KVAOF1 帧格式, 逐帧 CRC 校验) ----


int kvs_aof_load(void) {

	// 整个 aof 只读映射进内存(文件不存在/为空 = 首次启动, 无历史数据)
	int fd = -1;
	size_t size = 0;
	char *base = (char *)kvs_disk_mmap(AOF_FILENAME, &fd, &size);
	if (!base) return 0;

	const char *p = base;
	const char *end = base + size;

	// 进入回放模式: kvs_aof_append 会跳过(两种格式共用)
	aof_loading = 1;

	if (size >= AOF_MAGIC_LEN && memcmp(p, AOF_MAGIC, AOF_MAGIC_LEN) == 0) {
		// 新格式: 跳过文件头, 逐帧 CRC 校验回放
		aof_load_framed(p, p + AOF_MAGIC_LEN, end);
	} else {
		// 非 KVAOF1 头: 视为损坏/未知格式, 拒绝加载(防污染引擎)
		LOG_WARN("AOF load: unknown format (expect KVAOF1), refuse to load");
	}

	aof_loading = 0;
	kvs_disk_munmap(base, fd, size);
	return 0;
}


// ---- AOF rewrite(手动触发, REWRITE 命令) ----
// 遍历引擎的数据集, 生成最简命令日志, 原子替换旧 aof
// 单线程同步: rewrite 期间不处理新命令, 故无需防并发
// 序列化复用 resp_dump_engines(String→SET / Hash→HSET / ZSet→ZADD)
//   每条命令经 aof_rewrite_writer 帧化后由 io_uring 写出(s_rewrite_off 跟踪偏移)
// 流程: 开临时文件 -> 写文件头 -> 帧化导出 -> fsync -> rename -> 重开 fd

int kvs_aof_rewrite(void) {

	// 1. 开临时文件(O_TRUNC: 每次重写从零开始; 无 O_APPEND, 显式偏移落盘)
	int tmp_fd = open(AOF_FILENAME ".tmp", O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (tmp_fd < 0) {
		LOG_ERROR("AOF rewrite: open tmp failed");
		return -1;
	}

	// 2. 文件头(魔数): rewrite 产物必须仍是合法新格式
	if (kvs_disk_write(tmp_fd, AOF_MAGIC, AOF_MAGIC_LEN, 0) != AOF_MAGIC_LEN) {
		LOG_ERROR("AOF rewrite: write magic failed");
		close(tmp_fd);
		return -1;
	}
	s_rewrite_off = AOF_MAGIC_LEN;

	// 3. 遍历引擎, 每条命令帧化 + io_uring 写出
	//    任一帧写失败: 半成品 tmp 不得替换旧 aof, 放弃本次 rewrite
	//    (同 RDB dump 的 ctx.err 防线, 否则磁盘满/io 错误时残缺 dump 覆盖好文件)
	int total = resp_dump_engines(tmp_fd, aof_rewrite_writer);
	if (total < 0) {
		LOG_ERROR("AOF rewrite: dump write failed, keep old aof");
		close(tmp_fd);
		unlink(AOF_FILENAME ".tmp");
		return -1;
	}

	// 4. 刷盘 + 关临时文件
	kvs_disk_fsync(tmp_fd);
	close(tmp_fd);

	// 5. 关旧 aof_fd: rename 后旧 fd 指向已 unlink 的旧 inode, 必须重开
	if (aof_fd >= 0) {
		close(aof_fd);
		aof_fd = -1;
	}

	// 6. 原子替换
	if (rename(AOF_FILENAME ".tmp", AOF_FILENAME) < 0) {
		LOG_ERROR("AOF rewrite: rename failed");
		// 替换失败: 尽量恢复, 重新打开旧文件
		aof_fd = open(AOF_FILENAME, O_WRONLY | O_CREAT, 0644);
		if (aof_fd >= 0) {
			struct stat st;
			if (fstat(aof_fd, &st) == 0) aof_off = st.st_size;
		}
		return -1;
	}

	// 7. 重新打开新文件, 偏移回到文件尾(后续 append 写到新文件末尾)
	aof_fd = open(AOF_FILENAME, O_WRONLY | O_CREAT, 0644);
	if (aof_fd >= 0) {
		struct stat st;
		if (fstat(aof_fd, &st) == 0) aof_off = st.st_size;
	} else {
		aof_off = 0;
	}

	LOG_INFO("AOF rewrite: %d keys written", total);
	return 0;
}


#endif
