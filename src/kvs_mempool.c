#include "kvs_mempool.h"
#include "kvs_log.h"    // LOG_ERROR

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include <execinfo.h>


// ==================== 法医模式(排查主从同步后从机数据丢失) ====================
//
// 现象: 两台主机主从同步, master verify 全对, slave 整段 hash 链缺失,
//       且每次 verify 纯读操作后缺失还会增多; 换 glibc malloc(MEMPOOL=0)后现象消失
//       -> 腐坏与池的 free_list 机制强相关.
// 推断: 64B 桶的 free_list 里混进了"还挂在 hash 链上的活节点",
//       后续分配弹出并写入(backup ~50B / 组合键 ~13B)把节点的 key/value/next
//       指针覆盖 -> 链表在断点之后的整段失踪(与整桶连续缺失的症状吻合).
//
// 检测原理(块几何与原版完全一致, block_size 不变, 尽量不扰动时序):
//   已分配块: [pool_index:4][MAGIC_ALLOC:4][user data ...]  (魔数占用原 _pad 死字段)
//   已释放块: [next:8][MAGIC_FREE:4][orig_pool:4]           (邮戳盖在原用户区开头)
//
// 三道检测:
//   1. free()  : 魔数校验 -- 双重释放/野指针/header 被踩, 当场捕获
//   2. alloc() : 弹出块邮戳校验 -- 活块混入 free_list / 释放后被写入(UAF) / 跨桶污染
//   3. 周期巡检: free_list 长度与计数不符 / 成环 / 节点邮戳异常
//
// 命中即打印案发现场(分配序号 + 调用栈)并 abort -- 第一现场最有价值, 不带病运行.
// 定位方法: 直接 gdb ./kvstore -> run ... -> 崩溃后 bt 看栈;
//          或对打印出的地址做 addr2line -e ./kvstore <addr>.
//
// 置 0 可完全还原原始行为(做 A/B 对照用)

#define KVS_MEM_FORENSIC	1

#define MAGIC_ALLOC			0xA110CA7Eu
#define MAGIC_FREE			0xF7EE81ADu
#define AUDIT_INTERVAL		100000u   // 每 N 次 kvs_mem_alloc 巡检一轮 free_list


// 桶参数: [尺寸, 初始块数]
// 增设 16B/32B 小档: KV 场景 key(~14B)/value(~9B)/hashnode(24B) 原先全落 64B 桶,
// 单块取整浪费最高 ~85%(10w 条实测峰值 VmRSS 27MB, 约为 glibc 的 2.5 倍);
// 小档把这三类最常见对象对齐到 24B/40B 块, 峰值显著回落(数据见 README 内存对比)
const int kvs_mem_bucket_size[KVS_MEM_BUCKETS]     = {16, 32, 64, 128, 1024};
const int kvs_mem_bucket_init_cnt[KVS_MEM_BUCKETS] = {10000, 5000, 5000, 2000, 1000};


// 单个桶: 由空闲块组成的 free_list(单向链表)
//   - free_list: 指向第一个空闲块; 每个空闲块开头 8 字节当下一个指针
//
// 一个"块"的内存布局(空闲时, 法医模式):
//   +--------+---------+-----------+
//   | next   | stamp   | orig_pool |   -> next 指向下一个空闲块(或 NULL)
//   +--------+---------+-----------+      stamp=MAGIC_FREE 标记"已释放"态
//
// 已分配时:
//   +--------+---------+
//   | header |  user ...|   -> header = [pool_index][MAGIC_ALLOC]
//   +--------+---------+
typedef struct kvs_mem_bucket {
	void *free_list;      // 空闲块链表头
	int   block_size;     // 每块总大小(含 header)
	int   init_cnt;       // 初始块数
} kvs_mem_bucket_t;


// 大块链表节点: 挂在 large_list 上, destroy 时统一释放
typedef struct kvs_mem_large {
	struct kvs_mem_large *next;
	void *raw;            // 真正 malloc 出来的整块地址(含 header)
} kvs_mem_large_t;


