# kvstore

一个用 C 实现的内存 KV 存储服务，兼容 Redis 协议（redis-cli / hiredis / redis-benchmark 可直接使用）。

**功能概览**

- 四种存储引擎：数组、红黑树、哈希表、跳表，用命令前缀选择（`SET` / `RSET` / `HSET` / `SSET`）
- 三种网络模型：reactor（epoll，默认）、协程（NtyCo hook）、io_uring
- 标准 RESP 协议：支持半包、pipeline、10MB 级大 key / 大 value
- 两种持久化：全量快照（`SAVE`）、增量日志（io_uring 批量异步落盘，三种 fsync 策略）
- 主从复制：全量同步期间主机可继续写入，从机只读，断线自动重连
- 配置文件与分级日志
- 76 项自动化测试，并用 ThreadSanitizer、valgrind 做过检查

**目录结构**

```
kvstore.c          命令解析与执行、持久化、程序入口
reactor.c          epoll reactor 网络模型（默认）
uring_tcp_server.c io_uring 网络模型
hook_tcpserver.c   NtyCo 协程网络模型
kvs_*.c            四种存储引擎
journal.c/h        增量持久化（io_uring 落盘）
replication.c/h    主从复制
config.c/h         配置文件解析
log.c/h            分级日志
kvstore.conf       配置文件示例
tests/             测试脚本、Testcase.c、article.txt
```

## 1. 编译与运行

### 1.1 环境依赖

测试环境：Ubuntu 22.04（内核 5.15）/ Ubuntu 20.04（内核 5.4）。

| 依赖 | 用途 | 安装方式 |
|---|---|---|
| build-essential | gcc、make 等编译工具 | apt |
| git | 拉取代码和子模块 | apt |
| libjemalloc-dev | 内存分配器（链接后替换系统 malloc） | apt |
| liburing | io_uring 落盘与 io_uring 网络模型 | Ubuntu 22.04 用 apt；20.04 源里没有，需源码编译 |
| NtyCo | 协程库（协程网络模型使用） | 项目子模块，随项目编译 |

io_uring 对内核版本的要求：

| 用途 | 使用的操作 | 最低内核 |
|---|---|---|
| journal 落盘 | writev、fsync | 5.1 |
| io_uring 网络模型 | accept、recv、send | 5.6 |

**一键安装（推荐）**：克隆仓库后，在项目根目录执行

```bash
bash install_deps.sh
```

脚本会自动安装上述依赖，并编译子模块和主程序。

**手动安装**：

```bash
sudo apt update
sudo apt install -y build-essential git libjemalloc-dev

# Ubuntu 22.04 及以上：
sudo apt install -y liburing-dev

# Ubuntu 20.04（源里没有 liburing-dev，需源码编译）：
git clone --depth 1 --branch liburing-2.5 https://github.com/axboe/liburing.git
cd liburing && ./configure --prefix=/usr && make -j$(nproc) && sudo make install && sudo ldconfig
cd ..
```

测试和客户端工具（运行测试脚本的机器需要）：

```bash
sudo apt install -y redis-tools libhiredis-dev
```

### 1.2 克隆与编译

```bash
git clone http://gitlab.0voice.com/tulongqing/kvstore.git
cd kvstore
git submodule update --init --recursive
make -C submodule          # 编译 NtyCo
make                       # 编译 kvstore
```

### 1.3 运行

```bash
./kvstore kvstore.conf      # 指定配置文件（推荐）
./kvstore                   # 读取当前目录的 kvstore.conf，没有则使用默认配置
./kvstore 2000 0            # 兼容旧用法：<端口> <0=snapshot 1=journal>
```

网络模型在 `kvstore.h` 中切换，三个宏只能有一个为 1：

```c
#define REACTOR_MAIN    1    // epoll reactor（默认）
#define HOOK_MAIN       0    // NtyCo 协程
#define URING_MAIN      0    // io_uring（需要内核 5.6+）
```

### 1.4 测试一览

| 测试 | 命令 | 内容 |
|---|---|---|
| 配置与日志 | `bash tests/test_config.sh` | 24 项 |
| 增量持久化 | `bash tests/test_journal.sh` | 23 项，并输出三种 fsync 策略的 QPS |
| 主从复制 | `bash tests/test_replication.sh` | 29 项，单机启动 1 主 2 从 |
| 功能 / 大 value / QPS | `./Testcase <ip> <port> <mode>` | 见第 3 节 |
| hiredis 兼容 | `./hiredis_test <ip> <port>` | 见第 3 节 |

