#include "kvstore.h"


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

void *kvs_malloc(size_t size) {
#if ENABLE_MEMPOOL
	return kvs_mem_alloc(size);
#else
	return malloc(size);
#endif
}

void kvs_free(void *ptr) {
#if ENABLE_MEMPOOL
	kvs_mem_free(ptr);
#else
	return free(ptr);
#endif
}


int init_kvengine(void) {

#if ENABLE_ARRAY
	memset(&global_array, 0, sizeof(kvs_array_t));
	kvs_array_create(&global_array);
#endif

#if ENABLE_RBTREE
	memset(&global_rbtree, 0, sizeof(kvs_rbtree_t));
	kvs_rbtree_create(&global_rbtree);
#endif

#if ENABLE_HASH
	memset(&global_hash, 0, sizeof(kvs_hash_t));
	kvs_hash_create(&global_hash);
#endif

#if ENABLE_SKIPLIST
	memset(&global_skiplist, 0, sizeof(kvs_skiplist_t));
	kvs_skiplist_create(&global_skiplist);
#endif

	return 0;
}

void dest_kvengine(void) {
#if ENABLE_ARRAY
	kvs_array_destory(&global_array);
#endif
#if ENABLE_RBTREE
	kvs_rbtree_destory(&global_rbtree);
#endif
#if ENABLE_HASH
	kvs_hash_destory(&global_hash);
#endif
#if ENABLE_SKIPLIST
	kvs_skiplist_destory(&global_skiplist);
#endif

}



/*
 * 启动流程(main):
 *   1. 配置解析: 默认值 -> 配置文件(-c 指定或自动找 ./kvstore.conf) -> 命令行覆盖
 *   2. 内存池/引擎初始化
 *
 * 网络层(协议 + 收发)与持久化在后续提交接入, 当前只验证"配置 + 引擎"骨架。
 *
 * 用法:
 *   ./kvstore                          # 全默认(0.0.0.0:8000), 自动加载 ./kvstore.conf
 *   ./kvstore -c /path/to/kvstore.conf # 指定配置文件
 *   ./kvstore 9000                     # 覆盖端口(其余仍走配置文件)
 */
int main(int argc, char *argv[]) {

	// ---- 1. 配置: 默认值 -> 配置文件 ----
	kvs_config_default(&g_config);

	//找-c参数指定的配置文件, 没有则尝试默认路径 ./kvstore.conf(不存在则静默用默认值)
	//举例：./kvstore -c my.conf 9000 → argc=4，argv = ["./kvstore", "-c", "my.conf", "9000"]
	const char *conf_path = NULL;
	int i;
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
			conf_path = argv[i + 1];
			i++;   // 跳过参数值
		}
	}

	// 无 -c: 尝试默认路径 ./kvstore.conf(不存在则静默用默认值)
	if (!conf_path) conf_path = "kvstore.conf";
	int conf_loaded = (kvs_config_load(&g_config, conf_path) == 0);

	// 日志级别尽早生效(配置解析告警从这之后按新级别输出)
	kvs_log_set_level(g_config.loglevel);

	// ---- 2. 命令行覆盖配置 ----
	// 位置参数 = port(向后兼容 ./kvstore 8000 老用法)
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0) { i++; continue; }
		if (argv[i][0] != '-') {
			int port = atoi(argv[i]);
			if (port <= 0 || port > 65535) {
				fprintf(stderr, "bad port '%s'\n", argv[i]);
				return -1;
			}
			g_config.port = port;
		}
	}

	LOG_INFO("kvstore starting: conf=%s, bind=%s:%d, loglevel=%s",
		conf_loaded ? conf_path : "(defaults)",
		g_config.ip, g_config.port, kvs_log_level_name(g_config.loglevel));

#if ENABLE_MEMPOOL
	kvs_mem_init();
#endif

	init_kvengine();

	LOG_INFO("engines ready: array=%d rbtree=%d hash=%d skiplist=%d",
		ENABLE_ARRAY, ENABLE_RBTREE, ENABLE_HASH, ENABLE_SKIPLIST);

	dest_kvengine();

#if ENABLE_MEMPOOL
	kvs_mem_destroy();
#endif

	return 0;
}
