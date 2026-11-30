# kvstore-easy_redis

一个用 C 实现的单线程事件驱动 KV 存储系统：**四种存储引擎** + **自研 1:1 协程网络层** + **io_uring 落盘 / mmap 加载的 AOF+RDB 双持久化** + **主从同步**，协议兼容 RESP2，`redis-cli` / `hiredis` / `redis-benchmark` 可直接连接。

仓库地址：<https://github.com/fly888peace/kvstore-easy_redis>

> 定位：轻量、可直接阅读的学习型项目。重点在"网络模型 / 内存管理 / 存储引擎 / 持久化正确性"这几件事的实现细节，代码里保留了充分的注释说明每处取舍的原因。

## 特性

- **四种存储引擎**：数组、红黑树、哈希、跳表，编译期宏开关；对外映射为 Redis 的 String/Hash/ZSet 类型（红黑树保留编译，无对外命令）
- **自研 1:1 协程网络层**：每连接一个协程，同步写法处理异步 IO；协程调度器基于 `ucontext` + `epoll`，不依赖任何第三方协程库，**也不 hook libc**（收发一律走显式 `kvs_co_*` 封装，阻塞点一目了然）
- **RESP2 协议**：支持 multibulk 与 inline 行式命令，`redis-cli`/`hiredis`/`redis-benchmark` 无改动直连
- **Redis 命令子集**：String(SET/GET/DEL/EXISTS/KEYS)、Hash(HSET/HGET/HDEL/HEXISTS/HGETALL)、ZSet(ZADD/ZSCORE/ZREM/ZCARD/ZRANGE)
- **分桶内存池**：16B/32B/64B/128B/1KB 五档桶复用优先 + 大块直配，减少小对象分配碎片
- **io_uring 落盘**：AOF 帧追加走单笔同步写（逐笔等完成保帧序），RDB dump 每条记录整块提交批量写、一次收割；全部显式偏移，不依赖 O_APPEND
- **mmap 加载**：AOF/RDB 启动恢复把整个文件只读映射进内存，指针遍历替代循环 read + 缓冲搬移
- **AOF 增量持久化**：写命令日志追加 + 启动回放，`REWRITE` 命令压缩日志；每条记录带 CRC32，载入逐条验证
- **RDB 全量快照**：`SAVE` 命令手动触发，二进制格式 + 引擎标识 + 每条记录 CRC32，`fsync` + `rename` 原子替换
- **配置文件**：ip / 端口 / 日志级别 / 主从模式 / 全量增量持久化开关，redis.conf 风格
- **主从同步（双通道）**：已有数据（**全量**）可选 **RDMA** 搬运，实时变更（**增量**）可选 **eBPF uprobe** 捕获转发；默认都是 TCP，从节点只读，单二进制 `--slave-of` 切换角色
- **粘包/半包处理**：单连接累积接收，一次 recv 处理多条指令，支持批量指令传输

## 快速开始

### 依赖

- Linux（内核 ≥ 5.2，持久化依赖 io_uring；eBPF 通道需要 ≥ 5.8 以支持 ringbuf）
- gcc、make
- liburing 开发包：`sudo apt install liburing-dev`
- 可选 - RDMA 全量同步（`make RDMA=1`）：`sudo apt install rdma-core libibverbs-dev librdmacm-dev ibverbs-utils perftest`
- 可选 - eBPF 实时同步：`sudo apt install clang llvm libelf-dev zlib1g-dev linux-headers-$(uname -r)`，另需 libbpf-bootstrap 源码
- 可选 - `libhiredis-dev`（hiredis 客户端测试）、`libjemalloc-dev`（内存对比测试）

### 编译

