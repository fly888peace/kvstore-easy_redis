#ifndef __KVS_DISK_H__
#define __KVS_DISK_H__

// 磁盘 IO 层 —— 持久化专用(AOF/RDB 共用)
//   落盘: 统一走 io_uring(单笔同步写 / 批量写+收割两种模式)
//   加载: 统一走 mmap(整个文件只读映射, 指针遍历替代循环 read)
// 网络层(协程 socket)不经过本模块, socket IO 与磁盘 IO 彻底分开
//
// 显式偏移: 所有写都带 off, 不用 O_APPEND/文件位置——
//   1) 批量写的 SQE 完成顺序无关紧要(各写各的区间, 互不覆盖)
//   2) 不依赖 io_uring 对"当前文件位置/-1 偏移"语义的处理差异
// 偏移由调用方单线程维护(aof_off / rdb_ctx.off), 与项目单线程模型一致

#include <stddef.h>
#include <sys/types.h>

// 初始化 io_uring(队列深度 = 批量写挂起上限)
// 返回 0 成功, -1 失败(io_uring 不可用; 持久化是硬依赖, main 里直接退出)
int  kvs_disk_init(void);

// 收尾: 收割残留批量写 + 释放 ring
// 必须在 kvs_aof_close 之后、kvs_mem_destroy 之前调用
void kvs_disk_exit(void);

// 单笔同步语义写: 提交 write SQE 并阻塞等 CQE, 返回后 buf 即可释放/复用
// 返回值与 write() 一致(>0 写入字节数, <0 -errno)
// 使用方: AOF 帧追加 / 文件头魔数(帧序影响回放正确性, 必须逐笔等完成)
// 约定: 单线程下调用时不存在未收割的批量写(当前调用路径天然满足)
int  kvs_disk_write(int fd, const void *buf, int len, off_t off);

// 批量写: 只提交不等待, 高吞吐落盘路径(如 RDB dump 每条记录)
// buf 必须是 kvs_malloc 的堆缓冲; 调用后所有权移交本层:
//   完成前不得读写, flush 收割时统一 kvs_free(失败路径本层也会释放)
// 挂起数达到队列深度会自动先 flush(背压)
// 返回 0 成功, -1 失败(buf 均已由本层释放, 调用者不用善后)
int  kvs_disk_batch_write(int fd, void *buf, int len, off_t off);

// 收割全部批量写: 等待完成 + 逐笔校验写入字节数 + 释放缓冲
// 任何一笔失败/短写返回 -1(fsync/rename 前必须检查)
int  kvs_disk_flush(void);

// fsync: 先收割批量写(保证 fsync 晚于之前的写), 再提交 FSYNC 并等待完成
// 返回 0 成功, -1 失败
int  kvs_disk_fsync(int fd);

// 只读映射整个文件(启动加载用)
// 返回映射地址; 文件不存在/为空返回 NULL(首次启动的正常路径, 不报错)
// 真正的失败(打开/统计/映射出错)打日志并返回 NULL
// 成功时 *fd_out 带出打开的 fd, *size_out 带出文件大小, 用完配对 munmap
// 注意: 映射区只读(PROT_READ)——需要修改的场合(如 RESP 解析写 \0)必须先拷贝
void *kvs_disk_mmap(const char *path, int *fd_out, size_t *size_out);

// 解除映射并关闭 fd(与 kvs_disk_mmap 配对)
void kvs_disk_munmap(void *addr, int fd, size_t size);

#endif
