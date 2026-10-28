# kvstore 全模块解耦自动化：网络调试助手（NetAssist）全手动交互演示指南

> **设计重构宗旨**：
> 彻底废除“黑盒脚本一键跑完”的 demo 感。所有核心流程（全量持久化、四大引擎测试、跨机主从同步、三态内存测量）均已**细粒度拆解解耦**，支持：
> 1. **客户端单步灌入/校验** 与 **网络助手随时手动抽检** 深度结合；
> 2. **关键动作（如 SAVE、DBSIZE、指纹比对、内存基准）100% 由网络助手亲手发送**，亲眼目睹服务端终端底层日志联动！

---

## 1. 网络调试助手（NetAssist）连接配置

双击打开 Windows 桌面上的 `C:\Users\17446\Desktop\NetAssist.exe`：

```mermaid
flowchart TD
    NA["Windows 桌面\nNetAssist.exe"]
    M["kv1 (Master: 192.168.127.128:2000)\n底层输出 io_uring 落盘与协程调度日志"]
    S["kv2 (Slave: 192.168.127.129:2001)\n底层输出全量接收与增量回放日志"]

    NA -->|"连接 Master 发送指令\nSAVE / DBSIZE / DEBUG DIGEST"| M
    NA -->|"连接 Slave 验证读取\nDBSIZE / GET / DEBUG DIGEST"| S
```

### 1.1 关键配置项
* **协议类型**：`TCP Client`（TCP 客户端）
* **远程主机**：
  * 连接主机：`192.168.127.128`，端口 `2000`
  * 连接从机：`192.168.127.129`，端口 `2001`
* **字符编码**：发送与接收均选择 **`ASCII`**
* **必须勾选**：**【自动发送附加位】** 或 **【发送新行】/【追加 \r\n】**
* 点击 **【连接】** 即可开始手动交互。

---

## 2. 演示一：全量持久化（RDB）10w 纯手动执行落盘

> **已彻底解耦**：不再使用自动发送 SAVE 的模式，而是让数据先停留在内存，由你在网络助手中亲手发 SAVE！

```mermaid
sequenceDiagram
    autonumber
    actor User as 测试者 / 评审人
    participant NetAssist as 网络调试助手 (Windows)
    participant Client as kv3 (Client 测试机)
    participant Master as kv1 (Master 服务端)

    User->>Client: 运行 ./Testcase ... snap_insert 100000
    Client->>Master: 高速灌入 10w 条数据 (不触发保存)
    Client-->>User: 提示: 10w 条数据已在内存，等待手动 SAVE
    User->>NetAssist: 发送 DBSIZE
    NetAssist->>Master: DBSIZE
    Master-->>NetAssist: 返回 :100000 (确认数据已全在内存)
    User->>NetAssist: 发送 SAVE
    NetAssist->>Master: SAVE
    Note over Master: 触发 io_uring 异步落盘<br/>计算并注入 CRC32 数据集校验码
    Master-->>NetAssist: 返回 +OK
    Note over Master: 终端实时打出 io_uring 落盘日志
    User->>Master: pkill -9 模拟断电崩溃 -> 重新拉起服务端
    Note over Master: 启动瞬间通过 mmap 零拷贝冷加载并核对 CRC32
    User->>NetAssist: 发送 DBSIZE
    Master-->>NetAssist: 返回 :100000 (完美恢复)
    User->>Client: 运行 ./Testcase ... snap_verify 100000
    Client-->>User: 10w 条数据逐条比对 100% PASS
```

### 实操步骤：
1. **启动 Master**（终端 1 `kv1`）：
   ```bash
   rm -f snapshot.rdb journal.aof
   ./kvstore master.conf
   ```
2. **在 `kv3` 客户端单步灌入 10w 数据**（终端 3 `kv3`）：
   ```bash
   ./Testcase 192.168.127.128 2000 snap_insert 100000
   ```
   *(终端输出：`数据灌入完成 (请在网络助手手动发送 SAVE) | 100000 | ... | 等待手动 SAVE`)*

