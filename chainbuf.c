#include "chainbuf.h"

#include <stdlib.h>
#include <string.h>

static kvs_cb_node_t *cb_node_alloc(kvs_chainbuf_t *cb, size_t min_cap) {
    size_t base_chunk = cb->chunk_size ? cb->chunk_size : KVS_CB_DEFAULT_CHUNK;
    if (cb->free_list && min_cap <= base_chunk) {
        kvs_cb_node_t *n = cb->free_list;
        cb->free_list = n->next;
        cb->free_cnt--;
        n->next = NULL;
        n->rpos = 0;
        n->wpos = 0;
        return n;
    }

    size_t alloc_cap = (min_cap > base_chunk) ? min_cap : base_chunk;
    kvs_cb_node_t *n = (kvs_cb_node_t *)malloc(sizeof(kvs_cb_node_t) + alloc_cap);
    if (!n) return NULL;
    n->next = NULL;
    n->cap  = alloc_cap;
    n->rpos = 0;
    n->wpos = 0;
    return n;
}

static void cb_node_release(kvs_chainbuf_t *cb, kvs_cb_node_t *n) {
    if (!n) return;
    /* 超大块节点（如 10MB bigvalue）用完立即归还 OS/分配器，防止长期占用 RSS */
    if (n->cap == cb->chunk_size && cb->free_cnt < KVS_CB_MAX_FREE_NODES) {
        n->next = cb->free_list;
        n->rpos = 0;
        n->wpos = 0;
        cb->free_list = n;
        cb->free_cnt++;
        return;
    }
    free(n);
}

static void cb_strip_empty_head(kvs_chainbuf_t *cb) {
    while (cb->head && cb->head->rpos == cb->head->wpos) {
        kvs_cb_node_t *old = cb->head;
        cb->head = old->next;
        if (!cb->head) cb->tail = NULL;
        cb_node_release(cb, old);
    }
}

void cb_init(kvs_chainbuf_t *cb, size_t chunk_size) {
    if (!cb) return;
    memset(cb, 0, sizeof(*cb));
    cb->chunk_size = (chunk_size > 0) ? chunk_size : KVS_CB_DEFAULT_CHUNK;
}

void cb_reset(kvs_chainbuf_t *cb) {
    if (!cb) return;
    kvs_cb_node_t *cur = cb->head;
    cb->head = NULL;
    cb->tail = NULL;
    cb->total_len = 0;
    while (cur) {
        kvs_cb_node_t *next = cur->next;
        cb_node_release(cb, cur);
        cur = next;
    }
}

void cb_free(kvs_chainbuf_t *cb) {
    if (!cb) return;
    cb_reset(cb);
    kvs_cb_node_t *cur = cb->free_list;
    cb->free_list = NULL;
    cb->free_cnt = 0;
    while (cur) {
        kvs_cb_node_t *next = cur->next;
        free(cur);
        cur = next;
    }
    cb->chunk_size = 0;
}

void cb_swap(kvs_chainbuf_t *a, kvs_chainbuf_t *b) {
    if (!a || !b || a == b) return;
    kvs_chainbuf_t tmp = *a;
    *a = *b;
    *b = tmp;
}

char *cb_reserve_write(kvs_chainbuf_t *cb, size_t min_space, size_t *avail_out) {
    if (!cb) return NULL;
    if (cb->chunk_size == 0) cb->chunk_size = KVS_CB_DEFAULT_CHUNK;
    if (min_space == 0) min_space = 1;

    if (cb->head && cb->head == cb->tail && cb->head->rpos == cb->head->wpos) {
        cb->head->rpos = 0;
        cb->head->wpos = 0;
        if (cb->head->cap < min_space) {
            cb_reset(cb);
        }
    }

    if (cb->tail) {
        if (cb->tail->rpos == cb->tail->wpos) {
            cb->tail->rpos = 0;
            cb->tail->wpos = 0;
        }
        size_t tail_avail = cb->tail->cap - cb->tail->wpos;
        if (tail_avail >= min_space) {
            if (avail_out) *avail_out = tail_avail;
            return cb->tail->data + cb->tail->wpos;
        }
    }

    kvs_cb_node_t *n = cb_node_alloc(cb, min_space);
    if (!n) {
        if (avail_out) *avail_out = 0;
        return NULL;
    }
    if (cb->tail) cb->tail->next = n;
    else          cb->head = n;
    cb->tail = n;

    if (avail_out) *avail_out = n->cap;
    return n->data;
}

void cb_commit_write(kvs_chainbuf_t *cb, size_t n) {
    if (!cb || !cb->tail || n == 0) return;
    size_t max_add = cb->tail->cap - cb->tail->wpos;
    if (n > max_add) n = max_add;
    cb->tail->wpos += n;
    cb->total_len  += n;
}

