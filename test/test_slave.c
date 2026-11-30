// ============================================================
// 单元测试: 主从同步 5w+5w(万级, 全量 + 增量)
//   一个功能一个测试用例: master 插 5w -> slave 全量同步 -> master 再插 5w(增量转发)
//   -> 双侧各校验 10w, 全对即主从一致
//
// 用法(master/slave 地址都要给, 便于打印下一步命令):
//   ./test_slave <master_ip> <master_port> <slave_ip> <slave_port> wait-sync <expect> [base=0]
//   ./test_slave <master_ip> <master_port> <slave_ip> <slave_port> verify <count> [base=0]
//
//   wait-sync: 轮询 slave 直到 [base, base+expect) 抽样探针全命中(DBSIZE 是桩,
//              不能数条数; 精确性由 verify 全量校验把关), 超时 120s 失败
//   verify   : master 与 slave 各自全量校验, 双侧全对 exit 0
//
// 服务进程由人手动管理(不使用 shell 脚本: 服务进程由人手动启停), 标准流程:
//   1. 终端A: ./kvstore                                    # master
//   2.        ./test_10w 127.0.0.1 8000 insert 50000 0     # 第一批 5w
//   3. 终端B: ./kvstore --slave-of 127.0.0.1 8000 8001     # slave 全量同步
//   4.        ./test_slave 127.0.0.1 8000 127.0.0.1 8001 wait-sync 50000
//   5.        ./test_10w 127.0.0.1 8000 insert 50000 50000 # 第二批 5w(增量转发)
//   6.        ./test_slave 127.0.0.1 8000 127.0.0.1 8001 wait-sync 100000
//   7.        ./test_slave 127.0.0.1 8000 127.0.0.1 8001 verify 100000
//
// 输出纪律: 等同步每 5s 一行进度 + 汇总, 无逐条噪声
// ============================================================

#include "test_common.h"

#define WAIT_SYNC_TIMEOUT_SEC  120
#define WAIT_SYNC_POLL_MS      500

static void usage(const char *prog) {
	printf("usage: %s <master_ip> <master_port> <slave_ip> <slave_port> wait-sync|verify <n> [base=0]\n", prog);
	printf("  wait-sync <n>: 轮询 slave 直到 n 条抽样探针全命中(超时 %ds)\n", WAIT_SYNC_TIMEOUT_SEC);
	printf("  verify <n>   : master 与 slave 双侧全量校验 n 条, 全对 exit 0\n");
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
		printf("[test_slave] wait-sync: 等 slave(%s:%d) 同步到 %d 条(base %d)\n", sip, sport, n, base);

		double t0 = tc_now_sec();
		int probes = n < TC_PROBE_CNT ? n : TC_PROBE_CNT;
		int last_hit = -1;
		int connect_warned = 0;

		while (tc_now_sec() - t0 < WAIT_SYNC_TIMEOUT_SEC) {
			int fd = tc_connect(sip, (unsigned short)sport);
			if (fd < 0) {
				// slave 启动时全量同步是阻塞的(同步完成前不 listen), 连不上就继续等
				if (!connect_warned) {
					printf("  等待 slave 监听(全量同步中?): %s:%d\n", sip, sport);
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

				// 提示块按标准 5w+5w 流程的进度分档(见文件头): 半量 = 还需插第二批,
				// 全量 = 直接双侧校验
				tc_manual_header("5w+5w 主从流程");
				if (n < 100000) {
					printf("  - 第一批已同步(%d): 在 master 插第二批(增量转发):\n", n);
					printf("      ./test_10w %s %d insert 50000 50000\n", mip, mport);
					printf("    然后等增量追平:\n");
					printf("      ./test_slave %s %d %s %d wait-sync 100000\n", mip, mport, sip, sport);
				}
				printf("  - 已全部插入(%d): 双侧校验:\n", n < 100000 ? 100000 : n);
				printf("      ./test_slave %s %d %s %d verify %d\n", mip, mport, sip, sport,
					n < 100000 ? 100000 : n);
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

		printf("[test_slave] FAIL: 等同步超时(%ds), 探针最后命中 %d/%d\n",
			WAIT_SYNC_TIMEOUT_SEC, last_hit, probes);
		printf("  排查: slave 日志 grep executed/dumped 看 'executed + 丢失 == dumped, proto_err 0'\n");
		ret = 1;
	} else {
		printf("[test_slave] verify: master(%s:%d) 与 slave(%s:%d) 双侧校验 %d 条\n",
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
		printf("[test_slave] %s: 主从同步 5w+5w, 双侧 %d/%d %s\n",
			ret == 0 ? "PASS" : "FAIL", n, n,
			ret == 0 ? "全部一致" : "存在不一致(见上 missing/mismatched)");
	}

	return ret;
}
