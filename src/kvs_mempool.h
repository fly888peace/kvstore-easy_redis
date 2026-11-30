#ifndef __KVS_MEMPOOL_H__
#define __KVS_MEMPOOL_H__

#include <stddef.h>

// 内存池开关：1 启用桶式内存池，0 退回到原生 malloc/free
// 用 #ifndef 守卫，允许编译时 -DENABLE_MEMPOOL=0 覆盖
#ifndef ENABLE_MEMPOOL
#define ENABLE_MEMPOOL		1
#endif


// 桶式内存池设计
//   - 5 个固定桶: 16B / 32B / 64B / 128B / 1KB，覆盖 key/value/引擎节点等小对象
//     (16B/32B 小档: KV 场景 key/value 多为 9~14B、hashnode 24B,
//      若全挤 64B 桶, 单块取整浪费最高 ~85%)
//   - 超过最大桶尺寸(>1KB)的对象(如博客内容)走 large 路径，直接 malloc
//   - 每块前加一个 header 记录归属(pool_index)，释放时按归属回收或 free
//
// 内存布局:
//   +--------+--------------------------+
//   | header |       user data          |
//   +--------+--------------------------+
//   ^        ^
//   raw      returned to caller
//
// 业务层只看到 user data 起始地址，header 由内存池内部维护

#define KVS_MEM_BUCKETS			5
#define KVS_MEM_LARGE_FLAG		(-1)

// 每个桶的"块尺寸"和"初始块数"
// 16B 桶: 短 key/value(如 f_011432 = 9B)
// 32B 桶: 引擎节点(如 hashnode = 24B)
// 64B 桶: 中等对象(如 RESP 备份报文 ~50B)
// 128B 桶: 中等 value
// 1KB 桶: 稍大块
extern const int kvs_mem_bucket_size[KVS_MEM_BUCKETS];
extern const int kvs_mem_bucket_init_cnt[KVS_MEM_BUCKETS];


// 每块头: 仅记录归属桶下标
//  - >= 0: 属于该桶，释放时归还到 free_list
//  - == KVS_MEM_LARGE_FLAG: 大块，释放时直接 free
// 补 _pad 让 header 占 8 字节，保证返回给用户的地址是 8 字节对齐
// (malloc 返回 16 字节对齐地址，+8 后仍是 8 字节对齐，可安全存放指针/双精度)
typedef struct kvs_mem_header {
	int pool_index;
	int _pad;
} kvs_mem_header_t;


// 初始化内存池: 给每个桶预分配初始块，串成 free_list
void  kvs_mem_init(void);

// 销毁内存池: 释放所有桶 chunk + large 链表
void  kvs_mem_destroy(void);

// 分配 size 字节(返回 user data 起始地址, 失败返回 NULL)
void *kvs_mem_alloc(size_t size);

// 释放 ptr(由 kvs_mem_alloc 返回的地址)
void  kvs_mem_free(void *ptr);


#endif
