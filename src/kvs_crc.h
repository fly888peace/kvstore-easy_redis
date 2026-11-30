#ifndef __KVS_CRC_H__
#define __KVS_CRC_H__

#include <stddef.h>
#include <stdint.h>

// CRC-32 校验(IEEE 802.3, 与 zlib/zip 的 crc32 同参数)
//   多项式(反射): 0xEDB88320, 初值 0xFFFFFFFF, 结果异或 0xFFFFFFFF
//   标准校验值: crc32("123456789") == 0xCBF43926
//
// 用途: AOF 每条记录的完整性校验——载入时逐条比对, 不匹配即认为
//       文件被篡改/损坏, 停止回放(见 kvs_aof.c)
//
// 能力边界(诚实说明): CRC 能可靠检测"意外损坏"(位翻转/截断/误编辑),
//  也能拦住"改了内容没改校验"的随手篡改; 但它不是密码学签名,
//   攻击者可以改完数据再重算 CRC。防"蓄意伪造"需要 HMAC-SHA256 之类,
//   且密钥不能放在同一台机器上。本项目取 CRC 的"零依赖 + 实现简单"。

// 一次性计算 data[0..len) 的 CRC-32
uint32_t kvs_crc32(const void *data, size_t len);

// 增量计算: crc 传上一次的返回值(首次传 0), 分段拼出整体 CRC
// 满足 kvs_crc32(a, n) 分两段算与一次算结果相同(与 zlib crc32 链式用法一致)
uint32_t kvs_crc32_update(uint32_t crc, const void *data, size_t len);


#endif
