#define _GNU_SOURCE
#include "kvstore.h"
#include "replication.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <sched.h>
#include <sys/time.h>

pthread_mutex_t g_data_lock = PTHREAD_MUTEX_INITIALIZER;

// 跨线程读写的计数器/状态用原子操作（INFO 在主线程读，复制线程写）
#define ATOMIC_GET(x)     __atomic_load_n(&(x), __ATOMIC_RELAXED)
#define ATOMIC_SET(x, v)  __atomic_store_n(&(x), (v), __ATOMIC_RELAXED)
#define ATOMIC_ADD(x, v)  __atomic_add_fetch(&(x), (v), __ATOMIC_RELAXED)
__thread int tl_repl_apply = 0;

#define REPL_MAX_SLAVES       16
#define REPL_OUTPUT_LIMIT     (512UL * 1024 * 1024)   // 从机积压超过 512MB 就断开它（防止慢从机拖垮主机内存）

static void set_nodelay_nonblock(int fd, int nonblock) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));   // 命令很小，关掉 Nagle 降低复制延迟
    if (nonblock) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
}

/* =====================================================================
 * 主机
 * ===================================================================== */

enum { SLAVE_FREE = 0, SLAVE_WAIT_SYNC, SLAVE_ONLINE };

typedef struct {
    int    state;
    int    fd;
    char   ip[INET_ADDRSTRLEN];
    int    port;
    char   inbuf[64];
    int    inlen;

    // 链式双缓冲：主线程往 pending 追加（持有 g_slaves_lock），复制线程从 sending 发送（不加锁）
    kvs_chainbuf_t pending;
    kvs_chainbuf_t sending;

    int    in_sync;                 // 快照还没发完
    size_t snapshot_left;           // 快照还剩多少字节没发
    size_t snapshot_bytes;
    unsigned long long writes_during_sync;   // 快照发送期间主机上发生的写命令数（老师要求验证的场景）
    unsigned long long sent_bytes;
    int    want_close;
    int    epollout_armed;
} repl_slave_t;

static repl_slave_t     g_slaves[REPL_MAX_SLAVES];
static pthread_mutex_t  g_slaves_lock = PTHREAD_MUTEX_INITIALIZER;
static int              g_online_slaves = 0;       // 修改在 g_slaves_lock 内，repl_feed 无锁快速读取
static int g_repl_epfd = -1, g_repl_wakefd = -1, g_repl_listenfd = -1;

#define TAG_LISTEN  (-1)
#define TAG_WAKE    (-2)

static void epoll_set(int fd, int tag, uint32_t events, int op) {
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.u64 = (uint64_t)(int64_t)tag;
    epoll_ctl(g_repl_epfd, op, fd, &ev);
}

static void slave_close(int idx, const char *reason) {
    repl_slave_t *s = &g_slaves[idx];
    LOG_INFO("slave %s:%d disconnected (%s)", s->ip, s->port, reason);
    epoll_ctl(g_repl_epfd, EPOLL_CTL_DEL, s->fd, NULL);
    close(s->fd);

    pthread_mutex_lock(&g_slaves_lock);
    if (s->state == SLAVE_ONLINE) ATOMIC_ADD(g_online_slaves, -1);
    cb_free(&s->pending);
    cb_free(&s->sending);
    memset(s, 0, sizeof(*s));
    pthread_mutex_unlock(&g_slaves_lock);
}

int repl_has_slaves(void) {
    return ATOMIC_GET(g_online_slaves) > 0;
}

// 主线程调用：不做组提交囤积，来一条写命令立即追加给在线从机并立刻 eventfd 唤醒复制线程
void repl_feed(const char *data, size_t len) {
    if (ATOMIC_GET(g_online_slaves) == 0 || !data || len == 0) return;

    int woke_any = 0;
    pthread_mutex_lock(&g_slaves_lock);
    for (int i = 0; i < REPL_MAX_SLAVES; i++) {
        repl_slave_t *s = &g_slaves[i];
        if (s->state != SLAVE_ONLINE || ATOMIC_GET(s->want_close)) continue;
        if (cb_append(&s->pending, data, len) < 0 || cb_len(&s->pending) > REPL_OUTPUT_LIMIT) {
            ATOMIC_SET(s->want_close, 1);
        }
        if (s->in_sync) s->writes_during_sync++;
        woke_any = 1;
    }
    pthread_mutex_unlock(&g_slaves_lock);

    if (woke_any && g_repl_wakefd >= 0) {
        uint64_t one = 1;
        ssize_t r = write(g_repl_wakefd, &one, sizeof(one));
        (void)r;
    }
}