```bash
git clone https://github.com/fly888peace/kvstore-easy_redis.git
cd kvstore-easy_redis

make                 # 默认构建: 引擎 + 协程网络层 + 持久化 + TCP 主从 + 全部测试工具
make RDMA=1          # 追加 RDMA 全量同步通道(需要 rdma-core)

# eBPF 探针与 agent 是独立构建, 需要 libbpf-bootstrap 源码路径
make bpf LIBBPF_BOOTSTRAP=/path/to/libbpf-bootstrap   # 产出 bpf/kvwrite
```

`make` 不会因为缺少 RDMA / eBPF 依赖而失败：RDMA 默认关闭（`ENABLE_RDMA=0`），eBPF 完全不参与主 Makefile。

### 运行

```bash
./kvstore                    # 默认加载 ./kvstore.conf, 监听 0.0.0.0:8000
./kvstore 8000               # 命令行覆盖端口(其余仍走配置文件)
./kvstore -c /path/to.conf   # 指定配置文件

# 任何 Redis 客户端直连
redis-cli -p 8000 SET k1 a
redis-cli -p 8000 GET k1
redis-cli -p 8000 HSET h1 f1 v1
redis-cli -p 8000 ZADD z1 1 m
```

## 配置文件

默认文件 `kvstore.conf`（redis.conf 风格：指令 + 空格分隔参数，`#` 注释）：

| 指令 | 默认 | 说明 |
|------|------|------|
| `ip` | `0.0.0.0` | 监听地址（两台主机主从部署时可设为内网 IP） |
| `port` | `8000` | 监听端口 |
| `loglevel` | `info` | 日志级别：`debug`/`info`/`warn`/`error`/`quiet` |
| `rdb-enabled` | `yes` | 全量持久化（RDB）独立开关 |
| `aof-enabled` | `yes` | 增量持久化（AOF）独立开关 |
| `slaveof <ip> <port>` | 无 | 从节点模式：连主节点地址（缺省即主节点） |
| `sync-mode` | `tcp` | **全量**通道：`tcp`（基线） / `rdma`（RDMA 搬运已有数据，需 `make RDMA=1`） |
| `rdma-port` | `8001` | RDMA 全量同步监听端口（与 KV 服务端口分开；两端须一致） |
| `realtime-mode` | `tcp` | **实时**通道：`tcp`（进程内直接转发） / `ebpf`（uprobe 捕获 + agent 转发） |

**优先级**：命令行参数 > 配置文件 > 代码默认值。`./kvstore 8000 --slave-of 1.2.3.4 8000` 会覆盖配置文件的 port 与 slaveof。

**全量/增量持久化功能独立**：`rdb-enabled` 与 `aof-enabled` 是两个独立开关（叠加在编译宏之上）。关 AOF 只影响增量日志，SAVE 快照与主从转发不受影响；关 RDB 只影响快照与启动加载。

## 持久化

### 启动恢复顺序

```
引擎创建 → load RDB(全量, 恢复到 SAVE 时刻) → load AOF(增量, 补 SAVE 之后的新命令) → 监听端口
```

RDB 在前、AOF 在后：先有全量底座，再补增量，避免仅靠 AOF 从头回放所有历史命令。从节点跳过本机加载，数据靠主节点全量同步恢复。

### AOF（增量，命令日志）

- 文件 `kvstore.aof`，以显式偏移追加写命令的**帧化 RESP 报文**（仅 SET/DEL/HSET/HDEL/ZADD/ZREM，读命令与错误响应不落盘）
- **每条记录带 CRC32**：文件头 8B 魔数 `KVAOF1\r\n`，之后每条记录为 `[payload_len:4B][crc32:4B][RESP 原文]` 的二进制帧；CRC 覆盖"长度字段 + 载荷"
- 启动时 mmap 整个文件，逐帧校验后回放；任一条失配（篡改/损坏/截断）立即停止回放，随后 `ftruncate` 截掉坏尾巴再续写 —— 否则新帧会追加在坏帧之后，下次加载仍停在同一处
- **整帧一次 io_uring 写**：写一半断电只会产生尾部截断帧，会被长度/CRC 发现，不会产生"看起来合法"的半条数据
- CRC32 与 zlib/zip 同参数（`crc32("123456789") == 0xCBF43926`），自研查表实现，零外部依赖
- `REWRITE` 命令：遍历引擎生成最简命令日志，`fsync` + `rename` 原子替换

