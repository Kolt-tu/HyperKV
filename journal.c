#include "journal.h"
#include "log.h"
#include "liburing_compat.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/time.h>
#include <sys/mman.h>
#include <sys/uio.h>

#define J_TAG_WRITE  1
#define J_TAG_FSYNC  2

/* ---------------- IEEE 802.3 CRC32 (Slice-by-8 + GF(2) 合并) ---------------- */
static uint32_t g_crc32_tab[8][256];
static int      g_crc32_inited = 0;

static void crc32_init_table(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++) {
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        }
        g_crc32_tab[0][i] = c;
    }
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = g_crc32_tab[0][i];
        for (int k = 1; k < 8; k++) {
            c = g_crc32_tab[0][c & 0xFF] ^ (c >> 8);
            g_crc32_tab[k][i] = c;
        }
    }
    g_crc32_inited = 1;
}

uint32_t kvs_crc32(uint32_t crc, const void *buf, size_t len) {
    if (!g_crc32_inited) crc32_init_table();
    const uint8_t *p = (const uint8_t *)buf;
    crc = ~crc;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    while (len >= 8) {
        uint32_t one, two;
        memcpy(&one, p, 4);
        memcpy(&two, p + 4, 4);
        one ^= crc;
        crc = g_crc32_tab[7][one & 0xFF] ^
              g_crc32_tab[6][(one >> 8) & 0xFF] ^
              g_crc32_tab[5][(one >> 16) & 0xFF] ^
              g_crc32_tab[4][(one >> 24) & 0xFF] ^
              g_crc32_tab[3][two & 0xFF] ^
              g_crc32_tab[2][(two >> 8) & 0xFF] ^
              g_crc32_tab[1][(two >> 16) & 0xFF] ^
              g_crc32_tab[0][(two >> 24) & 0xFF];
        p += 8;
        len -= 8;
    }
#endif
    for (size_t i = 0; i < len; i++) {
        crc = g_crc32_tab[0][(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

static uint32_t gf2_matrix_times(const uint32_t *mat, uint32_t vec) {
    uint32_t sum = 0;
    while (vec) {
        if (vec & 1) sum ^= *mat;
        vec >>= 1;
        mat++;
    }
    return sum;
}

static void gf2_matrix_square(uint32_t *square, const uint32_t *mat) {
    for (int n = 0; n < 32; n++) {
        square[n] = gf2_matrix_times(mat, mat[n]);
    }
}

uint32_t kvs_crc32_combine(uint32_t crc1, uint32_t crc2, size_t len2) {
    if (len2 == 0) return crc1;
    uint32_t odd[32], even[32];
    odd[0] = 0xEDB88320u;
    uint32_t row = 1;
    for (int n = 1; n < 32; n++) {
        odd[n] = row;
        row <<= 1;
    }
    gf2_matrix_square(even, odd);
    gf2_matrix_square(odd, even);
    do {
        gf2_matrix_square(even, odd);
        if (len2 & 1) crc1 = gf2_matrix_times(even, crc1);
        len2 >>= 1;
        if (len2 == 0) break;
        gf2_matrix_square(odd, even);
        if (len2 & 1) crc1 = gf2_matrix_times(odd, crc1);
        len2 >>= 1;
    } while (len2 != 0);
    crc1 ^= crc2;
    return crc1;
}

/* ---------------- 通用 io_uring 文件落盘接口（供 Snapshot 全量/增量持久化复用） ---------------- */
static struct io_uring g_snap_ring;
static int g_snap_ring_state = 0; /* 0=未初始化, 1=可用, -1=降级 pwrite */
static int g_snap_fsync_inflight = 0;
#define SNAP_MAX_INFLIGHT_FSYNC 8

static int snap_ring_acquire(void) {
    if (g_snap_ring_state == 1) return 0;
    if (g_snap_ring_state < 0) return -1;
    int ret = getenv("KVS_DISABLE_IO_URING") ? -ENOSYS : io_uring_queue_init(64, &g_snap_ring, 0);
    if (ret == 0) {
        g_snap_ring_state = 1;
        return 0;
    }
    g_snap_ring_state = -1;
    return -1;
}

static int uring_snap_wait_one(void) {
    if (g_snap_ring_state != 1 || g_snap_fsync_inflight <= 0) return 0;
    struct io_uring_cqe *cqe = NULL;
    int wret;
    do {
        wret = io_uring_wait_cqe(&g_snap_ring, &cqe);
    } while (wret == -EINTR);
    if (wret < 0 || !cqe) {
        io_uring_queue_exit(&g_snap_ring);
        g_snap_ring_state = -1;
        g_snap_fsync_inflight = 0;
        return -1;
    }
    if (cqe->res < 0 && cqe->res != -ECANCELED) {
        LOG_ERROR("snapshot async fsync failed: %s", strerror(-cqe->res));
    }
    if (g_snap_fsync_inflight > 0) g_snap_fsync_inflight--;
    io_uring_cqe_seen(&g_snap_ring, cqe);
    return 0;
}

void uring_snap_drain(int wait) {
    if (g_snap_ring_state != 1 || g_snap_fsync_inflight <= 0) return;
    struct io_uring_cqe *cqe = NULL;
    while (io_uring_peek_cqe(&g_snap_ring, &cqe) == 0) {
        if (cqe->res < 0 && cqe->res != -ECANCELED) {
            LOG_ERROR("snapshot async fsync failed: %s", strerror(-cqe->res));
        }
        if (g_snap_fsync_inflight > 0) g_snap_fsync_inflight--;
        io_uring_cqe_seen(&g_snap_ring, cqe);
    }
    if (wait) {
        while (g_snap_fsync_inflight > 0 && g_snap_ring_state == 1) {
            if (uring_snap_wait_one() < 0) break;
        }
    }
}

void uring_snap_close(void) {
    if (g_snap_ring_state == 1) {
        uring_snap_drain(1);
        if (g_snap_ring_state == 1) {
            io_uring_queue_exit(&g_snap_ring);
        }
    }
    g_snap_fsync_inflight = 0;
    g_snap_ring_state = 0;
}

static int sync_pwrite_all(int fd, const void *buf, size_t len, off_t base_off) {
    const char *p = (const char *)buf;
    size_t done = 0;
    while (done < len) {
        ssize_t n = pwrite(fd, p + done, len - done, base_off + (off_t)done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        done += (size_t)n;
    }
    return 0;
}

int uring_write_file_all(int fd, const void *buf, size_t len, int do_fsync, int *used_uring_out) {
    if (used_uring_out) *used_uring_out = 0;
    if (fd < 0) return -1;

    if (snap_ring_acquire() == 0) {
        uring_snap_drain(1);
        if (g_snap_ring_state != 1) goto sync_fallback;
        if (used_uring_out) *used_uring_out = 1;
        const char *p = (const char *)buf;
        size_t done = 0;
        while (done < len) {
            size_t chunk = len - done;
            if (chunk > (4 * 1024 * 1024)) chunk = 4 * 1024 * 1024;
            struct iovec iov = { .iov_base = (void *)(p + done), .iov_len = chunk };
            struct io_uring_sqe *sqe = io_uring_get_sqe(&g_snap_ring);
            if (!sqe) {
                io_uring_submit(&g_snap_ring);
                sqe = io_uring_get_sqe(&g_snap_ring);
            }
            if (!sqe) goto fallback_reset;
            io_uring_prep_writev(sqe, fd, &iov, 1, (off_t)done);
            io_uring_sqe_set_data(sqe, (void *)(uintptr_t)J_TAG_WRITE);
            io_uring_submit(&g_snap_ring);

            struct io_uring_cqe *cqe = NULL;
            int wret = io_uring_wait_cqe(&g_snap_ring, &cqe);
            if (wret < 0 || !cqe || cqe->res <= 0) {
                if (wret == 0 && cqe) io_uring_cqe_seen(&g_snap_ring, cqe);
                goto fallback_reset;
            }
            int written = cqe->res;
            io_uring_cqe_seen(&g_snap_ring, cqe);
            done += (size_t)written;
        }

        if (do_fsync) {
            struct io_uring_sqe *sqe = io_uring_get_sqe(&g_snap_ring);
            if (!sqe) {
                io_uring_submit(&g_snap_ring);
                sqe = io_uring_get_sqe(&g_snap_ring);
            }
            if (!sqe) goto fallback_fsync;
            io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC);
            io_uring_sqe_set_data(sqe, (void *)(uintptr_t)J_TAG_FSYNC);
            io_uring_submit(&g_snap_ring);

            struct io_uring_cqe *cqe = NULL;
            if (io_uring_wait_cqe(&g_snap_ring, &cqe) == 0 && cqe) {
                int fres = cqe->res;
                io_uring_cqe_seen(&g_snap_ring, cqe);
                if (fres < 0) fdatasync(fd);
            } else {
                goto fallback_fsync;
            }
        }
        return 0;
    }
    goto sync_fallback;

fallback_fsync:
    uring_snap_close();
    g_snap_ring_state = -1;
    if (fdatasync(fd) < 0) return -1;
    return 0;

fallback_reset:
    uring_snap_close();
    g_snap_ring_state = -1;

sync_fallback:
    if (used_uring_out) *used_uring_out = 0;
    if (sync_pwrite_all(fd, buf, len, 0) < 0) return -1;
    if (do_fsync && fdatasync(fd) < 0) return -1;
    return 0;
}

int uring_patch_snapshot_inc(int fd, off_t tail_off, const void *tail_buf, size_t tail_len,
                             const void *hdr_buf, size_t hdr_len, int do_fsync, int *used_uring_out) {
    if (used_uring_out) *used_uring_out = 0;
    if (fd < 0 || !tail_buf || !hdr_buf) return -1;

    /* 先将增量尾部与新头部写入内核页缓存，保证回 +OK 前崩溃重启立即可见且不丢数据 */
    if (sync_pwrite_all(fd, tail_buf, tail_len, tail_off) < 0) return -1;
    if (sync_pwrite_all(fd, hdr_buf, hdr_len, 0) < 0) return -1;

    if (!do_fsync) return 0;

    if (snap_ring_acquire() == 0) {
        uring_snap_drain(0);
        while (g_snap_fsync_inflight >= SNAP_MAX_INFLIGHT_FSYNC && g_snap_ring_state == 1) {
            if (uring_snap_wait_one() < 0) break;
        }
        if (g_snap_ring_state == 1) {
            struct io_uring_sqe *sqe = io_uring_get_sqe(&g_snap_ring);
            if (!sqe) {
                uring_snap_drain(1);
                if (g_snap_ring_state == 1) sqe = io_uring_get_sqe(&g_snap_ring);
            }
            if (sqe) {
                io_uring_prep_fsync(sqe, fd, IORING_FSYNC_DATASYNC);
                io_uring_sqe_set_data(sqe, (void *)(uintptr_t)J_TAG_FSYNC);
                int sret = io_uring_submit(&g_snap_ring);
                if (sret >= 0) {
                    g_snap_fsync_inflight++;
                    if (used_uring_out) *used_uring_out = 1;
                    return 0;
                }
                uring_snap_close();
                g_snap_ring_state = -1;
            }
        }
    }

    if (used_uring_out) *used_uring_out = 0;
    if (fdatasync(fd) < 0) return -1;
    return 0;
}

/* ---------------- 增量持久化 (Journal) 双缓冲 + io_uring ---------------- */

typedef struct {
    char  *data;
    size_t len;
    size_t cap;
} jbuf_t;

static int  j_fd = -1;
static int  j_policy = JOURNAL_FSYNC_EVERYSEC;
static int  j_use_uring = 0;
static struct io_uring j_ring;

static jbuf_t j_active;
static jbuf_t j_flight;
static size_t j_flight_done;
static off_t  j_flight_off;
static int    j_write_inflight;
static int    j_write_error;
static struct iovec j_iov;

static off_t  j_file_end;
static off_t  j_written;
static off_t  j_synced;
static int    j_fsync_inflight;
static off_t  j_fsync_target;
static long long j_last_fsync_ms;
static long long j_last_write_ms;

#define J_BATCH_BYTES        65536
#define J_BATCH_MAX_DELAY_MS 50

static unsigned long long j_stat_commands, j_stat_writes, j_stat_fsyncs, j_stat_bytes;
static uint32_t           j_running_crc32   = 0;
static size_t             j_active_crc_done = 0;
static unsigned int       j_poll_skip       = 0;
static size_t             j_last_active_len = 0;

static long long now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC_COARSE, &ts) == 0) {
        return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void journal_crc_catchup(void) {
    if (j_active.len > j_active_crc_done) {
        j_running_crc32 = kvs_crc32(j_running_crc32,
                                    j_active.data + j_active_crc_done,
                                    j_active.len - j_active_crc_done);
        j_active_crc_done = j_active.len;
    }
}

static int buf_append(jbuf_t *b, const char *data, size_t len) {
    if (b->len + len > b->cap) {
        size_t ncap = b->cap ? b->cap : 128 * 1024;
        while (ncap < b->len + len) ncap *= 2;
        char *p = (char *)realloc(b->data, ncap);
        if (!p) return -1;
        b->data = p;
        b->cap = ncap;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 0;
}

static struct io_uring_sqe *submit_write(void) {
    struct io_uring_sqe *sqe = io_uring_get_sqe(&j_ring);
    if (!sqe) {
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

static struct io_uring_sqe *start_write_if_idle(void) {
    if (j_write_inflight) return NULL;
    if (j_flight.len == 0) {
        if (j_active.len == 0) return NULL;
        journal_crc_catchup();
        jbuf_t tmp = j_flight;
        j_flight = j_active;
        j_active = tmp;
        j_active.len = 0;
        j_active_crc_done = 0;
        j_last_active_len = 0;
        j_flight_done = 0;
        j_flight_off = j_file_end;
        j_file_end += j_flight.len;
    }
    return submit_write();
}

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
        if (j_flight_done < j_flight.len) {
            submit_write();
            return;
        }
        j_written = j_flight_off + j_flight.len;
        j_flight.len = 0;
        j_flight_done = 0;
        j_stat_writes++;
    } else if (tag == J_TAG_FSYNC) {
        j_fsync_inflight = 0;
        if (res == -ECANCELED) return;
        if (res < 0) {
            LOG_ERROR("journal fsync failed: %s", strerror(-res));
            return;
        }
        j_synced = j_fsync_target;
        j_last_fsync_ms = now_ms();
        j_stat_fsyncs++;
    }
}

static void reap(void) {
    struct io_uring_cqe *cqe;
    while (io_uring_peek_cqe(&j_ring, &cqe) == 0) {
        handle_cqe(cqe);
        io_uring_cqe_seen(&j_ring, cqe);
    }
}

static void reap_wait(void) {
    struct io_uring_cqe *cqe;
    io_uring_submit(&j_ring);
    int ret = io_uring_wait_cqe(&j_ring, &cqe);
    if (ret == 0 && cqe) {
        handle_cqe(cqe);
        io_uring_cqe_seen(&j_ring, cqe);
    }
    reap();
}

static int sync_write_all(void) {
    journal_crc_catchup();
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
    j_file_end += off;
    j_written = j_file_end;
    j_stat_bytes += off;
    if (off > 0) j_stat_writes++;
    if (off < j_active.len) {
        memmove(j_active.data, j_active.data + off, j_active.len - off);
        j_active.len -= off;
        j_active_crc_done = j_active.len;
        j_last_active_len = j_active.len;
        return -1;
    }
    j_active.len = 0;
    j_active_crc_done = 0;
    j_last_active_len = 0;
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
    long long now = now_ms();
    if (j_policy == JOURNAL_FSYNC_ALWAYS) {
        if (j_active.len > 0) sync_write_all();
        if (j_written > j_synced) sync_fsync();
        return -1;
    }

    int fsync_due = (j_policy == JOURNAL_FSYNC_EVERYSEC &&
                     (j_written > j_synced || j_active.len > 0) &&
                     now - j_last_fsync_ms >= 1000);
    if (j_active.len >= J_BATCH_BYTES ||
        (j_active.len > 0 && (fsync_due || now - j_last_write_ms >= J_BATCH_MAX_DELAY_MS))) {
        sync_write_all();
        j_last_write_ms = now;
    }
    if (j_policy == JOURNAL_FSYNC_EVERYSEC && j_written > j_synced &&
        now - j_last_fsync_ms >= 1000) {
        sync_fsync();
    }

    int timeout = -1;
    if (j_active.len > 0) {
        long long wleft = J_BATCH_MAX_DELAY_MS - (now - j_last_write_ms);
        timeout = (wleft > 0) ? (int)wleft : 1;
    }
    if (j_policy == JOURNAL_FSYNC_EVERYSEC && j_written > j_synced) {
        long long fleft = 1000 - (now - j_last_fsync_ms);
        int ft = (fleft > 0) ? (int)fleft : 1;
        if (timeout < 0 || ft < timeout) timeout = ft;
    }
    return timeout;
}

int journal_open(const char *path, int fsync_policy) {
    if (j_fd >= 0) return 0;
    j_active_crc_done = 0;
    j_flight_done     = 0;
    j_poll_skip       = 0;
    j_last_active_len = 0;

    j_fd = open(path, O_RDWR | O_CREAT, 0644);
    if (j_fd < 0) {
        LOG_ERROR("open journal %s failed: %s", path, strerror(errno));
        return -1;
    }
    j_policy = fsync_policy;
    j_file_end = lseek(j_fd, 0, SEEK_END);
    if (j_file_end < 0) j_file_end = 0;

    /* 如果文件末尾存在整文件校验尾部 #CRC32:xxxxxxxx\r\n (正好 17 字节)，将其剥离以便继续追加新写入 */
    if (j_file_end >= 17) {
        char tail[18] = {0};
        if (pread(j_fd, tail, 17, j_file_end - 17) == 17) {
            if (memcmp(tail, "#CRC32:", 7) == 0 && tail[15] == 13 && tail[16] == 10) {
                if (ftruncate(j_fd, j_file_end - 17) == 0) {
                    off_t tr = lseek(j_fd, 0, SEEK_END);
                    if (tr >= 0) j_file_end = tr;
                }
            }
        }
    }

    j_written = j_synced = j_file_end;
    j_last_fsync_ms = now_ms();
    j_last_write_ms = j_last_fsync_ms;
    j_stat_commands = j_stat_writes = j_stat_fsyncs = j_stat_bytes = 0;
    j_running_crc32 = 0;

    /* 继承已有内容的 CRC32，使后续追加命令能继续保持整文件累计 CRC32 */
    if (j_file_end > 0) {
        void *map = mmap(NULL, (size_t)j_file_end, PROT_READ, MAP_PRIVATE, j_fd, 0);
        if (map != MAP_FAILED) {
            j_running_crc32 = kvs_crc32(0, map, (size_t)j_file_end);
            munmap(map, (size_t)j_file_end);
        }
    }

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

/*
 * 增量持久化追加执行命令（纯 RESP 指令流 + 整文件累计 CRC32）
 * 保存格式：标准 RESP 指令（如 *3\r\n$3\r\nSET\r\n...），不再逐条加帧头
 */
void journal_feed(const char *data, size_t len) {
    if (j_fd < 0 || !data || len == 0) return;

    if (buf_append(&j_active, data, len) < 0) {
        LOG_ERROR("journal buffer malloc failed, %zu bytes dropped", len);
        return;
    }
    j_stat_commands++;
}

static inline int j_u64_to_dec(char *dst, size_t v) {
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

void journal_feed_set(const char *key, size_t klen, const char *val, size_t vlen) {
    if (j_fd < 0 || !key || !val) return;
    size_t need = klen + vlen + 64;
    if (j_active.len + need > j_active.cap) {
        size_t ncap = j_active.cap ? j_active.cap : 128 * 1024;
        while (ncap < j_active.len + need) ncap *= 2;
        char *p = (char *)realloc(j_active.data, ncap);
        if (!p) {
            LOG_ERROR("journal buffer realloc failed, %zu bytes dropped", need);
            return;
        }
        j_active.data = p;
        j_active.cap = ncap;
    }
    char *w = j_active.data + j_active.len;
    memcpy(w, "*3\r\n$3\r\nSET\r\n$", 14);
    w += 14;
    w += j_u64_to_dec(w, klen);
    *w++ = '\r'; *w++ = '\n';
    memcpy(w, key, klen);
    w += klen;
    memcpy(w, "\r\n$", 3);
    w += 3;
    w += j_u64_to_dec(w, vlen);
    *w++ = '\r'; *w++ = '\n';
    memcpy(w, val, vlen);
    w += vlen;
    *w++ = '\r'; *w++ = '\n';
    j_active.len = (size_t)(w - j_active.data);
    j_stat_commands++;
}

int journal_before_sleep(void) {
    if (j_fd < 0) return -1;
    if (!j_use_uring) return sync_before_sleep();

    if (j_active.len == 0 && j_flight.len == 0 && !j_write_inflight && !j_fsync_inflight) {
        if (j_policy != JOURNAL_FSYNC_EVERYSEC || j_written == j_synced) return -1;
    }

    /* 高频小包写入期间，无在途 I/O 且未满 64KB 时每 64 次直接返回，闲置唤醒（长度未变）立即检查刷盘 */
    if (j_policy != JOURNAL_FSYNC_ALWAYS &&
        !j_write_inflight && !j_fsync_inflight && !j_write_error &&
        j_flight.len == 0 && j_active.len < J_BATCH_BYTES) {
        if (j_active.len != j_last_active_len && (++j_poll_skip & 63) != 0) {
            j_last_active_len = j_active.len;
            return J_BATCH_MAX_DELAY_MS;
        }
        j_last_active_len = j_active.len;
    }

    reap();

    if (j_policy == JOURNAL_FSYNC_ALWAYS) {
        if (j_active.len > 0 || j_flight.len > 0 || j_written > j_synced) journal_flush_all();
        return -1;
    }

    static long long last_error_retry = 0;
    long long now = now_ms();
    if (j_write_error) {
        if (now - last_error_retry < 100) return 100;
        last_error_retry = now;
        j_write_error = 0;
    }

    /* 背压保护：仅当积压缓冲超过 4MB 时才等待前一批 io_uring 写完成 */
    if (j_write_inflight && j_active.len >= (4 * 1024 * 1024)) {
        while (j_write_inflight) reap_wait();
    }

    int fsync_due = (j_policy == JOURNAL_FSYNC_EVERYSEC &&
                     (j_written > j_synced || j_active.len > 0 || j_flight.len > 0) &&
                     now - j_last_fsync_ms >= 1000);
    int want_write = (j_flight.len > 0) ||
                     (j_active.len >= J_BATCH_BYTES) ||
                     (j_active.len > 0 && (fsync_due || now - j_last_write_ms >= J_BATCH_MAX_DELAY_MS));

    if (want_write && start_write_if_idle() != NULL) {
        io_uring_submit(&j_ring);
        j_last_write_ms = now;
    }
    /* 顺手收割无需等待即可完成的 CQE，但不阻塞等待磁盘写完 */
    reap();
    if (!j_write_inflight && (j_flight.len > 0 || j_active.len >= J_BATCH_BYTES) &&
        start_write_if_idle() != NULL) {
        io_uring_submit(&j_ring);
        j_last_write_ms = now;
    }

    if (j_policy == JOURNAL_FSYNC_EVERYSEC && !j_fsync_inflight &&
        j_written > j_synced && now - j_last_fsync_ms >= 1000) {
        submit_fsync();
        io_uring_submit(&j_ring);
    }

    if (j_write_error) return 100;
    if (j_write_inflight || j_fsync_inflight) return 1;
    if (j_active.len > 0) {
        long long wleft = J_BATCH_MAX_DELAY_MS - (now - j_last_write_ms);
        return wleft > 0 ? (int)wleft : 1;
    }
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

    while (j_write_inflight || j_fsync_inflight) reap_wait();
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
    if (j_written > j_synced) {
        submit_fsync();
        while (j_fsync_inflight) reap_wait();
    }
    return (j_active.len == 0 && j_flight.len == 0) ? 0 : -1;
}

void journal_close(void) {
    if (j_fd < 0) return;

    journal_crc_catchup();
    /* 在文件尾部追加整文件 CRC32 校验尾部（#CRC32:<8位十六进制>\r\n） */
    if (j_file_end > 0 || j_active.len > 0 || j_flight.len > 0) {
        char ftr[32];
        int flen = snprintf(ftr, sizeof(ftr), "#CRC32:%08x\r\n", j_running_crc32);
        if (flen > 0) {
            buf_append(&j_active, ftr, (size_t)flen);
            j_active_crc_done = j_active.len;
        }
    }

    journal_flush_all();
    LOG_INFO("journal: %llu commands, %llu writes, %llu fsyncs, %llu bytes, whole_file_crc32=0x%08x",
             j_stat_commands, j_stat_writes, j_stat_fsyncs, j_stat_bytes, j_running_crc32);
    if (j_use_uring) io_uring_queue_exit(&j_ring);
    close(j_fd);
    j_fd = -1;
    free(j_active.data);
    free(j_flight.data);
    memset(&j_active, 0, sizeof(j_active));
    memset(&j_flight, 0, sizeof(j_flight));
    j_last_write_ms = 0;
    j_active_crc_done = 0;
    j_flight_done = 0;
    j_poll_skip = 0;
    j_last_active_len = 0;
}

void journal_get_stats(journal_stats_t *st) {
    journal_crc_catchup();
    memset(st, 0, sizeof(*st));
    st->io_uring       = j_use_uring;
    st->commands       = j_stat_commands;
    st->writes         = j_stat_writes;
    st->fsyncs         = j_stat_fsyncs;
    st->bytes_written  = j_stat_bytes;
    st->pending_bytes  = j_active.len + (j_flight.len > j_flight_done ? (j_flight.len - j_flight_done) : 0);
    st->unsynced_bytes = (j_written > j_synced) ? (unsigned long long)(j_written - j_synced) : 0;
    st->running_crc32  = j_running_crc32;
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
