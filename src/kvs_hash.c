


#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>


#include "kvstore.h"


// Key, Value --> 
// Modify 



kvs_hash_t global_hash;


//Connection
// 问题⑨修复: 旧哈希是逐字节求和取模 —— 字节和相同的 key 全部撞同桶
// (如 "h10w\x1ff_000012" 与 "h10w\x1ff_000021", 10w 数据实测挤进约 46 桶,
// 单链长 ~2200, HGET 退化 O(2200))。
// 换 djb2: hash = hash*33 + c, 雪崩效应让 key 均匀散到 1024 桶, 链长降到 ~100
static int _hash(char *key, int size) {

	if (!key) return -1;

	unsigned long h = 5381;
	int i = 0;

	while (key[i] != 0) {
		h = h * 33 + (unsigned char)key[i];
		i ++;
	}

	return (int)(h % size);

}

hashnode_t *_create_node(char *key, char *value) {

	hashnode_t *node = (hashnode_t*)kvs_malloc(sizeof(hashnode_t));
	if (!node) return NULL;
	
#if ENABLE_KEY_POINTER
	char *kcopy = kvs_malloc(strlen(key) + 1);
	if (kcopy == NULL) {
		// 回滚已分配的 node(与下方 kvalue 失败路径对齐, 否则 node 泄漏)
		kvs_free(node);
		return NULL;
	}
	memset(kcopy, 0, strlen(key) + 1);
	strncpy(kcopy, key, strlen(key));

	node->key = kcopy;

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (kvalue == NULL) {
		// 笔误修正: 之前 kvs_free(kvalue) 释放的是 NULL, 应该回滚已分配的 kcopy + node
		kvs_free(kcopy);
		kvs_free(node);
		return NULL;
	}
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	node->value = kvalue;
	
#else
	strncpy(node->key, key, MAX_KEY_LEN);
	strncpy(node->value, value, MAX_VALUE_LEN);
#endif
	node->next = NULL;

	return node;
}


//
int kvs_hash_create(kvs_hash_t *hash) {

	if (!hash) return -1;

	hash->nodes = (hashnode_t**)kvs_malloc(sizeof(hashnode_t*) * MAX_TABLE_SIZE);
	if (!hash->nodes) return -1;

	// 必须清零: kvs_malloc 不保证返回零内存(内存池 free_list 复用旧块)
	// 桶指针若为垃圾值, kvs_hash_set 的 while(node!=NULL) 会进循环 → strcmp 野指针 crash
	memset(hash->nodes, 0, sizeof(hashnode_t*) * MAX_TABLE_SIZE);

	hash->max_slots = MAX_TABLE_SIZE;
	hash->count = 0;

	return 0;
}

// 
void kvs_hash_destory(kvs_hash_t *hash) {

	if (!hash) return;

	int i = 0;
	for (i = 0;i < hash->max_slots;i ++) {
		hashnode_t *node = hash->nodes[i];

		while (node != NULL) {

			hashnode_t *tmp = node;
			node = node->next;
			hash->nodes[i] = node;

#if ENABLE_KEY_POINTER
			// key/value 是单独 kvs_malloc 的, 必须逐个释放, 否则每个节点泄漏两块
			kvs_free(tmp->key);
			kvs_free(tmp->value);
#endif
			kvs_free(tmp);

		}
	}

	kvs_free(hash->nodes);

}

// 5 + 2

// mp
int kvs_hash_set(kvs_hash_t *hash, char *key, char *value) {

	if (!hash || !key || !value) return -1;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];
#if 1
	while (node != NULL) {
		if (strcmp(node->key, key) == 0) { // exist
			return 1;
		}
		node = node->next;
	}
#endif

	hashnode_t *new_node = _create_node(key, value);
	if (!new_node) return -1;   // 分配失败直接报错, 否则下面解引用 NULL 崩溃

	new_node->next = hash->nodes[idx];
	hash->nodes[idx] = new_node;
	
	hash->count ++;

	return 0;
}