### RDB（全量，数据快照）

- 文件 `kvstore.rdb`，`SAVE` 命令手动触发
- 格式：8B 魔数 `KVRDB2\r\n`，每条记录 `[engine:1B][klen:4B][key][vlen:4B][value][crc32:4B]`；`engine` 标识归属引擎（0=array 1=rbtree 2=hash 3=skiplist）
- **每条记录带 CRC32**：覆盖自 `engine` 起至 `value` 末字节；载入逐条验证，失配即停止加载。v1（`KVRDB1`）无校验，升级后旧快照会拒载
- hash/zset 的 key 是组合键（`key\x1ffield`），load 时按引擎直接 `kvs_xxx_set` 恢复
- 落盘走 io_uring 批量写 + 一次收割 + `fsync`，`rename` 原子替换

### 格式设计取舍

1. **引擎标识用单字节**：4 个引擎足够区分，load 时是 `switch(engine)` 的密集分支，单字节可直接当整数路由，紧凑也利于 mmap 后顺序扫描。
2. **长度前缀自描述（klen/vlen）**：key/value 二进制安全（可能含 `\0`、`\r\n`），无法用分隔符定界；4B 长度前缀让解析器无需扫描内容即可跳过整条记录，配合 mmap 实现零拷贝解析。
3. **组合键复用引擎接口**：引擎只存扁平 key→value，不感知 field/member；`key\x1ffield` 把"哈希表的域"编码进引擎 key，让 RDB dump 走引擎 foreach、load 直接 set，快照层零新增逻辑。
4. **临时文件 + fsync + rename**：任何时刻 `kvstore.rdb` 要么是完整旧版、要么是完整新版，不存在写了一半的中间态。
5. **两层防护**：rename 是"整文件"层防线，逐条 CRC 是"单条记录"层防线（文件整体在、但某条被改过/字节错位时能定位并拒载）。
6. **8 字节魔数文件头**：野文件改名、介质错放、旧格式残留都可能被当成快照解析；魔数让 load 先验明正身，失败模式从"静默收垃圾"变"大声拒绝"，版本号也是格式升级的分流口。

## 主从同步

```bash
# 主节点: 正常启动, 可读可写
./kvstore 8000

# 从节点: 加 --slave-of 参数, 只读, 数据实时同步
./kvstore 8001 --slave-of 127.0.0.1 8000
```

- **全量同步**：从节点连接后发 `*1\r\n$4\r\nSYNC\r\n`，主节点遍历引擎序列化为 SET/HSET/ZADD 命令流推送，以 `+SYNC_DONE\r\n` 标记结束
- **增量同步**：主节点每条写命令成功后实时转发给所有从节点（与 AOF 追加复用同一份报文备份）
- **从节点只读**：客户端写命令返回 `-ERR READONLY`；主节点同步来的命令正常执行
- **转发不阻塞客户端**：增量转发只入队，由唯一的写协程广播；队列超限（64MB）即断开从节点触发重同步，不让内存无限增长
- 从节点不落盘，重启后重新全量同步

### 双通道：已有数据走 RDMA，实时变更走 eBPF（均为可选）

| 通道 | 承载 | 实现 | 关掉时 |
|------|------|------|--------|
| RDMA 数据面 | 已有数据（全量） | `src/kvs_rdma.c` | 退回 TCP `handle_sync` |
| eBPF + agent | 实时变更（增量） | `bpf/kvwrite.bpf.c` + `bpf/kvwrite.c` | 退回进程内转发 |
| TCP 控制面 | SYNC 握手、兜底、对比基线 | 始终保留 | — |

#### RDMA 全量（`sync-mode rdma`，`make RDMA=1`）

