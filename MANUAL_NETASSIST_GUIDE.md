# kvstore 网络调试助手（NetAssist）全手动交互演示指南

> **核心价值**：
> 相比于自动化黑盒脚本，使用 Windows 桌面上的 **网络调试助手（NetAssist）** 或终端原生工具手动连接服务端发送指令，可以直观看到：
> 1. **TCP Socket 实时交互**：发送纯文本指令，秒级返回标准 RESP 响应（如 `+OK\r\n`、`+PONG\r\n`）。
> 2. **服务端实时日志联动**：发送 `SAVE` 时，可在服务端终端亲眼目睹 **`io_uring` 落盘**、**CRC32 校验码计算** 与 **数据集记录数** 的日志刷新。
> 3. **主从链路透明比对**：在 Master 写入，在 Slave 调试助手中立即查询到最新数据。

---

## 1. 网络调试助手（NetAssist）配置连接

你的 Windows 桌面上已就绪 `C:\Users\17446\Desktop\NetAssist.exe`，双击打开后按如下配置：

```mermaid
flowchart LR
    NA["Windows 桌面\nNetAssist.exe"] -->|"TCP 客户端\n192.168.127.128:2000"| M["kv1 (Master)\n终端输出 io_uring 落盘日志"]
    NA -.->|"TCP 客户端\n192.168.127.129:2001"| S["kv2 (Slave)\n验证实时同步与读取"]
```

### 1.1 参数配置步骤
1. **协议类型**：选择 **`TCP Client`（TCP 客户端）**
2. **远程主机**：
   - 连接 Master（主机）：填 **`192.168.127.128`**，端口填 **`2000`**
   - 连接 Slave（从机）：填 **`192.168.127.129`**，端口填 **`2001`**
3. **关键选项设置**：
   - 接收设置：选择 **`ASCII`**（文本模式显示）
   - 发送设置：选择 **`ASCII`**
   - **必选勾选**：勾选 **【自动发送附加位】** 或 **【发送新行】/【追加 \r\n】**
     *(注：kvstore 服务端采用行内文本/RESP 协议，以 `\r\n` 作为一条指令的结束标记)*
4. 点击 **【连接】** 按钮，状态变为已连接即可开始手动发送。

---

## 2. 核心演示一：手动执行全量持久化 `SAVE` 与 `mmap` 恢复

### 步骤 1：启动 Master 服务端
在 FinalShell 的 **`kv1`** 终端运行：
```bash
cd /home/kv1/share/kvstore
./kvstore master.conf
```

### 步骤 2：在网络助手中写入数据并发送 `SAVE`
在 NetAssist 输入框中输入以下指令并点击 **【发送】**：

| 发送指令 | NetAssist 接收窗口回显 | 说明 |
|---|---|---|
| `PING` | `+PONG` | 心跳自测连通性 |
| `SET course linux_kernel` | `+OK` | 写入一条测试数据 |
| `HSET user:1001 king` | `+OK` | 在哈希引擎中写入数据 |
| `DBSIZE` | `:2` | 查询当前数据总量（显示为 2 条） |
| **`SAVE`** | **`+OK`** | **手动触发全量快照持久化** |

### 步骤 3：观察 Master 终端的底层日志刷新（重点亮点）
当你发送 `SAVE` 的瞬间，`kv1` 终端会立即打出如下日志：
```text
[INFO ] kvstore.c:352 snapshot saved to snapshot.rdb (format=dataset, records=2, bytes=..., crc32=0x3f2809a8, flush=io_uring) in 1 ms
```
> **现场讲解亮点**：
> 1. `format=dataset`：证明保存的是紧凑二进制**数据集**，而不是单纯保存命令。
> 2. `flush=io_uring`：证明磁盘落盘经由 Linux 最先进的异步 I/O 框架 **io_uring** 完成。
> 3. `crc32=0x...`：证明快照文件在落盘时计算并注入了 **IEEE 802.3 CRC32 校验码**，防数据损坏与篡改。

### 步骤 4：模拟宕机与冷启动 `mmap` 零拷贝恢复
1. 在 **`kv1`** 终端按 `Ctrl+C` 或输入：
   ```bash
   pkill -9 kvstore
   ```
2. 重新启动服务端：
   ```bash
   ./kvstore master.conf
   ```
3. 观察终端首屏加载日志：
   ```text
   [INFO ] kvstore.c:480 loaded snapshot snapshot.rdb via mmap (format=dataset, records=2, bytes=..., crc32=0x3f2809a8 verified) in 0 ms
   ```