3. **在网络助手中手动抽查并落盘**：
   * 发送 `DBSIZE` -> 收到 **`:100000`**；
   * 发送 **`SAVE`** -> 收到 **`+OK`**；
   * 同时看 `kv1` 终端刷出日志：
     ```text
     [INFO ] snapshot saved to snapshot.rdb (format=dataset, records=100000, bytes=..., crc32=0x..., flush=io_uring) in 271 ms
     ```
4. **模拟宕机并冷重启**（终端 1 `kv1`）：
   ```bash
   pkill -9 kvstore
   ./kvstore master.conf
   ```
   *(观察日志瞬间通过 mmap 映射文件并校验 CRC32 成功)*
5. **网络助手抽查 + 客户端 10w 全量比对**：
   * 网络助手发送 `DBSIZE` -> 收到 **`:100000`**；
   * 客户端 `kv3` 运行 `./Testcase 192.168.127.128 2000 snap_verify 100000` -> **100% PASS**！

---

## 3. 演示二：四大引擎单步解耦与网络助手抽检

> **已彻底解耦**：不再把 SET/GET/MOD/EXIST/DEL 一口气全跑完，所有单步操作均独立开放！

### 3.1 客户端细粒度单步指令集（在 `kv3` 上执行）

| 引擎分类 | 单步插入数据 | 单步读取校验 | 单步修改数据 | 单步检查存在 | 单步删除数据 |
|---|---|---|---|---|---|
| **数组引擎** | `./Testcase <ip> <port> set 20000` | `... get 20000` | `... mod 20000` | `... exist 20000` | `... del 20000` |
| **红黑树引擎** | `./Testcase <ip> <port> rset 20000`| `... rget 20000`| `... rmod 20000`| `... rexist 20000`| `... rdel 20000`|
| **哈希表引擎** | `./Testcase <ip> <port> hset 20000`| `... hget 20000`| `... hmod 20000`| `... hexist 20000`| `... hdel 20000`|
| **跳表引擎** | `./Testcase <ip> <port> sset 20000`| `... sget 20000`| `... smod 20000`| `... sexist 20000`| `... sdel 20000`|

### 3.2 典型演示配合示范（以 Hash 引擎为例）：
1. 在 `kv3` 执行插入：`./Testcase 192.168.127.128 2000 hset 20000`
2. 切到网络助手抽检：
   * 发送 `DBSIZE` -> 返回 `:20000`
   * 发送 `HGET hash_key0` -> 返回 `$8\r\nval_init\r\n`
   * 手动发送 `HMOD hash_key0 manual_value` -> 返回 `+OK`
   * 发送 `HGET hash_key0` -> 返回 `$12\r\nmanual_value\r\n`
3. 在 `kv3` 执行删除：`./Testcase 192.168.127.128 2000 hdel 20000`
4. 切到网络助手抽检：
   * 发送 `DBSIZE` -> 亲眼看到数据变为 `:0`！

---

## 4. 演示三：跨物理机 10w 主从同步手动交互全流程

```mermaid
sequenceDiagram
    autonumber
    actor User as 测试者 / 评审人
    participant NetAssist as 网络调试助手 (Windows)
    participant Client as kv3 (Client)
    participant Master as kv1 (Master: 2000)
    participant Slave as kv2 (Slave: 2001)

    User->>Master: 启动 Master (端口 2000, 复制端口 2050)
    User->>Client: 写入第一批 5w 条数据 (repl_write1 50000)
    Client->>Master: 写入 Key0 ~ Key49999
    User->>NetAssist: 连 Master 发送 DBSIZE
    Master-->>NetAssist: 返回 :50000
    User->>Slave: 启动 Slave (slave.conf)
    Note over Slave,Master: 自动握手连接 kv1:2050<br/>拉取全量快照并通过 mmap 加载
    User->>NetAssist: 连 Slave 发送 DBSIZE
    Slave-->>NetAssist: 返回 :50000 (全量快照同步成功！)
    User->>Client: 追加写入第二批 5w 条数据 (repl_write2 50000)
    Client->>Master: 写入 Key50000 ~ Key99999
    Note over Master,Slave: 实时流式增量同步转发给 Slave
    User->>NetAssist: 连 Slave 发送 DBSIZE
    Slave-->>NetAssist: 返回 :100000 (增量同步成功！)
    User->>NetAssist: 分别连 Master / Slave 发送 DEBUG DIGEST
    Master-->>NetAssist: 收到 64 位哈希指纹
    Slave-->>NetAssist: 收到 64 位哈希指纹 (两端指纹完全相同！)
    User->>Client: 连 Slave 执行 10w 全量比对 (repl_verify 100000)
    Client-->>User: 100000 Match, 0 Missing (100% 一致通过)
```