int cb_append(kvs_chainbuf_t *cb, const void *data, size_t len) {
    if (!cb || (!data && len > 0)) return -1;
    if (len == 0) return 0;
    if (cb->chunk_size == 0) cb->chunk_size = KVS_CB_DEFAULT_CHUNK;

    size_t tail_avail = 0;
    if (cb->tail) {
        if (cb->tail->rpos == cb->tail->wpos) {
            cb->tail->rpos = 0;
            cb->tail->wpos = 0;
        }
        tail_avail = cb->tail->cap - cb->tail->wpos;
    }

    if (tail_avail >= len) {
        memcpy(cb->tail->data + cb->tail->wpos, data, len);
        cb->tail->wpos += len;
        cb->total_len  += len;
        return 0;
    }

    size_t rem = len - tail_avail;
    kvs_cb_node_t *n = cb_node_alloc(cb, rem);
    if (!n) return -1;

    const char *src = (const char *)data;
    if (tail_avail > 0) {
        memcpy(cb->tail->data + cb->tail->wpos, src, tail_avail);
        cb->tail->wpos += tail_avail;
    }
    memcpy(n->data, src + tail_avail, rem);
    n->wpos = rem;

    if (cb->tail) cb->tail->next = n;
    else          cb->head = n;
    cb->tail = n;
    cb->total_len += len;
    return 0;
}

void cb_drain(kvs_chainbuf_t *cb, size_t n) {
    if (!cb) return;
    if (n >= cb->total_len) {
        cb_reset(cb);
        return;
    }
    while (n > 0 && cb->head) {
        size_t avail = cb->head->wpos - cb->head->rpos;
        if (n >= avail) {
            n -= avail;
            cb->total_len -= avail;
            kvs_cb_node_t *old = cb->head;
            cb->head = old->next;
            if (!cb->head) cb->tail = NULL;
            cb_node_release(cb, old);
        } else {
            cb->head->rpos += n;
            cb->total_len  -= n;
            n = 0;
        }
    }
    cb_strip_empty_head(cb);
}

char *cb_first_span(kvs_chainbuf_t *cb, size_t *len_out) {
    if (!cb || cb->total_len == 0) {
        if (len_out) *len_out = 0;
        return NULL;
    }
    cb_strip_empty_head(cb);
    if (!cb->head) {
        if (len_out) *len_out = 0;
        return NULL;
    }
    if (len_out) *len_out = cb->head->wpos - cb->head->rpos;
    return cb->head->data + cb->head->rpos;
}

int cb_peek_iov(const kvs_chainbuf_t *cb, struct iovec *iov, int max_iov, size_t *out_bytes) {
    if (out_bytes) *out_bytes = 0;
    if (!cb || !iov || max_iov <= 0 || cb->total_len == 0) return 0;

    int cnt = 0;
    size_t bytes = 0;
    for (const kvs_cb_node_t *cur = cb->head; cur && cnt < max_iov; cur = cur->next) {
        size_t avail = cur->wpos - cur->rpos;
        if (avail == 0) continue;
        iov[cnt].iov_base = (void *)(cur->data + cur->rpos);
        iov[cnt].iov_len  = avail;
        bytes += avail;
        cnt++;
    }
    if (out_bytes) *out_bytes = bytes;
    return cnt;
}

char *cb_pullup(kvs_chainbuf_t *cb, size_t len) {
    if (!cb || len == 0 || cb->total_len < len) return NULL;
    cb_strip_empty_head(cb);
    if (!cb->head) return NULL;

    if (cb->head->wpos - cb->head->rpos >= len) {
        return cb->head->data + cb->head->rpos;
    }

    kvs_cb_node_t *merged = cb_node_alloc(cb, len);
    if (!merged) return NULL;

    size_t copied = 0;
    while (copied < len && cb->head) {
        size_t avail = cb->head->wpos - cb->head->rpos;
        size_t take  = (len - copied < avail) ? (len - copied) : avail;
        memcpy(merged->data + copied, cb->head->data + cb->head->rpos, take);
        copied += take;
        cb->head->rpos += take;
        if (cb->head->rpos == cb->head->wpos) {
            kvs_cb_node_t *old = cb->head;
            cb->head = old->next;
            if (!cb->head) cb->tail = NULL;
            cb_node_release(cb, old);
        }
    }
    cb_strip_empty_head(cb);

    merged->rpos = 0;
    merged->wpos = copied;
    merged->next = cb->head;
    cb->head = merged;
    if (!cb->tail) cb->tail = merged;
    return merged->data;
}
