# 第四次功能演示实操手册 (3机集群 + 网络调试助手)

---

### 一、演示架构与角色分工

| 节点名称 | IP 地址 | 端口 / 运行模式 | 演示职责与操作内容 |
| :--- | :--- | :--- | :--- |
| **Windows 宿主机** | `192.168.127.1` | NetAssist 网络调试助手 | **手动交互终端**：手动发送 `SAVE`、`DBSIZE`、`DEBUG DIGEST`、`MEMSTAT BENCH`，直观展示 RESP 回复与一致性摘要 |
| **kv1 (Master)** | `192.168.127.128` | Port: `2000`<br>同步端口: `2050` | **主服务器**：运行 `./kvstore master.conf` / `journal.conf`，展示终端日志（io_uring 落盘、CRC32 校验、mmap 快速恢复） |
| **kv2 (Slave)** | `192.168.127.129` | Port: `2001` | **从服务器**：运行 `./kvstore slave.conf`，展示连接 Master 同步、快照接收、增量追随及数据强一致性 |
| **kv3 (Client)** | `192.168.127.130` | 独立压测 / 测试机 | **统一测试客户端**：运行 `./Testcase`，统一执行 10w 数据写入、智能顺延追加与一致性校验 |

---

### 二、网络调试助手 (NetAssist) 关键配置 (必看)

1. **协议类型**：`TCP Client`
2. **远程主机地址与端口**：
   - 连接 Master：`192.168.127.128` : `2000`
   - 连接 Slave ：`192.168.127.129` : `2001`
3. **发送设置**：
   - 勾选 **`[√] 自动解析转义符`**
   - 发送命令末尾必须携带 `\r\n`（例如：`SAVE\r\n`，`DBSIZE\r\n`，`DEBUG DIGEST\r\n`）
4. **接收设置**：
   - 勾选 **`[√] 按日志模式显示`**
   - 勾选 **`[√] 接收区自动换行`**

---

### 三、第四次功能演示步骤 (按考核项依次演示)

#### 【考核项 1】四大引擎独立万级功能测试与原生批量
- **目标**：验证 Array / RBTree / Hash / Skiptable 四大引擎各自独立支持万级 SET / GET / MOD / EXIST / DEL，以及原生 MSET/MGET 和 RESP Pipeline 批量吞吐。
- **演示操作**（在 `kv3` 终端执行）：
  ```bash
  # 1. 四大独立引擎万级增删改查
  ./Testcase 192.168.127.128 2000 array 10000
  ./Testcase 192.168.127.128 2000 rbtree 10000
  ./Testcase 192.168.127.128 2000 hash 10000
  ./Testcase 192.168.127.128 2000 skiptable 10000

  # 2. 批量处理专项 (Pipeline 10w + 四大引擎原生 MSET/MGET)
  ./Testcase 192.168.127.128 2000 batch 100000
  ```
- **网络助手互动**：
  - 在 NetAssist 中发送 `DBSIZE\r\n` 查看总条数。

---

#### 【考核项 2】全量持久化 10w 条数据演示 (io_uring 落盘 + mmap 快速恢复 + CRC32)
- **核心逻辑**：kv3 批量写入 10w -> NetAssist 手动发送 `SAVE` 指令 -> 模拟宕机 kill -> 重启通过 mmap 秒级恢复 10w 条 -> kv3 校验一致性。
- **详细步骤**：
  1. **启动 Master**（在 `kv1` 终端执行）：
     ```bash
     cd ~/share/kvstore
     rm -rf snapshot.rdb journal.aof
     ./kvstore master.conf
     ```
  2. **灌入 10w 条数据**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.128 2000 write 100000
     ```
  3. **手动触发快照落盘**（在 **NetAssist** 发送）：
     - 发送输入：`SAVE\r\n`
     - **观察 NetAssist 接收**：`+OK`
     - **观察 kv1 终端日志**：打印 `snapshot: save finished, ... keys, ... bytes, crc32=0x... (io_uring)`
  4. **模拟宕机**（在 `kv1` 终端操作）：
     - 直接按 `Ctrl+C` 退出，或执行：`killall -9 kvstore`
  5. **重启服务（验证恢复）**（在 `kv1` 终端执行）：
     ```bash
     ./kvstore master.conf
     ```
     - **观察 kv1 终端日志**：打印 `snapshot file snapshot.rdb loaded via mmap: 100000 keys restored, crc32 match`
  6. **数据一致性校验**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.128 2000 verify 100000
     # 输出：[PASS] 读取校验 (起始: 0) | 数量: 100000 | 数据一致: 100000/100000 (100%)
     ```

---

#### 【考核项 3】增量持久化 10w 条数据演示 (AOF 命令流 + io_uring 刷盘 + CRC32 帧校验)
- **核心逻辑**：kv1 运行 `journal.conf` -> kv3 写入 10w -> 终端观察实时 io_uring 刷盘 -> 模拟宕机 kill -> 重启通过 mmap 重放 AOF -> kv3 校验一致性。
- **详细步骤**：
  1. **以增量持久化配置启动**（在 `kv1` 终端执行）：
     ```bash
     cd ~/share/kvstore
     rm -rf snapshot.rdb journal.aof
     ./kvstore journal.conf
     ```
  2. **写入 10w 条数据**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.128 2000 write 100000
     ```
     - **观察 kv1 终端日志**：屏幕实时滚动打印增量持久化刷盘日志，帧头帧尾 CRC32 实时校验。
  3. **模拟宕机**（在 `kv1` 终端操作）：
     - 直接按 `Ctrl+C` 退出，或执行：`killall -9 kvstore`
  4. **重启服务恢复**（在 `kv1` 终端执行）：
     ```bash
     ./kvstore journal.conf
     ```
     - **观察 kv1 终端日志**：打印 `journal file journal.aof loaded via mmap: replay 100000 commands, verify frame CRC32 passed`
  5. **数据一致性校验**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.128 2000 verify 100000
     # 输出：[PASS] 读取校验 (起始: 0) | 数量: 100000 | 数据一致: 100000/100000 (100%)
     ```