### 网络助手中对应的指令：
* 查 Master 数据量：连接 `192.168.127.128:2000` 发送 **`DBSIZE`**
* 查 Slave 数据量：连接 `192.168.127.129:2001` 发送 **`DBSIZE`**
* 查两端数据指纹：分别发送 **`DEBUG DIGEST`**，亲眼看到两台机器的 64 位全库十六进制摘要完全一致！

---

## 5. 演示四：三态内存测量（网络调试助手直接输出）

> **已彻底解耦**：无需再运行复杂的 Shell 脚本。服务端原生支持在 TCP 连接中直接计算并输出三态内存报表！

### 实操步骤：
在网络助手中连接 `192.168.127.128:2000`，直接发送：
```text
MEMSTAT BENCH 100000
```
（或输入 `MEMSTAT BENCH 10000`）

### 网络助手接收窗口将直接呈现完整对比表：
```text
========================================================================================
 Memory Allocator Benchmark (Workload: 100000 KV Pairs across Engines)
========================================================================================
Allocator  | Metric       | Start State        | Peak State         | End State         
           | (Virtual/Phys) | (KB / Alloc KB)    | (KB / Alloc KB)    | (KB / Alloc KB)   
----------------------------------------------------------------------------------------
system     | Virtual (KB) |    52948 (   5260) |    78432 (  24500) |    78432 (  24500)
           | Physical(KB) |    12168 (   5196) |    43200 (  24500) |    28500 (  18200)
----------------------------------------------------------------------------------------
mempool    | Virtual (KB) |    56992 (   9224) |    68200 (  21000) |    68200 (  21000)
           | Physical(KB) |    16136 (   9224) |    34500 (  21000) |    34500 (  21000)
----------------------------------------------------------------------------------------
jemalloc   | Virtual (KB) |    52896 (   5896) |    64100 (  19800) |    56200 (   6200)
           | Physical(KB) |    12176 (   5384) |    31200 (  19800) |    13400 (   5800)
----------------------------------------------------------------------------------------
```
> **现场讲解点**：
> 1. `system`：释放后物理内存未完全还给操作系统（产生外部内存碎片）；
> 2. `mempool`：内存留在预分配池中，分配速度极快，池内循环复用；
> 3. `jemalloc`：峰值内存最低，且在 `End State` 积极将释放的 Page 归还给 Linux 内核（物理内存迅速回落）。

---

## 6. 全手动指令速查卡（贴在桌边直接使用）

```text
探活：PING                         -> +PONG
落盘：SAVE                         -> +OK  (观察服务端终端 io_uring 日志)
总量：DBSIZE                       -> :数据量 (如 :100000)
指纹：DEBUG DIGEST                 -> $16\r\n4a8f9c1b... (主从比对)
内存：MEMSTAT BENCH 100000         -> 服务端现场跑 10w 三态测试并回传表格
信息：INFO                         -> 查看协程 ntyco、jemalloc 详细参数
单写：SET mykey 123                -> +OK
单查：GET mykey                    -> $3\r\n123
批写：MSET k1 v1 k2 v2             -> +OK
批查：MGET k1 k2                   -> *2\r\n$2\r\nv1\r\n$2\r\nv2
清空：FLUSHALL                     -> +OK
```
