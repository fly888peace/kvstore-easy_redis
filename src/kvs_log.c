#include "kvs_log.h"

#include <stdio.h>
#include <stdarg.h>
#include <string.h>

// 当前全局日志级别(默认 info: debug 细节默认关闭)
static int g_log_level = KVS_LOG_INFO;

static const char *g_level_names[KVS_LOG_LEVEL_MAX] = {
	"debug", "info", "warn", "error", "quiet"
};

// 级别字母: [D]ebug [I]nfo [W]arn [E]rror
static const char g_level_char[KVS_LOG_QUIET] = { 'D', 'I', 'W', 'E' };

void kvs_log_set_level(int level) {
	if (level >= KVS_LOG_DEBUG && level < KVS_LOG_LEVEL_MAX) {
		g_log_level = level;
	}
}

int kvs_log_get_level(void) {
	return g_log_level;
}

int kvs_log_level_from_name(const char *name) {
	int i;
	for (i = 0; i < KVS_LOG_LEVEL_MAX; i++) {
		if (name && strcasecmp(g_level_names[i], name) == 0) return i;
	}
	return -1;
}

const char *kvs_log_level_name(int level) {
	if (level < 0 || level >= KVS_LOG_LEVEL_MAX) return "unknown";
	return g_level_names[level];
}

void kvs_log_write(int level, const char *file, int line, const char *fmt, ...) {
	// 级别过滤: 低于当前设置直接丢弃(开销一次整数比较)
	if (level < g_log_level || level < KVS_LOG_DEBUG || level > KVS_LOG_ERROR) return;

	// 先格式化到局部缓冲, 一次 printf 输出(多段 printf 会与协程层输出交错)
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	// 文件名去掉目录前缀, 只留 basename(输出可读)
	const char *base = file;
	const char *slash = strrchr(file, '/');
	if (slash) base = slash + 1;

	printf("[%c] %s:%d: %s\n", g_level_char[level], base, line, msg);
	fflush(stdout);   // 重定向到文件时 stdout 全缓冲, 逐条刷出保证日志及时可见
}
