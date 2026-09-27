#include "journal.h"
#include "log.h"

#include <liburing.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/uio.h>

#define J_TAG_WRITE  1
#define J_TAG_FSYNC  2

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} jbuf_t;

static int  j_fd = -1;
static int  j_policy = JOURNAL_FSYNC_EVERYSEC;
static int  j_use_uring = 0;
static struct io_uring j_ring;

/*
 * 双缓冲：
 *   j_active：新命令追加到这里
 *   j_flight：正在由 io_uring 写入文件的那一批数据（写的过程中不能被修改）
 * 同一时刻只有一个 writev 在进行，保证写入顺序与命令顺序一致；
 * 写的过程中新来的命令继续攒在 j_active，下一轮再一次性提交（天然批量）。
 */
static jbuf_t j_active;
static jbuf_t j_flight;
static size_t j_flight_done;      // j_flight 中已经写完的字节数（处理短写）
static off_t  j_flight_off;       // j_flight 在文件中的起始偏移
static int    j_write_inflight;
static int    j_write_error;      // 上一次写失败，下一轮重试
static struct iovec j_iov;        // 提交后到完成前必须保持有效，所以放在全局

static off_t  j_file_end;         // 下一批数据写入的文件偏移
static off_t  j_written;          // 已确认写入内核的文件偏移
static off_t  j_synced;           // 已确认 fsync 到磁盘的文件偏移
static int    j_fsync_inflight;
static off_t  j_fsync_target;
static long long j_last_fsync_ms;

static unsigned long long j_stat_commands, j_stat_writes, j_stat_fsyncs, j_stat_bytes;

