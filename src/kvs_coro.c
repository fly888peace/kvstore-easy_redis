#define _GNU_SOURCE
#include "kvs_coro.h"

#include <ucontext.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/epoll.h>

#define CO_PAGE_SIZE		(4096)
#define CO_MAX_EVENTS		(64)
/* mmap 总长度 = 栈 + 一页保护页(放在栈底, 栈溢出立刻段错误, 而不是静默踩内存) */
#define CO_MAP_SIZE			(KVS_CO_STACK_SIZE + CO_PAGE_SIZE)

enum {
	CO_READY = 0,
	CO_RUNNING,
	CO_WAITING,
	CO_DONE
};

struct kvs_co {
	ucontext_t ctx;          /* 协程上下文(ucontext 切换) */
	void *map_base;          /* mmap 起始地址(含保护页) */
	size_t map_size;
	kvs_co_fn fn;
	void *arg;
	int state;
	int wake_err;            /* 1 = 被 kvs_co_close 唤醒: 该 fd 已关闭, 不许再碰 */
	struct kvs_co *next_ready;
	struct kvs_co *next_all;
};

/* 一个"在某 fd 上等某事件"的登记项, 生命周期在协程栈上(co_wait 的局部变量) */
struct co_waiter {
	int fd;
	uint32_t events;
	kvs_co *co;
	struct co_waiter *next;
};

static ucontext_t g_sched_ctx;         /* 调度器上下文 */
static kvs_co *g_current;              /* 正在跑的协程(NULL = 不在协程内) */
static kvs_co *g_ready_head;
static kvs_co *g_ready_tail;
static kvs_co *g_all;                  /* 所有存活协程(用于判断"还有没有活干") */
static struct co_waiter *g_waiters;    /* 全部等待者链表(数量小, 线性扫描足够) */
static int g_epfd = -1;
static int g_co_count;


static void co_make_ready(kvs_co *co) {
	if (!co) return;
	co->state = CO_READY;
	co->next_ready = NULL;
	if (g_ready_tail) g_ready_tail->next_ready = co;
	else              g_ready_head = co;
	g_ready_tail = co;
}

static kvs_co *co_pop_ready(void) {
	kvs_co *co = g_ready_head;
	if (!co) return NULL;
	g_ready_head = co->next_ready;
	if (!g_ready_head) g_ready_tail = NULL;
	co->next_ready = NULL;
	return co;
}

/* fd 上所有等待者关心的事件并集 —— epoll 只登记一次, 掩码取并集 */
static uint32_t fd_union_events(int fd) {
	uint32_t mask = 0;
	struct co_waiter *w;
	for (w = g_waiters; w; w = w->next) {
		if (w->fd == fd) mask |= w->events;
	}
	return mask;
}

/* 按当前等待者集合刷新 epoll 登记: 没人等就注销, 有人等就 MOD/ADD */
static void fd_refresh(int fd) {
	if (g_epfd < 0) return;

	uint32_t mask = fd_union_events(fd);
	if (mask == 0) {
		epoll_ctl(g_epfd, EPOLL_CTL_DEL, fd, NULL);
		return;
	}

	struct epoll_event ev;
	memset(&ev, 0, sizeof(ev));
	ev.events = mask;
	ev.data.fd = fd;
	if (epoll_ctl(g_epfd, EPOLL_CTL_MOD, fd, &ev) != 0 && errno == ENOENT) {
		epoll_ctl(g_epfd, EPOLL_CTL_ADD, fd, &ev);
	}
}

/* 协程内等待 fd 事件: 挂登记项 -> 切回调度器; 被唤醒时登记项已由调度器摘除 */
static int co_wait(int fd, uint32_t events) {
	if (!g_current) return -1;

	struct co_waiter w;
	w.fd = fd;
	w.events = events;
	w.co = g_current;
	w.next = g_waiters;
	g_waiters = &w;
	fd_refresh(fd);

	g_current->state = CO_WAITING;
	swapcontext(&g_current->ctx, &g_sched_ctx);

	/* fd 在等待期间被别人关掉了: 直接报错返回, 绝不再对 fd 发起系统调用 ——
	 * 该 fd 号可能已被新连接复用, 贸然收发会把两条连接的数据串到一起。 */
	if (g_current->wake_err) {
		g_current->wake_err = 0;
		errno = EBADF;
		return -1;
	}
	return 0;
}

/* 不在协程上下文时的退化路径: 普通 poll 阻塞等待(进程启动阶段的同步 IO 走这里) */
static int co_block_on_fd(int fd, short poll_events) {
	struct pollfd p;
	p.fd = fd;
	p.events = poll_events;
	p.revents = 0;

	for (;;) {
		int r = poll(&p, 1, -1);
		if (r > 0) return 0;
		if (r == 0) return -1;
		if (errno != EINTR) return -1;
	}
}

static int co_wait_fd(int fd, uint32_t events, short poll_events) {
	if (g_current) return co_wait(fd, events);
	return co_block_on_fd(fd, poll_events);
}

/* fd 事件到达: 唤醒所有关心该事件的等待者, 再按剩余等待者刷新登记 */
static void co_wake_fd(int fd, uint32_t revents) {
	uint32_t interests = revents | EPOLLERR | EPOLLHUP | EPOLLRDHUP;

	struct co_waiter **pp = &g_waiters;
	while (*pp) {
		struct co_waiter *w = *pp;
		if (w->fd == fd && (w->events & interests)) {
			*pp = w->next;
			co_make_ready(w->co);
		} else {
			pp = &w->next;
		}
	}
	fd_refresh(fd);
}

