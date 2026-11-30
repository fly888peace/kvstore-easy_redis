// ============================================================
// 单元测试: 内存多轮 churn + 五态 + HTML 报告(万级)
//   流程: 开始 -> (插入 count -> 删除 count) x rounds -> 结束
//     每轮记录: 插入峰值 peak[r] 与 删后 del[r](后台每 0.2s 采样)
//   判据:
//     归还差(首插峰值-删后)     : 分配器把释放块收进空闲链复用, 不马上还 OS, 正常
//     复用差(重插峰值-首插峰值) : <=10% = 删掉的空间被原样复用 = 无泄漏
//     churn 漂移(max(peak[r])-peak[0]) : 随轮数不累积 = 无泄漏(真泄漏逐轮爬升)
//   产物: mem_report.html(当前运行) + mem_report_<label>.html(按进程名)
//
// 用法: ./test_mem <pid> [count=100000] [rounds=5]
//   pid   : 服务进程 pid(服务由人手动启动/停止/更换)
//   count : 每轮数据条数
//   rounds: churn 轮数(>=2 才能算复用差; 建议 5~10)
//
// 前提: ./kvstore -c test/conf/mem.conf 已在运行(关 AOF/RDB, 排除落盘干扰)
//   三配置对比流程(换二进制由人手动执行):
//     1. ./kvstore -c test/conf/mem.conf &     # 或 kvstore_nomem / kvstore_jemalloc
//     2. ./test_mem $(pgrep -f kvstore | head -1) 100000 5
//     3. kill -9 $(pgrep -f kvstore)           # 换下一个二进制重复
//
// 输出纪律: 每轮一行 + 汇总表 + 判定, 装载进度每 1w 一行
// ============================================================

#include "test_common.h"
#include <pthread.h>
#include <time.h>

#define MEM_PORT    8000
#define QUIET_MS    2000     // 各阶段静置, 让分配器稳定
#define MAX_ROUNDS  64

// /proc/<pid>/status 采样值
typedef struct {
	long vsz;   // VmSize kB
	long rss;   // VmRSS  kB
} mem_snap_t;

static void read_mem(int pid, mem_snap_t *out) {
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/status", pid);
	FILE *f = fopen(path, "r");
	if (!f) { out->vsz = out->rss = -1; return; }

	char line[256];
	out->vsz = out->rss = -1;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "VmSize:", 7) == 0) sscanf(line + 7, "%ld", &out->vsz);
		else if (strncmp(line, "VmRSS:", 6) == 0) { sscanf(line + 6, "%ld", &out->rss); break; }
	}
	fclose(f);
}

// 进程名(内核截断到 15 字符): kvstore / kvstore_nomem / kvstore_jemallo
static void read_comm(int pid, char *out, int size) {
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	FILE *f = fopen(path, "r");
	if (!f || !fgets(out, size, f)) { snprintf(out, size, "kvstore"); if (f) fclose(f); return; }
	fclose(f);
	out[strcspn(out, "\n")] = '\0';
	if (out[0] == '\0') snprintf(out, size, "kvstore");
}

// 后台峰值采样线程: 每 0.2s 读一次, 记录最大值
static volatile long g_peak_vsz = 0, g_peak_rss = 0;
static volatile int  g_sample_stop = 0;
static volatile int  g_sample_fail = 0;   // /proc 读取失败次数(进程退出 / pid 传错)

static void *sampler_thread(void *arg) {
	int pid = *(int *)arg;
	mem_snap_t s;
	while (!g_sample_stop) {
		read_mem(pid, &s);
		if (s.vsz < 0 || s.rss < 0) {
			g_sample_fail ++;            // 采样失联: 记录, 判据据此直接 FAIL
		} else {
			if (s.vsz > g_peak_vsz) g_peak_vsz = s.vsz;
			if (s.rss > g_peak_rss) g_peak_rss = s.rss;
		}
		usleep(200 * 1000);
	}
	return NULL;
}

static void peak_reset(void) { g_peak_vsz = 0; g_peak_rss = 0; g_sample_fail = 0; }

