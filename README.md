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
采用标准纯 RESP 指令流编码 + 文件尾部整文件 CRC32 校验：

```text
*3\r\n$3\r\nSET\r\n$4\r\nname\r\n$4\r\nking\r\n
*3\r\n$3\r\nSET\r\n$3\r\nage\r\n$2\r\n18\r\n
#CRC32:3b887f9d\r\n
```
- **核心机制**：整文件 CRC32 快速校验防篡改，`io_uring` 异步批量刷盘，启动通过 `mmap` 零拷贝极速加载回放。

---

## 三、性能测试数据

### 1. 主从同步性能测试

#### (1) 实时主从同步性能对比（单连接逐条，10w 条）
| 同步方式 | QPS |
| :--- | :--- |
| 关闭主从同步 | 5,908 |
| 开启主从同步 eBPF 转发 | 6,476 |
| 开启主从同步网络转发 | 7,406 |

![实时主从同步性能对比](readme_picture/实时主从同步性能对比.png)

#### (2) 已有数据全量同步传输速度（1 GB 传输）
| 传输方式 | 传输速度 |
| :--- | :--- |
| RDMA | 11.60 MB/s |
| sendfile | 44.40 MB/s |
| iperf3 | 101.1 MB/s (sender: 809 Mbits/sec) / 52.1 MB/s (receiver: 417 Mbits/sec) |

![RDMA 传输测试](readme_picture/RDMA.png)
![sendfile 传输测试](readme_picture/sendfile.png)
![iperf3 带宽测试](readme_picture/iperf3.png)

### 2. 增量持久化性能测试（单连接逐条，10w 条）
| 测试项 | QPS |
| :--- | :--- |
| ECHO | 5,333 |
| kvstore SET (关 AOF) | 5,451 |
| kvstore SET (开 AOF) | 2,574 |
| Redis 官方 SET (关 AOF) | 3,235 |
| Redis 官方 SET (开 AOF) | 2,905 |

![增量持久化测试](readme_picture/增量持久化测试.png)

**优化后开启 AOF 实测（移除阻塞 `reap_wait`，改为主循环统一批量异步提交 `io_uring`）**
| 测试项 | 数量 | 耗时 | QPS |
| :--- | :--- | :--- | :--- |
| kvstore SET (开 AOF，优化后) | 100,000 | 20,963.5 ms | 4,770 |

![优化后的开启AOF](readme_picture/优化后的开启AOF.png)

### 3. 全量持久化 SAVE 指令性能测试（单连接逐条）
| SAVE 频率 | QPS |
| :--- | :--- |
| 100w/次 SAVE | 5,158 |
| 10w/次 SAVE | 5,626 |
| 1w/次 SAVE | 5,244 |
| 1k/次 SAVE | 4,183 |

![全量持久化 SAVE 测试](readme_picture/全量save.png)

### 4. 批量处理 Pipeline QPS 对比 (redis-benchmark `-c 1 -n 100000`)
| 批量条数 | kvstore QPS | Redis QPS |
| :--- | :--- | :--- |
| 10 条 | 41,067.76 | 22,568.27 |
| 20 条 | 55,309.73 | 35,486.16 |
| 40 条 | 76,219.51 | 81,103.00 |
| 80 条 | 301,204.84 | 129,870.13 |
| 160 条 | 392,156.88 | 180,831.83 |

![批量处理 Pipeline 测试](readme_picture/批量测试.png)

### 5. 内存管理三态测试 (10w 条数据负载)

#### (1) 红黑树引擎 (rbtree)
| 分配器方式 | 内存指标 | 开始状态 (KB) | 峰值状态 (KB) | 结束状态 (KB) |
| :--- | :--- | :--- | :--- | :--- |
| 无内存池 (glibc) | 物理内存 (RSS)<br>虚拟内存 (VM) | 14,612<br>60,276 | 31,772<br>77,460 | 14,612<br>60,276 |
| 自研内存池 (mempool) | 物理内存 (RSS)<br>虚拟内存 (VM) | 18,572<br>64,496 | 36,524<br>82,416 | 18,572<br>64,496 |
| jemalloc | 物理内存 (RSS)<br>虚拟内存 (VM) | 14,612<br>60,400 | 28,340<br>74,224 | 14,476<br>60,400 |

#### (2) 哈希表引擎 (hash)
| 分配器方式 | 内存指标 | 开始状态 (KB) | 峰值状态 (KB) | 结束状态 (KB) |
| :--- | :--- | :--- | :--- | :--- |
| 无内存池 (glibc) | 物理内存 (RSS)<br>虚拟内存 (VM) | 14,624<br>60,276 | 28,616<br>74,336 | 14,736<br>67,612 |
| 自研内存池 (mempool) | 物理内存 (RSS)<br>虚拟内存 (VM) | 18,572<br>64,372 | 36,524<br>82,292 | 18,572<br>64,372 |
| jemalloc | 物理内存 (RSS)<br>虚拟内存 (VM) | 14,612<br>60,276 | 26,756<br>72,564 | 14,476<br>60,276 |

![内存管理三态测试](readme_picture/内存测试.png)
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
