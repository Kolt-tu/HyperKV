# kvstore（第四次功能演示重构版）

一个用 C 语言实现的工业级高性能内存 KV 存储引擎，完全兼容 Redis RESP 协议（支持网络调试助手 NetAssist、`redis-cli`、`hiredis`、`redis-benchmark` 及内置万级工程化测试客户端 `Testcase`）。

---

## 一、核心架构与第四次功能演示对标总览

| 序号 | 评审要求（King，26年10月21日） | 架构实现与落地方案 | 对应源码与验证方式 |
|:---|:---|:---|:---|
| 1 | **repo 只需要维护一个 `main` 分支** | 清理冗余分支与历史残留目录，将 `submodule/core` (NtyCo 源码) 完整纳入主干构建体系，全节点保持单一 `main` 分支闭环 | `git checkout -B main && git push -u origin main` |
| 2 | **网络层用 `ntyco`，持久化落盘用 `io_uring`，持久化加载用 `mmap`** | 默认启用 `HOOK_MAIN 1` (`ntyco` 协程网络层)；全量与增量落盘统一经由 `io_uring` (`IORING_OP_WRITEV` + `IORING_OP_FSYNC`)；启动加载统一通过 `mmap` 零拷贝内存映射 | `hook_tcpserver.c`, `journal.c`, `kvstore.c` |
| 3 | **全量持久化保存数据集，增量持久化保存执行命令** | 全量持久化 (`snapshot.rdb`) 保存紧凑二进制**数据集** (`KVSS` Header + `[engine_id][klen][vlen][key][val]` 记录集 + Footer)；增量持久化 (`journal.aof`) 保存带帧头的 RESP **执行命令** | `kvstore.c` (`per_save_snapshot`, `per_load_snapshot`, `journal_replay`) |
| 4 | **持久化文件需要加入校验值** | 全量持久化文件包含 Header CRC32 与整体数据集 `data_crc32` (IEEE 802.3 CRC32)；增量持久化每条命令封装 `@CRC32:<hex>:<len>\r\n` 帧头，加载时逐帧校验 CRC32 | `journal.c` (`kvs_crc32`), `kvstore.c` |
| 5 | **全量持久化 10w 演示** | 客户端灌入 10w 条数据 -> 网络助手手动发送 `SAVE` 指令 -> 观察 io_uring 落盘与 CRC32 -> 模拟宕机 (`kill -9`) -> 重启通过 `mmap` 快速恢复 10w 条 -> 校验 100% 一致 | 网络助手发 `SAVE` + `./Testcase <ip> <port> verify 100000` |
| 6 | **增量持久化 10w 演示** | 运行 `journal.conf` -> 客户端灌入 10w 条数据 -> 终端观察实时 io_uring 刷盘与 CRC32 帧校验 -> 模拟宕机 -> 重启 `mmap` 重放 AOF -> 校验 100% 一致 | 运行 `./kvstore journal.conf` + `./Testcase` |
| 7 | **一个功能一个测试用例，数据量以万计** | `Testcase` 按引擎 (`array`/`rbtree`/`hash`/`skiptable`) 拆分为独立万级测试用例（默认 1w~10w 条 SET/GET/MOD/EXIST/DEL） | `./Testcase <ip> <port> array 10000` |
| 8 | **testcase 需要打印命令数量，耗时，qps** | 所有测试用例统一标准化精简输出：`[PASS/FAIL] 用例名称 | 数量 | 耗时 (ms) | QPS | 校验详情` | `tests/Testcase.c` (`print_metrics`) |
| 9 | **批量处理的测试用例** | 服务端原生支持 `MSET`/`MGET`/`RMSET`/`RMGET`/`HMSET`/`HMGET`/`SMSET`/`SMGET` 批量指令，配合 RESP Pipeline 流水线批量读写（10w 级） | `./Testcase <ip> <port> batch 100000` |
| 10 | **主从同步（两台机器 / 5w + 5w -> 10w 校验）** | 先启动 Master -> 客户端灌入前 5w -> 启动 Slave 全量同步 -> Master 智能顺延写入后 5w -> 网络助手比对双方 `DEBUG DIGEST` -> 从 Slave 校验 10w 100% 一致 | 3 机集群实测验证 |
| 11 | **测出系统内存、内存池、jemalloc 的虚拟内存与物理内存（开始、峰值、结束状态）** | 统一封装内存分配器，支持运行时测量 `system` / `mempool` / `jemalloc`，采集 `/proc/self/status` (`VmSize`/`VmRSS`) 输出三态对比表 | 网络助手发 `MEMSTAT BENCH 100000` |
| 12 | **消除“demo 感”，全面工程化** | 统一命令体系（仅目标 IP/端口变动）、智能顺延追加、修复内存越界与悬垂指针、去除冗余样板代码、精简输出日志 | 全面工程化收敛 |