// ---- 手绘 SVG 柱状图(写入 HTML) ----
static void svg_bars(FILE *f, const long *vals, const char **labels, int n) {
	long max = 1;
	for (int i = 0; i < n; i++) if (vals[i] > max) max = vals[i];

	int W = 980, H = 360, padL = 70, padR = 20, padT = 30, padB = 50;
	int cw = W - padL - padR, ch = H - padT - padB;

	fprintf(f, "<svg width='%d' height='%d' viewBox='0 0 %d %d' xmlns='http://www.w3.org/2000/svg'>", W, H, W, H);
	fprintf(f, "<rect width='%d' height='%d' fill='#ffffff'/>", W, H);

	for (int g = 0; g <= 4; g++) {
		int y = padT + ch - ch * g / 4;
		long v = max * g / 4;
		fprintf(f, "<line x1='%d' y1='%d' x2='%d' y2='%d' stroke='#e4e4e4' stroke-width='1'/>", padL, y, W - padR, y);
		fprintf(f, "<text x='%d' y='%d' font-size='10' text-anchor='end' fill='#777'>%ld</text>", padL - 6, y + 3, v);
	}
	fprintf(f, "<text x='%d' y='%d' font-size='10' text-anchor='end' fill='#999'>kB</text>", padL - 6, padT - 10);

	int slot = cw / n;
	int bw = slot * 3 / 5;
	if (bw < 6) bw = 6;
	for (int i = 0; i < n; i++) {
		int x = padL + slot * i + (slot - bw) / 2;
		int h = (int)((long)ch * vals[i] / max);
		int y = padT + ch - h;
		const char *color = (i == 0) ? "#1e88e5" : (i == n - 1 ? "#fb8c00" : "#4caf50");
		fprintf(f, "<rect x='%d' y='%d' width='%d' height='%d' fill='%s' rx='2'/>", x, y, bw, h, color);
		fprintf(f, "<text x='%d' y='%d' font-size='9' text-anchor='middle' fill='#333'>%ld</text>", x + bw / 2, y - 3, vals[i]);
		fprintf(f, "<text x='%d' y='%d' font-size='11' text-anchor='middle' fill='#222'>%s</text>", x + bw / 2, padT + ch + 18, labels[i]);
	}
	fprintf(f, "</svg>");
}

