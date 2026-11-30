#include "kvstore.h"
#include "kvs_resp.h"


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


/*
 * 数据变更通知点 —— 一条写命令已经执行成功、确定要落盘/同步的时刻。
 * eBPF 的 uprobe 就挂在这个函数上(见 kvstore.h 的注释: 为什么必须抽成函数)。
 *
 * 这里承载两件事: AOF 增量落盘 + 实时同步通道分流。
 * 返回 0 成功, -1 参数非法
 */
int kvs_write_notify(const char *msg, int len) {

	if (!msg || len <= 0) return -1;

#if ENABLE_AOF
	// 增量持久化: 与实时同步相互独立, 关 AOF 不影响同步通道
	if (g_config.aof_enabled) {
		kvs_aof_append(msg, len);
	}
#endif

#if ENABLE_SLAVE
	// 实时(增量)通道分流:
	//   tcp  = 进程内直接转发给所有从节点(已验证的基线路径)
	//   ebpf = 本进程不转发。增量改由 eBPF uprobe 捕获本函数调用, 经 ringbuf
	//          交给 agent 转发 —— 这才是"实时数据同步用 eBPF 实现"的那条路。
	//          两边都发会导致同一条命令被同步两次(SET/HSET 幂等所以不报错,
	//          但 eBPF 通道的捕获计数会与真实变更数对不上, 排障时严重误导)。
	if (g_config.realtime_mode != KVS_RT_EBPF) {
		kvs_slave_propagate(msg, len);
	}
#endif

	return 0;
}


/*
 * msg: request message (RESP2 multibulk)
 * length: length of request message
 * response: need to send
 * @return : length of response
 *
 * 流程: 备份原始报文 -> 解析出 argv -> 从节点只读闸门 -> 路由执行
 *       -> 成功的写命令走 kvs_write_notify(增量落盘 + 实时同步)
 */
int kvs_protocol(char *msg, int length, char *response) {

	if (msg == NULL || length <= 0 || response == NULL) return -1;

#if ENABLE_AOF
	// resp_parse_argv 会把 msg 里的 \r 原地改写 \0, 破坏原始报文
	// AOF 追加/主从转发需要原始字节(回放时才能用 resp_message_length 解析)
	// 所以解析之前先备份; 回放期间不需要备份(aof_loading 时 append 会跳过)
	char *aof_backup = NULL;
	if (!kvs_aof_is_loading()) {
		aof_backup = kvs_malloc(length);
		if (aof_backup) memcpy(aof_backup, msg, length);
	}
#endif

	char *argv[RESP_MAX_ARGV] = {0};
	int out_len = 0;
	int argc = resp_parse_route(msg, length, argv, RESP_MAX_ARGV, response, &out_len);

#if ENABLE_AOF
#define KVS_FREE_BACKUP() do { if (aof_backup) kvs_free(aof_backup); } while (0)
#else
#define KVS_FREE_BACKUP() do {} while (0)
#endif

	if (argc < 0) {
		KVS_FREE_BACKUP();
		return out_len;
	}

#if ENABLE_SLAVE
	// 从节点只读闸门: 拒绝客户端直接发来的写命令
	// 区分来源: kvs_slave_executing=1 表示是主节点同步来的命令, 放行
	// 单线程协程模型下 kvs_protocol 同步执行不切换协程, 标志安全
	if (kvs_slave_is_enabled() && !kvs_slave_is_executing() &&
		resp_cmd_is_write(argv[0])) {
		KVS_FREE_BACKUP();
		return sprintf(response, "-ERR READONLY You can't write against a read only replica.\r\n");
	}

	// 全量同步闸门(主节点侧, 问题①a): dump 的 write 被 hook 会 yield,
	// 同步期间客户端写命令若执行, 会修改 dump 正在遍历的引擎结构(节点释放 → UAF);
	// 转发侧已由 backlog 队列挡住, 执行侧在这里拒绝(客户端收到错误自然重试, 不丢数据)
	// 主节点同步来的命令不受限(从节点上 kvs_slave_is_syncing 恒为 0)
	if (!kvs_slave_is_enabled() && kvs_slave_is_syncing() &&
		resp_cmd_is_write(argv[0])) {
		KVS_FREE_BACKUP();
		return sprintf(response, "-ERR SYNCING full resync in progress, retry later\r\n");
	}
#endif

#if ENABLE_AOF
	// 追加 AOF + 增量转发从节点的条件:
	//   1. 备份成功
	//   2. 是写命令(SET/DEL/HSET/HDEL/ZADD/ZREM)
	//   3. 响应不是错误(不以 '-' 开头; DEL 删 0 个也回 :0, 同样落盘, 与 Redis 一致)
	// AOF 开关(g_config.aof_enabled)与主从转发相互独立:
	//   关 AOF 不影响转发; 主节点身份与是否落盘无关
	if (aof_backup && resp_cmd_is_write(argv[0]) &&
		out_len > 0 && response[0] != '-') {
		// 一条写命令确定成功: 交给数据变更通知点(eBPF 的 uprobe 就挂在这里)
		//
		// !! 但从主节点同步来的命令不能进通知点, 否则会形成回环:
		//   uprobe 是按"二进制 inode"挂的, 会挂到所有映射该二进制的进程 ——
		//   本项目主/从是同一个 kvstore 二进制, 单机上从节点也被挂上了。
		//   从节点执行同步来的命令 → 又触发 kvs_write_notify → agent 再次
		//   捕获并转发回从节点 → 无限循环。
		//   实测: master 只写 1.5w 条, 却 captured 41 万、从节点执行 89 万条。
		//   executing=1 恰好标记"这条命令是同步来源", 用它切断回环。
		//   (从节点本来也不需要再向外同步: 它的 AOF 未打开、slave 列表为空)
		//   单线程模型下执行段不切协程, 这个标志的读写是安全的。
#if ENABLE_SLAVE
		if (!kvs_slave_is_executing())
#endif
		{
			kvs_write_notify(aof_backup, length);
		}
	}
	KVS_FREE_BACKUP();
#undef KVS_FREE_BACKUP
#endif

	return out_len;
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

#if ENABLE_RDB
	// 加载 RDB 全量快照: 直接调 kvs_xxx_set 恢复数据到引擎
	// 必须在 AOF load 之前: RDB 恢复到 SAVE 时刻, AOF 再补 SAVE 之后的增量
	// 从节点跳过: 数据靠主节点全量同步, 不加载本机快照
	// 运行期开关 rdb-enabled=no: 不加载(编译宏决定代码在不在, 配置决定用不用)
#if ENABLE_SLAVE
	if (!kvs_slave_is_enabled() && g_config.rdb_enabled)
#else
	if (g_config.rdb_enabled)
#endif
	kvs_rdb_load();
#endif

#if ENABLE_AOF
	// 回放 AOF: 读 aof 文件，逐条调 kvs_protocol 把历史数据灌进引擎
	// 必须在引擎创建之后、网络启动之前
	// 在 RDB 之后: RDB 是全量快照, AOF 补 RDB 之后的新增命令
	// 从节点跳过: 从节点不落盘, 靠全量同步恢复
#if ENABLE_SLAVE
	if (!kvs_slave_is_enabled() && g_config.aof_enabled)
#else
	if (g_config.aof_enabled)
#endif
	kvs_aof_load();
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
 *   2. 内存池/磁盘层(io_uring)初始化
 *   3. 引擎创建 + 按配置加载 RDB(全量)/AOF(增量)
 *   4. 从节点: 连主节点做全量同步
 *   5. 协程网络层启动(事件循环, 阻塞直到退出)
 *
 * 用法:
 *   ./kvstore                          # 全默认(0.0.0.0:8000), 自动加载 ./kvstore.conf
 *   ./kvstore -c /path/to/kvstore.conf # 指定配置文件
 *   ./kvstore 9000                     # 覆盖端口(其余仍走配置文件)
 *   ./kvstore --slave-of 127.0.0.1 8000  # 从节点(覆盖配置文件的 slaveof)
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
	// 位置参数 = port(向后兼容 ./kvstore 8000 老用法); --slave-of 覆盖 slaveof
	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-c") == 0) { i++; continue; }
		if (strcmp(argv[i], "--slave-of") == 0 && i + 2 < argc) {
			snprintf(g_config.master_ip, sizeof(g_config.master_ip), "%s", argv[i + 1]);
			g_config.master_port = atoi(argv[i + 2]);
			i += 2;
			continue;
		}
		if (argv[i][0] != '-') {
			int port = atoi(argv[i]);
			if (port <= 0 || port > 65535) {
				fprintf(stderr, "bad port '%s'\n", argv[i]);
				return -1;
			}
			g_config.port = port;
		}
	}

	int is_slave = (g_config.master_ip[0] != '\0');

	LOG_INFO("kvstore starting: conf=%s, bind=%s:%d, loglevel=%s, rdb=%s, aof=%s, role=%s",
		conf_loaded ? conf_path : "(defaults)",
		g_config.ip, g_config.port, kvs_log_level_name(g_config.loglevel),
		g_config.rdb_enabled ? "on" : "off",
		g_config.aof_enabled ? "on" : "off",
		is_slave ? "slave" : "master");