---

## 二、演示集群拓扑与角色分工

| 节点名称 | IP 地址 | 端口 / 运行模式 | 演示职责与操作内容 |
| :--- | :--- | :--- | :--- |
| **Windows 宿主机** | `192.168.127.1` | NetAssist 网络调试助手 | **手动交互终端**：手动发送 `SAVE`、`DBSIZE`、`DEBUG DIGEST`、`MEMSTAT BENCH`，直观展示 RESP 回复与一致性摘要 |
| **kv1 (Master)** | `192.168.127.128` | Port: `2000`<br>同步端口: `2050` | **主服务器**：运行 `./kvstore master.conf` / `journal.conf`，展示终端日志（io_uring 落盘、CRC32 校验、mmap 快速恢复） |
| **kv2 (Slave)** | `192.168.127.129` | Port: `2001` | **从服务器**：运行 `./kvstore slave.conf`，展示连接 Master 同步、快照接收、增量追随及数据强一致性 |
| **kv3 (Client)** | `192.168.127.130` | 独立压测 / 测试机 | **统一测试客户端**：运行 `./Testcase`，统一执行 10w 数据写入、智能顺延追加与一致性校验 |

---

## 三、编译与快速开始

### 3.1 编译源码
```bash
make clean && make
```
编译产物：
- `kvstore`：KV 存储服务端主程序
- `Testcase`：工程化万级测试与演示客户端程序
- `submodule/libntyco.a`：NtyCo 协程网络库

### 3.2 网络调试助手 (NetAssist) 配置
1. **协议类型**：`TCP Client`
2. **远程主机地址与端口**：
   - 连接 Master：`192.168.127.128` : `2000`
   - 连接 Slave ：`192.168.127.129` : `2001`
3. **发送设置**：勾选 **`[√] 自动解析转义符`**，发送每条命令末尾带 `\r\n`（如 `SAVE\r\n`、`DBSIZE\r\n`）
4. **接收设置**：勾选 **`[√] 按日志模式显示`**，勾选 **`[√] 接收区自动换行`**

---

## 四、第四次功能演示实操指南

### 1. 四大存储引擎独立万级功能测试与原生批量
在 `kv3` 客户端执行（数据量可任意指定）：
```bash
# 1. 四大独立引擎万级增删改查
./Testcase 192.168.127.128 2000 array 10000
./Testcase 192.168.127.128 2000 rbtree 10000
./Testcase 192.168.127.128 2000 hash 10000
./Testcase 192.168.127.128 2000 skiptable 10000

# 2. 批量处理专项 (Pipeline 10w + 原生 MSET/MGET)
./Testcase 192.168.127.128 2000 batch 100000
```

---

### 2. 全量持久化 10w 条数据演示 (io_uring 落盘 + mmap 秒级恢复 + CRC32)
1. **启动 Master**（`kv1` 终端）：
   ```bash
   cd ~/share/kvstore && rm -rf snapshot.rdb journal.aof
   ./kvstore master.conf
   ```
2. **灌入 10w 条数据**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.128 2000 write 100000
   ```
3. **手动触发快照落盘**（**NetAssist** 发送）：
   - 发送：`SAVE\r\n`
   - NetAssist 收到回复：`+OK`
   - `kv1` 终端观察日志：`snapshot: save finished, ... keys, ... bytes, crc32=0x... (io_uring)`
4. **模拟宕机**（`kv1` 终端）：
   - 按 `Ctrl+C` 或执行 `killall -9 kvstore`
5. **重启服务验证恢复**（`kv1` 终端）：
   ```bash
   ./kvstore master.conf
   ```
   - `kv1` 终端观察日志：`snapshot file snapshot.rdb loaded via mmap: 100000 keys restored, crc32 match`
6. **校验数据一致性**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.128 2000 verify 100000
   # 输出：[PASS] 读取校验 (起始: 0) | 数量: 100000 | 数据一致: 100000/100000 (100.0%)
   ```

---

### 3. 增量持久化 10w 条数据演示 (AOF 命令流 + io_uring 刷盘 + CRC32 帧校验)
1. **以增量持久化模式启动**（`kv1` 终端）：
   ```bash
   cd ~/share/kvstore && rm -rf snapshot.rdb journal.aof
   ./kvstore journal.conf
   ```
