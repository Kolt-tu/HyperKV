#include <pthread.h>

#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 从机连接结构体
typedef struct {
    int sockfd;                // 从机套接字
    struct sockaddr_in addr;   // 从机地址
    pthread_t thread;          // 处理从机的线程
} slave_t;

// 从机列表（动态数组）
#define MAX_SLAVES 10
static slave_t slaves[MAX_SLAVES] = {0};
static int slave_count = 0;
static pthread_mutex_t slave_mutex = PTHREAD_MUTEX_INITIALIZER;  // 保护从机列表的互斥锁

void broadcast_to_slaves(const char *resp_cmd, int resp_len);
void master_init(int slave_port);