#ifndef __KVS_CHAINBUF_H__
#define __KVS_CHAINBUF_H__

#include <stddef.h>
#include <sys/uio.h>

/*
 * 通用链式动态扩容缓冲区（参考 libevent evbuffer / iovec 分片链设计）：
 *   - 写入/接收空间不足时只追加新节点，不做整块 realloc；
 *   - 头部消费时只移动 rpos 或摘除首节点，不做整块 memmove；
 *   - 支持 scatter-gather (cb_peek_iov) 直接对接 sendmsg / io_uring_prep_writev；
 *   - 默认大小节点回收至轻量空闲链（最多 KVS_CB_MAX_FREE_NODES 个），超大块节点排空即 free。
 */

#define KVS_CB_DEFAULT_CHUNK   16384
#define KVS_CB_MAX_FREE_NODES  4
#define KVS_CB_MAX_IOV         32

typedef struct kvs_cb_node {
    struct kvs_cb_node *next;
    size_t cap;
    size_t rpos;
    size_t wpos;
    char   data[];
} kvs_cb_node_t;

typedef struct kvs_chainbuf {
    kvs_cb_node_t *head;
    kvs_cb_node_t *tail;
    kvs_cb_node_t *free_list;
    int            free_cnt;
    size_t         total_len;
    size_t         chunk_size;
} kvs_chainbuf_t;

static inline size_t cb_len(const kvs_chainbuf_t *cb) {
    return cb ? cb->total_len : 0;
}

void  cb_init(kvs_chainbuf_t *cb, size_t chunk_size);
void  cb_reset(kvs_chainbuf_t *cb);
void  cb_free(kvs_chainbuf_t *cb);
void  cb_swap(kvs_chainbuf_t *a, kvs_chainbuf_t *b);

/* 在尾节点预留至少 min_space 字节可写空间，并配合 cb_commit_write 提交实际写入字节数 */
char *cb_reserve_write(kvs_chainbuf_t *cb, size_t min_space, size_t *avail_out);
void  cb_commit_write(kvs_chainbuf_t *cb, size_t n);

int   cb_append(kvs_chainbuf_t *cb, const void *data, size_t len);
void  cb_drain(kvs_chainbuf_t *cb, size_t n);

/* 返回首个非空可读片段的连续内存指针及长度（O(1) 零拷贝快路径） */
char *cb_first_span(kvs_chainbuf_t *cb, size_t *len_out);

/* 提取前 max_iov 个非空可读分片供 sendmsg / writev / io_uring_prep_writev 使用 */
int   cb_peek_iov(const kvs_chainbuf_t *cb, struct iovec *iov, int max_iov, size_t *out_bytes);

/* 确保前 len 字节连续存放于首节点并返回首地址（仅在跨节点命令边界时按需线性化一次） */
char *cb_pullup(kvs_chainbuf_t *cb, size_t len);

#endif /* __KVS_CHAINBUF_H__ */
