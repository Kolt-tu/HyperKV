



#ifndef __SERVER_H__
#define __SERVER_H__

#define BUFFER_LENGTH		16384
#define BUFFER_INITIAL_SIZE 16384
#define ENABLE_HTTP         0
#define ENABLE_WEBSOCKET    0
#define ENABLE_KVSTORE      1

//msg_handler 是一个 “能指向符合 [int (char*, int, char*)] 签名的函数” 的指针变量。
//原本的 “函数指针变量 msg_handler”，变成了 “一个新的类型名 msg_handler”；
typedef int (*msg_handler)(char *msg,int length,char *response);
typedef int (*RCALLBACK)(int fd);


struct conn {
    int fd;
    char *rbuffer; 
    int rlength; 
    int rsize;    

    char *wbuffer;
    int wlength;
    int wsize;     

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
int kvs_request(struct conn *c);
int kvs_response(struct conn *c);

static msg_handler kvs_handler;

#endif
int reactor_main(unsigned short port,msg_handler hanlder);
int hook_main(unsigned short port,msg_handler handler);
int uring_main(unsigned short port,msg_handler handler);

#endif