#if ENABLE_MEMPOOL
	kvs_mem_init();
#endif

	// 磁盘 IO 层: AOF/RDB 落盘统一走 io_uring
	// 初始化失败直接退出——io_uring 不可用时持久化无从谈起(硬依赖, 不降级)
	if (kvs_disk_init() != 0) return -1;

#if ENABLE_SLAVE
	// 先标记角色, init_kvengine 里据此决定是否加载本机 rdb/aof
	kvs_slave_set_enabled(is_slave);
#endif

	init_kvengine();   // 内部会按配置加载 rdb/aof 恢复历史数据

#if ENABLE_SLAVE
	// 从节点: 连接主节点并完成全量同步(启动阶段同步阻塞, 此时还没进网络调度器)
	if (is_slave) {
		int master_fd = -1;
		if (kvs_slave_init(g_config.master_ip, g_config.master_port, &master_fd) != 0) {
			LOG_ERROR("slave: connect master failed, exit");
			return -1;
		}
	}
#endif

#if ENABLE_AOF
	// 主节点才开 aof 文件; 从节点不落盘(aof_fd 保持 -1, append 自动跳过)
	// aof-enabled=no: 不打开文件, append 短路(配置开关, 独立于 rdb)
#if ENABLE_SLAVE
	if (!kvs_slave_is_enabled() && g_config.aof_enabled)
#else
	if (g_config.aof_enabled)
#endif
	kvs_aof_init();    // 打开 aof 文件，准备追加新命令(必须在 load 之后)
#endif


	// 网络层: 1:1 协程模型(唯一网络实现, 内部含从节点增量同步协程)
	kvs_net_start(g_config.ip, (unsigned short)g_config.port, kvs_protocol);

#if ENABLE_AOF
	kvs_aof_close();   // 关闭前 flush，保证数据落盘
#endif

	dest_kvengine();

	kvs_disk_exit();   // 收尾 io_uring(在 mempool 销毁前, 批量写缓冲可能还在用池)

#if ENABLE_MEMPOOL
	kvs_mem_destroy();
#endif

}