4. 在 NetAssist 重新点击【连接】，发送查询指令验证数据完璧归赵：
   ```text
   GET course        -> 收到: $12\r\nlinux_kernel\r\n
   HGET user:1001    -> 收到: $4\r\nking\r\n
   ```

---

## 3. 核心演示二：跨机真实主从同步（Master 写 -> Slave 查）

在 FinalShell 中保持 `kv1` 和 `kv2` 打开。

### 步骤 1：启动 Slave 服务端（`kv2`）
在 **`kv2`** 终端执行：
```bash
cd /home/kv2/share/kvstore
./kvstore slave.conf
```
终端会输出连接 `192.168.127.128:2050` 并成功握手完成全量快照同步的日志：
```text
[INFO ] replication: connected to master 192.168.127.128:2050
[INFO ] replication: full sync complete, loaded snapshot via mmap
```

### 步骤 2：在网络助手中连接 Master 发送实时写入
在 NetAssist 中（连接 `192.168.127.128:2000`）发送：
```text
SET city beijing
RSET score 99
```
收到 `+OK`。

### 步骤 3：在网络助手新建窗口连接 Slave 验证读取
在 NetAssist 中新建一个连接或断开重连到 **`192.168.127.129:2001`**（从机）：
```text
GET city          -> 返回: $7\r\nbeijing\r\n
RGET score        -> 返回: $2\r\n99\r\n
```
> **现场讲解亮点**：Master 写入的同时，增量命令流毫秒级跨物理机同步到从机，从机即刻可读！

---

## 4. 常用交互指令速查表（可直接复制粘贴到网络助手）

| 业务分类 | 发送指令 | 预期返回 | 作用说明 |
|---|---|---|---|
| **状态/探活** | `PING` | `+PONG` | 检测服务端网络与协程状态 |
| | `INFO` | 大段文本 | 打印网络模型 `ntyco`、分配器 `jemalloc`、持久化配置等详细运行态 |
| | `DBSIZE` | `:数字` | 返回当前内存中所有引擎的数据总条数 |
| **持久化** | **`SAVE`** | **`+OK`** | **手动触发全量持久化 (io_uring 落盘)** |
| | `FLUSHALL` | `+OK` | 清空所有引擎内存数据 |
| **数据一致性校验** | `DEBUG DIGEST` | `$16\r\n16位哈希` | 计算全量数据的 64 位哈希指纹（主从比对该指纹一致即证明数据 100% 同步） |
| **数组引擎 (Array)** | `SET k1 v1` | `+OK` | 写入 |
| | `GET k1` | `$2\r\nv1` | 读取 |
| | `MOD k1 v2` | `+OK` | 修改 |
| | `EXIST k1` | `:1` | 判断存在（1 存在，0 不存在） |
| | `DEL k1` | `:1` | 删除 |
| **红黑树引擎 (RBTree)** | `RSET rk1 rv1` | `+OK` | 树引擎插入 |
| | `RGET rk1` | `$3\r\nrv1` | 树引擎查询 |
| **哈希表引擎 (Hash)** | `HSET hk1 hv1` | `+OK` | FNV-1a 哈希桶插入 |
| | `HGET hk1` | `$3\r\nhv1` | 哈希查询 |
| **跳表引擎 (Skiptable)**| `SSET sk1 sv1` | `+OK` | 跳表有序插入 |
| | `SGET sk1` | `$3\r\nsv1` | 跳表查询 |
| **批量处理 (Batch)** | `MSET a 1 b 2 c 3` | `+OK` | 单条指令原子批量插入多组 KV |
| | `MGET a b c` | `*3...` | 批量获取多个 key 的值 |

---

## 5. 万级与十万级数据的混合演示建议

对于 10w 条级的大规模数据：
* **数据灌入**：纯靠手工在网络助手里输入 10w 条耗时较长，推荐在客户端 **`kv3`** 执行：
  ```bash
  # 在 kv3 上往 kv1 灌入 10w 条数据
  ./Testcase 192.168.127.128 2000 snap_insert 100000
  ```
* **手动交互**：数据灌入完成后，立刻切回 Windows 上的 **网络调试助手**：
  1. 发送 `DBSIZE` -> 亲眼看到返回 `:100000`。
  2. 发送 `SAVE` -> 亲眼看到服务端刷出 10w 条 `io_uring` 落盘与 CRC32 日志。
  3. `kill -9` 后重启 -> 发送 `DBSIZE` 再次确认为 `:100000`。
  4. 发送 `GET Key0`、`GET Key99999` -> 手动验证边界数据全部准确无误！

这种 **“批量压测注入 + 网络调试助手手动交互抽检验证”** 的组合，既展现了万级吞吐的大并发实力，又展示了对底层协议细节的绝对把控！