三个测试脚本使用 2100~2302 端口，不影响正在 2000 端口运行的服务。

## 2. 性能优化：QPS 对比 echo

### 2.1 测试方法

- **echo 对照组**：`echo_server` 使用与 kvstore 相同的单线程 epoll 模型，只回显、不做任何处理。它的 QPS 就是当前网络环境的上限。
- 客户端与服务端在不同虚拟机上，单连接一问一答，每个引擎 10 万次 SET。

```bash
# 服务端（kv1）
gcc -O2 -o echo_server echo_server.c && ./echo_server 2001
./kvstore 2000 0

# 客户端（kv3）
gcc -O2 -o echo_client echo_client.c && ./echo_client 192.168.127.128 2001
gcc -O2 -o Testcase tests/Testcase.c && ./Testcase 192.168.127.128 2000 0
```

### 2.2 测试结果

优化前：

|引擎|耗时（timeused）|QPS|
|---|---|---|
|array|447694 ms|223|
|rbtree|336592 ms|297|
|hash|375128 ms|266|
|skiptable|343847 ms|290|
|echo|183707 ms|544|

优化后：

|引擎|耗时（timeused）|QPS|
|---|---|---|
|array|287796 ms|347|
|rbtree|179279 ms|557|
|hash|197690 ms|505|
|skiptable|184077 ms|543|
|echo|183679 ms|544|

### 2.3 原因分析

- **瓶颈**：协议解析中，每处理一条命令都要清零约 8MB 缓冲区（`cmd_elements` 3MB，而且清零了两次；`single_resp`、`escaped_result` 各 1MB）。`char buf[N] = {0}` 每次调用函数都会被编译成一次 memset。
- **修复**：改为 static 缓冲区，并去掉多余的 memset（解析时本来就会写入 `'\0'`）。
- **结论**：一次请求的耗时 = 网络往返 + 服务端处理。优化后，服务端处理时间远小于网络往返（约 1.8ms），所以 QPS 接近 echo 的上限。
- **array 偏低的原因**：`kvs_array_set` 插入前要线性查找 key 是否已存在，复杂度 O(n)；rbtree / skiptable 为 O(log n)，hash 为 O(1)。

## 3. 兼容 Redis 协议

### 3.1 协议说明

请求使用标准 RESP 协议，也支持内联命令（`PING\r\n`、`SET k v\r\n`）：

```
*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n
```

回复格式与 Redis 一致：

| 场景 | 回复 |
|---|---|
| SET / MOD 成功 | `+OK\r\n` |
| GET 命中 | `$5\r\nvalue\r\n` |
| GET 不存在 | `$-1\r\n` |
| DEL / EXIST | `:1\r\n` 或 `:0\r\n` |
| 错误 | `-ERR ...\r\n` |

### 3.2 支持的命令

| 命令 | 说明 |
|---|---|
| SET / GET / DEL / MOD / EXIST(S) | 默认引擎（array，可在 kvstore.h 修改 `KVS_DEFAULT_ENGINE`） |
| RSET / RGET / RDEL / RMOD / REXIST | 红黑树 |
| HSET / HGET / HDEL / HMOD / HEXIST | 哈希表 |
| SSET / SGET / SDEL / SMOD / SEXIST | 跳表 |
| SAVE | 立即全量持久化到快照文件 |
| INFO | 运行状态：持久化统计、主从复制状态 |
| DBSIZE | 数据总条数 |
| DEBUG DIGEST | 整个数据集的摘要（主从一致性校验用） |
| CONFIG GET &lt;配置项&gt; | 查询当前生效的配置 |
| PING / ECHO | 连通性测试 |
| COMMAND / SELECT | 兼容 redis-cli、redis-benchmark 启动时发送的命令 |

SET 对已存在的 key 会覆盖（与 Redis 一致）；MOD 只修改已存在的 key，不存在时返回 `-ERR no such key`。

### 3.3 实现要点

- **半包**：解析函数返回已消费的字节数。数据不完整时不执行、不丢弃，留在接收缓冲区，等下一次 recv 后再解析。
- **pipeline**：一次收到多条命令时依次执行，回复按顺序追加到发送缓冲区。
- **大 key / 大 value**：接收缓冲区按需翻倍扩容；一次 send 发不完时记录发送位置，等下一次 EPOLLOUT 继续发送。单个参数最大 512MB。
- **零拷贝解析**：参数直接指向接收缓冲区，只把参数末尾的 `\r` 改成 `\0`。
- **引擎表**：4 个引擎 × 5 个命令原来是 20 个 case，现在统一为一张引擎表：命令名 = 前缀 + 基础命令。

