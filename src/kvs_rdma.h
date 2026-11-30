#ifndef __KVS_RDMA_H__
#define __KVS_RDMA_H__

// RDMA 全量同步通道 —— 主从同步的"已有数据"搬运面
//
// 定位: 主从同步分两部分, 已有数据(全量)可用 RDMA 搬运, 实时变更(增量)可用 eBPF 捕获转发。
// 本模块只管全量搬运; 增量转发仍走 kvs_slave.c / eBPF agent。
//
// 为什么不替换现有 TCP 全量同步: 新增路径是"叠加"不是"替换"。
// sync-mode 决定走哪条, TCP 路径保留为回归基线与降级兜底。
//
// 传输语义(分两步走, 当前为第一步):
//   第一步 SEND/RECV: 打通全链路
//   第二步 RDMA_WRITE_WITH_IMM: 从节点预注册 MR, 主节点单边写入(零拷贝)
// 两者不二选一 —— 用一次 SEND/RECV 带外交换从节点的 buf 地址 + rkey(换钥匙),
// 之后大块走 WRITE。
//
// 编译开关: 默认关闭(ENABLE_RDMA=0), 普通环境无需安装 rdma-core 即可构建;
// 需要时用 `make RDMA=1` 打开, 会链接 -libverbs -lrdmacm。

#ifndef ENABLE_RDMA
#define ENABLE_RDMA		0
#endif

#include <stdint.h>

// 同步通道模式常量。
// 刻意放在 ENABLE_RDMA 守卫之外: 它们只是"走哪条通道"的取值, 不依赖 RDMA 库;
// 即使编译时关掉 RDMA(ENABLE_RDMA=0), 配置项与 eBPF 通道仍要能引用这些常量。
typedef enum { KVS_SYNC_TCP = 0, KVS_SYNC_RDMA = 1 } kvs_sync_mode_t;
typedef enum { KVS_RT_TCP = 0, KVS_RT_EBPF = 1 } kvs_rt_mode_t;

#if ENABLE_RDMA

// ---- 分片参数 ----

// 单个分片的净载荷大小(不含头)。4MB: 兼顾 MR 内存占用与单次传输效率
#define KVS_RDMA_CHUNK		(4 * 1024 * 1024)

// 在途分片上限(credit 背压): 未收到 CQE 的分片不许超过这个数。
// 常见错误是不等 CQE 就 memset 复用同一块 send_buffer, 在途数据会被下一片覆盖;
// 这里用 credit 从根上避免。
#define KVS_RDMA_QD			4

// 等待 CQE 的超时(毫秒): 超时即判定对端失联, 返回失败让上层降级 TCP
#define KVS_RDMA_TIMEOUT_MS	30000

// 从节点连接重试次数(每次间隔 1 秒):
// 覆盖"主节点收到 SYNC 后才开始 RDMA 监听"这段启动竞态窗口 ——
// 从节点若连得太早会被拒, 重试即可, 全部失败才降级 TCP
#define KVS_RDMA_CONNECT_RETRY	5

// ---- 分片头 ----
// 每片 = [头][净载荷]。头里带 seq/total/len/crc32, 从节点逐片校验。
// 若没有结束标记、没有总长度、没有最后一片长度, 只能靠对端断开才知道传输结束。
// 这里用 flags 的 LAST 位 + total 字段补齐。
//
// 字节序: 两端同构(x86_64 小端)且是同一份二进制, 结构体直接收发。
// magic 校验能兜住"版本/字节序/结构体布局不一致"这类静默错位。
struct kvs_rdma_chunk_hdr {
	uint32_t magic;     // KVS_RDMA_MAGIC, 验明正身
	uint32_t seq;       // 分片序号, 从 0 开始
	uint32_t total;     // 总分片数(LAST 片到达时才最终确定)
	uint32_t len;       // 本片净载荷字节数(不含头)
	uint32_t crc32;     // 本片净载荷的 CRC32(与 AOF/RDB 同参数, 复用 kvs_crc.c)
	uint32_t flags;     // 位标记, 见下
};

#define KVS_RDMA_MAGIC		0x4B56434Bu   // "KVCK" = KV Chunk
#define KVS_RDMA_FLAG_LAST	0x1           // 最后一片(后面没有数据了)

// 头 + 净载荷 = 一次 SEND 的实际字节数
#define KVS_RDMA_HDR_SIZE	((int)sizeof(struct kvs_rdma_chunk_hdr))

// ---- 对外接口 ----

// 主节点侧: 在 <ip:port> 上监听, 接受一个从节点连接并完成全量同步。
// ip: 监听地址(通常 0.0.0.0 或内网 IP); port: RDMA 监听端口(与 KV 端口分开)
// 返回导出的数据条数, <0 失败(调用方据此降级 TCP)
int  kvs_rdma_master_serve(const char *ip, int port);

// 从节点侧: 连接主节点的 RDMA 端口, 接收全量数据并灌进本地引擎。
// 返回导入的数据条数, <0 失败(调用方据此降级 TCP)
int  kvs_rdma_slave_sync(const char *master_ip, int port);

// dump 写出器: 直接喂给 resp_dump_engines(fd, writer)。
// 签名与 resp_dump_writer_t 一致; fd 不用(传 -1), 数据走 RDMA 而非文件/socket。
// 内部把引擎遍历出来的一条条 RESP 命令累积成分片, 满一片发一片。
// 单线程 + 全量同步串行: 文件级 static 指向当前会话, 无并发, 安全。
int  kvs_rdma_dump_writer(int fd, const char *buf, int len);

// 释放 RDMA 资源(逆序: MR -> QP -> CQ/comp_channel -> PD -> cm_id)
// 无论成功失败都要调用, 是内存泄漏审计的重点路径
void kvs_rdma_exit(void);

// RDMA 通道是否可用(设备存在且资源建起来了)
int  kvs_rdma_available(void);

#endif /* ENABLE_RDMA */
#endif
