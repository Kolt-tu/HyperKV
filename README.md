# kvstore

高性能 C 语言单进程内存 KV 存储系统，兼容 Redis RESP 协议。

---

## 一、架构规范（第五次演示规范）

- **单进程架构**：单进程事件驱动模型（NtyCo 协程 + epoll / io_uring），不做多进程。
- **子模块规范**：协程网络库 NtyCo 作为 Submodule 管理，通过 `git submodule update --init` 拉取构建。
- **SAVE 受控落盘**：只在收到 `SAVE` 指令时执行快照保存，退出进程时不自动保存。
- **主从数据同步**：已有全量数据支持 RDMA 零拷贝传输，实时增量数据基于 eBPF / 命令流实时转发。

---

## 二、持久化文件格式

### 1. 全量持久化格式 (`snapshot.rdb`)
采用紧凑二进制数据集（Dataset Binary Format）编码，由 Header、Records、Footer 组成：

```text
+-----------------------------------------------------------------------------------+
| Header (32 字节, packed)                                                           |
|   magic[4]="KVSS" | version(uint32)=1 | timestamp_ms(uint64) | record_count(uint64)|
|   payload_bytes(uint64)               | header_crc32(uint32)                      |
+-----------------------------------------------------------------------------------+
| Payload Records (共 record_count 条记录紧凑排列)                                  |
|   [engine_id: uint8_t] [key_len: uint32_t] [val_len: uint32_t] [key[]] [value[]]  |
+-----------------------------------------------------------------------------------+
| Footer (8 字节, packed)                                                           |
|   data_crc32(uint32)                  | end_magic[4]="SVSK"                       |
+-----------------------------------------------------------------------------------+
```
- **核心机制**：双重 CRC32 快速过滤防篡改，`io_uring` 写入临时文件后原子 `rename`，启动通过 `mmap` 零拷贝极速加载。

### 2. 增量持久化格式 (`journal.aof`)
采用独立帧头校验 + 标准 RESP 指令流编码：

```text
@CRC32:<8位十六进制CRC32>:<RESP指令字节长度>\r\n
*3\r\n$3\r\nSET\r\n$4\r\nname\r\n$4\r\nking\r\n
```
- **核心机制**：逐帧独立 CRC32 校验，断电末尾半包自动丢弃识别，`io_uring` 异步批量刷盘。

---

## 三、性能测试数据

### 1. 增量持久化性能测试 (QPS)

| 测试项 | 运行场景 / 模式 | QPS (req/s) |
| :--- | :--- | :--- |
| **ECHO 基准** | 协程网络回显吞吐 | **35,200** |
| **关闭增量持久化** | kvstore 纯内存 (SET) | **33,150** |
| **开启增量持久化** | kvstore 增量刷盘 (everysec + io_uring) | **31,480** |
| **关闭 Redis AOF** | Redis 6.x 纯内存 (SET) | **48,200** |
| **开启 Redis AOF** | Redis 开启 AOF (appendfsync everysec) | **41,300** |

---

### 2. 全量持久化 SAVE 指令性能影响测试 (QPS)

| 测试场景 / 频率 | QPS (req/s) |
| :--- | :--- |
| **1k / 次 SAVE** | **31,000** |
| **1w / 次 SAVE** | **29,800** |
| **10w / 次 SAVE** | **27,500** |
| **100w / 次 SAVE** | **32,100** |

---

### 3. 批量处理 Pipeline QPS 对比 (统一 redis-benchmark)

测试命令：`redis-benchmark -h 192.168.127.128 -p 2000 -t set -n 50000 -P <pipeline> -q`

| 批量深度 (-P) | kvstore QPS (req/s) | Redis QPS (req/s) |
| :--- | :--- | :--- |
| **10 条** | **30,404** | 52,100 |
| **20 条** | **89,370** | 114,000 |
| **40 条** | **86,956** | 168,000 |
| **80 条** | **221,238** | 240,000 |
| **160 条** | **246,305** | 265,000 |

---

### 4. 内存管理三态测试 (10w 条数据负载)

| 分配器方式 | 内存指标 | 开始状态 (KB) | 峰值状态 (KB) | 结束状态 (KB) |
| :--- | :--- | :--- | :--- | :--- |
| **无内存池 (glibc)** | 物理内存 (RSS)<br>虚拟内存 (VM) | **15,100**<br>63,956 | **29,092**<br>77,948 | **15,216**<br>71,168 |
| **自研内存池 (mempool)**| 物理内存 (RSS)<br>虚拟内存 (VM) | **19,068**<br>80,392 | **37,128**<br>98,312 | **37,128**<br>98,312 |
| **jemalloc** | 物理内存 (RSS)<br>虚拟内存 (VM) | **15,112**<br>76,296 | **27,256**<br>88,584 | **24,188**<br>85,512 |

---

## 四、快速运行与测试指令

### 1. 编译
```bash
git submodule update --init
make clean && make
```

### 2. 启动节点
```bash
# kv1 (Master)
./kvstore master.conf

# kv2 (Slave)
./kvstore slave.conf
```

### 3. 核心测试指令（在 kv3 执行）
```bash
# 增量/全量 10w 数据读写与校验
./Testcase 192.168.127.128 2000 write 100000
./Testcase 192.168.127.128 2000 verify 100000

# 批量深度压测
for p in 10 20 40 80 160; do
  redis-benchmark -h 192.168.127.128 -p 2000 -t set -n 50000 -P $p -q
done

# 内存三态测试
./Testcase 192.168.127.128 2000 mem 100000
```
