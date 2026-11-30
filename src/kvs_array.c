

#include "kvstore.h"


// singleton

kvs_array_t global_array = {0};

int kvs_array_create(kvs_array_t *inst) {

	if (!inst) return -1;
	if (inst->table) {
		LOG_ERROR("array: table has alloc");
		return -1;
	}	
	inst->table = kvs_malloc(KVS_ARRAY_SIZE * sizeof(kvs_array_item_t));
	if (!inst->table) {
		return -1;
	}

	inst->total = 0;

	return 0;
}

void kvs_array_destory(kvs_array_t *inst) {

	if (!inst) return ;

	if (inst->table) {
		kvs_free(inst->table);
	}

}


/*
 * @return: <0, error; =0, success; >0, exist
 */

int kvs_array_set(kvs_array_t *inst, char *key, char *value) {

	if (inst == NULL || key == NULL || value == NULL) return -1;
	if (inst->total == KVS_ARRAY_SIZE) return -1;

	char *str = kvs_array_get(inst, key);
	if (str) {
		return 1; // 
	}

	char *kcopy = kvs_malloc(strlen(key) + 1);
	if (kcopy == NULL) return -2;
	memset(kcopy, 0, strlen(key) + 1);
	strncpy(kcopy, key, strlen(key));

	char *kvalue = kvs_malloc(strlen(value) + 1);
	if (kvalue == NULL) {
		// 回滚已分配的 kcopy(与 hash _create_node 同款, 否则 kcopy 泄漏)
		kvs_free(kcopy);
		return -2;
	}
	memset(kvalue, 0, strlen(value) + 1);
	strncpy(kvalue, value, strlen(value));

	int i = 0;
	for (i = 0;i < inst->total;i ++) {
		if (inst->table[i].key == NULL) {

			inst->table[i].key = kcopy;
			inst->table[i].value = kvalue;
			// hole 已在 [0,total) 范围内, 复用只是填坑, 不增加 total
			// (del 中间元素时 total 未减, 这里再 ++ 会导致 total 虚增 → 越界)

			return 0;
		}
	}

	if (i == inst->total && i < KVS_ARRAY_SIZE) {

		inst->table[i].key = kcopy;
		inst->table[i].value = kvalue;
		inst->total ++;
	}

	return 0;
}

char* kvs_array_get(kvs_array_t *inst, char *key) {

	if (inst == NULL || key == NULL) return NULL;

	int i = 0;
	for (i = 0;i < inst->total;i ++) {
		if (inst->table[i].key == NULL) {
			continue;
		}

		if (strcmp(inst->table[i].key, key) == 0) {
			return inst->table[i].value;
		}
	}

	return NULL;
}


/*
 * @return < 0, error;  =0,  success; >0, no exist
 */

int kvs_array_del(kvs_array_t *inst, char *key) {

	if (inst == NULL || key == NULL) return -1;

	int i = 0;
	for (i = 0;i < inst->total;i ++) {

		if (inst->table[i].key == NULL) continue; // 跳过已删除的 hole

		if (strcmp(inst->table[i].key, key) == 0) {

			kvs_free(inst->table[i].key);
			inst->table[i].key = NULL;

			kvs_free(inst->table[i].value);
			inst->table[i].value = NULL;
// error: > 1024
			if (inst->total-1 == i) {
				inst->total --;
			}


			return 0;
		}
	}

	// 没找到: 返回正数表示 no exist
	// 不能 return i: total==0 时循环不执行, i 停在 0, 与"删除成功"撞车 -> 空表 DEL 假回 OK
	// (假 OK 还会被当成功写进 AOF 并转发给从节点)
	return 1;
}


/*
 * @return : < 0, error; =0, success; >0, no exist 
 */

int kvs_array_mod(kvs_array_t *inst, char *key, char *value) {

	if (inst == NULL || key == NULL || value == NULL) return -1;
// error: > 1024
	if (inst->total == 0) {
		return KVS_ARRAY_SIZE;
	}
	

	int i = 0;
	for (i = 0;i < inst->total;i ++) {

		if (inst->table[i].key == NULL) {
			continue;
		}

		if (strcmp(inst->table[i].key, key) == 0) {

			// 问题③修复: 先分配新 value, 成功后才释放旧的
			// (旧顺序"先 free 后 malloc", 分配失败返回时 value 已悬垂, 下次 GET 即 UAF)
			char *kvalue = kvs_malloc(strlen(value) + 1);
			if (kvalue == NULL) return -2;
			memset(kvalue, 0, strlen(value) + 1);
			strncpy(kvalue, value, strlen(value));

			kvs_free(inst->table[i].value);
			inst->table[i].value = kvalue;

			return 0;
		}

	}

	return i;
}


/*
 * @return 0: exist, 1: no exist
 */
int kvs_array_exist(kvs_array_t *inst, char *key) {

	if (!inst || !key) return -1;

	char *str = kvs_array_get(inst, key);
	if (!str) {
		return 1; //
	}
	return 0;
}

// 遍历 [0, total), 跳过 del 留下的 hole(key==NULL)
// 对每个有效项调 cb(key, value, arg), 返回有效项个数
int kvs_array_foreach(kvs_array_t *inst, kvs_foreach_cb cb, void *arg) {

	if (!inst || !inst->table || !cb) return 0;

	int n = 0;
	int i;
	for (i = 0; i < inst->total; i++) {
		if (inst->table[i].key == NULL) continue; // 跳过 hole
		cb(inst->table[i].key, inst->table[i].value, arg);
		n++;
	}
	return n;
}


