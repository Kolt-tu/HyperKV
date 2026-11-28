#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <string.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/time.h>


#include "server.h"
#include "log.h"
#include "kvstore.h"
#include <arpa/inet.h>

static msg_handler kvs_handler = NULL;


#define CONNECTION_SIZE			4096   // 支持的最大 fd 值（redis-benchmark -c 并发连接数不要超过它）

#define MAX_PORTS			1

#define TIME_SUB_MS(tv1, tv2)  ((tv1.tv_sec - tv2.tv_sec) * 1000 + (tv1.tv_usec - tv2.tv_usec) / 1000)


int accept_cb(int fd);
int recv_cb(int fd);
int send_cb(int fd);


int epfd = 0;
struct timeval begin;

struct conn conn_list[CONNECTION_SIZE] = {0};


int set_event(int fd, int event, int flag) {
	struct epoll_event ev;
	ev.events = event;
	ev.data.fd = fd;
	if (flag) {  // non-zero add
		return epoll_ctl(epfd, EPOLL_CTL_ADD, fd, &ev);
	} else {     // zero mod
		return epoll_ctl(epfd, EPOLL_CTL_MOD, fd, &ev);
	}
}

static void set_nonblock(int fd) {
	int flags = fcntl(fd, F_GETFL, 0);
	fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	int one = 1;
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
}

void conn_buffer_init(struct conn *c) {
    cb_init(&c->rbuf, BUFFER_INITIAL_SIZE);
    cb_init(&c->wbuf, BUFFER_INITIAL_SIZE);
}

void conn_buffer_free(struct conn *c) {
    kvs_conn_cleanup(&c->wbuf);
    cb_free(&c->rbuf);
    cb_free(&c->wbuf);
}

static void conn_close(int fd) {
    LOG_DEBUG("client disconnected: fd=%d", fd);
    epoll_ctl(epfd, EPOLL_CTL_DEL, fd, NULL);
    close(fd);
    conn_buffer_free(&conn_list[fd]);
}

int event_register(int fd, int event) {
    if (fd < 0) return -1;

    conn_list[fd].fd = fd;
    conn_list[fd].r_action.recv_callback = recv_cb;
    conn_list[fd].send_callback = send_cb;

    if (conn_list[fd].rbuf.chunk_size == 0) {
        conn_buffer_init(&conn_list[fd]);
    } else {
        cb_reset(&conn_list[fd].rbuf);
        cb_reset(&conn_list[fd].wbuf);
    }

    return set_event(fd, event, 1);
}


// listenfd(sockfd) --> EPOLLIN --> accept_cb
int accept_cb(int fd) {
	while (1) {
		struct sockaddr_in  clientaddr;
		socklen_t len = sizeof(clientaddr);

		int clientfd = accept(fd, (struct sockaddr*)&clientaddr, &len);
		if (clientfd < 0) {
			if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
			LOG_WARN("accept failed: %s", strerror(errno));
			break;
		}
		if (clientfd >= CONNECTION_SIZE) {
			LOG_WARN("too many connections, fd %d >= %d, reject", clientfd, CONNECTION_SIZE);
			close(clientfd);
			continue;
		}

		set_nonblock(clientfd);
		event_register(clientfd, EPOLLIN);

		LOG_DEBUG("client connected: %s:%d fd=%d",
		          inet_ntoa(clientaddr.sin_addr), ntohs(clientaddr.sin_port), clientfd);
	}
	return 0;
}


static int reactor_send_cb(int fd, kvs_chainbuf_t *wbuf) {
    struct iovec iov[KVS_CB_MAX_IOV];
    while (cb_len(wbuf) > 0) {
        size_t iov_bytes = 0;
        int cnt = cb_peek_iov(wbuf, iov, KVS_CB_MAX_IOV, &iov_bytes);
        if (cnt <= 0) break;

        ssize_t sent;
        if (cnt == 1) {
            sent = send(fd, iov[0].iov_base, iov[0].iov_len, MSG_NOSIGNAL);
        } else {
            struct msghdr msg;
            memset(&msg, 0, sizeof(msg));
            msg.msg_iov    = iov;
            msg.msg_iovlen = (size_t)cnt;
            sent = sendmsg(fd, &msg, MSG_NOSIGNAL);
        }
        if (sent > 0) {
            cb_drain(wbuf, (size_t)sent);
            continue;
        }
        if (sent < 0 && errno == EINTR) continue;
        if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 1;
        return -1;
    }
    return 0;
}