static kvs_mem_bucket_t s_buckets[KVS_MEM_BUCKETS];
static kvs_mem_large_t *s_large_list = NULL;

#if KVS_MEM_FORENSIC
static uint32_t s_alloc_seq = 0;                    // 全局分配序号(定位第几次分配)
static uint32_t s_ops_since_audit = 0;              // 距上次巡检的分配次数
static int      s_free_cnt[KVS_MEM_BUCKETS];        // 各桶 free_list 期望长度
#endif


// 取块大小向上对齐到 8 字节, 避免 header 跨字节
static size_t align_up8(size_t n) {
	return (n + 7) & ~((size_t)7);
}


#if KVS_MEM_FORENSIC

// 案发现场报告: 打印期望/实际/分配序号/调用栈, 然后 abort
static void forensic_report(const char *what, void *block, long expect, long actual) {
	void *bt[20];
	int n = backtrace(bt, 20);
	printf("\n*** MEMPOOL FORENSIC HIT ***\n"
	       "    what      : %s\n"
	       "    block     : %p\n"
	       "    expect    : 0x%lx\n"
	       "    actual    : 0x%lx\n"
	       "    alloc_seq : %u\n",
	       what, block, expect, actual, s_alloc_seq);
	if (n > 0) {
		printf("    backtrace (%d frames):\n", n);
		char **syms = backtrace_symbols(bt, n);
		if (syms) {
			int i;
			for (i = 0; i < n && i < 8; i++) printf("      [%d] %s\n", i, syms[i]);
			free(syms);
		}
	}
	printf("*** aborting (gdb ./kvstore 重跑, 崩溃后 bt 可看完整栈) ***\n");
	fflush(stdout);
	abort();
}

// 盖"已释放"邮戳: 块内偏移 8..16(原用户区开头)写 [MAGIC_FREE][orig_pool]
// 注意写在 next 指针(偏移 0..8)之后, 两者不冲突
static void forensic_stamp_free(void *raw, int pool_index) {
	uint32_t *p = (uint32_t *)((char *)raw + 8);
	p[0] = MAGIC_FREE;
	p[1] = (uint32_t)pool_index;
}

// 盖"已分配"章: header 写 [pool_index][MAGIC_ALLOC](复用 _pad 死字段, 不改结构体)
static void forensic_stamp_alloc(void *raw, int pool_index) {
	uint32_t *p = (uint32_t *)raw;
	p[0] = (uint32_t)pool_index;
	p[1] = MAGIC_ALLOC;
}

// 巡检: 遍历各桶 free_list, 校验长度/邮戳/成环
// 单线程协程模型下在 alloc 内同步执行, 快照一致, 无并发问题
static void forensic_audit(void) {
	int i;
	for (i = 0; i < KVS_MEM_BUCKETS; i++) {
		kvs_mem_bucket_t *bkt = &s_buckets[i];
		int walked = 0;
		char *p = (char *)bkt->free_list;
		while (p) {
			walked ++;
			// 走过的节点数超过期望+1 还没到尾: 成环或被重复入列
			if (walked > s_free_cnt[i] + 1)
				forensic_report("audit: free_list 长度超期望(成环或重复入列)",
					p, s_free_cnt[i], walked);
			uint32_t stamp = *(uint32_t *)(p + 8);
			uint32_t orig  = *(uint32_t *)(p + 12);
			if (stamp != MAGIC_FREE || orig != (uint32_t)i)
				forensic_report("audit: free_list 节点邮戳异常(UAF 写入/活块入列/跨桶)",
					p + 8, (long)MAGIC_FREE, (long)stamp);
			p = *(char **)p;
		}
		if (walked != s_free_cnt[i])
			forensic_report("audit: free_list 长度与计数不符",
				bkt->free_list, s_free_cnt[i], walked);
	}
}

#endif // KVS_MEM_FORENSIC


