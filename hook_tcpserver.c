#include "submodule/core/nty_coroutine.h"
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <fcntl.h>
#include <errno.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "server.h"
#include "log.h"
#include "kvstore.h"

/*
 * NtyCo 协程网络模型（持久 epoll 注册 + 批量 accept + 非阻塞直读直写）
 * 每个 fd 在连接生命周期内仅注册一次 epoll，仅在 EAGAIN 时让出调度，消除逐次 epoll_ctl 抖动。
 */

#define HOOK_MAX_FD 65536
static msg_handler kvs_handler = NULL;
static nty_coroutine *g_fd_co[HOOK_MAX_FD];

static void set_sock_fast(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0 && !(flags & O_NONBLOCK)) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
}

static ssize_t fast_co_recv(nty_schedule *sched, int fd, void *buf, size_t len) {
    while (1) {
        ssize_t ret = recv(fd, buf, len, 0);
        if (ret >= 0) return ret;
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (fd >= 0 && fd < HOOK_MAX_FD) {
                g_fd_co[fd] = sched->curr_thread;
                nty_coroutine_yield(sched->curr_thread);
                g_fd_co[fd] = NULL;
                continue;
            }
            return nty_recv(fd, buf, len, 0);
        }
        return -1;
    }
}

static ssize_t fast_co_send(nty_schedule *sched, int fd, const void *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t ret = send(fd, (const char *)buf + sent, len - sent, MSG_NOSIGNAL);
        if (ret > 0) {
            sent += (size_t)ret;
            continue;
        }
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (fd >= 0 && fd < HOOK_MAX_FD) {
                struct epoll_event ev;
                ev.events = EPOLLOUT | EPOLLERR | EPOLLHUP;
                ev.data.fd = fd;
                epoll_ctl(sched->poller_fd, EPOLL_CTL_MOD, fd, &ev);

                g_fd_co[fd] = sched->curr_thread;
                nty_coroutine_yield(sched->curr_thread);
                g_fd_co[fd] = NULL;

                ev.events = EPOLLIN | EPOLLERR | EPOLLHUP;
                ev.data.fd = fd;
                epoll_ctl(sched->poller_fd, EPOLL_CTL_MOD, fd, &ev);
                continue;
            }
            ssize_t tail = nty_send(fd, (const char *)buf + sent, len - sent, 0);
            if (tail <= 0) return -1;
            sent += (size_t)tail;
            continue;
        }
        return -1;
    }
    return (ssize_t)sent;
}

