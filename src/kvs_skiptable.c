
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>

#include "kvstore.h"


#if ENABLE_SKIPLIST


kvs_skiplist_t global_skiplist;


// 创建节点：分配节点 + forward 数组 + 堆上复制 key/value
static skiplist_node_t *skiplist_create_node(int level, char *key, char *value) {

	skiplist_node_t *node = (skiplist_node_t *)kvs_malloc(sizeof(skiplist_node_t));
	if (!node) return NULL;

	node->forward = (skiplist_node_t **)kvs_malloc((level + 1) * sizeof(skiplist_node_t *));
	if (!node->forward) {
		kvs_free(node);
		return NULL;
	}
	memset(node->forward, 0, (level + 1) * sizeof(skiplist_node_t *));

	// 复制 key 到堆上
	node->key = kvs_malloc(strlen(key) + 1);
	if (!node->key) {
		kvs_free(node->forward);
		kvs_free(node);
		return NULL;
	}
	memset(node->key, 0, strlen(key) + 1);
	strncpy(node->key, key, strlen(key));

	// 复制 value 到堆上
	node->value = kvs_malloc(strlen(value) + 1);
	if (!node->value) {
		kvs_free(node->key);
		kvs_free(node->forward);
		kvs_free(node);
		return NULL;
	}
	memset(node->value, 0, strlen(value) + 1);
	strncpy(node->value, value, strlen(value));

	return node;
}

// 随机层数：用概率决定节点高度
static int skiplist_random_level(void) {
	int level = 0;
	while ((rand() & 1) && level < SKIPLIST_MAX_LEVEL) {
		level++;
	}
	return level;
}

// 创建跳表
int kvs_skiplist_create(kvs_skiplist_t *inst) {
	if (!inst) return -1;

	srand(time(NULL));

	inst->level = 0;

	// header 是哨兵节点，key/value 为空，有所有层
	inst->header = (skiplist_node_t *)kvs_malloc(sizeof(skiplist_node_t));
	if (!inst->header) return -1;

	inst->header->key = NULL;
	inst->header->value = NULL;
	inst->header->forward = (skiplist_node_t **)kvs_malloc(
		(SKIPLIST_MAX_LEVEL + 1) * sizeof(skiplist_node_t *));
	if (!inst->header->forward) {
		kvs_free(inst->header);
		return -1;
	}

	int i = 0;
	for (i = 0; i <= SKIPLIST_MAX_LEVEL; i++) {
		inst->header->forward[i] = NULL;
	}

	return 0;
}

// 插入
int kvs_skiplist_set(kvs_skiplist_t *inst, char *key, char *value) {
	if (!inst || !key || !value) return -1;

	skiplist_node_t *update[SKIPLIST_MAX_LEVEL + 1];
	skiplist_node_t *current = inst->header;

	int i = 0;

	// 从最高层往下找，记录每层要更新 forward 的前驱节点
	for (i = inst->level; i >= 0; i--) {
		while (current->forward[i] != NULL &&
		       strcmp(current->forward[i]->key, key) < 0) {
			current = current->forward[i];
		}
		update[i] = current;
	}

	current = current->forward[0];

	// key 已存在
	if (current != NULL && strcmp(current->key, key) == 0) {
		return 1;
	}

	// 随机一个层数
	int level = skiplist_random_level();

	// 如果新层数比当前最高高，补上 header
	if (level > inst->level) {
		for (i = inst->level + 1; i <= level; i++) {
			update[i] = inst->header;
		}
		inst->level = level;
	}

	// 创建节点
	skiplist_node_t *node = skiplist_create_node(level, key, value);
	if (!node) return -1;

	// 逐层插入
	for (i = 0; i <= level; i++) {
		node->forward[i] = update[i]->forward[i];
		update[i]->forward[i] = node;
	}

	return 0;
}

