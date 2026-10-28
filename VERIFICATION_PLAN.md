# kvstore 第四次功能演示：3 节点（主/从/独立客户端）验证规划与实操手册

> **架构对齐**：
> - **`kv1`（192.168.127.128）**：**服务端 - Master（主节点）**
> - **`kv2`（192.168.127.129）**：**服务端 - Slave（从节点）**
> - **`kv3`（192.168.127.130）**：**独立客户端 - Client（压测/验证机）**
>
> 客户端与服务端实现彻底的物理机隔离，避免测试客户端（`Testcase`）与数据库服务端抢占 CPU/内存，完全贴合工业级生产测试与评审标准！

---

## 1. 3 节点物理拓扑与角色分工

```mermaid
flowchart TD
    subgraph ClientMachine["【客户端机】kv3 (192.168.127.130)"]
        TC["Testcase 客户端程序\n• 发起四大引擎万级测试\n• 发起 10w 级批量与 Pipeline 压测\n• 往 Master 注入前 5w 与后 5w 数据\n• 连入 Slave 进行 10w 条全量比对"]
    end

    subgraph MasterMachine["【主服务器】kv1 (192.168.127.128)"]
        M["kvstore (Master 实例)\n• 服务端口: 2000\n• 复制监听: 2050\n• NtyCo 协程网络 + io_uring 落盘"]
    end

    subgraph SlaveMachine["【从服务器】kv2 (192.168.127.129)"]
        S["kvstore (Slave 实例)\n• 服务端口: 2001\n• 自动连接 kv1:2050 复制链路\n• 内存装载全量快照 + 回放增量命令"]
    end

    TC -->|"① 写入前 5w 数据 (0~49999)\n② 写入后 5w 数据 (50000~99999)"| M
    M -->|"全量快照 (snapshot.rdb) +\n实时增量命令流"| S
    TC -->|"③ 从从机逐条拉取 10w 条数据比对"| S
```

### 1.1 节点属性总览

| 主机名 | 节点 IP | 操作系统 | 开放端口 | 职责定位 | 终端操作内容 |
|---|---|---|---|---|---|
| **`kv1`** | `192.168.127.128` | Ubuntu 22.04 | `2000` (服务), `2050` (复制) | **Master 主机** | 启动 `./kvstore master.conf`，观察全量/增量落盘与复制日志 |
| **`kv2`** | `192.168.127.129` | Ubuntu 20.04 | `2001` (服务) | **Slave 从机** | 启动 `./kvstore slave.conf`，观察快照载入与命令同步日志 |
| **`kv3`** | `192.168.127.130` | Ubuntu 20.04 | - | **Client 独立测试机** | **发起所有 `Testcase` 测试命令**，输出 QPS/耗时与校验结果 |

---

## 2. 评审 12 项需求对齐矩阵

| 序号 | 评审硬性要求 | 实施角色 | 执行指令所在节点 | 预期合格标准 |
|:---:|---|---|:---:|---|
| **1** | **repo 只需要维护单一 `main` 分支** | 全节点 | `kv1` / `kv2` / `kv3` | 仅存在单一 `main` 分支，全节点代码提交哈希严格一致 |
| **2** | **网络层用 `ntyco`，落盘用 `io_uring`，加载用 `mmap`** | Master | `kv1` | 日志打印 `network: ntyco`，落盘经由 `io_uring`，加载由 `mmap` 秒级映射 |
| **3** | **全量保存数据集，增量保存执行命令** | Master | `kv1` | `snapshot.rdb` 为 `KVSS` 二进制紧凑集，`journal.aof` 为文本命令流 |
| **4** | **持久化文件加入校验值** | Master | `kv1` | 文件带 CRC32，加载时输出 `CRC32 verify: PASS`，具备防篡改校验 |
| **5** | **全量持久化 10w 演示** | 客户端/主 | `kv3` 写入，`kv1` 宕机重启 | 10w 数据落盘 -> `kill -9` -> 重启 -> `kv3` 验证 100% 数据一致 |
| **6** | **增量持久化 10w 演示** | 客户端/主 | `kv3` 写入，`kv1` 宕机重启 | 10w 数据带 `@CRC32` 落盘 -> `kill -9` -> 重启 -> `kv3` 验证 100% 一致 |
| **7** | **一个功能一个用例，数据量以万计** | 客户端 | **`kv3` 发起** | 覆盖四大引擎各 20,000 条独立 SET/GET/MOD/EXIST/DEL |
| **8** | **testcase 打印命令数量、耗时、QPS** | 客户端 | **`kv3` 发起** | 终端格式化输出：`[PASS] 用例名 \| 总数 \| 耗时(ms) \| QPS \| 详情` |
| **9** | **批量处理测试用例** | 客户端 | **`kv3` 发起** | 10w 级 `MSET`/`MGET`/`RMSET`/`HMSET`/`SMSET` 与 Pipeline 测试 |
| **10** | **主从同步（跨机 5w + 5w -> 10w 校验）** | 主/从/客 | **`kv1` + `kv2` + `kv3`** | `kv3` 写 `kv1` 前 5w -> 启 `kv2` -> `kv3` 写 `kv1` 后 5w -> `kv3` 读 `kv2` 校验 10w 一致 |
| **11** | **系统/内存池/jemalloc 三态内存测量** | 服务端 | `kv1` | 测量初始态、10w 条峰值态、释放态的 `VmSize` 与 `VmRSS` |
| **12** | **消除 demo 感，全面工程化** | 全局 | 全节点 | Makefile 全平台自适应、哈希防倾斜、内存防泄漏与全自动化演练 |

