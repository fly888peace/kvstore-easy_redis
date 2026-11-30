// ============================================================
// 单元测试: RDB 全量持久化恢复(万级)
//   一个功能一个测试用例: 插入 10w -> SAVE -> 手动宕机 -> 重启 mmap 加载 -> 校验一致
//
// 用法:
//   ./test_rdb <ip> <port> prepare <count>   # 阶段1: 插入 + SAVE + 打印手动宕机步骤
//   ./test_rdb <ip> <port> verify  <count>   # 阶段2: 重启后全量校验, 全对 exit 0
//
// 服务进程由人手动管理(不使用 shell 脚本: 服务进程由人手动启停):
//   prepare 阶段跑完会打印 kill -9 / 重启 / verify 的完整命令, 复制执行即可
//
// 前提: ./kvstore -c test/conf/rdb_only.conf 已在运行(仅 RDB, 关 AOF)
// 输出纪律: 进度每 1w 一行 + 最终汇总, 无逐条噪声
// ============================================================

#include "test_common.h"
#include <sys/stat.h>

static void usage(const char *prog) {
	printf("usage: %s <ip> <port> prepare|verify <count>\n", prog);
	printf("  prepare: 插入 count 条 + SAVE 触发 RDB 快照, 然后打印手动宕机步骤\n");
	printf("  verify : 重启后全量校验 count 条, 全对 exit 0\n");
}

int main(int argc, char *argv[]) {
	if (argc != 5) {
		usage(argv[0]);
		return 1;
	}

	const char *ip = argv[1];
	int port = atoi(argv[2]);
	const char *mode = argv[3];
	int count = atoi(argv[4]);
	if (port <= 0 || count <= 0 ||
	    (strcmp(mode, "prepare") != 0 && strcmp(mode, "verify") != 0)) {
		usage(argv[0]);
		return 1;
	}

	int fd = tc_connect(ip, (unsigned short)port);
	if (fd < 0) {
		printf("connect %s:%d failed(服务起了吗? ./kvstore -c test/conf/rdb_only.conf)\n", ip, port);
		return 1;
	}

	int ret;
	if (strcmp(mode, "prepare") == 0) {
		printf("[test_rdb] 阶段1: 插入 %d 条 + SAVE\n", count);
		if (tc_insert(fd, count, 0) != 0) {
			printf("[test_rdb] FAIL: 插入失败\n");
			close(fd);
			return 1;
		}

		// SAVE 触发 RDB 全量快照(临时文件 + rename 原子替换)
		// (应答行尾的 \r 由比较逻辑容忍: tc_recv_line 按 \n 截断, \r 保留在行内)
		char reply[128];
		if (tc_send_cmd_line(fd, "*1\r\n$4\r\nSAVE\r\n", reply, sizeof(reply)) < 0 ||
		    strncmp(reply, "+OK", 3) != 0) {
			printf("[test_rdb] FAIL: SAVE 应答异常: '%s'\n", reply);
			close(fd);
			return 1;
		}
		struct stat st;
		if (stat("kvstore.rdb", &st) == 0)
			printf("  SAVE +OK, kvstore.rdb 大小: %ld 字节\n", (long)st.st_size);
		else
			printf("  SAVE +OK(注意: cwd 下未找到 kvstore.rdb, 确认服务的工作目录)\n");

		tc_manual_header("模拟宕机后用 RDB 恢复");
		printf("  1. kill -9 $(pgrep -x kvstore)      # 模拟宕机(不经优雅退出, 检验 rename 原子性)\n");
		printf("  2. rm -f kvstore.aof                # 保证纯 RDB 恢复路径\n");
		printf("  3. ./kvstore -c test/conf/rdb_only.conf   # 重启, mmap 加载 kvstore.rdb\n");
		printf("  4. ./test_rdb %s %d verify %d     # 阶段2: 全量校验\n", ip, port, count);
		tc_manual_footer();
		ret = 0;
	} else {
		printf("[test_rdb] 阶段2: 重启后校验 %d 条\n", count);
		ret = tc_verify(fd, count, 0);
		printf("[test_rdb] %s: RDB 全量恢复 %s\n",
			ret == 0 ? "PASS" : "FAIL",
			ret == 0 ? "数据全部一致" : "存在缺失/不一致");
	}

	close(fd);
	return ret == 0 ? 0 : 1;
}
