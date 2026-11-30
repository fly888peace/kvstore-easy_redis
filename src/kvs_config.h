#ifndef __KVS_CONFIG_H__
#define __KVS_CONFIG_H__

// 运行期配置 —— 两层开关设计
//   编译期宏(ENABLE_AOF/ENABLE_RDB/...): 决定代码是否编进二进制(裁剪能力)
//   运行期配置(g_config): 决定编进来的功能是否启用(部署灵活性)
// 关系: 运行期开关只在编译宏打开的模块内生效, 例:
//   ENABLE_AOF=0 编译   -> 代码里根本没有 AOF, 配置开了也没用
//   ENABLE_AOF=1 且 aof-enabled no -> 代码在, 启动不加载不追加
//
// 配置文件为 redis.conf 风格(指令 + 空格分隔参数, '#' 注释), 见 kvstore.conf
// 优先级: 命令行参数 > 配置文件 > 代码默认值

typedef struct {
	char ip[64];        // 监听地址, 默认 "0.0.0.0"(全部网卡)
	int  port;          // 监听端口, 默认 8000
	int  loglevel;      // 日志级别(kvs_log.h), 默认 KVS_LOG_INFO
	int  rdb_enabled;   // 全量持久化(RDB)独立开关, 默认 1
	int  aof_enabled;   // 增量持久化(AOF)独立开关, 默认 1
	char master_ip[64]; // 主从模式: 主节点地址; 空串 = 本节点是主节点
	int  master_port;   // 主从模式: 主节点端口

	// ---- 主从同步通道(全量走 RDMA, 实时走 eBPF; 默认都走 TCP) ----
	// 两个通道各自独立开关, 新增路径是"叠加"不是"替换":
	// TCP 路径始终保留, 作为回归基线与降级兜底
	int  sync_mode;     // 全量(已有数据)通道: 0=TCP 基线, 1=RDMA; 默认 0
	int  rdma_port;     // RDMA 全量同步监听端口(与 KV 服务端口分开), 默认 8001
	int  realtime_mode; // 实时(增量)通道: 0=TCP 转发基线, 1=eBPF 捕获; 默认 0
} kvs_config_t;

// 全局配置实例(main 里加载一次, 全模块只读)
extern kvs_config_t g_config;

// 填充各字段默认值
void kvs_config_default(kvs_config_t *cfg);

// 解析配置文件到 cfg(在现有值之上覆盖, 未出现的字段保持不变)
// 逐行解析: '#'/'\n' 开头跳过; 未知指令打 warn 并忽略
// 返回 0 成功, -1 文件打不开(此时 cfg 保持传入值, 调用方继续用默认/命令行)
int kvs_config_load(kvs_config_t *cfg, const char *path);

#endif
