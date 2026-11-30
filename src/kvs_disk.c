#include "kvs_disk.h"
#include "kvstore.h"   // kvs_malloc/kvs_free(批量写缓冲由本层代管释放)

#include <liburing.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/mman.h>
#include <sys/stat.h>


// 队列深度, 同时是批量写挂起上限(挂满先 flush, 背压)
#define KVS_DISK_QD		64


static struct io_uring kvs_ring;
static int kvs_disk_inited = 0;

// 批量写挂起项: SQE 完成前 buf 生命周期归本层, 收割时释放
struct kvs_disk_pending {
	char *buf;
	int len;
};
static struct kvs_disk_pending kvs_pend[KVS_DISK_QD];
static int kvs_pend_cnt = 0;


int kvs_disk_init(void) {

	int ret = io_uring_queue_init(KVS_DISK_QD, &kvs_ring, 0);
	if (ret < 0) {
		LOG_ERROR("kvs_disk: io_uring_queue_init failed: %s (kernel >= 5.2 required)",
			strerror(-ret));
		return -1;
	}

	kvs_disk_inited = 1;
	kvs_pend_cnt = 0;
	return 0;
}

void kvs_disk_exit(void) {

	if (!kvs_disk_inited) return;

	kvs_disk_flush();                    // 收割残留批量写
	io_uring_queue_exit(&kvs_ring);
	kvs_disk_inited = 0;
}

int kvs_disk_write(int fd, const void *buf, int len, off_t off) {

	if (!kvs_disk_inited || fd < 0 || !buf || len <= 0) return -1;

	struct io_uring_sqe *sqe = io_uring_get_sqe(&kvs_ring);
	if (!sqe) return -1;
	io_uring_prep_write(sqe, fd, buf, (size_t)len, off);
	io_uring_sqe_set_data(sqe, NULL);     // NULL = 同步写, 不挂 pending

	if (io_uring_submit(&kvs_ring) < 0) return -1;

	struct io_uring_cqe *cqe = NULL;
	if (io_uring_wait_cqe(&kvs_ring, &cqe) < 0 || !cqe) return -1;
	int res = cqe->res;
	io_uring_cqe_seen(&kvs_ring, cqe);
	return res;
}

int kvs_disk_batch_write(int fd, void *buf, int len, off_t off) {

	// 所有权完整移交: 失败路径也由本层释放, 调用者不用善后
	if (!kvs_disk_inited || fd < 0 || !buf || len <= 0) {
		kvs_free(buf);
		return -1;
	}

	if (kvs_pend_cnt >= KVS_DISK_QD) {   // 背压: 挂满先收割一波
		if (kvs_disk_flush() != 0) {
			kvs_free(buf);
			return -1;
		}
	}

	struct io_uring_sqe *sqe = io_uring_get_sqe(&kvs_ring);
	if (!sqe) {
		kvs_free(buf);
		return -1;
	}

	io_uring_prep_write(sqe, fd, buf, (size_t)len, off);
	// user_data = 挂起序号(1-based), flush 收割时据此找到该归还哪个 buf
	io_uring_sqe_set_data(sqe, (void *)(uintptr_t)(kvs_pend_cnt + 1));

	kvs_pend[kvs_pend_cnt].buf = (char *)buf;
	kvs_pend[kvs_pend_cnt].len = len;
	kvs_pend_cnt ++;

	io_uring_submit(&kvs_ring);
	return 0;
}

int kvs_disk_flush(void) {

	if (!kvs_disk_inited || kvs_pend_cnt == 0) return 0;

	io_uring_submit(&kvs_ring);          // 防御性补交(正常每笔 batch_write 已提交)

	int ret = 0;
	int freed = 0;
	while (freed < kvs_pend_cnt) {
		struct io_uring_cqe *cqe = NULL;
		if (io_uring_wait_cqe(&kvs_ring, &cqe) < 0 || !cqe) {
			ret = -1;
			break;
		}
		unsigned idx = (unsigned)(size_t)io_uring_cqe_get_data(cqe);
		int res = cqe->res;
		io_uring_cqe_seen(&kvs_ring, cqe);

		// 非批量写的 CQE(理论上不会出现)跳过, 只收割带挂起序号的
		if (idx < 1 || idx > (unsigned)kvs_pend_cnt) continue;

		struct kvs_disk_pending *pd = &kvs_pend[idx - 1];
		if (res != pd->len) {
			LOG_ERROR("kvs_disk: batch write res=%d expect=%d (%s)",
				res, pd->len, res < 0 ? strerror(-res) : "short write");
			ret = -1;
		}
		kvs_free(pd->buf);
		pd->buf = NULL;
		freed ++;
	}

	if (freed < kvs_pend_cnt) {
		// 异常中断: 剩余缓冲宁可泄漏也不提前释放
		// (SQE 可能仍被内核侧引用, 提前 free 会变成写已释放内存)
		LOG_WARN("kvs_disk: flush interrupted, %d buffers leaked", kvs_pend_cnt - freed);
	}

	kvs_pend_cnt = 0;
	return ret;
}

int kvs_disk_fsync(int fd) {

	if (!kvs_disk_inited || fd < 0) return -1;

	// 先收割批量写: fsync 必须晚于之前的写完成
	if (kvs_pend_cnt > 0 && kvs_disk_flush() != 0) return -1;

	struct io_uring_sqe *sqe = io_uring_get_sqe(&kvs_ring);
	if (!sqe) return -1;
	io_uring_prep_fsync(sqe, fd, 0);
	io_uring_sqe_set_data(sqe, NULL);

	if (io_uring_submit(&kvs_ring) < 0) return -1;

	struct io_uring_cqe *cqe = NULL;
	if (io_uring_wait_cqe(&kvs_ring, &cqe) < 0 || !cqe) return -1;
	int res = cqe->res;
	io_uring_cqe_seen(&kvs_ring, cqe);
	return res == 0 ? 0 : -1;
}

void *kvs_disk_mmap(const char *path, int *fd_out, size_t *size_out) {

	if (fd_out) *fd_out = -1;
	if (size_out) *size_out = 0;

	int fd = open(path, O_RDONLY);
	if (fd < 0) return NULL;             // 文件不存在 = 首次启动, 正常路径

	struct stat st;
	if (fstat(fd, &st) < 0) {
		LOG_ERROR("kvs_disk: fstat %s failed: %s", path, strerror(errno));
		close(fd);
		return NULL;
	}
	if (st.st_size == 0) {               // 空文件 = 无历史数据
		close(fd);
		return NULL;
	}

	void *addr = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (addr == MAP_FAILED) {
		LOG_ERROR("kvs_disk: mmap %s failed: %s", path, strerror(errno));
		close(fd);
		return NULL;
	}

	if (fd_out) *fd_out = fd;
	if (size_out) *size_out = (size_t)st.st_size;
	return addr;
}

void kvs_disk_munmap(void *addr, int fd, size_t size) {

	if (addr) munmap(addr, size);
	if (fd >= 0) close(fd);
}
