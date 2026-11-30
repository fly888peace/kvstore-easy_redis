// ============================================================
// 单元测试: RDMA 全量同步(万级)
//
// 一个功能一个测试用例: master 插 N 条 -> slave 启动时经 **RDMA** 拉全量
//   -> 双侧全量校验一致。
//
// 与 test_slave 的区别: 全量通道换成 RDMA(sync-mode rdma)。
// test_slave 验证的是 TCP 全量 + 增量转发; 本用例只针对"已有数据走 RDMA
// 搬运"这一条路径, 确保换了传输层之后数据仍然一条不差。
//
// 用法(master/slave 地址都要给, 便于打印下一步命令):
//   ./test_rdma <master_ip> <master_port> <slave_ip> <slave_port> wait-sync <expect> [base=0]
//   ./test_rdma <master_ip> <master_port> <slave_ip> <slave_port> verify <count> [base=0]
//
// 服务进程由人手动管理(不使用 shell 脚本: 服务进程由人手动启停), 标准流程:
//   1. 终端A(master): ./kvstore -c test/conf/master_rdma.conf
//   2.                ./test_10w 127.0.0.1 8000 insert 100000
//   3. 终端B(slave) : ./kvstore -c test/conf/slave_rdma.conf --slave-of <master_ip> 8000
//   4.                ./test_rdma <mip> 8000 <sip> 8002 wait-sync 100000
//   5.                ./test_rdma <mip> 8000 <sip> 8002 verify 100000
//
// !! 判定真的走了 RDMA(不只看数据对不对):
//   master 日志应有: "rdma: full sync done, dumped N entries in M chunks"
//   slave  日志应有: "rdma: full sync received, executed N cmds in M chunks"
//   若出现 "fall back to tcp" → RDMA 没成功, 本用例应判 FAIL
//   (数据对不代表走对了路: 降级 TCP 也能把数据搬过去)
//
// 前置: 两台机器都要 modprobe siw + rdma link add siw0 type siw netdev <网卡>
// ============================================================

#include "test_common.h"

#define WAIT_SYNC_TIMEOUT_SEC  120
#define WAIT_SYNC_POLL_MS      500

static void usage(const char *prog) {
	printf("usage: %s <master_ip> <master_port> <slave_ip> <slave_port> wait-sync|verify <n> [base=0]\n", prog);
	printf("  wait-sync <n>: 轮询 slave 直到 n 条抽样探针全命中(超时 %ds)\n", WAIT_SYNC_TIMEOUT_SEC);
	printf("  verify <n>   : master 与 slave 双侧全量校验 n 条, 全对 exit 0\n");
	printf("  前置: 两机 modprobe siw && rdma link add siw0 type siw netdev <网卡>\n");
}

int main(int argc, char *argv[]) {
	if (argc != 7 && argc != 8) {
		usage(argv[0]);
		return 1;
	}

	const char *mip = argv[1];
	int mport = atoi(argv[2]);
	const char *sip = argv[3];
	int sport = atoi(argv[4]);
	const char *mode = argv[5];
	int n = atoi(argv[6]);
	int base = (argc == 8) ? atoi(argv[7]) : 0;
	if (mport <= 0 || sport <= 0 || n <= 0 || base < 0 ||
	    (strcmp(mode, "wait-sync") != 0 && strcmp(mode, "verify") != 0)) {
		usage(argv[0]);
		return 1;
	}

	int ret;
	if (strcmp(mode, "wait-sync") == 0) {
		printf("[test_rdma] wait-sync: 等 slave(%s:%d) 经 RDMA 同步到 %d 条(base %d)\n",
			sip, sport, n, base);

		double t0 = tc_now_sec();
		int probes = n < TC_PROBE_CNT ? n : TC_PROBE_CNT;
		int last_hit = -1;
		int connect_warned = 0;

		while (tc_now_sec() - t0 < WAIT_SYNC_TIMEOUT_SEC) {
			int fd = tc_connect(sip, (unsigned short)sport);
			if (fd < 0) {
				if (!connect_warned) {
					printf("  等待 slave 监听(RDMA 全量同步中?): %s:%d\n", sip, sport);
					fflush(stdout);
					connect_warned = 1;
				}
				usleep(WAIT_SYNC_POLL_MS * 1000);
				continue;
			}
			int hit = tc_probe_keys(fd, n, base);
			close(fd);

			if (hit < 0) {
				printf("  FAIL: 探针读写异常\n");
				return 1;
			}
			if (hit == probes) {
				printf("  synced: %d/%d 条已到(探针全命中), 耗时 %.1fs\n", n, n, tc_now_sec() - t0);
				tc_manual_header("RDMA 全量同步");
				printf("  - 请先核对 master/slave 日志确认真的走了 RDMA:\n");
				printf("      master: rdma: full sync done, dumped %d entries in M chunks\n", n);
				printf("      slave : rdma: full sync received, executed %d cmds in M chunks\n", n);
				printf("      (若出现 fall back to tcp, 说明 RDMA 未生效, 本用例应判 FAIL)\n");
				printf("  - 双侧校验:\n");
				printf("      ./test_rdma %s %d %s %d verify %d\n", mip, mport, sip, sport, n);
				printf("  - 对照基线(TCP 全量, 应与 RDMA 结果一致):\n");
				printf("      ./test_slave %s %d %s %d verify %d\n", mip, mport, sip, sport, n);
				tc_manual_footer();
				return 0;
			}
			if (hit != last_hit) {
				printf("  syncing: 探针 %d/%d 命中 (%.0fs)\n", hit, probes, tc_now_sec() - t0);
				fflush(stdout);
				last_hit = hit;
			}
			usleep(WAIT_SYNC_POLL_MS * 1000);
		}

		printf("[test_rdma] FAIL: 等同步超时(%ds), 探针最后命中 %d/%d\n",
			WAIT_SYNC_TIMEOUT_SEC, last_hit, probes);
		printf("  排查顺序:\n");
		printf("   1) master/slave 日志是否有 'rdma: session ready' 和 'full sync ... chunks'\n");
		printf("   2) 是否出现 'fall back to tcp'(RDMA 失败降级, 数据仍对但没走 RDMA)\n");
		printf("   3) 两机 ibv_devices 是否都能看到 siw0\n");
		ret = 1;
	} else {
		printf("[test_rdma] verify: master(%s:%d) 与 slave(%s:%d) 双侧校验 %d 条\n",
			mip, mport, sip, sport, n);

		int m_fd = tc_connect(mip, (unsigned short)mport);
		int s_fd = tc_connect(sip, (unsigned short)sport);
		if (m_fd < 0 || s_fd < 0) {
			printf("  FAIL: 连接失败(master %s / slave %s)\n",
				m_fd < 0 ? "不通" : "ok", s_fd < 0 ? "不通" : "ok");
			if (m_fd >= 0) close(m_fd);
			if (s_fd >= 0) close(s_fd);
			return 1;
		}

		printf("  --- master ---\n");
		int m_ret = tc_verify(m_fd, n, base);
		printf("  --- slave ---\n");
		int s_ret = tc_verify(s_fd, n, base);
		close(m_fd);
		close(s_fd);

		ret = (m_ret == 0 && s_ret == 0) ? 0 : 1;
		printf("[test_rdma] %s: RDMA 全量同步, 双侧 %d/%d %s\n",
			ret == 0 ? "PASS" : "FAIL", n, n,
			ret == 0 ? "全部一致" : "存在不一致(见上 missing/mismatched)");
	}

	return ret;
}