// 给某个桶补充一块(从 malloc 拿, 不进 chunk)
// 调用场景: 池初始化时 / free_list 耗尽时
// 返回: 该块的 user data 起始地址(即 header 之后)
static void *bucket_alloc_block(kvs_mem_bucket_t *bkt, int pool_index) {
	size_t total = bkt->block_size;
	char *raw = (char *)malloc(total);
	if (!raw) return NULL;

#if KVS_MEM_FORENSIC
	forensic_stamp_alloc(raw, pool_index);
#else
	kvs_mem_header_t *hdr = (kvs_mem_header_t *)raw;
	hdr->pool_index = pool_index;
#endif
	return (void *)(raw + sizeof(kvs_mem_header_t));
}

void kvs_mem_init(void) {

	for (int i = 0; i < KVS_MEM_BUCKETS; i++) {
		kvs_mem_bucket_t *bkt = &s_buckets[i];

		bkt->block_size = (int)align_up8(sizeof(kvs_mem_header_t) + kvs_mem_bucket_size[i]);
		bkt->init_cnt   = kvs_mem_bucket_init_cnt[i];
		bkt->free_list  = NULL;

		// 预分配 init_cnt 块, 头插串成 free_list
		int pushed = 0;
		for (int k = 0; k < bkt->init_cnt; k++) {
			char *raw = (char *)malloc(bkt->block_size);
			if (!raw) {
				LOG_ERROR("kvs_mem_init: bucket %d alloc fail at %d", i, k);
				break;
			}
			// 空闲块: 头部 8 字节当 next 指针
#if KVS_MEM_FORENSIC
			forensic_stamp_free(raw, i);   // 初始块也要盖"已释放"邮戳
#endif
			void **slot = (void **)raw;
			*slot = bkt->free_list;
			bkt->free_list = slot;
			pushed ++;
		}

#if KVS_MEM_FORENSIC
		s_free_cnt[i] = pushed;
#endif
	}

	s_large_list = NULL;
}

void kvs_mem_destroy(void) {

	// 桶里的块在 init 时是逐块 malloc 的, 遍历 free_list 全部 free
	for (int i = 0; i < KVS_MEM_BUCKETS; i++) {
		kvs_mem_bucket_t *bkt = &s_buckets[i];
		void *cur = bkt->free_list;
		while (cur) {
			void **slot = (void **)cur;
			void *next = *slot;
			free(cur);
			cur = next;
		}
		bkt->free_list = NULL;
	}

	// large 链表: 逐节点 free
	kvs_mem_large_t *l = s_large_list;
	while (l) {
		kvs_mem_large_t *next = l->next;
		if (l->raw) free(l->raw);
		free(l);
		l = next;
	}
	s_large_list = NULL;
}

void *kvs_mem_alloc(size_t size) {
	if (size == 0) return NULL;

#if KVS_MEM_FORENSIC
	s_alloc_seq ++;
	if (++ s_ops_since_audit >= AUDIT_INTERVAL) {
		s_ops_since_audit = 0;
		forensic_audit();
	}
#endif

	// 1. 找第一个能装下 size 的桶
	int idx = -1;
	for (int i = 0; i < KVS_MEM_BUCKETS; i++) {
		if ((size_t)kvs_mem_bucket_size[i] >= size) {
			idx = i;
			break;
		}
	}

	if (idx >= 0) {
		// 命中桶: 优先复用 free_list
		kvs_mem_bucket_t *bkt = &s_buckets[idx];
		if (bkt->free_list) {
			void **slot = (void **)bkt->free_list;
			bkt->free_list = *slot;

#if KVS_MEM_FORENSIC
			// ---- 案发现场检测: 弹出的块必须处于"已释放"态 ----
			// 邮戳失配 = 活块混入 free_list(还在被业务引用), 或该块释放后被写入(UAF)
			// 归属失配 = 块被还进了错误的桶(header pool_index 被踩的表现)
			// (必须在写 header 之前读: 邮戳在偏移 8..16, header 在 0..8, 互不覆盖)
			uint32_t stamp = *(uint32_t *)((char *)slot + 8);
			uint32_t orig  = *(uint32_t *)((char *)slot + 12);
			if (stamp != MAGIC_FREE)
				forensic_report("alloc pop: stamp mismatch (live block in free_list / use-after-free write)",
					slot, (long)MAGIC_FREE, (long)stamp);
			if (orig != (uint32_t)idx)
				forensic_report("alloc pop: pool mismatch (cross-bucket contamination)",
					slot, (long)idx, (long)orig);
			s_free_cnt[idx] --;
			forensic_stamp_alloc(slot, idx);
#else
			kvs_mem_header_t *hdr = (kvs_mem_header_t *)slot;
			hdr->pool_index = idx;
#endif
			return (void *)((char *)slot + sizeof(kvs_mem_header_t));
		}

		// free_list 空: 临时 malloc 一块补上(池自增长)
		return bucket_alloc_block(bkt, idx);
	}

	// 2. 大块路径: malloc(raw = header + size), 挂到 large_list
	size_t total = align_up8(sizeof(kvs_mem_header_t) + size);
	char *raw = (char *)malloc(total);
	if (!raw) return NULL;

#if KVS_MEM_FORENSIC
	forensic_stamp_alloc(raw, KVS_MEM_LARGE_FLAG);
#else
	kvs_mem_header_t *hdr = (kvs_mem_header_t *)raw;
	hdr->pool_index = KVS_MEM_LARGE_FLAG;
#endif

	// 申请一个 large 节点(节点本身也走 malloc, 不进池)
	kvs_mem_large_t *node = (kvs_mem_large_t *)malloc(sizeof(kvs_mem_large_t));
	if (!node) {
		free(raw);
		return NULL;
	}
	node->raw  = raw;
	node->next = s_large_list;
	s_large_list = node;

	return (void *)(raw + sizeof(kvs_mem_header_t));
}

