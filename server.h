


#ifndef __SERVER_H__
#define __SERVER_H__

#include "chainbuf.h"

#define BUFFER_LENGTH		16384
#define BUFFER_INITIAL_SIZE 16384
#define ENABLE_HTTP         0
#define ENABLE_WEBSOCKET    0
#define ENABLE_KVSTORE      1

/*
 * 协议处理函数（网络层与 kvstore 的唯一接口）
 *   rbuf : 本连接的链式接收缓冲区，处理函数解析并消费（cb_drain）所有完整命令，半包保留待续
 *   wbuf : 本连接的链式发送缓冲区，处理函数将回复追加进去（动态扩容，无 realloc/memmove）
 *   返回值 : >=0 表示本次消费并排空的字节数；-1 表示协议格式错误，调用方发送错误回复后关闭连接
 */
typedef int (*msg_handler)(kvs_chainbuf_t *rbuf, kvs_chainbuf_t *wbuf);
typedef int (*RCALLBACK)(int fd);


struct conn {
    int fd;
    kvs_chainbuf_t rbuf;
    kvs_chainbuf_t wbuf;

    RCALLBACK send_callback;

    union {
        RCALLBACK recv_callback;
        RCALLBACK accept_callback;
    } r_action;

    int status;
#if 1 // websocket
    char *payload;
    char mask[4];
#endif
};

#if ENABLE_HTTP
int http_request(struct conn *c);
int http_response(struct conn *c);
#endif
#if ENABLE_WEBSOCKET
int ws_request(struct conn *c);
int ws_response(struct conn *c);
#endif
#if ENABLE_KVSTORE
int  kvs_protocol_cb(kvs_chainbuf_t *rbuf, kvs_chainbuf_t *wbuf);
int  kvs_protocol_mem(char *msg, int length);
void kvs_conn_cleanup(kvs_chainbuf_t *wbuf);
#endif
// 由 kvstore 提供：网络层每轮等待事件之前调用（处理退出信号、提交 journal 落盘）
// 返回值为本轮等待的超时毫秒数，-1 表示无限等待
int kvs_before_sleep(void);

// ip：监听地址（如 "0.0.0.0"），port：监听端口
int reactor_main(const char *ip, unsigned short port, msg_handler handler);
int hook_main(const char *ip, unsigned short port, msg_handler handler);
int uring_main(const char *ip, unsigned short port, msg_handler handler);

#endif