从节点上线时 TCP 上的 `SYNC` 只是**触发器**；主节点收到后进入 RDMA 监听（`rdma-port`），把引擎序列化成 RESP 命令流按 4MB 分片推给从节点。

分片格式：每片 = `[hdr:24B][payload]`，`hdr` 带 `magic/seq/total/len/crc32/flags`，最后一片置 `KVS_RDMA_FLAG_LAST`。从节点逐片校验三重：魔数（防版本/字节序错位）+ `seq` 连续性（防丢片乱序）+ CRC32。

工程上补了三个关键点：

1. **credit 背压**：不等 CQE 就复用发送缓冲会让在途数据被下一片覆盖；这里用在途计数轮转 slot，达到上限必须先收一个 CQE
2. **结束标记**：用 `flags.LAST` + `seq` 连续性判定完整，不靠对端断开
3. **CM 等待带超时**：`rdma_get_cm_event` 是阻塞的，而主节点是单线程协程；用 `poll` 加 30s 超时，超时即降级 TCP

**降级是双向的**：主节点 RDMA 失败退回 TCP dump；从节点 RDMA 失败重试 `KVS_RDMA_CONNECT_RETRY` 次后退回 TCP。宁可慢，不能丢同步。

#### eBPF 实时（`realtime-mode ebpf`）

```
kvstore(master) --uprobe--> [内核 BPF 程序] --ringbuf--> bpf/kvwrite(agent) --> kvstore(slave)
```

**挂点选在 `kvs_write_notify(msg, len)`**：这个函数的语义就是"数据变更通知点"——进去 = 一条写命令已执行成功、确定要落盘/同步，参数即原始 RESP 报文。

> **为什么不用 socket filter 抓端口**：抓到的是"客户端发来的请求"，不等于"已发生的变更"。被 `READONLY` 拒绝的、被 `SYNCING` 拒绝的、`DEL` 删 0 个的、协议错误的，全都会被当成变更同步给从库，主从当场分叉。

- 内核侧：`bpf_probe_read_user` 读报文（必须带 `_user` 后缀）、`bpf_ringbuf_reserve` 提交、**reserve 失败必须计数**（静默丢弃 = 主从悄悄分叉）
- 用户态 agent：`bpf_program__attach_uprobe_opts` 挂到任意进程（含后续启动的），周期打印 `captured/lost/truncated/forwarded/gaps`
- 从节点侧：agent 连上后先发 `SYNCSTREAM` 握手，网络层识别后把 fd 交给 `kvs_slave_handle_stream`，其上的命令视同"主节点同步来的"放行

**三个必须注意的坑**：

1. **回环放大**：uprobe 按二进制 inode 挂载，会挂到所有映射该二进制的进程。主/从是同一个二进制时，从节点执行同步来的命令又触发通知点 → 无限循环。修复：协议层判断"当前正执行同步命令"时不进通知点
2. **握手粘包**：agent 发完握手立刻发数据，两次 `send` 常被合并成一次 `recv`。网络层识别握手后若直接 `return`，同批剩余字节就丢了。修复：剩余字节作为 `init/init_len` 传进同步流继续解析
3. **握手报文长度**：`SYNCSTREAM` 是 10 个字符，长度写错会让 RESP 长度解析与实际错位，握手永远识别不了

#### 双机部署（含软 RDMA 设备）

```bash
sudo apt install -y rdma-core libibverbs-dev librdmacm-dev ibverbs-utils
echo "* soft memlock unlimited" | sudo tee -a /etc/security/limits.conf   # 注册 MR 要锁内存
echo "* hard memlock unlimited" | sudo tee -a /etc/security/limits.conf
sudo modprobe siw
sudo rdma link add siw0 type siw netdev <两台互通的网卡名>   # 必须有 IPv4
ibv_devices                                                   # 能看到 siw0 即可
```

