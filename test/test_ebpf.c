// ============================================================
// 单元测试: eBPF 实时同步(万级)
//
// 一个功能一个测试用例: master 插第一批(全量) -> slave 上线 ->
//   master 再插第二批(实时变更) -> **经由 eBPF uprobe 捕获 + agent 转发**
//   到达 slave -> 双侧全量校验一致。
//
// 与 test_slave 的区别: 实时增量通道换成 eBPF(realtime-mode ebpf)。
// test_slave 走的是"主节点进程内直接 propagate"; 本用例的增量必须经
//   kvstore --uprobe--> [内核 eBPF] --ringbuf--> agent --> slave
// 这条链路。所以启动 agent 是本用例的必要前置。
//
// 用法(master/slave 地址都要给, 便于打印下一步命令):
//   ./test_ebpf <master_ip> <master_port> <slave_ip> <slave_port> wait-sync <expect> [base=0]
//   ./test_ebpf <master_ip> <master_port> <slave_ip> <slave_port> verify <count> [base=0]
//
// 服务进程与 agent 都由人手动管理(不使用 shell 脚本: 服务进程由人手动启停), 标准流程:
//   1. 终端A(master): ./kvstore -c test/conf/master_ebpf.conf
//   2.                ./test_10w 127.0.0.1 8000 insert 10000 0     # 第一批(全量)
//   3. 终端B(slave) : ./kvstore -c test/conf/slave_ebpf.conf --slave-of <master_ip> 8000
//   4. 终端A(agent) : sudo ./bpf/kvwrite /绝对路径/kvstore <slave_ip> <slave_port>
//   5. 终端A        : ./test_10w 127.0.0.1 8000 insert 5000 10000  # 第二批(实时变更)
//   6.                ./test_ebpf <mip> 8000 <sip> 8002 wait-sync 15000
//   7.                ./test_ebpf <mip> 8000 <sip> 8002 verify 15000
//
// !! 判定真的走了 eBPF(不只看数据对不对):
//   agent 每 5s 打印: [STAT] captured=N lost=0 truncated=0 | forwarded=N gaps=0 send_err=0
//     - captured 应等于第二批插入条数(不能翻倍: 翻倍 = 回环)
//     - lost=0 表示 ringbuf 没丢件(丢件则从节点必然不一致)
//     - gaps=0 表示 seq 连续(没有事件在内核侧被丢)
//   slave 日志应有: "slave: ebpf agent stream attached fd=N"
//   master 配置为 realtime-mode ebpf 时, 它**不再**进程内转发:
//     agent 未启动时插入的数据不会同步到 slave(这是本用例有效的证明)
// ============================================================

#include "test_common.h"

#define WAIT_SYNC_TIMEOUT_SEC  120
#define WAIT_SYNC_POLL_MS      500

static void usage(const char *prog) {
	printf("usage: %s <master_ip> <master_port> <slave_ip> <slave_port> wait-sync|verify <n> [base=0]\n", prog);
	printf("  wait-sync <n>: 轮询 slave 直到 n 条抽样探针全命中(超时 %ds)\n", WAIT_SYNC_TIMEOUT_SEC);
	printf("  verify <n>   : master 与 slave 双侧全量校验 n 条, 全对 exit 0\n");
	printf("  前置: master 用 master_ebpf.conf 启动, 且 agent 已运行:\n");
	printf("        sudo ./bpf/kvwrite <kvstore绝对路径> <slave_ip> <slave_port>\n");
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
		printf("[test_ebpf] wait-sync: 等 slave(%s:%d) 经 eBPF 通道同步到 %d 条(base %d)\n",
			sip, sport, n, base);

		double t0 = tc_now_sec();
		int probes = n < TC_PROBE_CNT ? n : TC_PROBE_CNT;
		int last_hit = -1;
		int connect_warned = 0;

		while (tc_now_sec() - t0 < WAIT_SYNC_TIMEOUT_SEC) {
			int fd = tc_connect(sip, (unsigned short)sport);
			if (fd < 0) {
				if (!connect_warned) {
					printf("  等待 slave 监听: %s:%d\n", sip, sport);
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
				tc_manual_header("eBPF 实时同步");
				printf("  - 请核对 agent 每 5s 的统计行:\n");
				printf("      captured 应 = 第二批条数; lost=0; gaps=0\n");
				printf("      (captured 翻倍 = 回环; lost>0 = ringbuf 丢件, 需重新全量)\n");
				printf("  - 请核对 slave 日志: 'ebpf agent stream attached fd=N'\n");
				printf("  - 双侧校验:\n");
				printf("      ./test_ebpf %s %d %s %d verify %d\n", mip, mport, sip, sport, n);
				printf("  - 对照基线(进程内 TCP 转发, 应与 eBPF 结果一致):\n");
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

		printf("[test_ebpf] FAIL: 等同步超时(%ds), 探针最后命中 %d/%d\n",
			WAIT_SYNC_TIMEOUT_SEC, last_hit, probes);
		printf("  排查顺序:\n");
		printf("   1) agent 是否在运行: ps aux | grep kvwrite\n");
		printf("   2) agent 日志是否有 'uprobe attached' 和 captured 增长\n");
		printf("   3) master 配置是否 realtime-mode ebpf(master_ebpf.conf)\n");
		printf("   4) slave 日志是否有 'ebpf agent stream attached'(握手是否识别)\n");
		printf("   5) agent 日志是否出现 lost>0(ringbuf 丢件)\n");
		ret = 1;
	} else {
		printf("[test_ebpf] verify: master(%s:%d) 与 slave(%s:%d) 双侧校验 %d 条\n",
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
		printf("[test_ebpf] %s: eBPF 实时同步, 双侧 %d/%d %s\n",
			ret == 0 ? "PASS" : "FAIL", n, n,
			ret == 0 ? "全部一致" : "存在不一致(见上 missing/mismatched)");
	}

	return ret;
}