void kvs_mem_free(void *ptr) {
	if (!ptr) return;

	// 通过 ptr 反推 header
	kvs_mem_header_t *hdr = (kvs_mem_header_t *)ptr - 1;
	int idx = hdr->pool_index;

#if KVS_MEM_FORENSIC
	// ---- 案发现场检测: 魔数先行 ----
	// 双重释放: 第二次 free 时 header 已变成 next 指针字节, 魔数必不匹配
	// 野指针/内部指针: header 读到的是用户数据, 同样不匹配
	// header 被踩(越界写): pool_index/_pad 一起被改, 在这里现形
	if ((uint32_t)hdr->_pad != MAGIC_ALLOC)
		forensic_report("free: magic mismatch (double free / foreign ptr / header overwritten)",
			ptr, (long)MAGIC_ALLOC, (long)hdr->_pad);
#endif

	if (idx == KVS_MEM_LARGE_FLAG) {
		// 大块: 从 large_list 里摘掉并 free
		kvs_mem_large_t *prev = NULL;
		kvs_mem_large_t *cur  = s_large_list;
		while (cur) {
			if (cur->raw == (void *)hdr) {
				if (prev) prev->next = cur->next;
				else      s_large_list = cur->next;
				free(cur->raw);
				free(cur);
				return;
			}
			prev = cur;
			cur  = cur->next;
		}
		// 没在 large_list 里找到, 兜底直接 free
		free(hdr);
		return;
	}

#if KVS_MEM_FORENSIC
	// 原版此处对越界块直接 free(hdr) —— 对非 malloc 指针调 free 是未定义行为,
	// 本身就是腐坏的放大器; 法医模式下就地捕获, 不再放大
	if (idx < 0 || idx >= KVS_MEM_BUCKETS)
		forensic_report("free: pool_index out of range (header overwritten)",
			ptr, -1, (long)idx);
#else
	if (idx < 0 || idx >= KVS_MEM_BUCKETS) {
		// 异常: 不该到这里, 直接 free 防泄漏
		free(hdr);
		return;
	}
#endif

	// 桶块: 头插回该桶 free_list, 不真正 free
	kvs_mem_bucket_t *bkt = &s_buckets[idx];
#if KVS_MEM_FORENSIC
	forensic_stamp_free(hdr, idx);   // 先盖邮戳(偏移 8..16), 再写 next(偏移 0..8)
	s_free_cnt[idx] ++;
#endif
	void **slot = (void **)hdr;
	*slot = bkt->free_list;
	bkt->free_list = slot;
}
