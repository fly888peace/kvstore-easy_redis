


#ifndef __KV_STORE_H__
#define __KV_STORE_H__


#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <assert.h>
#include <stddef.h>

#include "kvs_mempool.h"
#include "kvs_aof.h"
#include "kvs_rdb.h"
#include "kvs_slave.h"
#include "kvs_rdma.h"
#include "kvs_disk.h"
#include "kvs_config.h"
#include "kvs_log.h"


// 网络层单连接接收/响应缓冲区大小(字节)
// 64KB: 足以装下一条技术博客(key=title, value=正文)
#define KV_BUFFER_SIZE		(64 * 1024)


#define ENABLE_ARRAY		1
#define ENABLE_RBTREE		1
#define ENABLE_HASH			1
#define ENABLE_SKIPLIST		1


typedef int (*msg_handler)(char *msg, int length, char *response);

// 遍历回调: 引擎遍历到每个 (key, value) 时调用一次
// arg: 上层传入的上下文(如 rewrite 的 fd + 命令前缀), 回调里据此决定写什么
// 用途: AOF rewrite / RDB dump 共用, 引擎只管遍历, 上层只管写
typedef void (*kvs_foreach_cb)(const char *key, const char *value, void *arg);


// 网络层唯一入口: 1:1 协程模型(收发循环 + 粘包/半包处理见 kvs_net.c,
// 协程调度与协程版 socket 封装见 kvs_coro.c)
// ip: 监听地址("0.0.0.0" = 所有网卡, 来自配置文件 g_config.ip)
extern int kvs_net_start(const char *ip, unsigned short port, msg_handler handler);



#if ENABLE_ARRAY

typedef struct kvs_array_item_s {
	char *key;
	char *value;
} kvs_array_item_t;

#define KVS_ARRAY_SIZE		1024

typedef struct kvs_array_s {
	kvs_array_item_t *table;
	int idx;
	int total;
} kvs_array_t;

int kvs_array_create(kvs_array_t *inst);
void kvs_array_destory(kvs_array_t *inst);

int kvs_array_set(kvs_array_t *inst, char *key, char *value);
char* kvs_array_get(kvs_array_t *inst, char *key);
int kvs_array_del(kvs_array_t *inst, char *key);
int kvs_array_mod(kvs_array_t *inst, char *key, char *value);
int kvs_array_exist(kvs_array_t *inst, char *key);

// 遍历所有有效项, 对每个 (key, value) 调 cb(key, value, arg)
// 返回遍历到的元素个数
int kvs_array_foreach(kvs_array_t *inst, kvs_foreach_cb cb, void *arg);


#endif


#if ENABLE_RBTREE

#define RED				1
#define BLACK 			2

#define ENABLE_KEY_CHAR		1

#if ENABLE_KEY_CHAR
typedef char* KEY_TYPE;
#else
typedef int KEY_TYPE; // key
#endif

typedef struct _rbtree_node {
	unsigned char color;
	struct _rbtree_node *right;
	struct _rbtree_node *left;
	struct _rbtree_node *parent;
	KEY_TYPE key;
	void *value;
} rbtree_node;

typedef struct _rbtree {
	rbtree_node *root;
	rbtree_node *nil;
} rbtree;


typedef struct _rbtree kvs_rbtree_t;

int kvs_rbtree_create(kvs_rbtree_t *inst);
void kvs_rbtree_destory(kvs_rbtree_t *inst);
int kvs_rbtree_set(kvs_rbtree_t *inst, char *key, char *value);
char* kvs_rbtree_get(kvs_rbtree_t *inst, char *key);
int kvs_rbtree_del(kvs_rbtree_t *inst, char *key);
int kvs_rbtree_mod(kvs_rbtree_t *inst, char *key, char *value);
int kvs_rbtree_exist(kvs_rbtree_t *inst, char *key);