static inline int r_u64_to_dec(char *dst, size_t v) {
    char tmp[24];
    int len = 0;
    do {
        tmp[len++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v > 0);
    for (int i = 0; i < len; i++) {
        dst[i] = tmp[len - 1 - i];
    }
    return len;
}

void repl_feed_set(const char *key, size_t klen, const char *val, size_t vlen) {
    if (ATOMIC_GET(g_online_slaves) == 0 || !key || !val) return;
    size_t need = klen + vlen + 64;
    char sbuf[4096];
    char *buf = (need <= sizeof(sbuf)) ? sbuf : (char *)malloc(need);
    if (!buf) return;

    char *w = buf;
    memcpy(w, "*3\r\n$3\r\nSET\r\n$", 14);
    w += 14;
    w += r_u64_to_dec(w, klen);
    *w++ = '\r'; *w++ = '\n';
    memcpy(w, key, klen);
    w += klen;
    memcpy(w, "\r\n$", 3);
    w += 3;
    w += r_u64_to_dec(w, vlen);
    *w++ = '\r'; *w++ = '\n';
    memcpy(w, val, vlen);
    w += vlen;
    *w++ = '\r'; *w++ = '\n';

    repl_feed(buf, (size_t)(w - buf));
    if (buf != sbuf) free(buf);
}

int repl_before_sleep(void) {
    return -1;
}

// kvs_foreach 的回调：把一条数据编码成 RESP 追加到链式缓冲区
static void snapshot_visit(const char *op, const char *key, const char *value, void *arg) {
    kvs_chainbuf_t *b = (kvs_chainbuf_t *)arg;
    char head[128];
    size_t lo = strlen(op), lk = strlen(key), lv = strlen(value);
    int n = snprintf(head, sizeof(head), "*3\r\n$%zu\r\n%s\r\n$%zu\r\n", lo, op, lk);
    cb_append(b, head, (size_t)n);
    cb_append(b, key, lk);
    n = snprintf(head, sizeof(head), "\r\n$%zu\r\n", lv);
    cb_append(b, head, (size_t)n);
    cb_append(b, value, lv);
    cb_append(b, "\r\n", 2);
}

// 复制线程：收到从机的 SYNC，生成快照并把从机标记为在线
static void slave_full_sync(int idx) {
    repl_slave_t *s = &g_slaves[idx];
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);

    // 加数据锁，确保快照时间点与后续增量流严格一致
    pthread_mutex_lock(&g_data_lock);
    pthread_mutex_lock(&g_slaves_lock);

    cb_reset(&s->pending);
    kvs_foreach(snapshot_visit, &s->pending);
    const char *done = "*1\r\n$8\r\nSYNCDONE\r\n";
    cb_append(&s->pending, done, strlen(done));

    s->snapshot_bytes = s->snapshot_left = cb_len(&s->pending);
    s->in_sync = 1;
    s->state = SLAVE_ONLINE;
    ATOMIC_ADD(g_online_slaves, 1);

    pthread_mutex_unlock(&g_slaves_lock);
    pthread_mutex_unlock(&g_data_lock);

    gettimeofday(&t1, NULL);
    LOG_INFO("slave %s:%d full sync started: snapshot %zu bytes, generated in %ld ms",
             s->ip, s->port, s->snapshot_bytes,
             (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000));
}