// ---- 生成 HTML 报告(可写多份路径) ----
static void write_report(const char *path,
                         const char *label, int count, int rounds,
                         const mem_snap_t *start, const mem_snap_t *end,
                         const long *peak_rss, const long *peak_vsz,
                         const long *del_rss, const long *del_vsz,
                         long give, long reuse, long drift, int ok) {

	FILE *h = fopen(path, "w");
	if (!h) { printf("  (无法写 %s)\n", path); return; }

	time_t now = time(NULL);
	char ts[64];
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", localtime(&now));

	// 柱状图数据: 开始 + 各轮峰值 + 结束
	int n = rounds + 2;
	long vr[MAX_ROUNDS + 2], vs[MAX_ROUNDS + 2];
	const char *labels[MAX_ROUNDS + 2];
	char labbuf[MAX_ROUNDS + 2][16];
	vr[0] = start->rss; vs[0] = start->vsz; labels[0] = "开始";
	for (int r = 0; r < rounds; r++) {
		snprintf(labbuf[r + 1], sizeof(labbuf[r + 1]), "轮%d峰值", r + 1);
		vr[r + 1] = peak_rss[r]; vs[r + 1] = peak_vsz[r]; labels[r + 1] = labbuf[r + 1];
	}
	vr[n - 1] = end->rss; vs[n - 1] = end->vsz; labels[n - 1] = "结束";

	fprintf(h, "<!DOCTYPE html>\n<html lang=\"zh\">\n<head>\n<meta charset=\"utf-8\">\n<title>kvstore 内存报告</title>\n<style>\n");
	fprintf(h, "body{font-family:'Helvetica Neue',Arial,'PingFang SC','Microsoft YaHei',sans-serif;margin:24px auto;max-width:1040px;background:#fafafa;color:#222;}\n");
	fprintf(h, "h1{font-size:22px;margin:0 0 4px;} h2{font-size:16px;margin:26px 0 6px;}\n");
	fprintf(h, ".meta{color:#777;font-size:13px;margin:0 0 8px;}\n");
	fprintf(h, "table{border-collapse:collapse;font-size:13px;margin-top:6px;background:#fff;}\n");
	fprintf(h, "th,td{border:1px solid #ddd;padding:5px 10px;text-align:right;} th{background:#f0f0f0;}\n");
	fprintf(h, "td.cfg{text-align:left;font-weight:600;} .good{color:#2e7d32;font-weight:600;} .warn{color:#c62828;font-weight:600;}\n");
	fprintf(h, ".note{color:#444;font-size:13px;margin-top:16px;line-height:1.8;background:#fff;border:1px solid #e4e4e4;border-radius:6px;padding:12px 16px;}\n");
	fprintf(h, "</style>\n</head>\n<body>\n");
	fprintf(h, "<h1>kvstore 内存报告</h1>\n");
	fprintf(h, "<p class=\"meta\">生成时间: %s | 分配器: %s | 每轮 %d 条 x %d 轮(中间全删) | 单位 kB(VmSize=虚拟, VmRSS=物理)</p>\n",
	        ts, label, count, rounds);

	fprintf(h, "<h2>物理内存 VmRSS (kB)</h2>\n");
	svg_bars(h, vr, labels, n);
	fprintf(h, "\n<h2>虚拟内存 VmSize (kB)</h2>\n");
	svg_bars(h, vs, labels, n);

	fprintf(h, "\n<h2>各轮采样 (kB)</h2>\n<table>\n");
	fprintf(h, "<tr><th>轮次</th><th>插入峰值 VmRSS</th><th>删后 VmRSS</th><th>漂移(峰值-首轮峰值)</th><th>插入峰值 VmSize</th><th>删后 VmSize</th></tr>\n");
	for (int r = 0; r < rounds; r++) {
		long round_drift = peak_rss[r] - peak_rss[0];   // 每轮相对首轮(展示用, 非判据)
		fprintf(h, "<tr><td class=\"cfg\">轮 %d</td><td>%ld</td><td>%ld</td><td class=\"%s\">%+ld</td><td>%ld</td><td>%ld</td></tr>\n",
		        r + 1, peak_rss[r], del_rss[r], (round_drift * 10 <= peak_rss[0] || round_drift <= 0) ? "good" : "warn",
		        round_drift, peak_vsz[r], del_vsz[r]);
	}
	fprintf(h, "</table>\n");

	fprintf(h, "<div class=\"note\">\n");
	fprintf(h, "<b>结论: %s</b> —— 归还差(首插峰值-删后)=%+ld kB, 复用差(重插峰值-首插峰值)=%+ld kB, 趋势漂移(末段均值-首轮峰值)=%+ld kB<br/>\n",
	        ok ? "无泄漏(趋势漂移 &le;10%)" : "疑似泄漏(趋势漂移 &gt;10%)",
	        give, reuse, drift);
	fprintf(h, "<b>怎么读</b>: 结束态库里仍装着数据, \"结束==峰值\"是存量不是泄漏; \"删了 RSS 不降\"是分配器把块收进自己的空闲链"
	           "(内存池各桶 free_list / glibc tcache/bin)等待复用, 并不还给 OS —— 这是所有分配器的常规行为。"
	           "真正的判据是<b>趋势漂移</b>(末段峰值均值相对首轮): 重插/多轮时若块被原样复用, 峰值进平台、漂移有界(&le;10%%); "
	           "若逐轮线性爬升, 才是泄漏。单轮尖峰(如 jemalloc decay 抖动)只作参考, 不据此判泄漏。jemalloc 有 dirty page decay, 会主动还页, 是\"能还长什么样\"的对照。</div>\n");
	fprintf(h, "</body>\n</html>\n");
	fclose(h);
	printf("  报告: %s\n", path);
}

static void usage(const char *prog) {
	printf("usage: %s <pid> [count=100000] [rounds=5]\n", prog);
	printf("  服务手动启动: ./kvstore -c test/conf/mem.conf &(或 kvstore_nomem / kvstore_jemalloc)\n");
}

