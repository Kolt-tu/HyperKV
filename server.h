


#ifndef __SERVER_H__
#define __SERVER_H__

#define BUFFER_LENGTH		16384
#define BUFFER_INITIAL_SIZE 16384
#define ENABLE_HTTP         0
#define ENABLE_WEBSOCKET    0
#define ENABLE_KVSTORE      1

/*
 * 协议处理函数（网络层与 kvstore 的唯一接口）
 *   msg/length : 本连接目前收到、尚未处理的全部数据（可能含多条命令，也可能最后一条不完整）
 *   wbuf/wlen/wsize : 本连接的发送缓冲区，处理函数把回复"追加"进去，空间不够会 realloc
 *   返回值 : >=0 表示本次消费了多少字节（完整命令）；剩下的半包留给下次 recv 后再解析
 *            -1  表示协议格式错误，调用方应在发送完错误信息后关闭连接
 */
typedef int (*msg_handler)(char *msg, int length, char **wbuf, int *wlen, int *wsize);
typedef int (*RCALLBACK)(int fd);


struct conn {
    int fd;
    char *rbuffer;
    int rlength;    // rbuffer 中已收到、未消费的字节数
    int rsize;      // rbuffer 容量

    char *wbuffer;
    int wlength;    // wbuffer 中待发送的字节数
    int wsize;      // wbuffer 容量
    int wpos;       // 已发送到的位置（处理一次 send 没发完的情况）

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
int kvs_protocol(char *msg, int length, char **wbuf, int *wlen, int *wsize);
#endif
// 由 kvstore 提供：网络层每轮等待事件之前调用（处理退出信号、提交 journal 落盘）
// 返回值为本轮等待的超时毫秒数，-1 表示无限等待
int kvs_before_sleep(void);

// ip：监听地址（如 "0.0.0.0"），port：监听端口
int reactor_main(const char *ip, unsigned short port, msg_handler handler);
int hook_main(const char *ip, unsigned short port, msg_handler handler);
int uring_main(const char *ip, unsigned short port, msg_handler handler);

#endif
