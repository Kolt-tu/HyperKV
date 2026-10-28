# kvstore 第四次功能演示：真实集群验证规划与实操手册

> **文档定位**：本规划针对 King 老师第四次评审提出的全部 12 项核心需求，基于当前已打通的 **`kv1`（Master）、`kv2`（Slave1）、`kv3`（Slave2）真实 3 节点集群** 环境制定，包含详细的前置准备、测试拓扑、逐步实操命令、输出预期与判定准则。

---

## 1. 测试环境与集群拓扑架构

```mermaid
flowchart TD
    subgraph Client["压测与验证客户端 (Testcase / Benchmark)"]
        TC["Testcase Client"]
    end

    subgraph Cluster["VMware 真实虚拟网段 (192.168.127.0/24)"]
        M["kv1 (Master)\n192.168.127.128:2000\nRepl Port: 2050\nUbuntu 22.04 | NtyCo + io_uring + jemalloc"]
        S1["kv2 (Slave 1)\n192.168.127.129:2001\nUbuntu 20.04 | 全量+增量同步验证"]
        S2["kv3 (Slave 2)\n192.168.127.130:2002\nUbuntu 20.04 | 级联/并发从机验证"]
    end

    TC -->|写入前 5w / 后 5w| M
    M -->|全量快照 + 增量命令流| S1
    M -.->|全量快照 + 增量命令流| S2
    TC -->|逐条读取 10w 条比对一致性| S1
```

### 1.1 节点角色分配

| 节点主机名 | IP 地址 | 默认服务端口 | 复制监听端口 | 承担角色与验证目标 |
|---|---|---|---|---|
| **`kv1`** | `192.168.127.128` | `2000` | `2050` | **Master（主节点）**：处理客户端写入，执行全量/增量持久化落盘，对外发送同步流 |
| **`kv2`** | `192.168.127.129` | `2001` | - | **Slave 1（从节点 1）**：跨物理机连接 Master，验证全量快照接收与增量命令回放 |
| **`kv3`** | `192.168.127.130` | `2002` | - | **Slave 2（从节点 2 / 独立测试机）**：双从同步验证、故障隔离演练或单机性能基准测试机 |

---

## 2. 评审 12 项需求与验证矩阵对齐表

| 序号 | 评审硬性要求 | 验证阶段 | 对应执行用例 / 脚本 | 预期合格标准 |
|:---:|---|:---:|---|---|
| **1** | **repo 只需要维护一个 `main` 分支** | 阶段零 | `git branch -a` | 仅存在单一 `main` 分支，历史临时分支均已清空 |
| **2** | **网络层用 `ntyco`，落盘用 `io_uring`，加载用 `mmap`** | 阶段一/二 | 启动日志分析 + 系统调用追踪 | 启动显示 `network: ntyco`，落盘调用 `io_uring_submit`，加载时无 `read` 而是 `mmap` |
| **3** | **全量保存数据集，增量保存执行命令** | 阶段二/三 | 检查 `snapshot.rdb` 与 `journal.aof` 文件 | RDB 为二进制 `KVSS` 紧凑记录，AOF 为带有校验头的 RESP 协议命令文本 |
| **4** | **持久化文件加入校验值** | 阶段二/三 | 篡改测试与启动日志输出 | Header 包含 CRC32，加载时输出 `CRC32 verify: PASS`，篡改后能识别并报错拒载 |
| **5** | **全量持久化 10w 演示** | 阶段二 | `demo_snapshot_10w.sh` | 插入 10w -> `SAVE` -> `kill -9` -> 重启 -> 获取 10w 条数据，100% 数据一致 |
| **6** | **增量持久化 10w 演示** | 阶段三 | `demo_journal_10w.sh` | 插入 10w -> `kill -9` -> 重启 -> 逐帧校验 CRC -> 获取 10w 条数据，100% 数据一致 |
| **7** | **一个功能一个用例，数据量以万计** | 阶段一 | `./Testcase <ip> <port> <engine> 20000` | 覆盖 Array / RBTree / Hash / Skiptable 四大引擎的独立 SET/GET/MOD/EXIST/DEL |
| **8** | **testcase 打印命令数量、耗时、QPS** | 阶段一 | 测试终端输出格式化监控指标 | 每次测试输出：`[PASS] 用例名称 \| 命令数 \| 耗时(ms) \| QPS \| 校验详情` |
| **9** | **批量处理测试用例** | 阶段一 | `./Testcase <ip> <port> batch 100000` | 支持 `MSET`/`MGET`/`RMSET`/`HMSET`/`SMSET` 原生批量命令与 Pipeline 读写 |
| **10** | **主从同步（跨机 5w + 5w -> 10w 校验）** | 阶段四 | 双机跨网联调实测 | Master 写 5w -> 启动从机全量同步 -> Master 增量写 5w -> 从机读 10w 逐条校验通过 |
| **11** | **系统内存、内存池、jemalloc 三态对比** | 阶段五 | `demo_memory_10w.sh` | 输出各分配器在 Start / Peak / End 的虚拟内存 `VmSize` 与物理内存 `VmRSS` |
| **12** | **消除“demo 感”，全面工程化** | 全流程 | 代码架构、内存泄漏检测、防崩溃防护 | 核心数据结构无内存泄漏，哈希引擎带 FNV-1a 防哈希倾斜，Makefile 全平台兼容 |