> `siw` 是内核里的软件 iWARP（底层仍是 TCP），验证的是**正确性不是性能**；性能对比必须注明"siw 模拟"。
> 本机回环注意：`siw0` 绑在真实网卡上时连 `127.0.0.1` 会 `rdma_resolve_addr failed`，单机测试也要用真实网卡 IP。

```bash
# 主机A(master): sync-mode rdma + realtime-mode ebpf
./kvstore -c test/conf/master_rdma.conf
./test_10w 127.0.0.1 8000 insert 50000

# 主机B(slave)
./kvstore -c test/conf/slave_rdma.conf --slave-of <A的内网IP> 8000

# 主机A(agent, 只有实时通道用 ebpf 时才需要)
sudo ./bpf/kvwrite /绝对路径/kvstore <B的内网IP> 8002

# 验证(跨机)
./test_rdma <A_IP> 8000 <B_IP> 8002 verify 50000
./test_ebpf <A_IP> 8000 <B_IP> 8002 verify 15000
```

### 两台主机部署（TCP 基线）

```bash
./kvstore 8000                              # 主机 A: 监听内网 IP
./kvstore 8001 --slave-of <A的内网IP> 8000   # 主机 B: 从节点

redis-cli -h <A的IP> -p 8000 SET k v
redis-cli -h <B的IP> -p 8001 GET k
```

两台主机需网络互通、端口开放（防火墙放行 8000/8001）。

## 测试

测试全部是**手动驱动的 C 单元测试**：服务进程由人手动启停（`./kvstore ...`），测试程序只做数据装载/校验并打印下一步手动命令，不依赖 shell 脚本。

| 用例 | 命令 | 验证什么 |
|------|------|----------|
| 功能回归 | `./test_function <ip> <port>` | String/Hash/ZSet CRUD + 特殊字符 + 大 value + KEYS + 未知命令（66 用例） |
| 压测 | `./test_bench <ip> <port> 4 10000` | 多连接吞吐与稳定性 |
| hiredis 兼容 | `./test_hiredis <ip> <port>` | hiredis 客户端 CRUD + 特殊字符 + pipeline（14 断言） |
| RDB 10w 恢复 | `./test_rdb <ip> <port> prepare\|verify 100000` | 插 10w → SAVE → 宕机 → 重启 mmap 加载 → 校验一致 |
| AOF 10w 恢复 | `./test_aof <ip> <port> prepare\|verify 100000` | 插 10w → 宕机 → 重启逐帧 CRC 回放 → 校验一致 |
| 主从 5w+5w | `./test_slave <mip> <mport> <sip> <sport> wait-sync\|verify <n>` | 全量 + 增量后双侧一致 |
| 内存 churn | `./test_mem <pid> 30000 5` | (插→删)×5 轮，三分配器 VmRSS/VmSize 与复用差判泄漏 |
| RDMA 全量 | `./test_rdma <mip> <mport> <sip> <sport> verify 50000` | 已有数据经 RDMA 分片搬运，双侧一致 |
| eBPF 实时 | `./test_ebpf <mip> <mport> <sip> <sport> verify 15000` | 全量 TCP + 增量经 uprobe/ringbuf/agent 转发，双侧一致 |

### 本次实测记录（迁移到自研协程层之后）

环境：WSL2 Ubuntu 22.04 / gcc 11.4 / liburing 2.1 / 单机，服务端与客户端同机。

| 用例 | 规模 | 结果 |
|---|---|---|
| 编译（默认配置，无 RDMA） | 16 个源文件 + 10 个测试程序 | 0 error / 0 warning |
| `test_function` | 66 用例 | **66 PASS / 0 FAIL** |
| `test_10w` insert + verify | 5000 条 HSET（BATCH pipeline） | CONSISTENT 5000/5000，1022 ops/s |
| `test_bench` | 2 线程 × 300 轮 = 1200 请求（AOF 开） | 2/2 线程成功，QPS 941 |
| `test_mem` | 2000 条 × 2 轮 churn | rc=0，峰值无累积 |
| `test_aof`（prepare → kill -9 → 重启 → verify） | 3000 条 | `AOF load: 3000 entries replayed`，CONSISTENT 3000/3000 |
| `test_rdb`（prepare+SAVE → kill -9 → 重启 → verify） | 3000 条 | `RDB load: 3000 keys restored`，CONSISTENT 3000/3000 |
| `test_slave`（全量 3000 + 增量 1000） | 4000 条 | master/slave 双侧 CONSISTENT 4000/4000 |