// 复制线程：通过 scatter-gather (send/sendmsg) 尽可能多地发送；发不完就注册 EPOLLOUT 等下次
static void slave_try_send(int idx) {
    repl_slave_t *s = &g_slaves[idx];
    if (s->state != SLAVE_ONLINE) return;
    if (ATOMIC_GET(s->want_close)) { slave_close(idx, "output buffer limit exceeded"); return; }

    struct iovec iov[KVS_CB_MAX_IOV];
    while (1) {
        if (cb_len(&s->sending) == 0) {
            // sending 发完了，和 pending 交换（只在交换的瞬间加锁）
            pthread_mutex_lock(&g_slaves_lock);
            if (cb_len(&s->pending) == 0) {
                pthread_mutex_unlock(&g_slaves_lock);
                if (s->epollout_armed) {
                    epoll_set(s->fd, idx, EPOLLIN, EPOLL_CTL_MOD);
                    s->epollout_armed = 0;
                }
                return;
            }
            cb_swap(&s->sending, &s->pending);
            pthread_mutex_unlock(&g_slaves_lock);
        }

        size_t iov_bytes = 0;
        int cnt = cb_peek_iov(&s->sending, iov, KVS_CB_MAX_IOV, &iov_bytes);
        if (cnt <= 0 || iov_bytes == 0) continue;

        ssize_t n;
        if (cnt == 1) {
            n = send(s->fd, iov[0].iov_base, iov[0].iov_len, MSG_NOSIGNAL);
        } else {
            struct msghdr msg;
            memset(&msg, 0, sizeof(msg));
            msg.msg_iov    = iov;
            msg.msg_iovlen = (size_t)cnt;
            n = sendmsg(s->fd, &msg, MSG_NOSIGNAL);
        }

        if (n > 0) {
            cb_drain(&s->sending, (size_t)n);
            ATOMIC_ADD(s->sent_bytes, (unsigned long long)n);
            if (s->in_sync) {
                s->snapshot_left -= ((size_t)n < s->snapshot_left) ? (size_t)n : s->snapshot_left;
                if (s->snapshot_left == 0) {
                    pthread_mutex_lock(&g_slaves_lock);
                    s->in_sync = 0;
                    unsigned long long w = s->writes_during_sync;
                    pthread_mutex_unlock(&g_slaves_lock);
                    LOG_INFO("slave %s:%d full sync sent (%zu bytes), %llu writes happened during sync",
                             s->ip, s->port, s->snapshot_bytes, w);
                }
            }
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!s->epollout_armed) {
                epoll_set(s->fd, idx, EPOLLIN | EPOLLOUT, EPOLL_CTL_MOD);   // 内核发送缓冲区满了，等可写
                s->epollout_armed = 1;
            }
            return;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            slave_close(idx, "send failed");
            return;
        }
    }
}

static void slave_on_readable(int idx) {
    repl_slave_t *s = &g_slaves[idx];
    char buf[256];
    ssize_t n = recv(s->fd, buf, sizeof(buf), 0);
    if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR)) {
        slave_close(idx, n == 0 ? "closed by slave" : "recv failed");
        return;
    }
    if (n < 0 || s->state != SLAVE_WAIT_SYNC) return;   // 在线从机不会再发数据，忽略

    int copy = (int)n;
    if (s->inlen + copy > (int)sizeof(s->inbuf) - 1) copy = sizeof(s->inbuf) - 1 - s->inlen;
    memcpy(s->inbuf + s->inlen, buf, copy);
    s->inlen += copy;
    s->inbuf[s->inlen] = '\0';

    if (strstr(s->inbuf, "\n") == NULL) {
        if (s->inlen >= (int)sizeof(s->inbuf) - 1) slave_close(idx, "invalid handshake");
        return;
    }
    if (strncasecmp(s->inbuf, "SYNC", 4) != 0) {
        LOG_WARN("slave %s:%d sent invalid handshake: %.20s", s->ip, s->port, s->inbuf);
        slave_close(idx, "invalid handshake");
        return;
    }
    slave_full_sync(idx);
    slave_try_send(idx);
}

static void master_accept(void) {
    while (1) {
        struct sockaddr_in addr;
        socklen_t len = sizeof(addr);
        int fd = accept(g_repl_listenfd, (struct sockaddr *)&addr, &len);
        if (fd < 0) return;

        int idx = -1;
        pthread_mutex_lock(&g_slaves_lock);
        for (int i = 0; i < REPL_MAX_SLAVES; i++) {
            if (g_slaves[i].state == SLAVE_FREE) { idx = i; break; }
        }
        if (idx >= 0) {
            memset(&g_slaves[idx], 0, sizeof(g_slaves[idx]));
            g_slaves[idx].state = SLAVE_WAIT_SYNC;
            g_slaves[idx].fd = fd;
            cb_init(&g_slaves[idx].pending, 16384);
            cb_init(&g_slaves[idx].sending, 16384);
            inet_ntop(AF_INET, &addr.sin_addr, g_slaves[idx].ip, sizeof(g_slaves[idx].ip));
            g_slaves[idx].port = ntohs(addr.sin_port);
        }
        pthread_mutex_unlock(&g_slaves_lock);

        if (idx < 0) {
            LOG_WARN("too many slaves (max %d), reject %s", REPL_MAX_SLAVES, inet_ntoa(addr.sin_addr));
            close(fd);
            continue;
        }
        set_nodelay_nonblock(fd, 1);
        epoll_set(fd, idx, EPOLLIN, EPOLL_CTL_ADD);
        LOG_INFO("slave connected: %s:%d", g_slaves[idx].ip, g_slaves[idx].port);
    }
}