### 3.4 测试

**redis-cli：**

```bash
redis-cli -h 192.168.127.128 -p 2000
192.168.127.128:2000> set name tu
OK
192.168.127.128:2000> get name
"tu"
192.168.127.128:2000> hset k1 v1
OK
192.168.127.128:2000> save
OK
```

**hiredis：**

```bash
gcc -o hiredis_test hiredis_test.c -lhiredis
./hiredis_test 192.168.127.128 2000
```

**redis-benchmark：**

```bash
redis-benchmark -h 192.168.127.128 -p 2000 -t set,get -n 100000 -c 50 -q        # 50 并发
redis-benchmark -h 192.168.127.128 -p 2000 -t set,get -n 100000 -c 50 -P 16 -q  # pipeline 16
redis-benchmark -h 192.168.127.128 -p 2000 -t set,get -n 10000 -d 1048576 -q    # 1MB value
```

**Testcase：**

```bash
gcc -O2 -o Testcase tests/Testcase.c
./Testcase 192.168.127.128 2000 1   # 功能测试（四个引擎 + pipeline + 管理命令）
./Testcase 192.168.127.128 2000 2   # 长文章（读取 tests/article.txt）
./Testcase 192.168.127.128 2000 3   # 大 key / 大 value（1KB ~ 10MB，逐字节比对）
./Testcase 192.168.127.128 2000 0   # 四个引擎各 10 万次 SET 的 QPS
```

## 4. 配置文件与日志

### 4.1 配置项（kvstore.conf）

| 配置项 | 默认值 | 说明 |
|---|---|---|
| bind | 0.0.0.0 | 监听地址，127.0.0.1 表示只允许本机连接 |
| port | 2000 | 客户端端口 |
| loglevel | info | 日志级别：debug / info / warn / error |
| logfile | "" | 日志文件，留空则输出到终端 |
| persistence | snapshot | 持久化模式：snapshot（全量）/ journal（增量） |
| snapshot_file | snapshot.txt | 快照文件名 |
| journal_file | journal.txt | 增量日志文件名 |
| journal_fsync | everysec | journal 的 fsync 策略：always / everysec / no |
| role | master | 主从角色：master / slave |
| repl_port | 2050 | 主机：监听从机连接的端口 |
| master_ip / master_port | 127.0.0.1 / 2050 | 从机：主机的地址和 repl_port |

配置文件写错时（未知配置项、端口越界、IP 不合法等），会提示第几行出错并拒绝启动。

### 4.2 日志

输出格式：`时间 [级别] 文件:行号 内容`

```
2026-09-26 11:41:12.718 [INFO ] kvstore.c:618 kvstore starting, pid 2370
2026-09-26 11:41:12.719 [INFO ] reactor.c:228 reactor listening on 0.0.0.0:2000
```

| 级别 | 输出内容 |
|---|---|
| debug | 每个连接的建立/断开、每条广播给从机的命令（只在调试时开启） |
| info | 启动配置、数据加载、快照保存、从机上下线（默认） |
| warn | 警告，例如持久化文件末尾不完整 |
| error | 错误，例如端口被占用、文件无法打开 |

- **关闭无效日志**：原来每条写命令广播给从机时都会 printf 一次，每个连接断开也会打印。这些都在热路径上，会拖慢 QPS，现在改为 debug 级别，默认的 info 级别下不输出。
- **日志宏先判断级别，再格式化字符串**，所以关闭的日志几乎没有开销。
- **安全退出**：Ctrl+C 时，信号处理函数只设置一个标志（信号可能打断任意代码，在处理函数里做文件读写不安全）。事件循环被唤醒后，再完成保存数据和退出。

## 5. 增量持久化：io_uring 落盘

### 5.1 原来的问题

每条写命令都执行一次 `fwrite + fflush + fsync`。fsync 要等数据真正写到磁盘，一次要几百微秒到几毫秒，而且是在事件循环里同步执行的，所以 journal 模式的 QPS 被磁盘拖到了几千。

### 5.2 现在的做法

```
写命令 ──memcpy──> j_active 内存缓冲区（攒一批）
                         │
     事件循环每轮 epoll_wait 之前（journal_before_sleep）
                         │  整批交换到 j_flight
                         ▼
              io_uring writev（一批命令一次提交）
                         │  等待写入内核页缓存（微秒级）
                         ▼
                  发送这批命令的回复
                         │
         fsync 按策略执行（everysec：io_uring 异步 fsync，不阻塞）
```