void server_reader(void *arg) {
    int fd = *(int *)arg;
    free(arg);

    LOG_DEBUG("client connected: fd=%d (ntyco coroutine)", fd);

    nty_schedule *sched = nty_coroutine_get_sched();
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLERR | EPOLLHUP;
    ev.data.fd = fd;
    epoll_ctl(sched->poller_fd, EPOLL_CTL_ADD, fd, &ev);

    int rsize = 65536, rlen = 0;
    char *rbuf = (char *)malloc(rsize);
    int wlen = 0, wsize = 8192;
    char *wbuf = (char *)malloc(wsize);

    if (!rbuf || !wbuf) {
        free(rbuf);
        free(wbuf);
        if (fd >= 0 && fd < HOOK_MAX_FD) g_fd_co[fd] = NULL;
        epoll_ctl(sched->poller_fd, EPOLL_CTL_DEL, fd, NULL);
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

        ssize_t ret = fast_co_recv(sched, fd, rbuf + rlen, rsize - rlen);
        if (ret <= 0) break;
        rlen += (int)ret;

        int consumed = kvs_handler(rbuf, rlen, &wbuf, &wlen, &wsize);
        if (consumed < 0) {
            if (wlen > 0) fast_co_send(sched, fd, wbuf, wlen);
            break;
        }
        if (consumed > 0) {
            rlen -= consumed;
            if (rlen > 0) memmove(rbuf, rbuf + consumed, rlen);
        }

        /* always 策略必须在回包前落盘；everysec/no 及主从复制唤醒交给外层调度循环统一批量异步提交 */
        if (g_config.persistence == KVS_PERSIST_JOURNAL &&
            g_config.journal_fsync == JOURNAL_FSYNC_ALWAYS) {
            kvs_before_sleep();
        }

        if (wlen > 0) {
            ssize_t sent = fast_co_send(sched, fd, wbuf, wlen);
            if (sent < (ssize_t)wlen) break;
            wlen = 0;
        }
        if (rlen == 0 && fd >= 0 && fd < HOOK_MAX_FD) {
            g_fd_co[fd] = sched->curr_thread;
            nty_coroutine_yield(sched->curr_thread);
            g_fd_co[fd] = NULL;
        }
    }

    if (fd >= 0 && fd < HOOK_MAX_FD) g_fd_co[fd] = NULL;
    epoll_ctl(sched->poller_fd, EPOLL_CTL_DEL, fd, NULL);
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
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, (char *)&reuse, sizeof(reuse));
#endif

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

    nty_schedule *sched = nty_coroutine_get_sched();
    struct epoll_event ev;
    ev.events = EPOLLIN | EPOLLERR | EPOLLHUP;
    ev.data.fd = fd;
    epoll_ctl(sched->poller_fd, EPOLL_CTL_ADD, fd, &ev);

    while (1) {
        while (1) {
            struct sockaddr_in remote;
            socklen_t len = sizeof(struct sockaddr_in);
            int cli_fd = accept(fd, (struct sockaddr *)&remote, &len);
            if (cli_fd < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                if (errno == EINTR || errno == ECONNABORTED) continue;
                break;
            }
            if (cli_fd >= HOOK_MAX_FD) {
                LOG_WARN("cli_fd %d >= HOOK_MAX_FD, closing", cli_fd);
                nty_close(cli_fd);
                continue;
            }
            set_sock_fast(cli_fd);

            int *pfd = (int *)malloc(sizeof(int));
            if (!pfd) {
                nty_close(cli_fd);
                continue;
            }
            *pfd = cli_fd;
            nty_coroutine *read_co = NULL;
            nty_coroutine_create(&read_co, server_reader, pfd);
        }

        if (fd >= 0 && fd < HOOK_MAX_FD) {
            g_fd_co[fd] = sched->curr_thread;
            nty_coroutine_yield(sched->curr_thread);
            g_fd_co[fd] = NULL;
        }
    }
}

static void kvs_nty_schedule_run(void) {
    nty_schedule *sched = nty_coroutine_get_sched();
    if (!sched) return;

    while (1) {
        while (!TAILQ_EMPTY(&sched->ready)) {
            nty_coroutine *co = TAILQ_FIRST(&sched->ready);
            TAILQ_REMOVE(&sched->ready, co, ready_next);
            if (co->status & BIT(NTY_COROUTINE_STATUS_FDEOF)) {
                nty_coroutine_free(co);
                continue;
            }
            nty_coroutine_resume(co);
        }

        int timeout_ms = kvs_before_sleep();
        if (timeout_ms < 0 || timeout_ms > 100) timeout_ms = 100;

        int nready = epoll_wait(sched->poller_fd, sched->eventlist, 4096, timeout_ms);
        if (nready < 0) {
            if (errno == EINTR) continue;
            break;
        }

        for (int i = 0; i < nready; i++) {
            int fd = sched->eventlist[i].data.fd;
            if (fd >= 0 && fd < HOOK_MAX_FD) {
                nty_coroutine *co = g_fd_co[fd];
                if (co != NULL) {
                    nty_coroutine_resume(co);
                }
            }
        }
    }
}

int hook_main(const char *ip, unsigned short port, msg_handler handler) {
    memset(g_fd_co, 0, sizeof(g_fd_co));
    kvs_handler = handler;
    g_hook_ip = ip;
    g_hook_port = port;

    nty_coroutine *co = NULL;
    nty_coroutine_create(&co, server, NULL);
    kvs_nty_schedule_run();
    return 0;
}