static void co_destroy(kvs_co *co) {
	kvs_co **pp = &g_all;
	while (*pp) {
		if (*pp == co) { *pp = co->next_all; break; }
		pp = &(*pp)->next_all;
	}
	if (co->map_base) munmap(co->map_base, co->map_size);
	free(co);
	g_co_count--;
}

/* 协程入口: 函数返回即协程结束, 切回调度器由它回收资源 */
static void co_entry(void) {
	kvs_co *co = g_current;
	if (co && co->fn) co->fn(co->arg);
	if (co) co->state = CO_DONE;
	swapcontext(&co->ctx, &g_sched_ctx);
}


int kvs_co_set_nonblock(int fd) {
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0) return -1;
	if (flags & O_NONBLOCK) return 0;
	return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

int kvs_co_create(kvs_co_fn fn, void *arg) {
	if (!fn) return -1;

	if (g_epfd < 0) {
		g_epfd = epoll_create1(EPOLL_CLOEXEC);
		if (g_epfd < 0) return -1;
	}

	kvs_co *co = (kvs_co *)calloc(1, sizeof(*co));
	if (!co) return -1;

	void *base = mmap(NULL, CO_MAP_SIZE, PROT_READ | PROT_WRITE,
					  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) { free(co); return -1; }
	mprotect(base, CO_PAGE_SIZE, PROT_NONE);   /* 栈底保护页 */

	co->map_base = base;
	co->map_size = CO_MAP_SIZE;
	co->fn = fn;
	co->arg = arg;
	co->state = CO_READY;

	if (getcontext(&co->ctx) != 0) {
		munmap(base, CO_MAP_SIZE);
		free(co);
		return -1;
	}
	co->ctx.uc_stack.ss_sp = (char *)base + CO_PAGE_SIZE;
	co->ctx.uc_stack.ss_size = KVS_CO_STACK_SIZE;
	co->ctx.uc_link = &g_sched_ctx;
	makecontext(&co->ctx, co_entry, 0);

	co->next_all = g_all;
	g_all = co;
	g_co_count++;
	co_make_ready(co);
	return 0;
}

void kvs_co_run(void) {
	while (1) {
		/* 先跑完所有就绪协程 */
		kvs_co *co;
		while ((co = co_pop_ready()) != NULL) {
			if (co->state != CO_READY) continue;
			g_current = co;
			co->state = CO_RUNNING;
			swapcontext(&g_sched_ctx, &co->ctx);
			g_current = NULL;
			if (co->state == CO_DONE) co_destroy(co);
		}

		/* 没有就绪协程且没有存活协程 -> 事件循环结束 */
		if (g_co_count == 0) break;

		struct epoll_event evs[CO_MAX_EVENTS];
		int n = epoll_wait(g_epfd, evs, CO_MAX_EVENTS, -1);
		if (n < 0) {
			if (errno == EINTR) continue;
			break;
		}
		int i;
		for (i = 0; i < n; i++) {
			co_wake_fd(evs[i].data.fd, evs[i].events);
		}
	}
}

void kvs_co_yield(void) {
	if (!g_current) return;
	co_make_ready(g_current);
	swapcontext(&g_current->ctx, &g_sched_ctx);
}


ssize_t kvs_co_recv(int fd, void *buf, size_t len, int flags) {
	for (;;) {
		ssize_t n = recv(fd, buf, len, flags);
		if (n >= 0) return n;
		if (errno == EINTR) continue;
		if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
		/* MSG_DONTWAIT 的调用方明确要求"不许等"(如存活探测), 直接返回 EAGAIN */
		if (flags & MSG_DONTWAIT) return -1;
		if (co_wait_fd(fd, EPOLLIN, POLLIN) < 0) return -1;
	}
}

ssize_t kvs_co_send(int fd, const void *buf, size_t len, int flags) {
	size_t sent = 0;

	while (sent < len) {
		ssize_t n = send(fd, (const char *)buf + sent, len - sent, flags | MSG_NOSIGNAL);
		if (n > 0) { sent += (size_t)n; continue; }
		if (n == 0) break;
		if (errno == EINTR) continue;
		if (errno == EAGAIN || errno == EWOULDBLOCK) {
			if (co_wait_fd(fd, EPOLLOUT, POLLOUT) < 0) return -1;
			continue;
		}
		return -1;
	}
	return (ssize_t)sent;
}

ssize_t kvs_co_read(int fd, void *buf, size_t len) {
	for (;;) {
		ssize_t n = read(fd, buf, len);
		if (n >= 0) return n;
		if (errno == EINTR) continue;
		if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
		if (co_wait_fd(fd, EPOLLIN, POLLIN) < 0) return -1;
	}
}

int kvs_co_accept(int fd, struct sockaddr *addr, socklen_t *addrlen) {
	for (;;) {
		int c = accept(fd, addr, addrlen);
		if (c >= 0) return c;
		if (errno == EINTR) continue;
		if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;
		if (co_wait_fd(fd, EPOLLIN, POLLIN) < 0) return -1;
	}
}

int kvs_co_close(int fd) {
	if (fd < 0) return -1;

	/* 唤醒挂在该 fd 上的等待者: 否则它们会永远等一个不会再来的事件。
	 * 打上 wake_err 标记, 让它们从 co_wait 返回错误而不是重新发起系统调用。 */
	int woken = 0;
	struct co_waiter **pp = &g_waiters;
	while (*pp) {
		struct co_waiter *w = *pp;
		if (w->fd == fd) {
			*pp = w->next;
			w->co->wake_err = 1;
			co_make_ready(w->co);
			woken = 1;
		} else {
			pp = &w->next;
		}
	}
	if (woken && g_epfd >= 0) epoll_ctl(g_epfd, EPOLL_CTL_DEL, fd, NULL);

	return close(fd);
}