### 本次未验证的部分

以下路径**没有在本次迁移后实际运行过**，相关描述来自迁移前的实现，请自行确认：

- **`make RDMA=1` 的编译与双机运行**：当前环境没有 `rdma-core`（libibverbs / librdmacm），RDMA 全量同步通道未编译、未联调
- **eBPF 实时同步通道**：依赖 clang / llvm / libbpf-bootstrap，未构建、未运行
- **`test_hiredis`**：缺少 `libhiredis-dev`，未编译未运行
- **`redis-benchmark` 相关数据**：未安装 redis-tools，性能一节的数据未复测
- **万级 / 十万级规模**：本次只跑到 3000~5000 条，10w 级 AOF/RDB 恢复与 5w+5w 主从同步未重跑
- **跨机部署**：全部在同机回环完成，两台主机的主从部署未验证
- **多分配器对比**：只构建了默认（分桶内存池），`MEMPOOL=0` / `MALLOC=jemalloc` 两份二进制及其内存数据未复测

## 性能

> 以下数字来自**迁移到自研协程层之前**的实现在同一台开发机上的测量，本次迁移后未复测（只做了功能与一致性回归）。请把它们当作量级参考，复现需自行测量。

### 吞吐（redis-benchmark，`-n 100000 -c 50`）

| 命令 | QPS | 说明 |
|------|-----|------|
| SET | ~880 rps | 写命令逐帧 AOF 落盘（io_uring 同步写）是瓶颈 |
| GET | ~11000 rps | 纯内存读，协程调度开销 |

### AOF 开关对比（`-c 1 -P 1 -n 10000`）

| 场景 | QPS | p50 |
|---|---|---|
| PING（纯内存基线） | 1850 | 0.391 ms |
| SET，AOF 关 | 1721 | 0.471 ms |
| SET，AOF 开（每帧同步落盘） | 607 | 1.479 ms |

开 AOF 后 QPS 掉约 65%：每帧都要等 io_uring 完成，换取更强的崩溃一致性。

### RDB SAVE 矩阵（`perf_rdb.conf`）

| 每次 SAVE 覆盖 | 耗时 | SAVE 吞吐 | rdb 大小 |
|---|---|---|---|
| 1k | 0.048 s | 20757 条/s | 34 KB |
| 1w | 0.427 s | 23420 条/s | 340 KB |
| 10w | 3.789 s | 26393 条/s | 3.4 MB |
| 100w | 40.640 s | 24606 条/s | 34 MB |

SAVE 吞吐恒定约 2.5w 条/秒、随条数线性、无退化；每条 34B（含 4B CRC）。

### pipeline 对比（`-c 1 -n 20000 -t set`）

| `-P` | 1 | 10 | 20 | 40 | 80 | 160 |
|---|---|---|---|---|---|---|
| kvstore | 1683 | 13850 | 20661 | 26631 | 30488 | 31746 |

随 `-P` 单调上升（约 19×），高 `-P` 趋平台：单线程协程 + 每条消息一次 send。

### 内存三配置（无内存池 / 内存池 / jemalloc）

`./test_mem <pid> 30000 5` 做多轮 churn：`开始 → (插 → 删)×5 轮 → 结束`，采 VmRSS/VmSize 峰值与删后值，并生成 `mem_report.html`。