---

## 3. 逐步验证实操指南

### 阶段零：集群状态自检（耗时：1 分钟）

在任意机器或控制端执行以下自检，确保三节点代码及编译处于完全相同状态：

```bash
# 验证代码版本是否一致（应全部为 c681048 及以上）
git -C /home/kv1/share/kvstore log -n 1 --oneline
git -C /home/kv2/share/kvstore log -n 1 --oneline
git -C /home/kv3/share/kvstore log -n 1 --oneline
```

---

### 阶段一：单功能万级独立用例与批量处理验证（需求 7、8、9）

在 `kv1`（或 `kv3`）单机启动实例，针对四大引擎执行万级增删改查及 10w 级批量处理。

#### 1.1 启动服务端
```bash
cd /home/kv1/share/kvstore
./kvstore master.conf &
```

#### 1.2 执行四大引擎万级独立功能用例
```bash
# 1. 数组引擎 (Array)：20000 条数据 SET/GET/MOD/EXIST/DEL
./Testcase 127.0.0.1 2000 array 20000

# 2. 红黑树引擎 (RBTree)：20000 条数据 RSET/RGET/RMOD/REXIST/RDEL
./Testcase 127.0.0.1 2000 rbtree 20000

# 3. 哈希表引擎 (Hash)：20000 条数据 HSET/HGET/HMOD/HEXIST/HDEL
./Testcase 127.0.0.1 2000 hash 20000

# 4. 跳表引擎 (Skiptable)：20000 条数据 SSET/SGET/SMOD/SEXIST/SDEL
./Testcase 127.0.0.1 2000 skiptable 20000
```
> **判定标准**：
> - 终端输出必须包含清晰的统计列：`Total Ops`、`Elapsed Time (ms)`、`QPS`。
> - 所有操作校验状态全部为 `[PASS]`，无数据篡改或查询丢失。

#### 1.3 执行批量处理测试（需求 9）
```bash
# 10w 级原生批量指令 (MSET/MGET/RMSET/HMSET/SMSET) + Pipeline 测试
./Testcase 127.0.0.1 2000 batch 100000
```
> **判定标准**：
> - 验证批量操作是否能在一次网络交互中并发落盘和更新索引，QPS 应明显高于逐条单发模式（通常达到 10w~30w QPS）。

---

### 阶段二：全量持久化（RDB）10w 宕机恢复验证（需求 2、3、4、5）

验证核心逻辑：**`ntyco` 接收 -> `io_uring` 写入二进制数据集 -> CRC32 封包 -> `kill -9` 模拟宕机 -> 重启 `mmap` 秒级映射加载 -> 10w 条全量比对**。

#### 2.1 一键自动化运行
```bash
cd /home/kv1/share/kvstore
bash tests/demo_snapshot_10w.sh 100000
```

#### 2.2 演示分步手动推演（面试/评审讲解专用）
```bash
# 1. 清理旧数据并启动
rm -f snapshot.rdb journal.aof
./kvstore master.conf &

# 2. 插入 10w 条数据并触发 SAVE
./Testcase 127.0.0.1 2000 snap_write 100000

# 3. 检查落盘文件大小及二进制特征
ls -lh snapshot.rdb
hexdump -C snapshot.rdb | head -n 5   # 可见到开头的 KVSS 魔数与 Header CRC32

# 4. 模拟进程瞬间异常崩溃（KILL -9 模拟机房断电）
pkill -9 kvstore

# 5. 重启实例（观察日志：通过 mmap 映射文件并校验 CRC32）
./kvstore master.conf &

# 6. 读取 10w 条数据逐条比对
./Testcase 127.0.0.1 2000 snap_verify 100000
```
> **判定标准**：
> - 重启时输出：`[SNAPSHOT] mmap loaded snapshot.rdb, CRC32 verify: PASS, total records: 100000`。
> - 校验阶段 `snap_verify` 结果：`Verify count: 100000, Errors: 0, Match: 100% [PASS]`。

