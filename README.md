# kvstore（第四次功能演示重构版）

一个用 C 语言实现的工业级高性能内存 KV 存储引擎，完全兼容 Redis RESP 协议（支持 `redis-cli`、`hiredis`、`redis-benchmark` 及内置万级工程化测试套件 `Testcase`）。

---

## 1. 核心架构与第四次功能演示对标总览

| 序号 | 评审要求（King，26年10月21日） | 架构实现与落地方案 | 对应源码与验证方式 |
|---|---|---|---|
| 1 | **repo 只需要维护一个 `main` 分支** | 清理冗余分支与历史残留目录，将 `submodule/core` (NtyCo 源码) 完整纳入主干构建体系，保持单一 `main` 分支闭环 | `git branch -M main && git push -u origin main --force` |
| 2 | **网络层用 `ntyco`，持久化落盘用 `io_uring`，持久化加载用 `mmap`** | 默认启用 `HOOK_MAIN 1` (`ntyco` 协程网络层)；全量与增量落盘统一经由 `io_uring` (`IORING_OP_WRITEV` + `IORING_OP_FSYNC`)；启动加载统一通过 `mmap` 零拷贝内存映射 | `hook_tcpserver.c`, `journal.c`, `kvstore.c` |
| 3 | **全量持久化保存数据集，增量持久化保存执行命令** | 全量持久化 (`snapshot.rdb`) 保存紧凑二进制**数据集** (`KVSS` Header + `[engine_id][klen][vlen][key][val]` 记录集 + Footer)；增量持久化 (`journal.aof`) 保存带帧头的 RESP **执行命令** | `kvstore.c` (`per_save_snapshot`, `per_load_snapshot`, `journal_replay`) |
| 4 | **持久化文件需要加入校验值** | 全量持久化文件包含 Header CRC32 与整体数据集 `data_crc32` (IEEE 802.3 CRC32)；增量持久化每条命令封装 `@CRC32:<hex>:<len>\r\n` 帧头，加载时逐帧校验 CRC32 | `journal.c` (`kvs_crc32`), `kvstore.c` |
| 5 | **全量持久化 10w 演示** | 启动 `kvstore` -> `Testcase` 插入 10w 条数据 -> 发送 `SAVE` 指令 -> `kvstore` 宕机 (`kill -9`) -> 重启 `mmap` 加载全量文件 -> `Testcase` 获取 10w 条数据，100% 一致 | `bash tests/demo_snapshot_10w.sh` |
| 6 | **增量持久化 10w 演示** | 启动 `kvstore` -> `Testcase` 插入 10w 条数据 -> `kvstore` 宕机 (`kill -9`) -> 重启 `mmap` 加载增量文件 -> `Testcase` 获取 10w 条数据，100% 一致 | `bash tests/demo_journal_10w.sh` |
| 7 | **一个功能一个测试用例，数据量以万计** | `Testcase` 按引擎 (`array`/`rbtree`/`hash`/`skiptable`) 与操作 (`SET`/`GET`/`MOD`/`EXIST`/`DEL`/`batch`/`mem`) 拆分为独立万级测试用例（默认 2w~10w 条） | `./Testcase 127.0.0.1 2000 all` |
| 8 | **testcase 需要打印命令数量，耗时，qps** | 所有测试用例统一标准化输出：`[PASS/FAIL] 用例名称 \| 命令数量 \| 耗时 (ms) \| QPS \| 校验详情` | `tests/Testcase.c` (`print_metrics`) |
| 9 | **批量处理的测试用例** | 服务端新增 `MSET`/`MGET`/`RMSET`/`RMGET`/`HMSET`/`HMGET`/`SMSET`/`SMGET` 原生批量指令，配合 RESP Pipeline 批量测试（10w 级数据规模） | `./Testcase 127.0.0.1 2000 batch 100000` |
| 10 | **主从同步（两台机器 / 5w + 5w -> 10w 校验）** | 先启动 `kvstore-master` -> `Testcase` 插入前 5w 条 -> 启动 `slave` 全量同步 -> 再往 `master` 插入后 5w 条增量同步 -> `Testcase` 从 `slave` 获取 10w 条数据逐条比对 100% 一致 | `bash tests/demo_replication_10w.sh` |
| 11 | **测出系统内存、内存池、jemalloc 的虚拟内存与物理内存（开始、峰值、结束状态）** | 统一封装 `kvs_mem_alloc`/`kvs_mem_free`，支持运行时切换 `system` / `mempool` / `jemalloc`，采集 `/proc/self/status` (`VmSize`/`VmRSS`) 与分配器池指标，输出三态对比表 | `bash tests/demo_memory_10w.sh` |
| 12 | **消除“demo 感”，全面工程化** | 升级 Hash 引擎为 FNV-1a 哈希 + 131072 桶、Array 引擎增加 O(1) 哈希索引、修复 RBTree/Hash 删除节点内存泄漏、完善 CRC32 防篡改与完整自动化脚本 | 全仓库代码重构 |