int recv_cb(int fd) {
    struct conn *c = &conn_list[fd];

    size_t avail = 0;
    char *wp = cb_reserve_write(&c->rbuf, 16384, &avail);
    if (!wp) {
        conn_close(fd);
        return 0;
    }

    ssize_t count = recv(fd, wp, avail, 0);
    if (count == 0) {
        conn_close(fd);
        return 0;
    } else if (count < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return 0;
        conn_close(fd);
        return 0;
    }
    cb_commit_write(&c->rbuf, (size_t)count);

#if ENABLE_KVSTORE
    int consumed = kvs_handler(&c->rbuf, &c->wbuf);
    if (consumed < 0) {
        if (cb_len(&c->wbuf) > 0) reactor_send_cb(fd, &c->wbuf);
        conn_close(fd);
        return 0;
    }

    if (g_config.persistence == KVS_PERSIST_JOURNAL &&
        g_config.journal_fsync == JOURNAL_FSYNC_ALWAYS) {
        kvs_before_sleep();
    }
#endif

    if (cb_len(&c->wbuf) > 0) {
        int rc = reactor_send_cb(fd, &c->wbuf);
        if (rc < 0) {
            conn_close(fd);
            return 0;
        }
        if (rc == 1) {
            set_event(fd, EPOLLOUT, 0);
        }
    }
    return (int)count;
}


int send_cb(int fd) {
    struct conn *c = &conn_list[fd];

    int rc = reactor_send_cb(fd, &c->wbuf);
    if (rc < 0) {
        conn_close(fd);
        return 0;
    }
    if (rc == 1) return 0; /* 仍未发完（大 value），保持 EPOLLOUT */

    set_event(fd, EPOLLIN, 0);
    return 0;
}


int R_init_server(const char *ip, unsigned short port) {

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);

	int opt = 1;   // 服务重启后可以立刻复用端口，不用等 TIME_WAIT
	setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
	setsockopt(sockfd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif

	struct sockaddr_in servaddr;
	memset(&servaddr, 0, sizeof(servaddr));
	servaddr.sin_family = AF_INET;
	if (inet_pton(AF_INET, ip, &servaddr.sin_addr) != 1) {
		LOG_ERROR("invalid bind address: %s", ip);
		exit(1);
	}
	servaddr.sin_port = htons(port);

	if (-1 == bind(sockfd, (struct sockaddr*)&servaddr, sizeof(struct sockaddr))) {
		LOG_ERROR("bind %s:%d failed: %s", ip, port, strerror(errno));
		exit(1);
	}

	set_nonblock(sockfd);
	listen(sockfd, 1024);   // redis-benchmark 会瞬间建立几十个连接，backlog 不能太小
	LOG_INFO("reactor listening on %s:%d", ip, port);

	return sockfd;
}

int reactor_main(const char *ip, unsigned short port, msg_handler handler) {
    kvs_handler = handler;

	epfd = epoll_create(1);

	for (int i = 0; i < MAX_PORTS; i++) {
		int sockfd = R_init_server(ip, port + i);
		conn_list[sockfd].fd = sockfd;
		conn_list[sockfd].r_action.recv_callback = accept_cb;
		set_event(sockfd, EPOLLIN, 1);
	}

	gettimeofday(&begin, NULL);

	struct epoll_event events[1024];
	while (1) { // mainloop

		int timeout = kvs_before_sleep();      // 提交 journal 落盘、检查退出信号
		int nready = epoll_wait(epfd, events, 1024, timeout);
		if (nready < 0) {
			if (errno == EINTR) continue;      // 被信号打断（例如 Ctrl+C），回到循环开头处理
			LOG_ERROR("epoll_wait failed: %s", strerror(errno));
			continue;
		}

		for (int i = 0; i < nready; i++) {
			int connfd = events[i].data.fd;

			if (events[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP)) {
				conn_list[connfd].r_action.recv_callback(connfd);
			} else if (events[i].events & EPOLLOUT) {
				conn_list[connfd].send_callback(connfd);
			}
		}
	}
	return 0;
}
