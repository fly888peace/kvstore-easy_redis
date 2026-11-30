#ifndef __KVS_RESP_H__
#define __KVS_RESP_H__

// RESP(Redis Serialization Protocol) v2 协议层 —— KVStore 唯一协议
// 让 KVStore 伪装成 Redis 服务端, 任何 Redis 客户端(redis-cli / hiredis / Lettuce)
// 无改动直连; AOF / 主从同步 / 测试全走同一编码
//
// 报文格式(客户端请求, multibulk):
//   *3\r\n$3\r\nSET\r\n$11\r\nSHOP_STATUS\r\n$1\r\n1\r\n
//   └数组3元素 └bulk长度3 └内容 └bulk长度11 └内容 ...
//
// 响应格式(服务端, 5 种类型按首字节区分):
//   +OK\r\n            简单字符串
//   -ERR ...\r\n       错误
//   :1\r\n             整数
//   $5\r\nhello\r\n    批量字符串(带长度, 内容可含\r\n)
//   *N\r\n...          数组

#include "kvstore.h"

// 单条命令最大参数个数(SET/GET/DEL... + key + value...)
#define RESP_MAX_ARGV 16

// ---- 半包判断 ----
// 支持两种请求格式: multibulk(*N\r\n$len\r\n...) 与 inline(一行文本, 以 \n 结尾)
// 返回: >0 一条完整消息字节数 / -1 数据不够继续 recv / -2 协议错误
int resp_message_length(const char *msg, int length);

// ---- 就地拆参数 ----
// multibulk: *N\r\n$len\r\n内容\r\n 拆成 argv[](参数尾部\r\n原地改写\0)
// inline   : 一行文本按空白分词(argv 指向行内各词)
// 返回参数个数 argc, 失败 -1
int resp_parse_argv(char *msg, int length, char *argv[], int max);

// ---- 命令路由 ----
// String: SET/GET/DEL(多key)/EXISTS/KEYS(pattern)   -> array 引擎
// Hash:   HSET/HGET/HDEL/HEXISTS/HGETALL            -> hash 引擎(组合键)
// ZSet:   ZADD/ZSCORE/ZREM/ZCARD/ZRANGE             -> skiplist 引擎(组合键)
// 管理:   SAVE(RDB快照)/REWRITE(AOF重写)
// 握手:   PING/SELECT/COMMAND/CLIENT/HELLO/EXPIRE/TTL
// 对外入口: 解析 multibulk 报文 + 路由
int resp_route(char *msg, int length, char *response);

// 拆分入口: 解析出 argv(供调用方做闸门/AOF 判定)再路由
// argv 由调用方提供(容量 max), 返回 argc, 失败 -1(out_len 里是错误响应长度)
int resp_parse_route(char *msg, int length, char *argv[], int max, char *response, int *out_len);

// 判断是否写命令(会改数据, 需要 AOF 落盘 + 主从转发)
int resp_cmd_is_write(const char *cmd);

// 序列化一条 multibulk 命令(AOF rewrite / 主从全量同步用)
// 返回写入字节数, cap 不够返回 -1
int resp_encode_cmd(char *out, int cap, const char *cmd, const char **args, int nargs);

// 写出器: dump 序列化好的一条命令(buf, n 字节 RESP 报文)交给它写到 fd
// fd 可为普通文件或 socket; 上层据此决定"裸写"还是"帧化+校验"再落盘
// 返回写入字节数(与 write 语义一致)
typedef int (*resp_dump_writer_t)(int fd, const char *buf, int len);

// 默认写出器: 直接 write(fd) —— 主从全量同步用(socket 收端按 RESP 流解析)
int resp_dump_write_plain(int fd, const char *buf, int len);

// 遍历 array/hash/skiplist 三个引擎, 把全部数据序列化成 RESP 命令流
// 经 writer 写到 fd
//   主从全量同步: 传 resp_dump_write_plain(裸 RESP 流)
//   AOF rewrite:  传帧化写出器(kvs_aof.c, 每条命令封装 [len][crc] 再写)
// 返回导出的条目总数; 任一条目写出失败(writer 返回 <0)返回 -1
int resp_dump_engines(int fd, resp_dump_writer_t writer);

#endif