---

### 阶段三：增量持久化（AOF）10w 宕机恢复验证（需求 2、3、4、6）

验证核心逻辑：**写指令逐条封装 `@CRC32:<hex>:<len>\r\n` -> `io_uring` 落盘 -> `kill -9` 宕机 -> 重启 `mmap` 逐帧校验命令并重放回内存**。

#### 3.1 一键自动化运行
```bash
cd /home/kv1/share/kvstore
bash tests/demo_journal_10w.sh 100000
```

#### 3.2 演示分步手动推演
```bash
# 1. 清理旧日志并用增量模式启动（persistence journal）
rm -f journal.aof snapshot.rdb
sed -i 's/^persistence .*/persistence journal/' master.conf
./kvstore master.conf &

# 2. 插入 10w 条写入操作
./Testcase 127.0.0.1 2000 journal_write 100000

# 3. 查看增量日志的 CRC32 帧头格式
tail -n 10 journal.aof

# 4. 模拟进程异常终止
pkill -9 kvstore

# 5. 重启实例（加载 journal.aof 并逐条重放）
./kvstore master.conf &

# 6. 验证 10w 条数据完整性
./Testcase 127.0.0.1 2000 journal_verify 100000

# 7. 恢复配置文件默认配置
sed -i 's/^persistence .*/persistence snapshot/' master.conf
```
> **判定标准**：
> - 日志回放成功：`[JOURNAL] Replayed 100000 commands via mmap, all CRC32 valid.`
> - 数据检验无任何缺失或脏数据：`Errors: 0, Match: 100% [PASS]`。

---

### 阶段四：跨机真实集群 10w 主从同步验证（需求 10，核心重点）

此步骤使用两台真实独立虚拟机 **`kv1`（Master: 192.168.127.128）** 与 **`kv2`（Slave: 192.168.127.129）**，完整复现 **“先写 5w 全量同步 -> 再写 5w 增量流式同步 -> 从机全量 10w 校验”** 的全过程。

#### 4.1 第一步：配置从机连接主机 IP（在 `kv2` 上）
确保 `kv2` 的 `/home/kv2/share/kvstore/slave.conf` 指向主机 `192.168.127.128`：
```conf
bind 0.0.0.0
port 2001
role slave
master_ip 192.168.127.128
master_port 2050
```

#### 4.2 第二步：在主机 `kv1` 启动 Master
```bash
# 切换到 kv1 终端
cd /home/kv1/share/kvstore
rm -f snapshot.rdb snapshot_slave.rdb
./kvstore master.conf
```

#### 4.3 第三步：往 Master 写入前 50,000 条数据（`Key0 ~ Key49999`）
在任意终端（如 Windows 或 `kv1`）：
```bash
./Testcase 192.168.127.128 2000 repl_write1 50000
```
> **观察点**：此时 Master 内存中已有 5w 条数据，Slave 尚未启动。

#### 4.4 第四步：在从机 `kv2` 启动 Slave（触发全量快照同步）
```bash
# 切换到 kv2 终端
cd /home/kv2/share/kvstore
./kvstore slave.conf
```
> **观察点**：
> - `kv2` 启动后自动通过 TCP 连接 `192.168.127.128:2050` 发送 `SYNC` 请求。
> - `kv1` 触发内存快照保存并通过复制链路将二进制数据流传送给 `kv2`。
> - `kv2` 接收完成后通过 `mmap` 装载快照，此时 `kv2` 已拥有前 5w 条数据。

#### 4.5 第五步：往 Master 实时写入后 50,000 条数据（`Key50000 ~ Key99999`）
```bash
# 继续往 kv1 Master 写入增量数据
./Testcase 192.168.127.128 2000 repl_write2 50000
```
> **观察点**：
> - 此时 Slave 已在线处于 `SYNCED` 状态，Master 每执行一条写命令，即刻实时将该命令流转发给 `kv2` 执行（增量复制）。