| 配置 | 开始/首插峰值/删后/重插峰值/结束 (kB) | 归还差 | 复用差 |
|------|--------------------------------------|--------|--------|
| 无内存池（glibc malloc） | 780 / 11036 / 11300 / 11300 / 11300 | −264 | +264 |
| 内存池（五档桶） | 4056 / 14468 / 14468 / 14468 / 14468 | 0 | 0 |
| jemalloc | 3852 / 10496 / 4672 / 10476 / 10476 | +5824 | −20 |

- **归还差**（首插峰值−删后）反映"删掉的内存还给 OS 没有"：内存池和 glibc 都 ≈0（块进了 free_list/tcache 复用），jemalloc 主动 decay 还了 5.8MB
- **复用差**（重插峰值−首插峰值）才是"有没有泄漏"的判据：三配置均 ≤10%

构建三配置：`make`（内存池）、`make MEMPOOL=0`（无内存池）、`make MALLOC=jemalloc`（jemalloc），产出 `kvstore`/`kvstore_nomem`/`kvstore_jemalloc`。**换配置必须 `make clean`**：make 只看时间戳，不 clean 时旧 `.o` 会链接出"名不对芯"的二进制。

## 目录结构

```
kvstore-easy_redis/
├── kvstore.conf              # 默认配置文件
├── Makefile                  # 构建 + 内存三配置开关 + RDMA 可选开关 + 各测试目标
├── src/
│   ├── kvstore.h             # 宏开关、引擎结构、公共接口
│   ├── kvstore.c             # main(配置解析)、命令执行管线、引擎生命周期
│   ├── kvs_coro.c/.h         # 自研协程运行时(ucontext + epoll + 协程式 socket 封装)
│   ├── kvs_net.c             # 网络层: 每连接一协程, 粘包/半包处理, SYNC 握手识别
│   ├── kvs_config.c/.h       # 配置文件解析(redis.conf 风格)
│   ├── kvs_log.c/.h          # 分级日志系统
│   ├── kvs_resp.c/.h         # RESP2 协议层
│   ├── kvs_array.c           # 数组引擎(String)
│   ├── kvs_rbtree.c          # 红黑树引擎(保留编译)
│   ├── kvs_hash.c            # 哈希引擎(Hash)
│   ├── kvs_skiptable.c       # 跳表引擎(ZSet)
│   ├── kvs_mempool.c         # 分桶内存池
│   ├── kvs_disk.c/.h         # 统一磁盘 IO 层(io_uring 落盘 + mmap 加载)
│   ├── kvs_crc.c/.h          # CRC-32 查表实现
│   ├── kvs_aof.c             # AOF 持久化(帧格式 + CRC, mmap 回放)
│   ├── kvs_rdb.c             # RDB 持久化(逐条 CRC32; io_uring 批量写 + mmap 加载)
│   ├── kvs_slave.c/.h        # 主从同步(TCP 全量/增量 + 通道分流 + 死连接回收)
│   └── kvs_rdma.c/.h         # RDMA 全量同步通道(rdmacm + 分片 + credit 背压)
├── bpf/                      # eBPF 实时同步(独立构建)
│   ├── Makefile              # 需要 LIBBPF_BOOTSTRAP 指定 libbpf-bootstrap 路径
│   ├── kvwrite.bpf.c         # 内核侧: uprobe 挂 kvs_write_notify, ringbuf 送变更
│   ├── kvwrite.h             # 内核/用户态共用事件与统计结构
│   └── kvwrite.c             # 用户态 agent: 读 ringbuf → 转发从节点 + 丢件告警
└── test/
    ├── test_common.h         # 测试公共工具(网络/RESP 流水线/手动步骤提示)
    ├── test_function.c       # 功能测试(66 用例)
    ├── test_bench.c          # 多线程压测
    ├── test_10w.c            # 万级插入/校验/删除工具
    ├── test_hiredis.c        # hiredis 客户端兼容测试
    ├── test_rdb.c            # RDB 恢复
    ├── test_aof.c            # AOF 恢复
    ├── test_slave.c          # 主从同步
    ├── test_mem.c            # 内存 churn + 生成 mem_report.html
    ├── test_rdma.c           # RDMA 全量同步
    ├── test_ebpf.c           # eBPF 实时同步
    └── conf/                 # 各种服务端配置(持久化/内存/性能/主从)
```