- **写命令不碰磁盘**：只把 RESP 数据拷贝进内存缓冲区。
- **批量写**：一轮事件循环里的所有写命令合成一次 io_uring writev。测试中 5000 条 pipeline 命令只用了 7 次 writev。
- **双缓冲**：`j_flight` 写入文件时，新命令继续追加到 `j_active`。同一时刻只有一个 writev 在进行，保证文件内容的顺序与命令顺序一致。
- **先写入内核再回复**：客户端只要收到回复，即使进程被 kill -9，数据也不会丢。
- **fsync 策略**（与 Redis `appendfsync` 相同）：

| 策略 | 行为 | 断电可能丢失 |
|---|---|---|
| always | write 与 fsync 用 `IOSQE_IO_LINK` 链接成一组提交，fsync 完成后才回复；同一轮的多条命令只 fsync 一次（组提交） | 不丢 |
| everysec（默认） | 每秒由 io_uring 异步 fsync 一次，不阻塞事件循环 | 最多 1 秒 |
| no | 不主动 fsync，由操作系统决定 | 取决于操作系统 |

- **兼容性**：只使用 `IORING_OP_WRITEV` 和 `IORING_OP_FSYNC`，内核 5.1 及以上即可。io_uring 初始化失败时，自动退化为同步 `pwrite + fdatasync`，功能不变。

### 5.3 QPS 对比（redis-benchmark SET）

<!-- 在 kv1 上运行 bash tests/test_journal.sh，最后一段会输出三种策略的 QPS，填入下表 -->

| journal 模式 | 1 连接 | 50 连接 |
|---|---|---|
| 旧：每条命令 fsync | 待测 | 待测 |
| 新：always | 待测 | 待测 |
| 新：everysec | 待测 | 待测 |
| 新：no | 待测 | 待测 |
| snapshot（参考上限） | 待测 | 待测 |

- **everysec** 在并发场景下与 snapshot 模式基本持平。
- **always** 在单连接时不比旧版快：必须等 fsync 完成才能回复，fsync 本身就是瓶颈；而且 io_uring 处理普通文件时，要交给内核的 io-wq 工作线程执行，多一次线程切换。它的优势在并发场景：多个连接的命令合并成一次 fsync（组提交）。

可以用 `INFO` 命令观察批量效果：

```
journal_commands:120000   写命令条数
journal_writes:44576      writev 次数（每次包含一批命令）
journal_fsyncs:1          fsync 次数
```

## 6. 主从复制

### 6.1 部署

主机和从机是同一个程序，由配置文件的 `role` 决定角色：

| 机器 | 角色 | 配置 |
|---|---|---|
| kv1 192.168.127.128 | 主机 | `role master`，`repl_port 2050` |
| kv2 192.168.127.129 | 从机 | `role slave`，`master_ip 192.168.127.128`，`master_port 2050` |
| kv3 192.168.127.130 | 客户端 | redis-cli / redis-benchmark / Testcase |

```bash
# kv1
./kvstore kvstore.conf                  # role master

# kv2（复制一份配置，把 role 改成 slave）
cp kvstore.conf slave.conf
sed -i 's/^role .*/role slave/' slave.conf
./kvstore slave.conf

# kv3
redis-cli -h 192.168.127.128 -p 2000 set name tu     # 写主机
redis-cli -h 192.168.127.129 -p 2000 get name        # 读从机 -> "tu"
redis-cli -h 192.168.127.129 -p 2000 set name x      # 从机只读 -> READONLY
redis-cli -h 192.168.127.128 -p 2000 info            # 主机：connected_slaves、各从机的同步状态
redis-cli -h 192.168.127.129 -p 2000 info            # 从机：master_link_status、master_sync_done
```

### 6.2 同步流程

```
从机                                   主机（复制线程）                      主机（主线程）
 │ 清空本地数据                           │                                    │ 处理客户端命令
 │ ── SYNC ──────────────────────────>   │                                    │
 │                                       │ 加数据锁 g_data_lock ─────────────> │ （所有命令暂停）
 │                                       │ 遍历全部数据生成 RESP 快照           │
 │                                       │ + SYNCDONE 标记，放进发送缓冲区      │
 │                                       │ 标记从机在线                         │
 │                                       │ 解锁 ────────────────────────────> │ （继续处理）
 │ <── 快照（异步发送，可能要几秒） ──── │                                    │ 写命令 ──> 追加到该从机发送缓冲区
 │ <── SYNCDONE ──────────────────────── │                                    │
 │ <── 快照期间及之后的写命令 ────────── │ <───────────────────────────────── │
```