// 中序遍历, 对每个 (key, value) 调 cb(key, value, arg)
// 返回遍历到的元素个数
int kvs_rbtree_foreach(kvs_rbtree_t *inst, kvs_foreach_cb cb, void *arg);



#endif


#if ENABLE_HASH

#define MAX_KEY_LEN	128
#define MAX_VALUE_LEN	512
#define MAX_TABLE_SIZE	1024

#define ENABLE_KEY_POINTER	1


typedef struct hashnode_s {
#if ENABLE_KEY_POINTER
	char *key;
	char *value;
#else
	char key[MAX_KEY_LEN];
	char value[MAX_VALUE_LEN];
#endif
	struct hashnode_s *next;
	
} hashnode_t;


typedef struct hashtable_s {

	hashnode_t **nodes; //* change **, 

	int max_slots;
	int count;

} hashtable_t;

typedef struct hashtable_s kvs_hash_t;


int kvs_hash_create(kvs_hash_t *hash);
void kvs_hash_destory(kvs_hash_t *hash);
int kvs_hash_set(hashtable_t *hash, char *key, char *value);
char * kvs_hash_get(kvs_hash_t *hash, char *key);
int kvs_hash_mod(kvs_hash_t *hash, char *key, char *value);
int kvs_hash_del(kvs_hash_t *hash, char *key);
int kvs_hash_exist(kvs_hash_t *hash, char *key);

// 遍历所有桶的链表, 对每个 (key, value) 调 cb(key, value, arg)
// 返回遍历到的元素个数
int kvs_hash_foreach(kvs_hash_t *hash, kvs_foreach_cb cb, void *arg);


#endif


#if ENABLE_SKIPLIST

#define SKIPLIST_MAX_LEVEL	6

typedef struct skiplist_node_s {
	char *key;
	char *value;
	struct skiplist_node_s **forward;
} skiplist_node_t;

typedef struct skiplist_s {
	int level;
	skiplist_node_t *header;
} kvs_skiplist_t;

int kvs_skiplist_create(kvs_skiplist_t *inst);
void kvs_skiplist_destory(kvs_skiplist_t *inst);
int kvs_skiplist_set(kvs_skiplist_t *inst, char *key, char *value);
char* kvs_skiplist_get(kvs_skiplist_t *inst, char *key);
int kvs_skiplist_del(kvs_skiplist_t *inst, char *key);
int kvs_skiplist_mod(kvs_skiplist_t *inst, char *key, char *value);
int kvs_skiplist_exist(kvs_skiplist_t *inst, char *key);

// 沿 level[0] 遍历, 对每个 (key, value) 调 cb(key, value, arg)
// 返回遍历到的元素个数
int kvs_skiplist_foreach(kvs_skiplist_t *inst, kvs_foreach_cb cb, void *arg);

#endif


void *kvs_malloc(size_t size);
void kvs_free(void *ptr);


// 协议处理: 解析 RESP 报文并路由到对应存储引擎, 响应写入 response
// 返回 response 长度, -1 表示错误
// 网络层收到一条完整消息后调用; AOF 回放也复用此函数
// 半包判断见 kvs_resp.h 的 resp_message_length
int kvs_protocol(char *msg, int length, char *response);

// 数据变更通知点 —— eBPF uprobe 的挂载目标
//
// 语义: 进这个函数 = 一条写命令已经执行成功、确定要落盘/同步。
//   msg/len 就是原始 RESP 报文(与 AOF 落盘、主从转发用的是同一份)。
//
// 为什么必须是独立函数而不是 kvs_protocol 里的一个 if 分支:
//   uprobe 只能挂在"函数边界", 挂不到分支内部。抽出后, 函数名本身就是
//   "数据变更通知点", eBPF 侧无需猜测语义, 答辩时一指就明白。
//
// 挂载前提(三者缺一不可):
//   1. 非 static(外部可见)  2. 二进制不 strip  3. 不开 LTO(否则被内联掉)
int kvs_write_notify(const char *msg, int len);




#endif