---

## 3. 标准多终端实操演练流程

在 FinalShell 中依次打开三个标签页：**`1 kv1`**、**`2 kv2`**、**`3 kv3`**。

### 阶段一：单功能万级独立用例与批量处理验证（由客户端 `kv3` 发起）

#### 1.1 在服务端 `kv1` 启动实例
```bash
# 【终端 1: kv1】
cd /home/kv1/share/kvstore
./kvstore master.conf
```

#### 1.2 在客户端 `kv3` 发起四大引擎万级独立测试
```bash
# 【终端 3: kv3】
cd /home/kv3/share/kvstore

# 1. 数组引擎 (Array)：20000 条数据 SET/GET/MOD/EXIST/DEL
./Testcase 192.168.127.128 2000 array 20000

# 2. 红黑树引擎 (RBTree)：20000 条数据 RSET/RGET/RMOD/REXIST/RDEL
./Testcase 192.168.127.128 2000 rbtree 20000

# 3. 哈希表引擎 (Hash)：20000 条数据 HSET/HGET/HMOD/HEXIST/HDEL
./Testcase 192.168.127.128 2000 hash 20000

# 4. 跳表引擎 (Skiptable)：20000 条数据 SSET/SGET/SMOD/SEXIST/SDEL
./Testcase 192.168.127.128 2000 skiptable 20000
```
> **判定标准**：
> - `kv3` 终端清晰打印每个引擎的 `耗时 (ms)` 与 `QPS`，全部显示 `[PASS]`。

#### 1.3 在客户端 `kv3` 发起 10w 级批量处理压测
```bash
# 【终端 3: kv3】
./Testcase 192.168.127.128 2000 batch 100000
```
> **判定标准**：
> - 验证批量原生指令与 Pipeline 网络吞吐，QPS 稳定达到 10w~30w 级别。

---

### 阶段二：全量持久化 10w 级宕机恢复验证（跨机协作）

#### 2.1 准备环境并启动服务端
```bash
# 【终端 1: kv1】
cd /home/kv1/share/kvstore
rm -f snapshot.rdb journal.aof
./kvstore master.conf
```

#### 2.2 客户端 `kv3` 写入 10w 数据并发送 SAVE
```bash
# 【终端 3: kv3】
./Testcase 192.168.127.128 2000 snap_insert 100000
```
> 写入完毕后自动触发 `SAVE` 指令，观察 `kv1` 日志打印 `[SNAPSHOT] io_uring saved 100000 records to snapshot.rdb`。

#### 2.3 模拟 `kv1` 宕机崩溃与重启
```bash
# 【终端 1: kv1】
pkill -9 kvstore             # 模拟断电崩溃
./kvstore master.conf        # 重启（自动 mmap 加载 snapshot.rdb 并校验 CRC32）
```