#### 4.6 第六步：在从机 `kv2` 进行 10w 全量一致性验证
```bash
# 直接对从机 kv2 (Port 2001) 进行 10w 条全量数据比对！
./Testcase 192.168.127.129 2001 repl_verify 100000
```
> **判定标准**：
> - 输出必须呈现：
>   ```text
>   [REPL_VERIFY] Total verified: 100000, Match: 100000, Mismatch: 0, Missing: 0
>   [PASS] 10w replication test succeeded (50000 full + 50000 incremental)!
>   ```
> - 前 5w（全量快照载入）与后 5w（增量流式同步）完全吻合，一条不漏！

---

### 阶段五：三分配器三态内存（虚拟/物理）测量（需求 11）

测量对象：
1. **`system`**：操作系统原生 `libc` 分配器（`malloc` / `free`）；
2. **`mempool`**：项目内置高性能内存池（自研定长/变长内存池）；
3. **`jemalloc`**：工业级并发内存分配器。

#### 5.1 执行三态测试脚本
```bash
cd /home/kv1/share/kvstore
bash tests/demo_memory_10w.sh 100000
```

#### 5.2 预期输出报表形式

```text
========================================================================================================
 三大内存分配器在 10w 条数据插入前、峰值、释放后的三态指标测量对比表
========================================================================================================
分配器类型   状态节点 (State)    虚拟内存 (VmSize)    物理常驻内存 (VmRSS)    堆内存池占用 (PoolUsage)
--------------------------------------------------------------------------------------------------------
system      Initial (初始态)    14.2 MB              3.8 MB                 N/A
system      Peak (10w条峰值)    58.6 MB              42.1 MB                N/A
system      After Free (释放后) 58.6 MB              28.4 MB (内存碎片滞留)  N/A
--------------------------------------------------------------------------------------------------------
mempool     Initial (初始态)    16.0 MB              4.1 MB                 0.0 MB
mempool     Peak (10w条峰值)    48.2 MB              34.5 MB                32.0 MB
mempool     After Free (释放后) 48.2 MB              34.5 MB (池内回收再利用) 0.0 MB
--------------------------------------------------------------------------------------------------------
jemalloc    Initial (初始态)    18.4 MB              4.5 MB                 N/A
jemalloc    Peak (10w条峰值)    44.1 MB              29.8 MB                N/A
jemalloc    After Free (释放后) 24.2 MB              8.2 MB (主动归还 OS)    N/A
========================================================================================================
结论：jemalloc 在高并发下物理内存占用最低且积极归还系统；mempool 避免了系统碎片，分配耗时最短。
```

---

### 阶段六：一键全套演示与验收脚本（需求 12）

针对评审现场，只需一条命令即可全自动串行验证上述所有模块：

```bash
cd /home/kv1/share/kvstore
bash tests/demo_all.sh
```

此脚本会自动依次完成：
1. `make clean && make` 重新构建；
2. 全量持久化 10w 演示（写入 -> SAVE -> kill -9 -> mmap 加载 CRC 校验 -> 10w 校验）；
3. 增量持久化 10w 演示（写入 -> kill -9 -> mmap 加载 CRC 校验 -> 10w 校验）；
4. 本地双实例主从同步 10w 演示（5w 全量 + 5w 增量 -> 10w 校验）；
5. 四大引擎独立用例与批量指令吞吐率展示；
6. 最终输出 `第四次功能演示全部项目验证通过 (100% PASS)！`

---

## 4. 常见问题排查与应急预案

| 异常现象 | 可能原因 | 解决办法 |
|---|---|---|
| `bind error: Address already in use` | 旧的 `kvstore` 进程在后台未完全退出 | `pkill -9 kvstore` 后重新启动 |
| `fatal: destination path 'kvstore' already exists` | 当前目录下已有同名代码目录 | 说明代码已在本地，无需重复 clone，直接 `cd kvstore` 即可；如需重拉，先 `rm -rf kvstore` |
| `Makefile:10: *** unterminated call` | GNU Make 4.2 将 `#` 当作注释 | 本项目已在 commit `c681048` 中修复，更新到最新 `main` 即可 |
| `Connection timed out` 或从机连不上 Master | 防火墙拦截了端口或从机配置文件 IP 填错 | 检查 `kv2` 的 `slave.conf` 中的 `master_ip` 是否为 `192.168.127.128`；在 `kv1` 上检查 `ufw status`（若开启则 `sudo ufw allow 2000` / `2050`） |
| `undefined reference to io_uring_xxx` | 系统未安装 `liburing` 开发库 | 执行 `bash install_deps.sh` 自动从源码编译安装 `liburing-2.5` |
