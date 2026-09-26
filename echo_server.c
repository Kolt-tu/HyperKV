// echo_server.c —— QPS 对照组：与 kvstore 相同的单线程 epoll 模型，只回显不处理
// 编译：gcc -O2 -o echo_server echo_server.c
// 运行：./echo_server 2001
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <netinet/in.h>

#define MAX_EVENTS 1024
#define BUF_SIZE   16384

int main(int argc, char *argv[]) {
    int port = (argc > 1) ? atoi(argv[1]) : 2001;

    int listenfd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(listenfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (bind(listenfd, (struct sockaddr *)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }
    listen(listenfd, 128);
    printf("echo server listening on %d\n", port);

    int epfd = epoll_create(1);
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = listenfd };
    epoll_ctl(epfd, EPOLL_CTL_ADD, listenfd, &ev);

    struct epoll_event events[MAX_EVENTS];
    char buf[BUF_SIZE];
    while (1) {
        int n = epoll_wait(epfd, events, MAX_EVENTS, -1);
        for (int i = 0; i < n; i++) {
            int fd = events[i].data.fd;
            if (fd == listenfd) {
                int connfd = accept(listenfd, NULL, NULL);
                if (connfd < 0) continue;
                struct epoll_event cev = { .events = EPOLLIN, .data.fd = connfd };
                epoll_ctl(epfd, EPOLL_CTL_ADD, connfd, &cev);
                printf("client connected: %d\n", connfd);
            } else {
                int len = recv(fd, buf, sizeof(buf), 0);
                if (len <= 0) {
                    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
                    close(fd);
                    printf("client disconnected: %d\n", fd);
                    continue;
                }
                send(fd, buf, len, 0);
            }
        }
    }
    return 0;
}
