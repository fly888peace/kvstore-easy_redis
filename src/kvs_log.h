#ifndef __KVS_LOG_H__
#define __KVS_LOG_H__

// 日志级别系统 —— 替代散落各处的裸 printf
//
// 级别(数值越大越安静): debug < info < warn < error
//   debug: 协议/引擎的执行细节, 默认关闭("关闭无效打印")
//   info : 一次性事件(启动/监听/load 统计/主从连接断开)
//   warn : 数据异常但仍可运行(持久化文件损坏/截断/拒绝加载)
//   error: 操作失败(io 错误/初始化失败/连接失败)
//
// 级别由配置文件 loglevel 指令运行期控制(kvs_config), 默认 info
// 单线程协程模型, 全局无并发, 不加锁

enum {
	KVS_LOG_DEBUG = 0,
	KVS_LOG_INFO  = 1,
	KVS_LOG_WARN  = 2,
	KVS_LOG_ERROR = 3,
	KVS_LOG_QUIET = 4,   // 全静默(连 error 也不打, 只留给 printf 级崩溃信息)
	KVS_LOG_LEVEL_MAX
};

// 设置/查询全局日志级别
void kvs_log_set_level(int level);
int  kvs_log_get_level(void);

// 级别名 <-> 数值: "debug"/"info"/"warn"/"error"/"quiet"
// 名字不认识返回 -1
int         kvs_log_level_from_name(const char *name);
const char *kvs_log_level_name(int level);

// 统一入口(不要直接调, 用下面的宏): 输出 "[级别字母] 文件:行: 内容"
void kvs_log_write(int level, const char *file, int line, const char *fmt, ...);

#define LOG_DEBUG(fmt, ...) kvs_log_write(KVS_LOG_DEBUG, __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...)  kvs_log_write(KVS_LOG_INFO,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_WARN(fmt, ...)  kvs_log_write(KVS_LOG_WARN,  __FILE__, __LINE__, fmt, ##__VA_ARGS__)
#define LOG_ERROR(fmt, ...) kvs_log_write(KVS_LOG_ERROR, __FILE__, __LINE__, fmt, ##__VA_ARGS__)

#endif