- **同步过程中主机继续写入**：生成快照时只在数据锁里停一下（10 万条数据约 100ms），传输是异步的，传输期间主机正常处理写命令。以加锁的时刻为分界点：之前的写入都在快照里，之后的写入都追加在快照后面发给从机。所以既不丢失，也不乱序。
- **从机读取数据**：从机的主线程照常对外提供读服务，写命令返回 `READONLY`。复制线程负责执行主机发来的命令。
- **线程安全**：每条命令都在 `g_data_lock` 内执行，无竞争时开销约几十纳秒。已用 ThreadSanitizer 验证没有数据竞争。
- **不阻塞主线程**：写命令只追加到内存缓冲区（双缓冲），每轮事件循环统一唤醒一次复制线程，由复制线程负责发送。从机积压超过 512MB 会被断开，防止主机内存被撑爆。
- **断线重连**：从机每秒重连一次，连上后重新全量同步。主机重启、从机重启都能自动恢复。
- **一致性校验**：`DEBUG DIGEST` 返回整个数据集的摘要（每条数据哈希后异或，与遍历顺序无关）。主从摘要相同，即数据完全一致。

### 6.3 测试覆盖（tests/test_replication.sh）

| 场景 | 验证方式 |
|---|---|
| 全量同步 | 主从 DBSIZE、DIGEST 相同 |
| 实时复制 SET/MOD/DEL/覆盖 | 从机读到最新值，摘要一致 |
| 从机只读 | 写命令返回 READONLY，且数据不变 |
| **同步期间主机持续写入** | redis-benchmark 持续写入时启动从机，最终摘要一致，INFO 中 `writes_during_sync` > 0 |
| 多个从机 | 一条写命令同时到达两个从机 |
| 从机下线后重启 | 下线期间的写入在重新同步后存在 |
| 主机重启 | 从机检测到断线（link down）、期间仍可读、自动重连并同步 |
| 10MB 大 value | 逐字节一致 |
| journal 模式主机 | 复制同样生效 |

## 7. 开发过程中修复的问题

| 问题 | 现象 / 发现方式 | 修复 |
|---|---|---|
| 每条命令清零约 8MB 缓冲区 | QPS 只有 echo 的一半；单独压测服务端处理速度定位 | static 缓冲区，去掉多余 memset |
| 半包未处理 | 数据不完整也执行，send 后丢弃剩余数据 | 解析返回消费字节数，保留半包 |
| 哈希表槽位未初始化 | 退出时崩溃；gdb 看到指针值 `0x676f6c2e726f7272` 即 "rror.log"，是 malloc 重用了配置文件的缓冲区 | 分配后 memset 清零（数组、红黑树哨兵同样修复） |
| journal 先回复后写入 | 10MB value 写完立刻 kill -9，数据丢失 | 等 writev 进入内核后再回复 |
| 信号处理函数中读写文件 | 非异步信号安全 | 处理函数只设标志，事件循环中退出 |
| snapshot 模式不广播给从机 | 从机收不到任何更新 | 写命令统一经 propagate 传播 |
| 同步 journal 文件与加入广播列表之间有空档 | 空档期间的写入丢失 | 加锁生成快照 + 同时登记从机 |
| 主线程对从机阻塞 send | 从机卡住，主机跟着卡住 | 复制线程异步发送 |
| 跨线程读写计数器 | ThreadSanitizer 报告数据竞争 | 原子操作；积压检查只访问加锁的缓冲区 |
| 引擎 destroy 内存泄漏 | 红黑树循环条件写反，一个节点都没释放；数组、哈希表漏释放 key/value | 重写 destroy，valgrind 验证 0 泄漏 |

## 8. 已知限制

- key / value 以 C 字符串存储，不支持内容中包含 `\0` 字节。
- 哈希表桶数固定为 1024 且不扩容，数据量达到十几万条时查找退化，HSET 的 QPS 明显下降。
- 主从复制每次重连都是全量同步，尚未实现基于复制偏移量的部分重同步（类似 Redis PSYNC）。
- 协程（hook）模式下单连接可用，多连接并发时会卡住（NtyCo 调度问题），建议使用默认的 reactor 模式；io_uring 网络模式已测试通过。