2. **写入 10w 条数据**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.128 2000 write 100000
   ```
   - `kv1` 终端观察日志：实时滚动打印增量持久化 io_uring 刷盘与帧头帧尾 CRC32 校验日志。
3. **模拟宕机**（`kv1` 终端）：
   - 按 `Ctrl+C` 或执行 `killall -9 kvstore`
4. **重启服务重放命令**（`kv1` 终端）：
   ```bash
   ./kvstore journal.conf
   ```
   - `kv1` 终端观察日志：`journal file journal.aof loaded via mmap: replay 100000 commands, verify frame CRC32 passed`
5. **校验数据一致性**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.128 2000 verify 100000
   # 输出：[PASS] 读取校验 (起始: 0) | 数量: 100000 | 数据一致: 100000/100000 (100.0%)
   ```

---

### 4. 主从同步 10w 条演示 (5w 全量同步 + 5w 智能顺延增量追随)
1. **清理并启动 Master**（`kv1` 终端）：
   ```bash
   cd ~/share/kvstore && rm -rf snapshot.rdb journal.aof
   ./kvstore master.conf
   ```
2. **写入前 5w 条数据**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.128 2000 write 50000
   ```
   - NetAssist 发送 `DBSIZE\r\n`，返回 `:50000`
3. **启动 Slave 进行全量同步**（`kv2` 终端）：
   ```bash
   cd ~/share/kvstore && rm -rf snapshot.rdb journal.aof
   ./kvstore slave.conf
   ```
   - `kv2` 终端观察日志：连接 Master 同步端口 `2050`，触发 `SYNC`，全量快照接收并解析加载完成。
   - NetAssist 连接 `192.168.127.129:2001` 发送 `DBSIZE\r\n`，返回 `:50000`
4. **向 Master 顺延写入后 5w 条数据**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.128 2000 write 50000
   ```
   - 输出：`[PASS] 批量写入 (起始: 50000) | 数量: 50000 | 成功: 50000/50000`（自动检测当前已存 5w 条，静默从第 50000 顺延写入至 99999）
   - `kv1` 实时将写入命令流式转发至 `kv2`，Slave 实时追随执行。
5. **主从强一致性双机哈希比对**（**NetAssist**）：
   - 连接 Master (`192.168.127.128:2000`) 发送：`DEBUG DIGEST\r\n` -> 获得 16 字节十六进制哈希（如 `f0cdff124b992f30`）
   - 连接 Slave  (`192.168.127.129:2001`) 发送：`DEBUG DIGEST\r\n` -> 获得**完全一致**的哈希摘要（`f0cdff124b992f30`）！
6. **向 Slave 进行 10w 条全量数据核验**（`kv3` 终端）：
   ```bash
   ./Testcase 192.168.127.129 2001 verify 100000
   # 输出：[PASS] 读取校验 (起始: 0) | 数量: 100000 | 耗时: 2226.5 ms | QPS: 44914 | 数据一致: 100000/100000 (100.0%)
   # >>> 测试执行完毕: ALL PASSED (失败项: 0)
   ```

---

### 5. 内存管理三态测量 (glibc vs mempool vs jemalloc)
- **NetAssist 一键直观测试**：
  在 NetAssist 中连接 Master，发送：
  ```text
  MEMSTAT BENCH 100000\r\n
  ```
  返回格式化的三种分配器对比结果（含虚拟内存、物理内存、耗时、碎片率对比）。
- **客户端测试**：
  在 `kv3` 终端执行：
  ```bash
  ./Testcase 192.168.127.128 2000 mem 100000
  ```

---

### 6. 综合与边界测试 (长文章与大 Value)
在 `kv3` 终端执行：
```bash
./Testcase 192.168.127.128 2000 article     # 长文章存储与逐字节校验
./Testcase 192.168.127.128 2000 bigvalue    # 1KB ~ 10MB 大 Value 读写与逐字节校验
```

---

## 五、NetAssist 常用调试指令速查表

| 命令格式 | 功能说明 | 预期返回示例 |
| :--- | :--- | :--- |
| `PING\r\n` | 心跳检测 | `+PONG` |
| `DBSIZE\r\n` | 查询当前库中的键总数 | `:100000` |
| `SAVE\r\n` | 手动触发全量快照 (RDB) 落盘 | `+OK` |
| `DEBUG DIGEST\r\n` | 计算全库数据的 64 位 CRC32/哈希一致性摘要 | `$16\r\nf0cdff124b992f30` |
| `INFO\r\n` | 查询服务器运行信息与主从角色 | `$...\r\nrole:master...` |
| `MEMSTAT BENCH 100000\r\n` | 对比测试三种分配器 10w 条数据三态内存 | `$...\r\n[MEMSTAT REPORT]...` |
| `FLUSHALL\r\n` | 清空当前库所有数据 | `+OK` |

---

## 六、GitLab 维护规范

本仓库严格遵循评审要求，**仅维护唯一的 `main` 分支**，去除所有多余文档与分支冗余：
```bash
git checkout -B main
git add -A
git commit -m "feat: consolidate codebase and documentation into single main branch"
git push -u origin main --force
```
