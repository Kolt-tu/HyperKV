#include "nty_coroutine.h"

#include <arpa/inet.h>
#include <errno.h>


#include "server.h"
#include "log.h"

// 每个连接一个协程：收数据 -> 解析执行（支持半包/pipeline）-> 把回复全部发完
void server_reader(void *arg) {
	int fd = *(int *)arg;
	free(arg);

	int rsize = BUFFER_INITIAL_SIZE, rlen = 0;
	char *rbuf = malloc(rsize);
	char *wbuf = NULL;
	int wlen = 0, wsize = 0;

	while (1) {
		if (rsize - rlen < 16384) {                 // 大 value：接收缓冲区翻倍
			rsize *= 2;
			char *p = realloc(rbuf, rsize);
			if (!p) break;
			rbuf = p;
		}
		// 注意：NtyCo hook 后的 recv 最多等 1ms，超时会返回 -1 且 errno=EAGAIN，这不是断开
		int ret = recv(fd, rbuf + rlen, rsize - rlen, 0);
		if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
		if (ret <= 0) break;
		rlen += ret;

		int consumed = kvs_handler(rbuf, rlen, &wbuf, &wlen, &wsize);
		if (consumed < 0) {
			if (wlen > 0) send(fd, wbuf, wlen, 0);
			break;
		}
		if (consumed > 0) {
			rlen -= consumed;
			if (rlen > 0) memmove(rbuf, rbuf + consumed, rlen);
		}

		int off = 0;
		while (off < wlen) {
			int n = send(fd, wbuf + off, wlen - off, 0);
			if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
			if (n <= 0) goto out;
			off += n;
		}
		wlen = 0;
	}
out:
	close(fd);
	free(rbuf);
	free(wbuf);
}



static const char *g_hook_ip = "0.0.0.0";
static unsigned short g_hook_port = 2000;

void server(void *arg) {
	(void)arg;
	unsigned short port = g_hook_port;

	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return ;

	int opt = 1;
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

	struct sockaddr_in local, remote;
	memset(&local, 0, sizeof(local));
	local.sin_family = AF_INET;
	local.sin_port = htons(port);
	inet_pton(AF_INET, g_hook_ip, &local.sin_addr);
	if (bind(fd, (struct sockaddr*)&local, sizeof(struct sockaddr_in)) < 0) {
		LOG_ERROR("bind %s:%d failed", g_hook_ip, port);
		return;
	}

	listen(fd, 1024);
	LOG_INFO("hook(coroutine) server listening on %s:%d", g_hook_ip, port);


	while (1) {
		socklen_t len = sizeof(struct sockaddr_in);
		int cli_fd = accept(fd, (struct sockaddr*)&remote, &len);
		if (cli_fd < 0) continue;

		// 每个协程拿自己的一份 fd 拷贝（原来传 &cli_fd，下一次 accept 会把它覆盖掉）
		int *pfd = malloc(sizeof(int));
		*pfd = cli_fd;
		nty_coroutine *read_co;
		nty_coroutine_create(&read_co, server_reader, pfd);
	}

}




// 协程模式没有显式的事件循环，用一个协程定期调用 kvs_before_sleep（journal 落盘、退出检查）
static void before_sleep_co(void *arg) {
	(void)arg;
	while (1) {
		int t = kvs_before_sleep();
		if (t < 0 || t > 10) t = 10;     // 最多 10ms 检查一次
		if (t == 0) t = 1;
		nty_coroutine_sleep(t);
	}
}

int hook_main(const char *ip, unsigned short port, msg_handler handler) {

	kvs_handler=handler;
	g_hook_ip = ip;
	g_hook_port = port;

	nty_coroutine *co = NULL;
	nty_coroutine_create(&co, server, NULL);
	nty_coroutine *bs_co = NULL;
	nty_coroutine_create(&bs_co, before_sleep_co, NULL);

	nty_schedule_run();
	return 0;
}