## 设计亮点

- **网络-业务解耦**：`msg_handler` 函数指针 + rbuffer/wbuffer，协议层与网络层零耦合
- **协程不 hook libc**：所有可能阻塞的调用都是显式 `kvs_co_recv/kvs_co_send/kvs_co_read/kvs_co_accept`，阻塞点可搜索、可审查；同一 fd 支持多个等待者，不会出现"第二个等待者注册失败"
- **统一磁盘 IO 层**：AOF/RDB 落盘全走 io_uring，加载全走 mmap；所有写显式偏移，不依赖 O_APPEND
- **统一序列化底座**：`resp_dump_engines` 遍历三引擎输出 RESP 命令流，被 AOF rewrite、主从全量同步两处复用
- **只读闸门**：全局 `executing` 标志区分"客户端直连"与"主节点同步"，单线程协程模型下同步执行段天然原子，无需加锁
- **内存池归属追踪**：每块 8 字节 header 记录归属桶，释放时按归属归还或 free，业务层无感知
- **RESP 半包统一**：`resp_message_length` 按长度跳内容定界，网络层接收、AOF 回放、从节点同步三处复用同一套逻辑

## 已知限制

- 单线程架构，`SAVE`/`REWRITE` 为同步阻塞操作，期间不处理新请求
- 单条消息须小于 `KV_BUFFER_SIZE`（64KB）
- array 引擎受 1024 key 上限约束，写满后 `SET` 返回 `-ERR cache full`（万级数据用 hash/zset 承载）
- hash/zset 组合键以 `\x1f` 为分隔符，业务 key 若含 `\x1f` 会错位
- `ZRANGE` 按 member 字典序返回，非 Redis 的 score 序
- rbtree 引擎保留编译但无对外命令
- 从节点断线后不做 offset 断点续传，重连即重新全量同步；不支持故障转移
- AOF 逐帧同步写保证崩溃一致性，代价是写吞吐受限；高吞吐写可考虑批量化 + 定期 fsync
- pipeline 吞吐随 `-P` 上升但规模小于 Redis（单线程 + 每条消息一次 send）
- RDMA 通道仅实现 SEND/RECV；`RDMA_WRITE_WITH_IMM` 单边写入（真零拷贝）是下一步升级项
- eBPF agent 必须跑在主节点机器上；agent 重启后只转发新变更，中断期间的变更需重新全量同步补齐
- 软 RDMA（`siw`）只验正确性不验性能

## 设计问答

1. 为什么做这个项目，使用场景在哪里？
2. 1:1 协程模型相比 reactor/proactor 的取舍是什么？持久化为什么选 io_uring 落盘 + mmap 加载？
3. 多线程化要改哪些地方？（引擎锁、AOF 串行化、主从转发队列）
4. RESP 协议相比自定义长度前缀协议，在安全性/兼容性上各有什么优劣？
5. 四种 KV 引擎各自的使用场景与性能差异？
6. RDB 的完整性防护为什么是"rename 原子性 + 逐条 CRC"两层？分别防什么？
7. 无内存池/内存池/jemalloc 三者的内存占用与适用场景差异？
8. 主从同步为什么拆成两条通道？全量走 RDMA、实时走 eBPF 各自的理由？
9. eBPF 为什么不用 socket filter 抓端口，而挂 uprobe？捕获到的语义差别在哪？
10. uprobe 挂在二进制上有哪三个坑（回环放大 / 握手粘包 / 报文长度）？分别怎么修的？
11. RDMA 的 credit 背压解决什么问题？
12. 内存泄漏怎么判？"还给 OS"和"块被重新利用"哪个才是判据？
