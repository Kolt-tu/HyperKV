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
- 注意事项：ubantu系统
    * 报错1：
    ```
    fatal error: jemalloc/jemalloc.h: No such file or directory
    #include <jemalloc/jemalloc.h>
            ^~~~~~~~~~~~~~~~~~~~~
            compilation terminated.
    ```
    * 解决：安装jemalloc(高性能内存分配库)    
    ```
    sudo apt update
    sudo apt install -y libjemalloc-dev 
    ```
    * 报错2：
    ```
    fatal error: liburing.h: No such file or directory
         #include <liburing.h>
                  ^~~~~~~~~~~~
       compilation terminated.
    ```   
    * 解决：安装liburing (Linux 内核的异步 IO 框架（IO_uring）)
    ```
    sudo apt install -y liburing-dev
    ```
## 2. 测试代码

### 2.1 持久化

为了方便测试使用简单案例分析：

```
void easy_testcase(int connfd){
    testcase(connfd, "SET Teacher tu", "OK\r\n", "SET-Teacher");
    testcase(connfd, "SET Doctor long", "OK\r\n", "SET-Doctor");
    testcase(connfd, "SET Student qing", "OK\r\n", "SET-Student");
    testcase(connfd, "SET Chef cola", "OK\r\n", "SET-Chef");
    testcase(connfd, "SET Electrician klot", "OK\r\n", "SET-Electrician");
    testcase(connfd, "GET Teacher", "tu\r\n", "GET-Teacher");
    testcase(connfd, "GET Doctor", "long\r\n", "GET-Doctor");
    testcase(connfd, "EXIST Teacher", "EXIST\r\n", "EXIST-Teacher");
    testcase(connfd, "MOD Teacher TU", "OK\r\n", "MOD-Teacher");
    testcase(connfd, "DEL Teacher", "OK\r\n", "DEL-Teacher");
}
```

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

第三个参数代表 0->easy_testcase

断开后重启服务端和客户端，通过网络编程发送LOAD恢复
### 2.2 多条指令执行

```
#define Multi_CMD \
"MULTI\n" \
"SET K1 V1\n" \
"GET K1\n" \
"MOD K1 V2\n" \
"EXIST K1\n" \
"DEL K1\n" \
"GET K1\n" \
"END"
```

#### 客户端运行

```bash
./Testcase 192.168.134.130 2000 1
```
第三个参数代表 1->Multi_testcase
### 2.3 发送长文章(1000字节)


#### 客户端运行

```bash
./Testcase 192.168.134.130 2000 2
```
第三个参数代表 2->Article_testcase
### 2.4 主从同步

#### 客户端运行

```bash
./slaveserver
```

### 2.5 内存池性能比对（10w QPS）

#### echo对比（基准测试）

测试10条简单收发：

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

- 耗时：3到6毫秒

- QPS：1666-3333

#### 性能对比（客户端运行命令）
```bash
./Testcase 192.168.134.130 2000 3
```      
第三个参数代表 3->testcase_10w
##### 10w测试结果

|引擎|耗时（timeused）|QPS|
|---|---|---|
|array|176170 ms|567|
|rbtree|96291 ms|1038|
|hash|120793 ms|827|
|skiptable|85233 ms|1173|
|echo|62203 ms|1607|

#### 结论
mempool、kvs_malloc、jemalloc的QPS均比echo测试略低