char * kvs_hash_get(kvs_hash_t *hash, char *key) {

	if (!hash || !key) return NULL;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	while (node != NULL) {

		if (strcmp(node->key, key) == 0) {
			return node->value;
		}

		node = node->next;
	}

	return NULL;

}


int kvs_hash_mod(kvs_hash_t *hash, char *key, char *value) {

	if (!hash || !key) return -1;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *node = hash->nodes[idx];

	while (node != NULL) {

		if (strcmp(node->key, key) == 0) {
			break;
		}

		node = node->next;
	}

	if (node == NULL) {
		return 1;
	}

	// 问题③修复: 先分配新 value, 成功后才释放旧的
	// (旧顺序"先 free 后 malloc", 分配失败返回时 node->value 已悬垂, 下次 GET 即 UAF)
	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (kvalue == NULL) return -2;
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	kvs_free(node->value);
	node->value = kvalue;

	return 0;
}

int kvs_hash_count(kvs_hash_t *hash) {
	return hash->count;
}

int kvs_hash_del(kvs_hash_t *hash, char *key) {
	if (!hash || !key) return -2;

	int idx = _hash(key, MAX_TABLE_SIZE);

	hashnode_t *head = hash->nodes[idx];
	if (head == NULL) return -1; // noexist
	// head node
	if (strcmp(head->key, key) == 0) {
		hashnode_t *tmp = head->next;
		hash->nodes[idx] = tmp;
		
#if ENABLE_KEY_POINTER
		// 与非头节点分支对齐: key/value 是单独分配的, 只释放节点本身会泄漏两块
		kvs_free(head->key);
		kvs_free(head->value);
#endif
		kvs_free(head);
		hash->count --;
		
		return 0;
	}

	hashnode_t *cur = head;
	while (cur->next != NULL) {
		if (strcmp(cur->next->key, key) == 0) break; // search node
		
		cur = cur->next;
	}

	if (cur->next == NULL) {
		
		return -1;
	}

	hashnode_t *tmp = cur->next;
	cur->next = tmp->next;
#if ENABLE_KEY_POINTER
	kvs_free(tmp->key);
	kvs_free(tmp->value);
#endif
	kvs_free(tmp);
	
	hash->count --;

	return 0;
}


int kvs_hash_exist(kvs_hash_t *hash, char *key) {

	char *value = kvs_hash_get(hash, key);
	if (!value) return 1;

	return 0;

}

// 遍历所有桶的链表, 对每个 (key, value) 调 cb(key, value, arg)
// 返回元素个数
int kvs_hash_foreach(kvs_hash_t *hash, kvs_foreach_cb cb, void *arg) {

	if (!hash || !hash->nodes || !cb) return 0;

	int n = 0;
	int s;
	for (s = 0; s < hash->max_slots; s++) {
		hashnode_t *p = hash->nodes[s];
		while (p) {
			cb(p->key, p->value, arg);
			n++;
			p = p->next;
		}
	}
	return n;
}

#if 0
int main() {

	kvs_hash_create(&hash);

	kvs_hash_set(&hash, "Teacher1", "King");
	kvs_hash_set(&hash, "Teacher2", "Darren");
	kvs_hash_set(&hash, "Teacher3", "Mark");
	kvs_hash_set(&hash, "Teacher4", "Vico");
	kvs_hash_set(&hash, "Teacher5", "Nick");

	char *value1 = kvs_hash_get(&hash, "Teacher1");
	printf("Teacher1 : %s\n", value1);

	int ret = kvs_hash_mod(&hash, "Teacher1", "King1");
	printf("mode Teacher1 ret : %d\n", ret);
	
	char *value2 = kvs_hash_get(&hash, "Teacher1");
	printf("Teacher2 : %s\n", value1);

	ret = kvs_hash_del(&hash, "Teacher1");
	printf("delete Teacher1 ret : %d\n", ret);

	ret = kvs_hash_exist(&hash, "Teacher1");
	printf("Exist Teacher1 ret : %d\n", ret);

	kvs_hash_destory(&hash);

	return 0;
}

#endif


