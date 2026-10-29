# kvstore（第四次功能演示重构版）

一个用 C 语言实现的工业级高性能内存 KV 存储引擎，完全兼容 Redis RESP 协议（支持网络调试助手 NetAssist、`redis-cli`、`hiredis`、`redis-benchmark` 及内置万级工程化测试客户端 `Testcase`）。

---

## 一、演示集群拓扑与角色分工

| 节点名称 | IP 地址 | 端口 / 运行模式 | 演示职责与操作内容 |
| :--- | :--- | :--- | :--- |
| **Windows 宿主机** | `192.168.127.1` | NetAssist 网络调试助手 | **手动交互终端**：手动发送 `SAVE`、`DBSIZE`、`DEBUG DIGEST`、`MEMSTAT BENCH`，直观展示 RESP 回复与一致性摘要 |
| **kv1 (Master)** | `192.168.127.128` | Port: `2000`<br>同步端口: `2050` | **主服务器**：运行 `./kvstore master.conf` / `journal.conf`，展示终端日志（io_uring 落盘、CRC32 校验、mmap 快速恢复） |
| **kv2 (Slave)** | `192.168.127.129` | Port: `2001` | **从服务器**：运行 `./kvstore slave.conf`，展示连接 Master 同步、快照接收、增量追随及数据强一致性 |
| **kv3 (Client)** | `192.168.127.130` | 独立压测 / 测试机 | **统一测试客户端**：运行 `./Testcase`，统一执行 10w 数据写入、智能顺延追加与一致性校验 |

---

## 二、编译与快速开始

### 2.1 编译源码
```bash
make clean && make
```
编译产物：
- `kvstore`：KV 存储服务端主程序
- `Testcase`：工程化万级测试与演示客户端程序
- `submodule/libntyco.a`：NtyCo 协程网络库

### 2.2 网络调试助手 (NetAssist) 配置
1. **协议类型**：`TCP Client`
2. **远程主机地址与端口**：
   - 连接 Master：`192.168.127.128` : `2000`
   - 连接 Slave ：`192.168.127.129` : `2001`
3. **发送设置**：勾选 **`[√] 自动解析转义符`**，发送每条命令末尾带 `\r\n`（如 `SAVE\r\n`、`DBSIZE\r\n`）
4. **接收设置**：勾选 **`[√] 按日志模式显示`**，勾选 **`[√] 接收区自动换行`**

---

## 三、第四次功能演示实操指南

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

## 四、NetAssist 常用调试指令速查表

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

## 五、GitLab 维护规范

本仓库严格遵循评审要求，**仅维护唯一的 `main` 分支**，去除所有多余文档与分支冗余：
```bash
git checkout -B main
git add -A
git commit -m "feat: consolidate codebase and documentation into single main branch"
git push -u origin main --force
```
