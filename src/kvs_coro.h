#ifndef __KVS_CORO_H__
#define __KVS_CORO_H__

/*
 * 轻量 1:1 协程运行时(自研, 替代外部协程库)
 *
 * 设计目标只有一个: 让业务层继续用"同步阻塞写法"处理网络 IO,
 * 而底层是单线程 epoll 事件循环 —— 一个阻塞在 recv 上的连接不会拖住其他连接。
 *
 *   协程创建  -> kvs_co_create(fn, arg)
 *   事件循环  -> kvs_co_run()            (阻塞直到所有协程结束)
 *   阻塞收发  -> kvs_co_recv / kvs_co_send / kvs_co_read / kvs_co_accept
 *
 * 关键取舍:
 *   1) 不 hook libc 的 recv/send/read/close。全部走显式 wrapper,
 *      想看"哪里会阻塞"直接搜函数名即可, 不会出现"我调的是 recv 还是协程版 recv"的歧义;
 *   2) 同一 fd 支持多个等待者(每个等待者独立登记自己的事件), 不会出现
 *      "同一 fd 第二个等待者注册失败"的问题;
 *   3) 不在协程上下文时(如进程启动阶段的同步全量拉取), wrapper 自动退化为
 *      普通 poll + 系统调用, 语义不变, 不会因为调度器还没启动而挂死。
 *
 * 仅依赖 Linux + ucontext(glibc 自带), 无需任何第三方库。
 */

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/socket.h>

typedef struct kvs_co kvs_co;
typedef void (*kvs_co_fn)(void *arg);

/* 单个协程栈大小: 业务缓冲(64KB 收发缓冲)都在堆上, 128KB 足够且留有余量 */
#define KVS_CO_STACK_SIZE		(128 * 1024)

/* 创建协程并放入就绪队列; 返回 0 成功, -1 失败(内存/系统调用失败) */
int  kvs_co_create(kvs_co_fn fn, void *arg);

/* 事件循环: 所有协程结束后返回(服务端 accept 协程常驻, 实际不会返回) */
void kvs_co_run(void);

/* 主动让出 CPU, 当前协程重新排到就绪队列尾部 */
void kvs_co_yield(void);

/* ---- 协程式阻塞 IO(语义同同名系统调用, 但会让出 CPU) ---- */
ssize_t kvs_co_recv(int fd, void *buf, size_t len, int flags);
/* 发送 len 字节, 未发完自动等待可写; 返回实际发送字节数(成功即 len), -1 出错 */
ssize_t kvs_co_send(int fd, const void *buf, size_t len, int flags);
ssize_t kvs_co_read(int fd, void *buf, size_t len);
int     kvs_co_accept(int fd, struct sockaddr *addr, socklen_t *addrlen);

/* 关闭 fd 并清理调度器里该 fd 的登记, 唤醒挂在它上面的等待者(让它们拿到错误而不是永久挂起) */
int     kvs_co_close(int fd);

/* 把 fd 设为非阻塞(协程 wrapper 的前提); 返回 0 成功 */
int     kvs_co_set_nonblock(int fd);

#endif /* __KVS_CORO_H__ */
