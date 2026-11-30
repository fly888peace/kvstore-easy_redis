#ifndef __KVS_SLAVE_H__
#define __KVS_SLAVE_H__

// 主从同步开关：1 启用，0 关闭
// 用 #ifndef 守卫，允许编译时 -DENABLE_SLAVE=0 覆盖
#ifndef ENABLE_SLAVE
#define ENABLE_SLAVE		1
#endif


#if ENABLE_SLAVE

// 主节点最多同时挂几个从节点
#define MAX_SLAVES			8

// 全量同步结束标记: 主节点发完所有数据后追加, 从节点据此切换增量模式
// 以 '+' 开头(普通命令不会以 '+' 开头), 从节点在接收流里 memcmp 检测, 不会误判
#define SYNC_DONE_MARK		"+SYNC_DONE\r\n"

// ==================== 主节点侧 ====================

// 将 fd 加入 slave 列表(SYNC 识别成功后调用)
// 返回 0 成功, -1 失败(列表满)
int  kvs_slave_add_fd(int fd);

// 从 slave 列表移除 fd(从节点断开时调用)
// 返回 0 成功, -1 失败(不在列表里)
int  kvs_slave_remove_fd(int fd);

// 主节点全量同步: 遍历引擎, 序列化成 RESP 命令流(SET/HSET/ZADD) send 给从节点
// 最后发 SYNC_DONE_MARK 标记全量结束
// 由网络层 server_reader 识别 SYNC 报文(*1\r\n$4\r\nSYNC\r\n)后调用
// (需持有 fd, 业务层 kvs_protocol 无 fd)
void kvs_slave_handle_sync(int fd);

// 增量转发: 把写命令投入发送队列, 由唯一的 slave_writer 协程异步广播给所有 slave
// (不在调用方协程里直接 send: 多协程写同一 fd 会互相干扰事件与字节流, 见 kvs_slave.c 头部说明)
// 在 kvs_protocol 里写命令成功后调用(与 AOF append 并列, 复用同一份备份)
// 返回 0(积压超限会自动断开全部 slave 触发重同步)
int  kvs_slave_propagate(const char *msg, int len);


// ==================== 从节点侧 ====================

// 设置/查询当前进程是否为从节点(main 解析 --slave-of 时设置)
void kvs_slave_set_enabled(int enabled);
int  kvs_slave_is_enabled(void);

// 设置/查询"当前正在执行主节点同步来的命令"
// kvs_protocol 的只读闸门据此区分命令来源:
//   executing=0 且是写命令 -> 客户端直连, 拒绝(READONLY)
//   executing=1            -> 主节点同步, 放行
void kvs_slave_set_executing(int v);
int  kvs_slave_is_executing(void);

// 查询是否有从节点正在全量同步(主节点侧)
// 同步期间 dump 正在遍历引擎, 客户端写命令会修改遍历中的结构(UAF),
// kvs_protocol 据此拒绝客户端写命令(主节点同步来的命令不受限)
int  kvs_slave_is_syncing(void);

// 从节点连接主节点: connect + 发 SYNC + 全量接收执行
// 成功后 master_fd 保存主节点连接 fd, 供增量协程使用
// 返回 0 成功, -1 失败
int  kvs_slave_init(const char *master_ip, int master_port, int *master_fd);

// 获取主节点连接 fd(增量协程创建时用)
int  kvs_slave_get_master_fd(void);

// 增量接收协程体(在协程调度器里跑): 持续 recv 主节点转发的写命令并执行
// 从节点断开主节点后退出
void kvs_slave_incr_reader(void *arg);



#endif

#endif