---

#### 【考核项 4】主从同步 10w 条演示 (5w 全量快照同步 + 5w 智能顺延增量追随)
- **核心逻辑**：Master 运行并存入前 5w -> Slave 启动全量快照同步 -> Master 顺延写入后 5w -> Slave 实时增量追随 -> NetAssist 验证双机 `DEBUG DIGEST` 100% 相同 -> kv3 校验 Slave 10w 数据。
- **详细步骤**：
  1. **环境清理并启动 Master**（在 `kv1` 终端执行）：
     ```bash
     cd ~/share/kvstore
     rm -rf snapshot.rdb journal.aof
     ./kvstore master.conf
     ```
  2. **写入前 5w 条数据**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.128 2000 write 50000
     ```
     - NetAssist 查询 Master：发送 `DBSIZE\r\n`，返回 `:50000`
  3. **启动 Slave 进行全量同步**（在 `kv2` 终端执行）：
     ```bash
     cd ~/share/kvstore
     rm -rf snapshot.rdb journal.aof
     ./kvstore slave.conf
     ```
     - **观察 kv2 终端**：显示连接到 `192.168.127.128:2050`，触发 `SYNC`，全量快照接收并加载完成。
     - NetAssist 连接 `192.168.127.129:2001` 查询 Slave：发送 `DBSIZE\r\n`，返回 `:50000`
  4. **向 Master 顺延写入后 5w 条数据**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.128 2000 write 50000
     ```
     - **测试端输出**：`[PASS] 批量写入 (起始: 50000) | 数量: 50000 | 耗时: 1160.1 ms | QPS: 43098 | 成功: 50000/50000`（自动静默检测库内数据量并顺延）
     - **观察 kv1 与 kv2 终端**：Master 收到写入后，实时流式转发给 Slave，Slave 实时追随执行。
  5. **主从强一致性双机哈希比对**（在 **NetAssist** 执行）：
     - 连接 Master (`192.168.127.128:2000`) 发送：`DEBUG DIGEST\r\n` -> 返回 16 字节十六进制摘要哈希（如 `f0cdff124b992f30`）
     - 连接 Slave  (`192.168.127.129:2001`) 发送：`DEBUG DIGEST\r\n` -> 返回**完全相同**的哈希摘要（`f0cdff124b992f30`）！
  6. **向 Slave 进行 10w 条全量数据核验**（在 `kv3` 终端执行）：
     ```bash
     ./Testcase 192.168.127.129 2001 verify 100000
     # 输出：[PASS] 读取校验 (起始: 0) | 数量: 100000 | 耗时: 2226.5 ms | QPS: 44914 | 数据一致: 100000/100000 (100%)
     # >>> 测试执行完毕: ALL PASSED (失败项: 0)
     ```

---

#### 【考核项 5】内存管理三态测量 (glibc vs mempool vs jemalloc)
- **目标**：测出系统内存、自研定长内存池、jemalloc 三种内存分配模式在【开始状态】、【峰值状态 (10w条)】、【结束状态 (删除释放后)】的物理内存 (RSS) 与虚拟内存 (VM)。
- **演示方式一（NetAssist 一键直观压测，推荐向评委演示）**：
  - 在 NetAssist 中连接 Master，直接发送：
    ```text
    MEMSTAT BENCH 100000\r\n
    ```
  - NetAssist 接收区直接返回格式化的三种分配器对比结果（含虚拟内存、物理内存、耗时、碎片率对比）。
- **演示方式二（kv3 终端三态测量表格）**：
  - 在 `kv3` 执行：
    ```bash
    ./Testcase 192.168.127.128 2000 mem 100000
    ```
  - 自动输出紧凑的三态内存对比表格。

---

#### 【考核项 6】综合与边界测试 (长文章与大 Value)
- **在 `kv3` 执行**：
  ```bash
  # 长文章存储与逐字节校验 (article.txt)
  ./Testcase 192.168.127.128 2000 article

  # 1KB ~ 10MB 大 Value 读写与逐字节校验
  ./Testcase 192.168.127.128 2000 bigvalue
  ```

---

### 四、NetAssist 常用调试指令备查表

| 命令格式 | 功能说明 | 预期返回示例 |
| :--- | :--- | :--- |
| `PING\r\n` | 心跳检测 | `+PONG` |
| `DBSIZE\r\n` | 查询当前库中的键总数 | `:100000` |
| `SAVE\r\n` | 手动触发全量快照 (RDB) 落盘 | `+OK` |
| `DEBUG DIGEST\r\n` | 计算当前全库数据的 64位 CRC32/哈希摘要 | `$16\r\nf0cdff124b992f30` |
| `INFO\r\n` | 查询服务器运行信息与主从角色 | `$...\r\nrole:master...` |
| `MEMSTAT BENCH 100000\r\n` | 对比测试三种分配器 10w 条数据三态内存 | `$...\r\n[MEMSTAT REPORT]...` |
| `FLUSHALL\r\n` | 清空当前库所有数据 | `+OK` |
