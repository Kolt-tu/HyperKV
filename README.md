# README

## 1. 使用说明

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
|array|176170 ms|567|
|rbtree|96291 ms|1038|
|hash|120793 ms|827|
|skiptable|85233 ms|1173|
|echo|62203 ms|1607|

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