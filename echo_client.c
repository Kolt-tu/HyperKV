// echo_client.c —— QPS 对照组客户端：一问一答发 10w 次
// 编译：gcc -O2 -o echo_client echo_client.c
// 运行：./echo_client <服务器IP> <端口>    例如 ./echo_client 192.168.1.101 2001
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>

#define COUNT 100000
#define TIME_SUB_MS(tv1, tv2) ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)

int main(int argc, char *argv[]) {
    if (argc != 3) {
        printf("usage: %s <ip> <port>\n", argv[0]);
        return -1;
    }
    int connfd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr(argv[1]);
    addr.sin_port = htons(atoi(argv[2]));
    if (connect(connfd, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("connect"); return -1; }

    // 与 Testcase 中 SET 命令长度相近，保证对比公平
    const char *msg = "*3\r\n$3\r\nSET\r\n$13\r\nteacher000000\r\n$2\r\ntu\r\n";
    int len = strlen(msg);
    char result[1024];

    struct timeval begin, end;
    gettimeofday(&begin, NULL);
    for (int i = 0; i < COUNT; i++) {
        if (send(connfd, msg, len, 0) < 0) { perror("send"); return -1; }
        int got = 0;
        while (got < len) {                      // 收满再发下一条
            int n = recv(connfd, result, sizeof(result), 0);
            if (n <= 0) { perror("recv"); return -1; }
            got += n;
        }
    }
    gettimeofday(&end, NULL);
    int time_used = TIME_SUB_MS(end, begin);
    printf("echo testcase --> timeused:%d ms, qps:%d\n", time_used, COUNT * 1000 / time_used);
    close(connfd);
    return 0;
}