static void *master_thread(void *arg) {
    (void)arg;
    struct epoll_event evs[64];
    while (1) {
        int n = epoll_wait(g_repl_epfd, evs, 64, -1);
        for (int i = 0; i < n; i++) {
            int tag = (int)(int64_t)evs[i].data.u64;
            if (tag == TAG_LISTEN) {
                master_accept();
            } else if (tag == TAG_WAKE) {
                uint64_t v;
                ssize_t r = read(g_repl_wakefd, &v, sizeof(v));
                (void)r;
                for (int j = 0; j < REPL_MAX_SLAVES; j++) {
                    if (g_slaves[j].state == SLAVE_ONLINE) slave_try_send(j);
                }
            } else {
                int idx = tag;
                if (g_slaves[idx].state == SLAVE_FREE) continue;
                if (evs[i].events & (EPOLLERR | EPOLLHUP)) { slave_close(idx, "connection error"); continue; }
                if (evs[i].events & EPOLLIN) slave_on_readable(idx);
                if (g_slaves[idx].state != SLAVE_FREE && (evs[i].events & EPOLLOUT)) slave_try_send(idx);
            }
        }
    }
    return NULL;
}

int repl_master_start(const char *bind_ip, int port) {
    g_repl_listenfd = socket(AF_INET, SOCK_STREAM, 0);
    int opt = 1;
    setsockopt(g_repl_listenfd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
#ifdef SO_REUSEPORT
    setsockopt(g_repl_listenfd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, bind_ip, &addr.sin_addr);
    if (bind(g_repl_listenfd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(g_repl_listenfd, 16) < 0) {
        LOG_ERROR("replication: bind %s:%d failed: %s (slaves cannot connect)", bind_ip, port, strerror(errno));
        close(g_repl_listenfd);
        return -1;
    }
    fcntl(g_repl_listenfd, F_SETFL, fcntl(g_repl_listenfd, F_GETFL, 0) | O_NONBLOCK);

    g_repl_epfd = epoll_create(1);
    g_repl_wakefd = eventfd(0, EFD_NONBLOCK);
    epoll_set(g_repl_listenfd, TAG_LISTEN, EPOLLIN, EPOLL_CTL_ADD);
    epoll_set(g_repl_wakefd, TAG_WAKE, EPOLLIN, EPOLL_CTL_ADD);

    pthread_t tid;
    if (pthread_create(&tid, NULL, master_thread, NULL) != 0) {
        LOG_ERROR("replication: create thread failed");
        return -1;
    }
    pthread_detach(tid);
    LOG_INFO("replication: master listening for slaves on %s:%d", bind_ip, port);
    return 0;
}

/* =====================================================================
 * 从机
 * ===================================================================== */

static char g_master_ip[64];
static int  g_master_port;
static int g_link_up = 0;
static int g_sync_done = 0;
static unsigned long long g_applied_bytes = 0;
static unsigned long long g_full_syncs = 0;

void repl_slave_sync_done(void) {
    ATOMIC_SET(g_sync_done, 1);
    ATOMIC_ADD(g_full_syncs, 1);
    LOG_INFO("replication: full sync from master %s:%d finished", g_master_ip, g_master_port);
}

static int connect_master(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(g_master_port);
    inet_pton(AF_INET, g_master_ip, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    set_nodelay_nonblock(fd, 0);
    return fd;
}

static void *slave_thread(void *arg) {
    (void)arg;
    tl_repl_apply = 1;               // 本线程执行的写命令来自主机
    kvs_chainbuf_t recv_cb;
    cb_init(&recv_cb, 65536);
    int fail_logged = 0;

    while (1) {
        int fd = connect_master();
        if (fd < 0) {
            if (!fail_logged) LOG_WARN("replication: cannot connect to master %s:%d, retry every second",
                                       g_master_ip, g_master_port);
            fail_logged = 1;
            sleep(1);
            continue;
        }
        fail_logged = 0;

        // 全量同步前清空本地数据（重连后也是重新全量同步）
        pthread_mutex_lock(&g_data_lock);
        kvs_flush_all();
        pthread_mutex_unlock(&g_data_lock);
        ATOMIC_SET(g_sync_done, 0);
        ATOMIC_SET(g_link_up, 1);
        cb_reset(&recv_cb);
        LOG_INFO("replication: connected to master %s:%d, full sync started", g_master_ip, g_master_port);

        if (send(fd, "SYNC\r\n", 6, MSG_NOSIGNAL) != 6) {
            close(fd);
            ATOMIC_SET(g_link_up, 0);
            sleep(1);
            continue;
        }

        while (1) {
            size_t avail = 0;
            char *wp = cb_reserve_write(&recv_cb, 16384, &avail);
            if (!wp) break;

            ssize_t n = recv(fd, wp, avail, 0);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            cb_commit_write(&recv_cb, (size_t)n);

            // 逐条执行（kvs_protocol_cb 内部每条命令都会加 g_data_lock 并自动排空链式分片），不产生回复
            int consumed = kvs_protocol_cb(&recv_cb, NULL);
            if (consumed < 0) {
                LOG_ERROR("replication: protocol error from master");
                break;
            }
            ATOMIC_ADD(g_applied_bytes, (unsigned long long)consumed);
        }

        close(fd);
        cb_reset(&recv_cb);
        ATOMIC_SET(g_link_up, 0);
        LOG_WARN("replication: lost connection to master %s:%d, reconnecting", g_master_ip, g_master_port);
        sleep(1);
    }
    cb_free(&recv_cb);
    return NULL;
}

int repl_slave_start(const char *master_ip, int master_port) {
    snprintf(g_master_ip, sizeof(g_master_ip), "%s", master_ip);
    g_master_port = master_port;
    pthread_t tid;
    if (pthread_create(&tid, NULL, slave_thread, NULL) != 0) {
        LOG_ERROR("replication: create slave thread failed");
        return -1;
    }
    pthread_detach(tid);
    return 0;
}

/* =====================================================================
 * INFO
 * ===================================================================== */

int repl_info(char *buf, int size) {
    int n = 0;
    if (g_config.role == KVS_ROLE_SLAVE) {
        n += snprintf(buf + n, size - n,
            "# Replication\r\n"
            "role:slave\r\n"
            "master_host:%s\r\n"
            "master_port:%d\r\n"
            "master_link_status:%s\r\n"
            "master_sync_done:%d\r\n"
            "full_syncs:%llu\r\n"
            "repl_applied_bytes:%llu\r\n",
            g_master_ip, g_master_port, ATOMIC_GET(g_link_up) ? "up" : "down",
            ATOMIC_GET(g_sync_done), ATOMIC_GET(g_full_syncs), ATOMIC_GET(g_applied_bytes));
        return n;
    }

    pthread_mutex_lock(&g_slaves_lock);
    n += snprintf(buf + n, size - n, "# Replication\r\nrole:master\r\nconnected_slaves:%d\r\n", ATOMIC_GET(g_online_slaves));
    int k = 0;
    for (int i = 0; i < REPL_MAX_SLAVES && n < size; i++) {
        repl_slave_t *s = &g_slaves[i];
        if (s->state != SLAVE_ONLINE) continue;
        n += snprintf(buf + n, size - n,
            "slave%d:ip=%s,port=%d,state=%s,snapshot_bytes=%zu,sent_bytes=%llu,"
            "pending_bytes=%zu,writes_during_sync=%llu\r\n",
            k++, s->ip, s->port, s->in_sync ? "sync" : "online", s->snapshot_bytes, ATOMIC_GET(s->sent_bytes),
            cb_len(&s->pending), s->writes_during_sync);
    }
    pthread_mutex_unlock(&g_slaves_lock);
    return n;
}