static long long now_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static int buf_append(jbuf_t *b, const char *data, size_t len) {
    if (b->len + len > b->cap) {
        size_t ncap = b->cap ? b->cap : 64 * 1024;
        while (ncap < b->len + len) ncap *= 2;
        char *p = realloc(b->data, ncap);
        if (!p) return -1;
        b->data = p;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

/* ---------------- io_uring 提交与完成 ---------------- */

static struct io_uring_sqe *submit_write(void) {
    struct io_uring_sqe *sqe = io_uring_get_sqe(&j_ring);
    if (!sqe) {                        // SQ 满了：先提交已有的，再取
        io_uring_submit(&j_ring);
        sqe = io_uring_get_sqe(&j_ring);
    }
    j_iov.iov_base = j_flight.data + j_flight_done;
    j_iov.iov_len  = j_flight.len - j_flight_done;
    io_uring_prep_writev(sqe, j_fd, &j_iov, 1, j_flight_off + j_flight_done);
    io_uring_sqe_set_data(sqe, (void *)(uintptr_t)J_TAG_WRITE);
    j_write_inflight = 1;
    return sqe;
}

// 没有写入在进行时，把 j_active 整批换到 j_flight 并提交；返回提交的 sqe（没有提交返回 NULL）
static struct io_uring_sqe *start_write_if_idle(void) {
    if (j_write_inflight) return NULL;
    if (j_flight.len == 0) {
        if (j_active.len == 0) return NULL;
        jbuf_t tmp = j_flight;         // 交换两个缓冲区（保留各自容量，避免反复 malloc）
        j_flight = j_active;
        j_active = tmp;
        j_active.len = 0;
        j_flight_done = 0;
        j_flight_off = j_file_end;
        j_file_end += j_flight.len;
    }
    return submit_write();             // 新的一批，或者上次失败/短写后的剩余部分
}

// target：这次 fsync 完成后，文件中哪个偏移之前的数据算是已经落盘
static void submit_fsync_to(off_t target) {
    struct io_uring_sqe *sqe = io_uring_get_sqe(&j_ring);
    if (!sqe) {
        io_uring_submit(&j_ring);
        sqe = io_uring_get_sqe(&j_ring);
    }
    io_uring_prep_fsync(sqe, j_fd, IORING_FSYNC_DATASYNC);
    io_uring_sqe_set_data(sqe, (void *)(uintptr_t)J_TAG_FSYNC);
    j_fsync_target = target;
    j_fsync_inflight = 1;
}

static void submit_fsync(void) { submit_fsync_to(j_written); }

static void handle_cqe(struct io_uring_cqe *cqe) {
    uintptr_t tag = (uintptr_t)io_uring_cqe_get_data(cqe);
    int res = cqe->res;

    if (tag == J_TAG_WRITE) {
        j_write_inflight = 0;
        if (res < 0) {
            LOG_ERROR("journal write failed: %s, will retry", strerror(-res));
            j_write_error = 1;
            return;
        }
        j_write_error = 0;
        j_flight_done += res;
        j_stat_bytes += res;
        if (j_flight_done < j_flight.len) {        // 短写：继续写剩下的
            submit_write();
            return;
        }
        j_written = j_flight_off + j_flight.len;
        j_flight.len = 0;
        j_stat_writes++;
    } else if (tag == J_TAG_FSYNC) {
        j_fsync_inflight = 0;
        if (res == -ECANCELED) return;             // 链接在前面的 write 短写/失败，fsync 被内核取消，稍后重做
        if (res < 0) {
            LOG_ERROR("journal fsync failed: %s", strerror(-res));
            return;
        }
        j_synced = j_fsync_target;
        j_last_fsync_ms = now_ms();
        j_stat_fsyncs++;
    }
}

// 非阻塞：回收所有已完成的事件
static void reap(void) {
    struct io_uring_cqe *cqe;
    while (io_uring_peek_cqe(&j_ring, &cqe) == 0) {
        handle_cqe(cqe);
        io_uring_cqe_seen(&j_ring, cqe);
    }
}

// 阻塞：等待至少一个完成事件
static void reap_wait(void) {
    struct io_uring_cqe *cqe;
    io_uring_submit(&j_ring);
    int ret = io_uring_wait_cqe(&j_ring, &cqe);
    if (ret == 0) {
        handle_cqe(cqe);
        io_uring_cqe_seen(&j_ring, cqe);
    }
    reap();
}

/* ---------------- 退化模式：同步 pwrite + fdatasync ---------------- */

static int sync_write_all(void) {
    size_t off = 0;
    while (off < j_active.len) {
        ssize_t n = pwrite(j_fd, j_active.data + off, j_active.len - off, j_file_end + off);
        if (n < 0) {
            if (errno == EINTR) continue;
            LOG_ERROR("journal pwrite failed: %s", strerror(errno));
            break;
        }
        off += n;
    }
    // 写失败时保留没写完的部分，下次再试
    j_file_end += off;
    j_written = j_file_end;
    j_stat_bytes += off;
    if (off > 0) j_stat_writes++;
    if (off < j_active.len) {
        memmove(j_active.data, j_active.data + off, j_active.len - off);
        j_active.len -= off;
        return -1;
    }
    j_active.len = 0;
    return 0;
}

static void sync_fsync(void) {
    if (fdatasync(j_fd) == 0) {
        j_synced = j_written;
        j_stat_fsyncs++;
    } else {
        LOG_ERROR("journal fdatasync failed: %s", strerror(errno));
    }
    j_last_fsync_ms = now_ms();
}

static int sync_before_sleep(void) {
    if (j_active.len > 0) sync_write_all();
    long long now = now_ms();
    if (j_written > j_synced) {
        if (j_policy == JOURNAL_FSYNC_ALWAYS) {
            sync_fsync();
        } else if (j_policy == JOURNAL_FSYNC_EVERYSEC) {
            if (now - j_last_fsync_ms >= 1000) sync_fsync();
            else return (int)(1000 - (now - j_last_fsync_ms));
        }
    }
    return -1;
}

/* ---------------- 对外接口 ---------------- */

int journal_open(const char *path, int fsync_policy) {
    j_fd = open(path, O_WRONLY | O_CREAT, 0644);
    if (j_fd < 0) {
        LOG_ERROR("open journal %s failed: %s", path, strerror(errno));
        return -1;
    }
    j_policy = fsync_policy;
    j_file_end = lseek(j_fd, 0, SEEK_END);    // 从文件末尾继续追加
    j_written = j_synced = j_file_end;
    j_last_fsync_ms = now_ms();

    // 环境变量 KVS_DISABLE_IO_URING=1 可强制使用同步写（用于测试退化路径）
    int ret = getenv("KVS_DISABLE_IO_URING") ? -ENOSYS : io_uring_queue_init(64, &j_ring, 0);
    if (ret == 0) {
        j_use_uring = 1;
        LOG_INFO("journal: %s opened, io_uring enabled, fsync=%s", path, journal_fsync_to_string(j_policy));
    } else {
        j_use_uring = 0;
        LOG_WARN("journal: io_uring init failed (%s), fallback to pwrite+fdatasync, fsync=%s",
                 strerror(-ret), journal_fsync_to_string(j_policy));
    }
    return 0;
}

void journal_feed(const char *data, size_t len) {
    if (j_fd < 0) return;
    if (buf_append(&j_active, data, len) < 0) {
        LOG_ERROR("journal buffer malloc failed, %zu bytes dropped", len);
        return;
    }
    j_stat_commands++;
}

int journal_before_sleep(void) {
    if (j_fd < 0) return -1;
    if (!j_use_uring) return sync_before_sleep();

    reap();

    if (j_policy == JOURNAL_FSYNC_ALWAYS) {
        // 本轮所有写命令的回复要等数据真正落盘后才能发送，所以这里阻塞等待
        if (j_active.len > 0 || j_flight.len > 0 || j_written > j_synced) journal_flush_all();
        return -1;
    }

    // 上次写失败时，不要在这一轮立刻疯狂重试，隔 100ms 再试
    static long long last_error_retry = 0;
    long long now = now_ms();
    if (j_write_error && now - last_error_retry < 100) return 100;
    last_error_retry = now;

    // 写入：提交后等待 writev 完成（数据进入内核页缓存，微秒级）再让事件循环去发回复。
    // 这样"客户端收到回复 => 数据已在内核"，进程崩溃（kill -9）不会丢已回复的数据；
    // 真正慢的 fsync（毫秒级）继续异步进行，不阻塞事件循环。
    start_write_if_idle();
    io_uring_submit(&j_ring);
    while (j_write_inflight) reap_wait();

    if (j_policy == JOURNAL_FSYNC_EVERYSEC && !j_fsync_inflight &&
        j_written > j_synced && now - j_last_fsync_ms >= 1000) {
        submit_fsync();
        io_uring_submit(&j_ring);
    }

    // 决定 epoll_wait 睡多久
    if (j_write_error || j_active.len > 0) return 100;   // 写失败：100ms 后重试
    if (j_fsync_inflight) return 1;                      // 1ms 后回来收 fsync 完成事件
    if (j_policy == JOURNAL_FSYNC_EVERYSEC && j_written > j_synced) {
        long long left = 1000 - (now - j_last_fsync_ms);
        return left > 0 ? (int)left : 0;
    }
    return -1;
}

int journal_flush_all(void) {
    if (j_fd < 0) return 0;

    if (!j_use_uring) {
        int ret = sync_write_all();
        if (j_written > j_synced) sync_fsync();
        return ret;
    }

    // 1. 等正在进行的写入和 fsync 结束
    while (j_write_inflight || j_fsync_inflight) reap_wait();
    // 2. 把剩下的数据全部写完，并且把 write 和 fsync 链接成一组（IOSQE_IO_LINK）：
    //    内核保证 write 完成后才执行 fsync，一次提交、一次等待，比"写完再单独 fsync"少一次往返
    //    写失败时最多重试 3 次，避免无限循环
    int retries = 0;
    while ((j_active.len > 0 || j_flight.len > 0) && retries < 3) {
        struct io_uring_sqe *w = start_write_if_idle();
        if (w) {
            w->flags |= IOSQE_IO_LINK;
            submit_fsync_to(j_flight_off + j_flight.len);
        }
        while (j_write_inflight || j_fsync_inflight) reap_wait();
        if (j_write_error) retries++;
    }
    // 3. fsync
    if (j_written > j_synced) {
        submit_fsync();
        while (j_fsync_inflight) reap_wait();
    }
    return (j_active.len == 0 && j_flight.len == 0) ? 0 : -1;
}

void journal_close(void) {
    if (j_fd < 0) return;
    journal_flush_all();
    LOG_INFO("journal: %llu commands, %llu writes, %llu fsyncs, %llu bytes",
             j_stat_commands, j_stat_writes, j_stat_fsyncs, j_stat_bytes);
    if (j_use_uring) io_uring_queue_exit(&j_ring);
    close(j_fd);
    j_fd = -1;
}

void journal_get_stats(journal_stats_t *st) {
    memset(st, 0, sizeof(*st));
    st->io_uring       = j_use_uring;
    st->commands       = j_stat_commands;
    st->writes         = j_stat_writes;
    st->fsyncs         = j_stat_fsyncs;
    st->bytes_written  = j_stat_bytes;
    st->pending_bytes  = j_active.len + (j_flight.len - j_flight_done);
    st->unsynced_bytes = (unsigned long long)(j_written - j_synced);
}

int journal_fsync_from_string(const char *s) {
    if (strcasecmp(s, "always") == 0)   return JOURNAL_FSYNC_ALWAYS;
    if (strcasecmp(s, "everysec") == 0) return JOURNAL_FSYNC_EVERYSEC;
    if (strcasecmp(s, "no") == 0)       return JOURNAL_FSYNC_NO;
    return -1;
}

const char *journal_fsync_to_string(int policy) {
    switch (policy) {
    case JOURNAL_FSYNC_ALWAYS:   return "always";
    case JOURNAL_FSYNC_EVERYSEC: return "everysec";
    case JOURNAL_FSYNC_NO:       return "no";
    }
    return "unknown";
}
