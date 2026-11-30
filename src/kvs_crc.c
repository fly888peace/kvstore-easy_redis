#include "kvs_crc.h"


// 查表法 CRC-32: 每字节查一次 256 项表, 比逐位运算快 8 倍
// 表项生成: 256 个初值各经 8 轮"最低位为 1 则异或多项式再右移"
// 本项目单线程, 惰性初始化无并发问题

static uint32_t s_crc_table[256];
static int s_table_ready = 0;

static void crc32_make_table(void) {

	uint32_t i;
	for (i = 0; i < 256; i++) {
		uint32_t c = i;
		int k;
		for (k = 0; k < 8; k++) {
			// 反射算法: 从最低位往高位处理
			c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
		}
		s_crc_table[i] = c;
	}
	s_table_ready = 1;
}

// crc 语义同 zlib: 入口/出口各异或 0xFFFFFFFF
// 链式调用时两次异或相抵, 分段累加 == 整体一次算
uint32_t kvs_crc32_update(uint32_t crc, const void *data, size_t len) {

	if (!s_table_ready) crc32_make_table();

	const unsigned char *p = (const unsigned char *)data;
	uint32_t c = crc ^ 0xFFFFFFFFu;

	while (len--) {
		c = s_crc_table[(c ^ (*p++)) & 0xFF] ^ (c >> 8);
	}

	return c ^ 0xFFFFFFFFu;
}

uint32_t kvs_crc32(const void *data, size_t len) {
	return kvs_crc32_update(0, data, len);
}