#### 2.4 客户端 `kv3` 校验 10w 条数据完整性
```bash
# 【终端 3: kv3】
./Testcase 192.168.127.128 2000 snap_verify 100000
```
> **判定标准**：
> - `kv3` 输出：`Verify count: 100000, Errors: 0, Match: 100% [PASS]`。

---

### 阶段三：增量持久化 10w 级宕机恢复验证（跨机协作）

#### 3.1 `kv1` 切换为增量模式启动
```bash
# 【终端 1: kv1】
pkill -9 kvstore
rm -f journal.aof snapshot.rdb
sed -i 's/^persistence .*/persistence journal/' master.conf
./kvstore master.conf
```

#### 3.2 客户端 `kv3` 写入 10w 条命令
```bash
# 【终端 3: kv3】
./Testcase 192.168.127.128 2000 journal_write 100000
```

#### 3.3 模拟 `kv1` 宕机并重启
```bash
# 【终端 1: kv1】
pkill -9 kvstore
./kvstore master.conf        # 重启（自动 mmap 逐帧重放命令并校验 @CRC32）
```

#### 3.4 客户端 `kv3` 校验数据
```bash
# 【终端 3: kv3】
./Testcase 192.168.127.128 2000 journal_verify 100000
```
> **判定标准**：
> - `kv3` 输出：`Errors: 0, Match: 100% [PASS]`。
> - 恢复配置：`sed -i 's/^persistence .*/persistence snapshot/' master.conf`。

---

### 阶段四：3 节点跨机 10w 主从同步完整演练（核心压轴项目）

#### 4.1 清理并启动 Master（`kv1`）
```bash
# 【终端 1: kv1】
cd /home/kv1/share/kvstore
pkill -9 kvstore 2>/dev/null || true
rm -f snapshot.rdb snapshot_slave.rdb
./kvstore master.conf
```

#### 4.2 客户端（`kv3`）向 Master 写入前 50,000 条数据
```bash
# 【终端 3: kv3】
cd /home/kv3/share/kvstore
./Testcase 192.168.127.128 2000 repl_write1 50000
```
> 观察：前 5w 条（`Key0 ~ Key49999`）成功写入 `kv1` 内存。

#### 4.3 启动 Slave（`kv2`）触发跨网全量快照同步
```bash
# 【终端 2: kv2】
cd /home/kv2/share/kvstore
pkill -9 kvstore 2>/dev/null || true
./kvstore slave.conf
```
> 观察：
> - `kv2` 连接 `kv1:2050` 发送 `SYNC` 请求；
> - `kv1` 发送全量快照；`kv2` 接收并利用 `mmap` 装载，完成全量同步。

#### 4.4 客户端（`kv3`）向 Master 实时追加写入后 50,000 条数据
```bash
# 【终端 3: kv3】
./Testcase 192.168.127.128 2000 repl_write2 50000
```
> 观察：后 5w 条（`Key50000 ~ Key99999`）写入 `kv1` 的同时，实时流式增量同步到 `kv2`。

#### 4.5 客户端（`kv3`）向 Slave（`kv2`）执行 10w 条全量比对
```bash
# 【终端 3: kv3】直接连接 kv2 从机端口 2001
./Testcase 192.168.127.129 2001 repl_verify 100000
```
> **判定标准**：
> ```text
> [REPL_VERIFY] Total verified: 100000, Match: 100000, Mismatch: 0, Missing: 0
> [PASS] 10w replication test succeeded (50000 full + 50000 incremental)!
> ```
> 证明在真正的 3 台独立虚拟机环境下，前 5w 全量快照与后 5w 增量流数据 100% 同步成功！

---

### 阶段五：三分配器三态内存对比测试

在 `kv1` 上测量三种内存分配器在 10w 数据规模下的虚拟内存与物理内存：

```bash
# 【终端 1: kv1】
cd /home/kv1/share/kvstore
bash tests/demo_memory_10w.sh 100000
```

* 初始态（Start）、峰值态（Peak）、释放后（End）的 `VmSize` 与 `VmRSS` 形成完整三态对比表。

---

### 阶段六：一键全自动本地验收（自测兜底）

若需要在单机上一键快速跑通所有流程，可在 `kv1` 上执行：
```bash
cd /home/kv1/share/kvstore
bash tests/demo_all.sh
```
最终自动输出：`第四次功能演示全部项目验证通过 (100% PASS)！`
