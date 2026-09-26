# README

## 1. 使用说明

### 1.0 环境依赖

测试环境：Ubuntu 20.04，内核 5.4 及以上（io_uring 需要）。

| 依赖 | 用途 | 安装方式 |
|---|---|---|
| build-essential | gcc、make 等编译工具 | apt |
| git | 拉取代码和子模块 | apt |
| libjemalloc-dev | 内存分配器（链接后替换系统 malloc） | apt |
| liburing | io_uring 网络/落盘 | Ubuntu 22.04+ 用 apt；20.04 源里没有，需源码编译 |
| NtyCo | 协程库（hook 模式使用） | 项目子模块，随项目编译 |

#### 方式一：一键安装（推荐）

克隆仓库后，在项目根目录执行：

```bash
bash install_deps.sh
```

脚本会自动安装上述依赖、编译子模块和主机程序。

#### 方式二：手动安装

```bash
sudo apt update
sudo apt install -y build-essential git libjemalloc-dev

# Ubuntu 22.04 及以上：
sudo apt install -y liburing-dev

# Ubuntu 20.04（源里没有 liburing-dev，需源码编译）：
git clone --depth 1 --branch liburing-2.5 https://github.com/axboe/liburing.git
cd liburing
./configure --prefix=/usr
make -j$(nproc)
sudo make install
sudo ldconfig
cd ..
```

检查是否安装成功：

```bash
gcc --version
make --version
ls /usr/include/liburing.h
```

### 1.1 克隆仓库

```bash
git clone http://gitlab.0voice.com/tulongqing/kvstore.git
cd kvstore
git submodule update --init --recursive
cd submodule
make
cd ..
```

### 1.2 编译项目

- 服务端编译：

    ```bash
    make
    ```

- 客户端编译：

    ```bash
    gcc -o Testcase Testcase.c
    ```

## 2. 测试代码
### 2.1 持久化（10w ）

#### 2.1.1 echo对比（测试10w条简单收发）

- 服务端运行：

    ```bash
    gcc -o echo_server echo_server.c
    ./echo_server
    ```
- 客户端运行：

    ```bash
    gcc -o echo_client echo_client.c
    ./echo_client
    ```

#### echo测试结果

- 耗时：62203 ms

- QPS：1607

#### 2.1.2 性能对比

#### 服务端运行说明

第三个参数代表持久化模式：0->snapshot；1->journal

- 全量持久化（保存至snapshot.txt）：

    ```bash
    ./kvstore 2000 0
    ```

- 增量持久化（保存至journal.txt）：

    ```bash
    ./kvstore 2000 1
    ```

#### 客户端运行

```bash
./Testcase 192.168.134.130 2000 0
```

第三个参数代表 0->testcase_10w

##### 10w测试结果

|引擎|耗时（timeused）|QPS|
|---|---|---|
|array|287796 ms|347|
|rbtree|179279 ms|557|
|hash|197690 ms|505|
|skiptable|184077 ms|543|
|echo|183679 ms|544|

#### 2.1.2 测试持久化 + 网络助手发送多条指令
服务端断开重新运行，测试代码如下
```bash
-2\r\n$3\r\nGET\r\n$13\r\nteacher099999\r\n
-2\r\n$4\r\nRGET\r\n$13\r\nteacher099999\r\n
-2\r\n$4\r\nHGET\r\n$13\r\nteacher099999\r\n
-2\r\n$4\r\nSGET\r\n$13\r\nteacher099999\r\n
```
### 2.2 主从同步 

#### 从机编译运行（进入kvstoreslave文件）

```bash
cd submodule
make
cd ..
make
./kvstore_slave 2050
```

### 2.3 多条指令执行

```
#define Multi_CMD \
"-3\r\n$3\r\nSET\r\n$5\r\nk1 \r\n\r\n$5\r\nv1 \r\n\r\n" \
"-2\r\n$3\r\nGET\r\n$5\r\nk1 \r\n\r\n" \
"-3\r\n$3\r\nMOD\r\n$5\r\nk1 \r\n\r\n$5\r\nv2 \r\n\r\n" \
"-2\r\n$5\r\nEXIST\r\n$5\r\nk1 \r\n\r\n" \
"-2\r\n$3\r\nDEL\r\n$5\r\nk1 \r\n\r\n" \
"-2\r\n$3\r\nGET\r\n$5\r\nk1 \r\n\r\n"
```

#### 客户端运行

```bash
./Testcase 192.168.134.130 2000 1
```
第三个参数代表 1->Multi_testcase
### 2.4 发送长文章


#### 客户端运行

```bash
./Testcase 192.168.134.130 2000 2
```
第三个参数代表 2->Article_testcase

#### 测试（网络助手）
```bash
+2\r\n$3\r\nGET\r\n$18\r\narticle_3b8d1f6a\r\n\r\n
```

## 3. 兼容 Redis 协议（redis-cli / hiredis / redis-benchmark）

### 3.1 协议说明

请求使用标准 RESP 协议，也支持内联命令（`PING\r\n`、`SET k v\r\n`）：

```
*3\r\n$3\r\nSET\r\n$3\r\nkey\r\n$5\r\nvalue\r\n
```

回复与 Redis 一致：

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
| SAVE | 立即全量持久化到 snapshot.txt |
| PING / ECHO | 连通性测试 |
| COMMAND / CONFIG GET / SELECT | 兼容 redis-cli、redis-benchmark 启动时发送的命令 |

SET 对已存在的 key 会覆盖（与 Redis 一致）；MOD 只修改已存在的 key，不存在返回 `-ERR no such key`。

### 3.3 实现要点

- **半包**：解析函数返回已消费的字节数，数据不完整时不执行、不丢弃，留在接收缓冲区等下一次 recv。
- **pipeline**：一次收到多条命令时依次执行，回复按顺序追加到发送缓冲区。
- **大 key / 大 value**：接收缓冲区按需翻倍扩容；一次 send 发不完时记录发送位置，等下一次 EPOLLOUT 继续发送。单个参数最大 512MB。
- **零拷贝解析**：参数直接指向接收缓冲区，只把参数末尾的 `\r` 改成 `\0`。

### 3.4 测试

客户端机器安装 Redis 工具和 hiredis：

```bash
sudo apt install -y redis-tools libhiredis-dev
```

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
gcc -O2 -o Testcase slavekvstore/Testcase.c
./Testcase 192.168.127.128 2000 1   # 功能测试（四个引擎 + pipeline + 管理命令）
./Testcase 192.168.127.128 2000 2   # 长文章（需要 article.txt）
./Testcase 192.168.127.128 2000 3   # 大 key / 大 value（1KB ~ 10MB，逐字节比对）
./Testcase 192.168.127.128 2000 0   # 四个引擎各 10w 次 SET 的 QPS
```

### 3.5 已知限制

- key/value 以 C 字符串存储，不支持内容中包含 `\0` 字节。
- hook（NtyCo 协程）模式下单连接可用，多连接并发时会卡住（NtyCo 调度问题）；默认使用 reactor 模式，io_uring 模式也已测试通过。
- 从机（slavekvstore）暂未同步修改，主从复制在后续步骤统一改造。