// 查找
char *kvs_skiplist_get(kvs_skiplist_t *inst, char *key) {
	if (!inst || !key) return NULL;

	skiplist_node_t *current = inst->header;

	int i = 0;
	for (i = inst->level; i >= 0; i--) {
		while (current->forward[i] != NULL &&
		       strcmp(current->forward[i]->key, key) < 0) {
			current = current->forward[i];
		}
	}

	current = current->forward[0];

	if (current != NULL && strcmp(current->key, key) == 0) {
		return current->value;
	}

	return NULL;
}

// 删除
int kvs_skiplist_del(kvs_skiplist_t *inst, char *key) {
	if (!inst || !key) return -1;

	skiplist_node_t *update[SKIPLIST_MAX_LEVEL + 1];
	skiplist_node_t *current = inst->header;

	int i = 0;

	// 从最高层往下找，记录每层前驱
	for (i = inst->level; i >= 0; i--) {
		while (current->forward[i] != NULL &&
		       strcmp(current->forward[i]->key, key) < 0) {
			current = current->forward[i];
		}
		update[i] = current;
	}

	current = current->forward[0];

	// 没找到
	if (current == NULL || strcmp(current->key, key) != 0) {
		return 1;
	}

	// 逐层摘除：让前驱跳过被删节点
	for (i = 0; i <= inst->level; i++) {
		if (update[i]->forward[i] != current) {
			break;
		}
		update[i]->forward[i] = current->forward[i];
	}

	// 释放节点内存（key + value + forward + node）
	kvs_free(current->key);
	kvs_free(current->value);
	kvs_free(current->forward);
	kvs_free(current);

	// 如果删的节点是最高层的唯一节点，降低跳表层数
	while (inst->level > 0 &&
	       inst->header->forward[inst->level] == NULL) {
		inst->level--;
	}

	return 0;
}

// 修改
int kvs_skiplist_mod(kvs_skiplist_t *inst, char *key, char *value) {
	if (!inst || !key || !value) return -1;

	skiplist_node_t *current = inst->header;

	int i = 0;
	for (i = inst->level; i >= 0; i--) {
		while (current->forward[i] != NULL &&
		       strcmp(current->forward[i]->key, key) < 0) {
			current = current->forward[i];
		}
	}

	current = current->forward[0];

	if (current == NULL || strcmp(current->key, key) != 0) {
		return 1; // 不存在
	}

	// 问题③修复: 先分配新 value, 成功后才释放旧的
	// (旧顺序"先 free 后 malloc", 分配失败返回时 value 已悬垂, 下次 GET 即 UAF)
	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (!kvalue) return -1;
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	kvs_free(current->value);
	current->value = kvalue;

	return 0;
}

// 查是否存在
int kvs_skiplist_exist(kvs_skiplist_t *inst, char *key) {

	char *result = kvs_skiplist_get(inst, key);
	if (!result) return 1; // 不存在
	return 0;             // 存在
}

// 沿最底层链表 level[0] 遍历, 对每个 (key, value) 调 cb(key, value, arg)
// 返回元素个数
int kvs_skiplist_foreach(kvs_skiplist_t *inst, kvs_foreach_cb cb, void *arg) {

	if (!inst || !inst->header || !cb) return 0;

	int n = 0;
	skiplist_node_t *cur = inst->header->forward[0];
	while (cur) {
		cb(cur->key, cur->value, arg);
		n++;
		cur = cur->forward[0];
	}
	return n;
}

// 销毁
void kvs_skiplist_destory(kvs_skiplist_t *inst) {
	if (!inst || !inst->header) return;

	skiplist_node_t *current = inst->header->forward[0];
	skiplist_node_t *next = NULL;

	// 沿最底层链表遍历，逐个释放
	while (current != NULL) {
		next = current->forward[0];

		kvs_free(current->key);
		kvs_free(current->value);
		kvs_free(current->forward);
		kvs_free(current);

		current = next;
	}

	// 释放 header
	kvs_free(inst->header->forward);
	kvs_free(inst->header);
	inst->header = NULL;
	inst->level = 0;
}


#endif
