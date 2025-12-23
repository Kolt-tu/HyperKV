#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
// 主机连接信息
#define MASTER_IP "127.0.0.1"  // 主机IP
#define BUF_SIZE 8192          // 通信缓冲区大小

int connect_to_master(int master_port);
int initial_sync(int sockfd);
void realtime_sync(int sockfd);
