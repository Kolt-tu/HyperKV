#include "nty_coroutine.h"
#include <arpa/inet.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "server.h"
#include "log.h"

/*
 * NtyCo 协程网络模型
 * 每个客户端连接独立分配一个协程：
 *   nty_recv -> kvs_handler 解析执行（支持半包、Pipeline、批量命令）-> kvs_before_sleep 提交落盘/主从 -> nty_send
 */
void server_reader(void *arg) {
    int fd = *(int *)arg;
    free(arg);

    LOG_DEBUG("client connected: fd=%d (ntyco coroutine)", fd);

    int rsize = BUFFER_INITIAL_SIZE, rlen = 0;
    char *rbuf = (char *)malloc(rsize);
    char *wbuf = NULL;
    int wlen = 0, wsize = 0;

    if (!rbuf) {
        nty_close(fd);
        return;
    }

    while (1) {
        if (rsize - rlen < 16384) {
            int nsize = rsize * 2;
            char *p = (char *)realloc(rbuf, nsize);
            if (!p) break;
            rbuf = p;
            rsize = nsize;
        }

        ssize_t ret = nty_recv(fd, rbuf + rlen, rsize - rlen, 0);
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        if (ret <= 0) break;
        rlen += (int)ret;

        int consumed = kvs_handler(rbuf, rlen, &wbuf, &wlen, &wsize);
        if (consumed < 0) {
            if (wlen > 0) nty_send(fd, wbuf, wlen, 0);
            break;
        }
        if (consumed > 0) {
            rlen -= consumed;
            if (rlen > 0) memmove(rbuf, rbuf + consumed, rlen);
        }

        /* 提交落盘及主从复制 */
        kvs_before_sleep();

        if (wlen > 0) {
            ssize_t sent = nty_send(fd, wbuf, wlen, 0);
            if (sent < (ssize_t)wlen) break;
            wlen = 0;
        }
    }

    LOG_DEBUG("client disconnected: fd=%d (ntyco coroutine)", fd);
    nty_close(fd);
    free(rbuf);
    free(wbuf);
}

static const char *g_hook_ip = "0.0.0.0";
static unsigned short g_hook_port = 2000;

void server(void *arg) {
    (void)arg;
    int fd = nty_socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return;

    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (char *)&reuse, sizeof(reuse));

    struct sockaddr_in local;
    memset(&local, 0, sizeof(local));
    local.sin_family = AF_INET;
    local.sin_port = htons(g_hook_port);
    inet_pton(AF_INET, g_hook_ip, &local.sin_addr);

    if (bind(fd, (struct sockaddr *)&local, sizeof(struct sockaddr_in)) < 0) {
        LOG_ERROR("bind %s:%d failed", g_hook_ip, g_hook_port);
        exit(1);
    }

    listen(fd, 1024);
    LOG_INFO("ntyco coroutine server listening on %s:%d", g_hook_ip, g_hook_port);

    while (1) {
        struct sockaddr_in remote;
        socklen_t len = sizeof(struct sockaddr_in);
        int cli_fd = nty_accept(fd, (struct sockaddr *)&remote, &len);
        if (cli_fd < 0) continue;

        int *pfd = (int *)malloc(sizeof(int));
        if (!pfd) {
            nty_close(cli_fd);
            continue;
        }
        *pfd = cli_fd;
        nty_coroutine *read_co = NULL;
        nty_coroutine_create(&read_co, server_reader, pfd);
    }
}

int hook_main(const char *ip, unsigned short port, msg_handler handler) {
    kvs_handler = handler;
    g_hook_ip = ip;
    g_hook_port = port;

    nty_coroutine *co = NULL;
    nty_coroutine_create(&co, server, NULL);
    nty_schedule_run();
    return 0;
}
