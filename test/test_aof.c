// ============================================================
// 单元测试: AOF 增量持久化恢复(万级)
//   一个功能一个测试用例: 插入 10w(逐帧落 AOF) -> 手动宕机 -> 重启逐帧 CRC 回放 -> 校验一致
//
// 用法:
//   ./test_aof <ip> <port> prepare <count>   # 阶段1: 插入(每帧带 CRC 落 AOF) + 打印手动宕机步骤
//   ./test_aof <ip> <port> verify  <count>   # 阶段2: 重启后全量校验, 全对 exit 0
//
// 服务进程由人手动管理(不使用 shell 脚本: 服务进程由人手动启停):
//   prepare 阶段跑完会打印 kill -9 / 重启 / verify 的完整命令, 复制执行即可
//
// 前提: ./kvstore -c test/conf/aof_only.conf 已在运行(仅 AOF, 关 RDB)
// 输出纪律: 进度每 1w 一行 + 最终汇总, 无逐条噪声
// ============================================================

#include "test_common.h"
#include <sys/stat.h>

static void usage(const char *prog) {
	printf("usage: %s <ip> <port> prepare|verify <count>\n", prog);
	printf("  prepare: 插入 count 条(每帧落 AOF), 然后打印手动宕机步骤\n");
	printf("  verify : 重启回放后全量校验 count 条, 全对 exit 0\n");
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
		printf("connect %s:%d failed(服务起了吗? ./kvstore -c test/conf/aof_only.conf)\n", ip, port);
		return 1;
	}

	int ret;
	if (strcmp(mode, "prepare") == 0) {
		printf("[test_aof] 阶段1: 插入 %d 条(逐帧落 AOF, 每帧带 CRC)\n", count);
		if (tc_insert(fd, count, 0) != 0) {
			printf("[test_aof] FAIL: 插入失败\n");
			close(fd);
			return 1;
		}

		struct stat st;
		if (stat("kvstore.aof", &st) == 0)
			printf("  kvstore.aof 大小: %ld 字节\n", (long)st.st_size);
		else
			printf("  (注意: cwd 下未找到 kvstore.aof, 确认服务的工作目录)\n");

		tc_manual_header("模拟宕机后用 AOF 恢复");
		printf("  1. kill -9 $(pgrep -x kvstore)      # 模拟宕机(AOF 帧已逐条落盘, 不依赖优雅退出)\n");
		printf("  2. rm -f kvstore.rdb                # 保证纯 AOF 恢复路径\n");
		printf("  3. ./kvstore -c test/conf/aof_only.conf   # 重启, 逐帧 CRC 校验回放 kvstore.aof\n");
		printf("  4. ./test_aof %s %d verify %d     # 阶段2: 全量校验\n", ip, port, count);
		tc_manual_footer();
		ret = 0;
	} else {
		printf("[test_aof] 阶段2: 重启回放后校验 %d 条\n", count);
		ret = tc_verify(fd, count, 0);
		printf("[test_aof] %s: AOF 增量恢复 %s\n",
			ret == 0 ? "PASS" : "FAIL",
			ret == 0 ? "数据全部一致" : "存在缺失/不一致");
	}

	close(fd);
	return ret == 0 ? 0 : 1;
}
