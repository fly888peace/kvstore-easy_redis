#ifndef __KVS_RDB_H__
#define __KVS_RDB_H__

// RDB(Redis Database) 持久化开关：1 启用，0 关闭
// 用 #ifndef 守卫，允许编译时 -DENABLE_RDB=0 覆盖
#ifndef ENABLE_RDB
#define ENABLE_RDB		1
#endif


#if ENABLE_RDB

// RDB 文件名
#define RDB_FILENAME		"kvstore.rdb"


// 文件头魔数(8 字节): 魔数+版本, 载入时识别新格式(与 AOF_MAGIC 同款约定)
// KVRDB2: v2 起每条记录尾部带 CRC32 校验值, 载入逐条验证
// 非 KVRDB2 头的文件(KVRDB1 旧格式 / 野文件)视为损坏/未知格式拒绝加载
#define RDB_MAGIC		"KVRDB2\r\n"
#define RDB_MAGIC_LEN	8


// 引擎标识(写入 RDB 文件每条记录首字节, load 时据此路由到对应引擎)
// 0=array, 1=rbtree, 2=hash, 3=skiplist
#define RDB_ENGINE_ARRAY	0
#define RDB_ENGINE_RBTREE	1
#define RDB_ENGINE_HASH		2
#define RDB_ENGINE_SKIPLIST	3


// 手动触发 RDB 快照(SAVE 命令): 遍历当前四引擎数据集, 生成二进制快照文件
// 单线程同步执行, 期间不处理新命令
// 流程: 开临时文件 -> 各引擎 foreach 写 [engine][klen][key][vlen][value][crc32] -> fsync -> rename
// 返回 0 成功, -1 失败
int  kvs_rdb_dump(void);

// 启动时加载: 读 RDB 文件, 逐条 CRC32 校验后按引擎标识调 kvs_xxx_set 恢复数据
// 任一记录校验失配即停止加载(篡改/损坏宁可不加载, 与 AOF 同策略)
// 文件不存在视为首次启动, 直接返回 0
// 必须在引擎 create 之后、网络启动之前调用
// 与 AOF 的关系: 先 load RDB(全量), 再 load AOF(增量), 顺序不能反
// 返回 0 成功, -1 失败
int  kvs_rdb_load(void);


#endif

#endif
