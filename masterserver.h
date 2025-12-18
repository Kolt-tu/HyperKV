#ifndef MASTERSERVER_H
#define MASTERSERVER_H

// 新增：malloc/free 依赖的头文件
#include <stdlib.h>
// 新增：time() 函数依赖的头文件（主线程用到了time(NULL)）
#include <time.h>

// 原有头文件保留
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <string.h>
#include <pthread.h>
#include <inttypes.h>
#include <errno.h>

// 配置宏（根据你的需求调整）
#define LISTEN_IP "192.168.134.130"
#define LISTEN_PORT 2025  // 统一主从端口
#define BUF_SIZE 4096
#define MASTER_FILE "journal.txt"

// 文件元信息结构体
typedef struct {
    char filename[256];
    off_t file_size;
} FileMeta;

// 发送文件的线程参数（传递多个变量给线程）
typedef struct {
    int slave_fd;               // 从节点连接fd
    struct sockaddr_in slave_addr; // 从节点地址
    FileMeta file_meta;         // 文件元信息
} SendFileArgs;

// 函数声明
void *accept_thread(void *arg);    // accept专用线程
void *send_file_thread(void *arg); // 发送文件线程
int master_main();                 // 主函数

#endif