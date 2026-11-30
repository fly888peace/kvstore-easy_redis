#include "kvs_config.h"
#include "kvs_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 全局配置实例: main 加载, 其余模块 extern 只读
kvs_config_t g_config;

void kvs_config_default(kvs_config_t *cfg) {
	if (!cfg) return;
	memset(cfg, 0, sizeof(*cfg));
	strcpy(cfg->ip, "0.0.0.0");
	cfg->port = 8000;
	cfg->loglevel = KVS_LOG_INFO;
	cfg->rdb_enabled = 1;
	cfg->aof_enabled = 1;
	cfg->master_ip[0] = '\0';   // 空 = 主节点
	cfg->master_port = 0;

	// 默认走 TCP(已验证的基线路径); 显式配置才切 RDMA / eBPF
	cfg->sync_mode = 0;
	cfg->rdma_port = 8001;
	cfg->realtime_mode = 0;
}

// yes/no 解析: yes|1|true -> 1, no|0|false -> 0, 其他 -1
static int config_parse_yes(const char *s) {
	if (!s) return -1;
	if (strcasecmp(s, "yes") == 0 || strcasecmp(s, "1") == 0 ||
	    strcasecmp(s, "true") == 0) return 1;
	if (strcasecmp(s, "no") == 0 || strcasecmp(s, "0") == 0 ||
	    strcasecmp(s, "false") == 0) return 0;
	return -1;
}

int kvs_config_load(kvs_config_t *cfg, const char *path) {

	FILE *fp = fopen(path, "r");
	if (!fp) return -1;   // 打不开(常见: 文件不存在): 调用方保持默认值

	char line[256];
	int lineno = 0;

	while (fgets(line, sizeof(line), fp)) {
		lineno++;

		// 去注释/空白, 空行跳过
		char *hash = strchr(line, '#');
		if (hash) *hash = '\0';
		char *p = line;
		while (*p == ' ' || *p == '\t') p++;
		if (*p == '\0' || *p == '\n' || *p == '\r') continue;

		// 拆出指令词 + 剩余参数串
		char *cmd = p;
		while (*p && *p != ' ' && *p != '\t' && *p != '\n') p++;
		if (*p) *p++ = '\0';
		while (*p == ' ' || *p == '\t') p++;
		// 去行尾 \r\n
		int len = (int)strlen(p);
		while (len > 0 && (p[len-1] == '\n' || p[len-1] == '\r' || p[len-1] == ' ')) {
			p[--len] = '\0';
		}

		if (strcmp(cmd, "ip") == 0) {
			if (*p == '\0') { LOG_WARN("config line %d: ip missing value", lineno); continue; }
			snprintf(cfg->ip, sizeof(cfg->ip), "%s", p);
		} else if (strcmp(cmd, "port") == 0) {
			int port = atoi(p);
			if (port <= 0 || port > 65535) { LOG_WARN("config line %d: bad port '%s'", lineno, p); continue; }
			cfg->port = port;
		} else if (strcmp(cmd, "loglevel") == 0) {
			int lv = kvs_log_level_from_name(p);
			if (lv < 0) { LOG_WARN("config line %d: bad loglevel '%s'", lineno, p); continue; }
			cfg->loglevel = lv;
		} else if (strcmp(cmd, "rdb-enabled") == 0) {
			int v = config_parse_yes(p);
			if (v < 0) { LOG_WARN("config line %d: bad rdb-enabled '%s'", lineno, p); continue; }
			cfg->rdb_enabled = v;
		} else if (strcmp(cmd, "aof-enabled") == 0) {
			int v = config_parse_yes(p);
			if (v < 0) { LOG_WARN("config line %d: bad aof-enabled '%s'", lineno, p); continue; }
			cfg->aof_enabled = v;
		} else if (strcmp(cmd, "slaveof") == 0) {
			// slaveof <ip> <port>: 空参数 = 取消从节点角色(变回主节点)
			if (*p == '\0') {
				cfg->master_ip[0] = '\0';
				cfg->master_port = 0;
				continue;
			}
			char mip[64];
			int mport = 0;
			if (sscanf(p, "%63s %d", mip, &mport) != 2 || mport <= 0 || mport > 65535) {
				LOG_WARN("config line %d: bad slaveof '%s' (want: slaveof <ip> <port>)", lineno, p);
				continue;
			}
			snprintf(cfg->master_ip, sizeof(cfg->master_ip), "%s", mip);
			cfg->master_port = mport;
			} else if (strcmp(cmd, "sync-mode") == 0) {
			// 全量同步通道: tcp = 已验证的基线路径, rdma = RDMA 搬运已有数据
			if (strcasecmp(p, "rdma") == 0)       cfg->sync_mode = 1;
			else if (strcasecmp(p, "tcp") == 0)   cfg->sync_mode = 0;
			else LOG_WARN("config line %d: bad sync-mode '%s' (want: tcp|rdma)", lineno, p);
			} else if (strcmp(cmd, "rdma-port") == 0) {
				int rp = atoi(p);
				if (rp <= 0 || rp > 65535) { LOG_WARN("config line %d: bad rdma-port '%s'", lineno, p); continue; }
				cfg->rdma_port = rp;
			} else if (strcmp(cmd, "realtime-mode") == 0) {
				// 实时(增量)通道: tcp = 进程内直接转发(基线), ebpf = 由 eBPF uprobe 捕获
				// 后交给 agent 转发。ebpf 模式下本进程不再直发, 避免同一条命令被同步两次。
				if (strcasecmp(p, "ebpf") == 0)      cfg->realtime_mode = 1;
				else if (strcasecmp(p, "tcp") == 0)  cfg->realtime_mode = 0;
				else LOG_WARN("config line %d: bad realtime-mode '%s' (want: tcp|ebpf)", lineno, p);
			} else {
			LOG_WARN("config line %d: unknown directive '%s', ignored", lineno, cmd);
		}
	}

	fclose(fp);
	return 0;
}
