#include <stdio.h>
#include <stdlib.h>
#include "liburing_compat.h"
#include <netinet/in.h>
#include <string.h>
#include <unistd.h>
#include "server.h"
#include "log.h"
#include "kvstore.h"
#include <arpa/inet.h>
#define EVENT_ACCEPT   	0
#define EVENT_READ		1
#define EVENT_WRITE		2

#define URING_MAX_CONN  4096

static msg_handler kvs_handler = NULL;

struct conn_info {
	int fd;
	int event;
};

// 每个连接独立的收发缓冲区（原来所有连接共用一个 buffer，多个客户端同时连会串数据）
struct uring_conn {
	char *rbuf;  int rlen;  int rsize;
	char *wbuf;  int wlen;  int wsize;  int wpos;
};
static struct uring_conn uconns[URING_MAX_CONN];


int U_init_server(const char *ip, unsigned short port) {

	int sockfd = socket(AF_INET, SOCK_STREAM, 0);
	int opt = 1;
	setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
	setsockopt(sockfd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif

	struct sockaddr_in serveraddr;
	memset(&serveraddr, 0, sizeof(struct sockaddr_in));
	serveraddr.sin_family = AF_INET;
	inet_pton(AF_INET, ip, &serveraddr.sin_addr);
	serveraddr.sin_port = htons(port);

	if (-1 == bind(sockfd, (struct sockaddr*)&serveraddr, sizeof(struct sockaddr))) {
		LOG_ERROR("bind %s:%d failed", ip, port);
		exit(1);
	}

	listen(sockfd, 1024);
	LOG_INFO("io_uring server listening on %s:%d", ip, port);

	return sockfd;
}



#define ENTRIES_LENGTH		1024

static struct io_uring_sqe *uring_get_sqe_safe(struct io_uring *ring) {
	struct io_uring_sqe *sqe = io_uring_get_sqe(ring);
	if (!sqe) {
		io_uring_submit(ring);
		sqe = io_uring_get_sqe(ring);
	}
	return sqe;
}

static int set_event(struct io_uring *ring, int sockfd, int event) {
	struct uring_conn *u = &uconns[sockfd];

	if (event == EVENT_READ) {
		if (u->rsize - u->rlen < 16384) {         // 大 value：接收缓冲区翻倍
			int nsize = u->rsize ? u->rsize * 2 : BUFFER_INITIAL_SIZE;
			while (nsize - u->rlen < 16384) nsize *= 2;
			char *p = realloc(u->rbuf, nsize);
			if (!p) {
				LOG_ERROR("uring realloc rbuf failed on fd=%d", sockfd);
				return -1;
			}
			u->rbuf = p;
			u->rsize = nsize;
		}
	}

	struct io_uring_sqe *sqe = uring_get_sqe_safe(ring);
	if (!sqe) {
		LOG_ERROR("uring SQ full, failed to queue event=%d on fd=%d", event, sockfd);
		return -1;
	}
	struct conn_info info = { .fd = sockfd, .event = event };

	if (event == EVENT_READ) {
		io_uring_prep_recv(sqe, sockfd, u->rbuf + u->rlen, u->rsize - u->rlen, 0);
	} else {
		io_uring_prep_send(sqe, sockfd, u->wbuf + u->wpos, u->wlen - u->wpos, 0);
	}
	memcpy(&sqe->user_data, &info, sizeof(struct conn_info));
	return 0;
}

int set_event_accept(struct io_uring *ring, int sockfd, struct sockaddr *addr,
					socklen_t *addrlen, int flags) {

	struct io_uring_sqe *sqe = uring_get_sqe_safe(ring);
	if (!sqe) {
		LOG_ERROR("uring SQ full, failed to queue accept on fd=%d", sockfd);
		return -1;
	}

	struct conn_info accept_info = {
		.fd = sockfd,
		.event = EVENT_ACCEPT,
	};

	io_uring_prep_accept(sqe, sockfd, (struct sockaddr*)addr, addrlen, flags);
	memcpy(&sqe->user_data, &accept_info, sizeof(struct conn_info));
	return 0;
}

static void uconn_close(int fd) {
	struct uring_conn *u = &uconns[fd];
	close(fd);
	free(u->rbuf);
	free(u->wbuf);
	memset(u, 0, sizeof(*u));
}


int uring_main(const char *ip, unsigned short port, msg_handler handler) {
	kvs_handler=handler;

	int sockfd = U_init_server(ip, port);

	struct io_uring_params params;
	memset(&params, 0, sizeof(params));

	struct io_uring ring;
	io_uring_queue_init_params(ENTRIES_LENGTH, &ring, &params);

	struct sockaddr_in clientaddr;
	socklen_t len = sizeof(clientaddr);
	set_event_accept(&ring, sockfd, (struct sockaddr*)&clientaddr, &len, 0);

	while (1) {

		int timeout = kvs_before_sleep();      // 提交 journal 落盘、检查退出信号
		io_uring_submit(&ring);

		struct io_uring_cqe *cqe;
		if (timeout < 0) {
			io_uring_wait_cqe(&ring, &cqe);
		} else {
			struct __kernel_timespec ts = { .tv_sec = timeout / 1000, .tv_nsec = (timeout % 1000) * 1000000LL };
			io_uring_wait_cqe_timeout(&ring, &cqe, &ts);   // 超时或被信号打断都会返回，下面 peek 不到就进入下一轮
		}

		struct io_uring_cqe *cqes[128];
		int nready = io_uring_peek_batch_cqe(&ring, cqes, 128);  // epoll_wait

		for (int i = 0; i < nready; i++) {

			struct io_uring_cqe *entries = cqes[i];
			struct conn_info result;
			memcpy(&result, &entries->user_data, sizeof(struct conn_info));
			int ret = entries->res;

			if (result.event == EVENT_ACCEPT) {

				len = sizeof(clientaddr);
				set_event_accept(&ring, sockfd, (struct sockaddr*)&clientaddr, &len, 0);
				int connfd = ret;
				if (connfd < 0) continue;
				if (connfd >= URING_MAX_CONN) { close(connfd); continue; }
				if (set_event(&ring, connfd, EVENT_READ) < 0) { uconn_close(connfd); }

			} else if (result.event == EVENT_READ) {

				struct uring_conn *u = &uconns[result.fd];
				if (ret <= 0) { uconn_close(result.fd); continue; }
				u->rlen += ret;

				int consumed = kvs_handler(u->rbuf, u->rlen, &u->wbuf, &u->wlen, &u->wsize);
				if (consumed < 0) {
					if (u->wlen > u->wpos) {
						ssize_t sr = send(result.fd, u->wbuf + u->wpos, u->wlen - u->wpos, MSG_NOSIGNAL);
						(void)sr;
					}
					uconn_close(result.fd);
					continue;
				}
				if (consumed > 0) {
					u->rlen -= consumed;
					if (u->rlen > 0) memmove(u->rbuf, u->rbuf + consumed, u->rlen);
				}

				if (g_config.persistence == KVS_PERSIST_JOURNAL &&
					g_config.journal_fsync == JOURNAL_FSYNC_ALWAYS) {
					kvs_before_sleep();
				}

				int ev_rc = (u->wlen > u->wpos)
					? set_event(&ring, result.fd, EVENT_WRITE)
					: set_event(&ring, result.fd, EVENT_READ);
				if (ev_rc < 0) { uconn_close(result.fd); }

			} else if (result.event == EVENT_WRITE) {

				struct uring_conn *u = &uconns[result.fd];
				if (ret < 0) { uconn_close(result.fd); continue; }
				u->wpos += ret;
				if (u->wpos < u->wlen) {                // 没发完，继续发
					if (set_event(&ring, result.fd, EVENT_WRITE) < 0) { uconn_close(result.fd); }
				} else {
					u->wlen = u->wpos = 0;
					if (set_event(&ring, result.fd, EVENT_READ) < 0) { uconn_close(result.fd); }
				}
			}
		}

		io_uring_cq_advance(&ring, nready);
	}
	return 0;
}