int main(int argc, char *argv[]) {
	if (argc < 2 || argc > 4) { usage(argv[0]); return 1; }

	int pid = atoi(argv[1]);
	int count = (argc >= 3) ? atoi(argv[2]) : 100000;
	int rounds = (argc >= 4) ? atoi(argv[3]) : 5;
	if (pid <= 0 || count <= 0 || rounds < 1) { usage(argv[0]); return 1; }
	if (rounds > MAX_ROUNDS) rounds = MAX_ROUNDS;

	char label[32];
	read_comm(pid, label, sizeof(label));

	mem_snap_t start;
	read_mem(pid, &start);
	if (start.rss < 0) {
		printf("read /proc/%d/status failed(pid 对吗? 服务还活着吗?)\n", pid);
		return 1;
	}

	int fd = tc_connect("127.0.0.1", MEM_PORT);
	if (fd < 0) {
		printf("connect 127.0.0.1:%d failed(服务起了吗? ./kvstore -c test/conf/mem.conf)\n", MEM_PORT);
		return 1;
	}

	printf("[test_mem] 分配器=%s, pid=%d, count=%d, rounds=%d, 端口 %d(关 AOF/RDB)\n",
	       label, pid, count, rounds, MEM_PORT);
	printf("  开始: VmRSS %ld kB | VmSize %ld kB\n", start.rss, start.vsz);

	pthread_t th;
	pthread_create(&th, NULL, sampler_thread, &pid);

	long peak_rss[MAX_ROUNDS], peak_vsz[MAX_ROUNDS], del_rss[MAX_ROUNDS], del_vsz[MAX_ROUNDS];
	int failed = 0;

	for (int r = 0; r < rounds; r++) {
		// 本轮插入 -> 峰值
		printf("  [轮 %d/%d] 插入 %d 条...\n", r + 1, rounds, count);
		fflush(stdout);
		peak_reset();
		if (tc_insert(fd, count, 0) != 0) { printf("[test_mem] FAIL: 插入失败\n"); failed = 1; break; }
		peak_rss[r] = g_peak_rss;
		peak_vsz[r] = g_peak_vsz;
		usleep(QUIET_MS * 1000);

		// 本轮全删 -> 删后
		printf("  [轮 %d/%d] 删除 %d 条...\n", r + 1, rounds, count);
		fflush(stdout);
		if (tc_del(fd, count, 0) != 0) { printf("[test_mem] FAIL: 删除失败\n"); failed = 1; break; }
		usleep(QUIET_MS * 1000);

		mem_snap_t d;
		read_mem(pid, &d);
		// 采样失联(服务被杀 / pid 传错 / /proc 不可读) -> 数据无效, 直接 FAIL
		// 旧版此处不检查: peak/del 退化成 0/-1, 指标算式反而判 PASS(假阴性)
		if (d.rss < 0 || peak_rss[r] <= 0 || g_sample_fail > 0) {
			printf("[test_mem] FAIL: /proc/%d/status 采样失败(服务退出或 pid 不对), 第 %d 轮数据无效\n",
			       pid, r + 1);
			failed = 1;
			break;
		}
		del_rss[r] = d.rss;
		del_vsz[r] = d.vsz;
		printf("  轮 %d 完成: 峰值 VmRSS %ld / VmSize %ld | 删后 VmRSS %ld / VmSize %ld\n",
		       r + 1, peak_rss[r], peak_vsz[r], del_rss[r], del_vsz[r]);
	}

	g_sample_stop = 1;
	pthread_join(th, NULL);
	close(fd);

	if (failed) {
		printf("[test_mem] FAIL: 装载/删除失败, 无有效结论\n");
		return 1;
	}

	mem_snap_t end;
	read_mem(pid, &end);

	// ---- 指标 ----
	//   归还差  = 首轮峰值 - 首轮删后              : 分配器还不还 OS(不是泄漏判据)
	//   复用差  = 第2轮峰值 - 首轮峰值              : 单轮重插涨幅, 受分配器 decay 抖动影响 -> 仅参考
	//   趋势漂移 = 末段(后 1/3 轮)峰值均值 - 首轮峰值 : 看整体走向; 真泄漏逐轮累加, 必抬高末段
	// 判据用"趋势漂移": 单点尖峰(如 jemalloc 第2轮 arena 抖动)不再误报, 持续爬升才判泄漏
	long give = peak_rss[0] - del_rss[0];              // 归还差
	long reuse = (rounds >= 2) ? (peak_rss[1] - peak_rss[0]) : 0;   // 复用差(参考)

	int tail_from = rounds - (rounds / 3 + 1);         // 末段起点(至少覆盖最后 1 轮)
	if (tail_from < 1) tail_from = 1;
	long tail_sum = 0;
	for (int r = tail_from; r < rounds; r++) tail_sum += peak_rss[r];
	long drift = tail_sum / (rounds - tail_from) - peak_rss[0];    // 趋势漂移

	long max_drift = 0;                                // 最大单轮漂移(仅参考)
	for (int r = 1; r < rounds; r++) {
		long d = peak_rss[r] - peak_rss[0];
		if (d > max_drift) max_drift = d;
	}
	int reuse_ok = (reuse <= 0) || (reuse * 10 <= peak_rss[0]);
	int drift_ok = (drift <= 0) || (drift * 10 <= peak_rss[0]);
	int ok = drift_ok;                                 // 成败以趋势漂移为准, 复用差只作参考

	// ---- 汇总 ----
	printf("\n[test_mem] 汇总(kB):\n");
	printf("  开始           VmRSS %8ld | VmSize %8ld\n", start.rss, start.vsz);
	for (int r = 0; r < rounds; r++)
		printf("  轮 %-2d 峰值     VmRSS %8ld | VmSize %8ld   (删后 VmRSS %ld)\n",
		       r + 1, peak_rss[r], peak_vsz[r], del_rss[r]);
	printf("  结束           VmRSS %8ld | VmSize %8ld\n", end.rss, end.vsz);

	printf("  归还差(首轮峰值-首轮删后)   : %+ld kB  %s\n", give,
		give > 0 ? "(分配器还了一部分给 OS)" : "(块进空闲链复用, 不还 OS, 正常)");
	printf("  复用差(轮2峰值-轮1峰值)     : %+ld kB  %s\n", reuse,
		reuse_ok ? "(<=10%, 参考)" : "(单轮偏高, 看趋势漂移)");
	printf("  趋势漂移(末段均值-首轮峰值) : %+ld kB  %s\n", drift,
		drift_ok ? "(<=10%, 多轮不累积 = 无泄漏)" : "(末段持续抬高, 疑似泄漏!)");
	printf("  最大单轮漂移(仅供参考)      : %+ld kB\n", max_drift);

	printf("\n[test_mem] %s: %s\n", ok ? "PASS" : "FAIL",
		ok ? "无泄漏判据通过 —— '删了 RSS 不降 / 结束==峰值'是分配器空闲链复用, 不是泄漏"
		   : "趋势漂移显著(末段峰值持续抬高), 疑似泄漏, 需用 valgrind/ASan 复核");

	// ---- HTML 报告 ----
	char p1[128], p2[128];
	snprintf(p1, sizeof(p1), "mem_report.html");
	snprintf(p2, sizeof(p2), "mem_report_%s.html", label);
	write_report(p1, label, count, rounds, &start, &end, peak_rss, peak_vsz, del_rss, del_vsz, give, reuse, drift, ok);
	write_report(p2, label, count, rounds, &start, &end, peak_rss, peak_vsz, del_rss, del_vsz, give, reuse, drift, ok);

	tc_manual_header("换下一个分配器二进制重复本测试");
	printf("  1. kill -9 %d                          # 关掉当前服务\n", pid);
	printf("  2. ./kvstore_nomem -c test/conf/mem.conf &   # glibc 版(或 kvstore_jemalloc)\n");
	printf("  3. ./test_mem $! %d %d                 # $! = 上一条后台命令的 pid\n", count, rounds);
	printf("  4. 浏览器打开 mem_report.html / mem_report_<分配器>.html 看柱状图\n");
	tc_manual_footer();
	return ok ? 0 : 1;
}
