#include "kvstore.h"
#include "kvs_resp.h"

#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>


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
 * msg: request message (RESP2 multibulk)
 * length: length of request message
 * response: need to send
 * @return : length of response
 *
 * 流程: 备份原始报文 -> 解析出 argv -> 路由执行 -> 成功的写命令进入数据变更通知点
 */
int kvs_protocol(char *msg, int length, char *response) {

	if (msg == NULL || length <= 0 || response == NULL) return -1;

	char *argv[RESP_MAX_ARGV] = {0};
	int out_len = 0;
	int argc = resp_parse_route(msg, length, argv, RESP_MAX_ARGV, response, &out_len);

	if (argc < 0) {
		return out_len;
	}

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
 * 本阶段的网络层: 阻塞式单连接服务端
 *
 *   accept -> recv 累积到 buf -> resp_message_length 切出一条完整报文
 *          -> kvs_protocol 执行 -> send 响应 -> 挪走已消费字节
 *
 * 已经解决了"粘包/半包"(一次 recv 可能是半条, 也可能含多条)。
 * 但模型有一个硬伤: 阻塞 accept/recv 一次只能服务一个连接, 一个客户端连着不动,
 * 其他客户端就只能排队 —— 这正是下一阶段换成 1:1 协程模型的直接动机。
 */
static void basic_server_loop(const char *ip, unsigned short port, msg_handler handler) {

	int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
	if (listen_fd < 0) {
		LOG_ERROR("net: socket failed: %s", strerror(errno));
		return;
	}

	// 允许重启后立即重新绑定(避免 TIME_WAIT 期间 "Address already in use")
	int reuse = 1;
	setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

	struct sockaddr_in local;
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	local.sin_port = htons(port);
	// "0.0.0.0" 时 inet_addr 返回 INADDR_ANY(全网卡)
	local.sin_addr.s_addr = inet_addr(ip);

	if (bind(listen_fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
		LOG_ERROR("net: bind %s:%d failed: %s (port in use?)", ip, port, strerror(errno));
		close(listen_fd);
		return;
	}
	if (listen(listen_fd, 20) < 0) {
		LOG_ERROR("net: listen %s:%d failed: %s", ip, port, strerror(errno));
		close(listen_fd);
		return;
	}
	LOG_INFO("net: listening on %s:%d (blocking, 单连接)", ip, port);

	char *buf = (char *)malloc(KV_BUFFER_SIZE);
	char *req = (char *)malloc(KV_BUFFER_SIZE + 1);
	char *response = (char *)malloc(KV_BUFFER_SIZE);
	if (!buf || !req || !response) {
		free(buf); free(req); free(response);
		close(listen_fd);
		return;
	}

	while (1) {
		struct sockaddr_in remote;
		socklen_t len = sizeof(remote);
		int fd = accept(listen_fd, (struct sockaddr *)&remote, &len);
		if (fd < 0) continue;

		// 关闭 Nagle: 回复多为 +OK/+PONG 等小包, 攒包会与对端 delayed-ACK 互相等待
		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

		int used = 0;   // buf 中已累积字节数
		while (1) {
			int n = (int)recv(fd, buf + used, KV_BUFFER_SIZE - used, 0);
			if (n <= 0) break;
			used += n;

			// 尽量多地解析完整报文(应对粘包)
			int pos = 0;
			while (pos < used) {
				int mlen = resp_message_length(buf + pos, used - pos);
				if (mlen == -1) break;              // 半包, 继续 recv
				if (mlen == -2) { used = 0; pos = 0; break; }   // 协议错误: 清空容错

				// kvs_protocol 会原地写 \0 截断, 必须拷到独立缓冲再解析
				memcpy(req, buf + pos, mlen);
				req[mlen] = '\0';

				int slen = handler(req, mlen, response);
				if (slen > 0 && send(fd, response, slen, 0) < 0) { pos = used; break; }
				pos += mlen;
			}

			// 消费掉已处理字节, 剩余挪到头部
			if (used == KV_BUFFER_SIZE && pos == 0) used = 0;   // 超长报文, 防卡死
			else { memmove(buf, buf + pos, used - pos); used -= pos; }
		}

		close(fd);
		LOG_INFO("net: client disconnected");
	}
}


/*
 * 启动流程(main):
 *   1. 配置解析: 默认值 -> 配置文件(-c 指定或自动找 ./kvstore.conf) -> 命令行覆盖
 *   2. 内存池/引擎初始化
 *   3. 阻塞式单连接服务端(协议已就绪, 并发模型在下一提交升级)
 *
 * 持久化在后续提交接入。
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

	// 网络层: 阻塞式单连接服务端(下一提交替换为 1:1 协程模型)
	basic_server_loop(g_config.ip, (unsigned short)g_config.port, kvs_protocol);

	dest_kvengine();

#if ENABLE_MEMPOOL
	kvs_mem_destroy();
#endif

	return 0;
}
