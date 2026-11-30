#ifndef __KVS_AOF_H__
#define __KVS_AOF_H__

// AOF(Append Only File) 持久化开关：1 启用，0 关闭
// 用 #ifndef 守卫，允许编译时 -DENABLE_AOF=0 覆盖
#ifndef ENABLE_AOF
#define ENABLE_AOF		1
#endif


#if ENABLE_AOF

// AOF 文件名
#define AOF_FILENAME		"kvstore.aof"


// AOF 文件格式(带 CRC 校验):
//
//   文件头(8B):  "KVAOF1\r\n"            魔数+版本, 用于识别新格式
//   每条记录:    [payload_len:4B][crc32:4B][payload: RESP 原文]
//
//   - crc32 覆盖"长度字段 + 载荷"(kvs_crc.c, 与 zlib 同参数): 改长度/改内容都会失配
//   - 载入时逐条校验, 失配即停止回放——被篡改/损坏的数据宁可不加载
//   - 仅支持 KVAOF1 帧格式; 非 KVAOF1 头的文件视为损坏/未知格式拒绝加载


// 初始化: 打开 aof 文件准备追加
// 新建/空文件补写 8B 文件头
// 返回 0 成功，-1 失败
int  kvs_aof_init(void);

// 关闭: flush + close
void kvs_aof_close(void);

// 追加一条命令: 封装成 [len][crc] 帧后一次 write 追加到 aof 文件
// 回放期间(aof_loading=1)会自动跳过，防止死循环
// 返回 0 成功，-1 失败
int  kvs_aof_append(const char *msg, int len);

// 启动时回放: 按文件头识别格式
//   KVAOF1 头: 逐帧读入 + CRC 校验 + 回放, 失配即停止(防篡改)
//   非 KVAOF1 头: 拒绝加载(防污染引擎)
// 文件不存在视为首次启动，直接返回 0
// 返回 0 成功，-1 失败
int  kvs_aof_load(void);

// 查询当前是否处于回放模式
// 返回 1 正在回放，0 正常运行
// 用途: kvs_protocol 里据此跳过无谓的 memcpy 备份
int  kvs_aof_is_loading(void);

// 手动触发 AOF 重写: 遍历当前数据集, 生成最简命令日志(带 CRC 帧), 原子替换旧 aof
// 单线程同步执行, 期间不处理新命令
// 返回 0 成功, -1 失败
int  kvs_aof_rewrite(void);


#endif

#endif
