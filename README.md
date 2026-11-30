# kvstore-easy_redis

用 C 实现一个 Redis 协议兼容的 KV 存储，重点在于把"网络模型 / 内存管理 / 存储引擎 / 持久化正确性"这几件事讲清楚。

仓库地址：<https://github.com/fly888peace/kvstore-easy_redis>

## 当前进度

- [x] 四种存储引擎：数组、红黑树、哈希、跳表
- [x] 分桶内存池（16B/32B/64B/128B/1KB）+ CRC-32
- [x] 配置文件（redis.conf 风格）+ 分级日志
- [ ] RESP2 协议与网络层
- [ ] AOF / RDB 持久化
- [ ] 主从同步
- [ ] RDMA / eBPF 同步通道

## 编译与运行

```bash
git clone https://github.com/fly888peace/kvstore-easy_redis.git
cd kvstore-easy_redis

make                 # 产出 kvstore
./kvstore            # 加载 ./kvstore.conf, 当前阶段只打印配置与引擎初始化结果
./kvstore -c kvstore.conf 9000   # 命令行覆盖端口
```

## 目录结构

```
kvstore-easy_redis/
├── kvstore.conf          # 默认配置(ip/端口/日志级别/持久化/主从)
├── Makefile
└── src/
    ├── kvstore.h         # 公共接口与编译期开关
    ├── kvstore.c         # main / 引擎生命周期
    ├── kvs_config.c/.h   # 配置解析
    ├── kvs_log.c/.h      # 分级日志
    ├── kvs_mempool.c/.h  # 分桶内存池
    ├── kvs_crc.c/.h      # CRC-32
    ├── kvs_array.c       # 数组引擎
    ├── kvs_rbtree.c      # 红黑树引擎
    ├── kvs_hash.c        # 哈希引擎
    └── kvs_skiptable.c   # 跳表引擎
```