---

## 2. 编译与快速开始

### 2.1 编译项目

```bash
make clean && make
```

编译完成后生成：
- `submodule/libntyco.a`：NtyCo 协程网络库
- `kvstore`：KV 存储服务端主程序
- `Testcase`：万级功能测试与第四次演示客户端程序

### 2.2 一键运行第四次功能演示全套测试

```bash
bash tests/demo_all.sh
```

---

## 3. 分项功能演示指南

### 3.1 全量持久化 10w 条数据演示

```bash
# 一键自动化演示：
bash tests/demo_snapshot_10w.sh 100000

# 或分步手动演示：
./kvstore master.conf &
./Testcase 127.0.0.1 2000 snap_write 100000    # 插入 10w 条数据并发送 SAVE 指令
pkill -9 kvstore                               # 模拟 kvstore 宕机
./kvstore master.conf &                        # 重启自动通过 mmap 加载 snapshot.rdb 并验证 CRC32
./Testcase 127.0.0.1 2000 snap_verify 100000   # 获取 10w 条数据并校验 100% 一致
```

### 3.2 增量持久化 10w 条数据演示

```bash
# 一键自动化演示：
bash tests/demo_journal_10w.sh 100000

# 或分步手动演示（将 master.conf 中 persistence 设为 journal）：
./kvstore master.conf &
./Testcase 127.0.0.1 2000 journal_write 100000  # 插入 10w 条数据（io_uring 落盘命令 + @CRC32 校验帧）
pkill -9 kvstore                                # 模拟 kvstore 宕机
./kvstore master.conf &                         # 重启自动通过 mmap 加载 journal.aof 并逐帧校验 CRC32
./Testcase 127.0.0.1 2000 journal_verify 100000 # 获取 10w 条数据并校验 100% 一致
```

### 3.3 主从同步 10w 条数据演示（支持两台机器跨网部署）

**双机部署方式（假设主机 IP 为 `192.168.127.128`，从机 IP 为 `192.168.127.129`）：**

1. **在第一台机器（Master）启动主机：**
   ```bash
   ./kvstore master.conf
   ```
2. **通过 Testcase 往 Master 插入前 5w 条数据（`0 ~ 49999`）：**
   ```bash
   ./Testcase 192.168.127.128 2000 repl_write1 50000
   ```
3. **在第二台机器（Slave）修改 `slave.conf` 中 `master_ip 192.168.127.128` 并启动从机：**
   ```bash
   ./kvstore slave.conf
   ```
4. **通过 Testcase 再往 Master 插入后 5w 条数据（`50000 ~ 99999`）：**
   ```bash
   ./Testcase 192.168.127.128 2000 repl_write2 50000
   ```
5. **通过 Testcase 往 Slave 获取全部 10w 条数据（`0 ~ 99999`），验证与 Master 写入的 10w 条数据 100% 一致：**
   ```bash
   ./Testcase 192.168.127.129 2001 repl_verify 100000
   ```

*(注：在单机上也可直接执行 `bash tests/demo_replication_10w.sh` 自动拉起 Master 与 Slave 两个实例完成上述完整流程。)*

### 3.4 一个功能一个测试用例 & 批量处理测试

```bash
./Testcase 127.0.0.1 2000 array 20000       # Array 引擎万级 SET/GET/MOD/EXIST/DEL 独立测试
./Testcase 127.0.0.1 2000 rbtree 20000      # RBTree 引擎万级 RSET/RGET/RMOD/REXIST/RDEL 独立测试
./Testcase 127.0.0.1 2000 hash 20000        # Hash 引擎万级 HSET/HGET/HMOD/HEXIST/HDEL 独立测试
./Testcase 127.0.0.1 2000 skiptable 20000   # Skiptable 引擎万级 SSET/SGET/SMOD/SEXIST/SDEL 独立测试
./Testcase 127.0.0.1 2000 batch 100000      # 批量处理：Pipeline 10w 读写 + 四大引擎 MSET/MGET 10w 测试
```

### 3.5 系统内存、内存池、jemalloc 虚拟内存与物理内存三态测量

```bash
bash tests/demo_memory_10w.sh 100000
```

---

## 4. Git 仓库维护单一 `main` 分支指令

在本地仓库根目录执行以下命令即可将修改推送至 GitLab 并只保留 `main` 分支：

```bash
git checkout -B main
git add -A
git commit -m "feat: complete 4th functional demo refactoring (ntyco + io_uring + mmap + crc32 + batch + 3-allocator memory stats)"
git push -u origin main --force
# 如远端存在其他旧分支（如 master / dev），可执行：
# git push origin --delete master
```
