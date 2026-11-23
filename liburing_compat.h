#ifndef __KVS_LIBURING_COMPAT_H__
#define __KVS_LIBURING_COMPAT_H__

#if defined(__has_include) && __has_include(<liburing.h>)
#include <liburing.h>
#else
/*
 * Built-in liburing implementation backed by <linux/io_uring.h> syscalls,
 * with user-space SQ/CQ ring execution fallback if the container kernel (<5.1) lacks __NR_io_uring_setup.
 */
#include <linux/io_uring.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>
#include <poll.h>

#ifndef __NR_io_uring_setup
#define __NR_io_uring_setup     425
#endif
#ifndef __NR_io_uring_enter
#define __NR_io_uring_enter     426
#endif

struct io_uring_sq {
    unsigned *khead;
    unsigned *ktail;
    unsigned *kring_mask;
    unsigned *kring_entries;
    unsigned *kflags;
    unsigned *kdropped;
    unsigned *array;
    struct io_uring_sqe *sqes;
    unsigned sqe_head;
    unsigned sqe_tail;
    size_t ring_sz;
    void *ring_ptr;
};

struct io_uring_cq {
    unsigned *khead;
    unsigned *ktail;
    unsigned *kring_mask;
    unsigned *kring_entries;
    unsigned *kflags;
    unsigned *koverflow;
    struct io_uring_cqe *cqes;
    size_t ring_sz;
    void *ring_ptr;
};

struct io_uring {
    struct io_uring_sq sq;
    struct io_uring_cq cq;
    unsigned flags;
    int ring_fd;
    int emulated;
    unsigned emu_entries;
    unsigned emu_mask;
    unsigned emu_sq_head, emu_sq_tail, emu_sq_flags, emu_sq_dropped;
    unsigned emu_cq_head, emu_cq_tail, emu_cq_flags, emu_cq_overflow;
};

static inline int io_uring_queue_init_params(unsigned entries, struct io_uring *ring,
                                             struct io_uring_params *p) {
    memset(ring, 0, sizeof(*ring));
    if (entries == 0) entries = 64;
    unsigned pow2 = 1;
    while (pow2 < entries) pow2 <<= 1;
    entries = pow2;

    int fd = (int)syscall(__NR_io_uring_setup, entries, p);
    if (fd >= 0) {
        size_t sq_sz = p->sq_off.array + p->sq_entries * sizeof(unsigned);
        size_t cq_sz = p->cq_off.cqes + p->cq_entries * sizeof(struct io_uring_cqe);
        if (p->features & IORING_FEAT_SINGLE_MMAP) {
            if (cq_sz > sq_sz) sq_sz = cq_sz;
            cq_sz = sq_sz;
        }
        void *sq_ptr = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQ_RING);
        if (sq_ptr != MAP_FAILED) {
            void *cq_ptr = sq_ptr;
            if (!(p->features & IORING_FEAT_SINGLE_MMAP)) {
                cq_ptr = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_CQ_RING);
            }
            size_t sqes_sz = p->sq_entries * sizeof(struct io_uring_sqe);
            void *sqes_ptr = mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
            if (cq_ptr != MAP_FAILED && sqes_ptr != MAP_FAILED) {
                ring->ring_fd = fd;
                ring->emulated = 0;
                ring->flags = p->flags;
                ring->sq.ring_ptr = sq_ptr;
                ring->sq.ring_sz = sq_sz;
                ring->sq.khead = (unsigned *)((char *)sq_ptr + p->sq_off.head);
                ring->sq.ktail = (unsigned *)((char *)sq_ptr + p->sq_off.tail);
                ring->sq.kring_mask = (unsigned *)((char *)sq_ptr + p->sq_off.ring_mask);
                ring->sq.kring_entries = (unsigned *)((char *)sq_ptr + p->sq_off.ring_entries);
                ring->sq.kflags = (unsigned *)((char *)sq_ptr + p->sq_off.flags);
                ring->sq.kdropped = (unsigned *)((char *)sq_ptr + p->sq_off.dropped);
                ring->sq.array = (unsigned *)((char *)sq_ptr + p->sq_off.array);
                ring->sq.sqes = (struct io_uring_sqe *)sqes_ptr;

                ring->cq.ring_ptr = cq_ptr;
                ring->cq.ring_sz = cq_sz;
                ring->cq.khead = (unsigned *)((char *)cq_ptr + p->cq_off.head);
                ring->cq.ktail = (unsigned *)((char *)cq_ptr + p->cq_off.tail);
                ring->cq.kring_mask = (unsigned *)((char *)cq_ptr + p->cq_off.ring_mask);
                ring->cq.kring_entries = (unsigned *)((char *)cq_ptr + p->cq_off.ring_entries);
                ring->cq.koverflow = (unsigned *)((char *)cq_ptr + p->cq_off.overflow);
                ring->cq.cqes = (struct io_uring_cqe *)((char *)cq_ptr + p->cq_off.cqes);
                return 0;
            }
        }
        close(fd);
    }

    /* Container kernel fallback: allocate SQ/CQ rings in memory */
    ring->ring_fd = 999999;
    ring->emulated = 1;
    ring->emu_entries = entries * 2;
    ring->emu_mask = ring->emu_entries - 1;

    ring->sq.sqes = (struct io_uring_sqe *)calloc(ring->emu_entries, sizeof(struct io_uring_sqe));
    ring->sq.array = (unsigned *)calloc(ring->emu_entries, sizeof(unsigned));
    ring->cq.cqes = (struct io_uring_cqe *)calloc(ring->emu_entries * 2, sizeof(struct io_uring_cqe));
    if (!ring->sq.sqes || !ring->sq.array || !ring->cq.cqes) return -ENOMEM;

    ring->sq.khead = &ring->emu_sq_head;
    ring->sq.ktail = &ring->emu_sq_tail;
    ring->sq.kring_mask = &ring->emu_mask;
    ring->sq.kring_entries = &ring->emu_entries;
    ring->sq.kflags = &ring->emu_sq_flags;
    ring->sq.kdropped = &ring->emu_sq_dropped;

    ring->cq.khead = &ring->emu_cq_head;
    ring->cq.ktail = &ring->emu_cq_tail;
    ring->cq.kring_mask = &ring->emu_mask;
    ring->cq.kring_entries = &ring->emu_entries;
    ring->cq.kflags = &ring->emu_cq_flags;
    ring->cq.koverflow = &ring->emu_cq_overflow;
    return 0;
}

static inline int io_uring_queue_init(unsigned entries, struct io_uring *ring, unsigned flags) {
    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    p.flags = flags;
    return io_uring_queue_init_params(entries, ring, &p);
}

static inline void io_uring_queue_exit(struct io_uring *ring) {
    if (ring->ring_fd <= 0) return;
    if (ring->emulated) {
        free(ring->sq.sqes);
        free(ring->sq.array);
        free(ring->cq.cqes);
        memset(ring, 0, sizeof(*ring));
        ring->ring_fd = -1;
        return;
    }
    if (ring->sq.sqes && ring->sq.kring_entries) {
        munmap(ring->sq.sqes, (*ring->sq.kring_entries) * sizeof(struct io_uring_sqe));
    }
    if (ring->cq.ring_ptr && ring->cq.ring_ptr != ring->sq.ring_ptr) {
        munmap(ring->cq.ring_ptr, ring->cq.ring_sz);
    }
    if (ring->sq.ring_ptr) {
        munmap(ring->sq.ring_ptr, ring->sq.ring_sz);
    }
    close(ring->ring_fd);
    ring->ring_fd = -1;
}

static inline struct io_uring_sqe *io_uring_get_sqe(struct io_uring *ring) {
    struct io_uring_sq *sq = &ring->sq;
    unsigned head = __atomic_load_n(sq->khead, __ATOMIC_ACQUIRE);
    unsigned next = sq->sqe_tail + 1;
    if (next - head <= *sq->kring_entries) {
        struct io_uring_sqe *sqe = &sq->sqes[sq->sqe_tail & *sq->kring_mask];
        sq->sqe_tail = next;
        memset(sqe, 0, sizeof(*sqe));
        return sqe;
    }
    return NULL;
}

static inline void _emu_push_cqe(struct io_uring *ring, uint64_t user_data, int res) {
    unsigned tail = ring->emu_cq_tail;
    struct io_uring_cqe *cqe = &ring->cq.cqes[tail & ring->emu_mask];
    cqe->user_data = user_data;
    cqe->res = res;
    cqe->flags = 0;
    __atomic_store_n(&ring->emu_cq_tail, tail + 1, __ATOMIC_RELEASE);
}

static inline int io_uring_submit(struct io_uring *ring) {
    struct io_uring_sq *sq = &ring->sq;
    unsigned to_submit = sq->sqe_tail - sq->sqe_head;
    if (to_submit == 0) return 0;

    if (!ring->emulated) {
        unsigned tail = *sq->ktail;
        unsigned mask = *sq->kring_mask;
        while (sq->sqe_head != sq->sqe_tail) {
            sq->array[tail & mask] = sq->sqe_head & mask;
            tail++;
            sq->sqe_head++;
        }
        __atomic_store_n(sq->ktail, tail, __ATOMIC_RELEASE);
        int ret = (int)syscall(__NR_io_uring_enter, ring->ring_fd, to_submit, 0, 0, NULL, 0);
        return ret < 0 ? -errno : ret;
    }

    int submitted = 0;
    int prev_failed = 0;
    while (sq->sqe_head != sq->sqe_tail) {
        struct io_uring_sqe *sqe = &sq->sqes[sq->sqe_head & ring->emu_mask];
        sq->sqe_head++;
        ring->emu_sq_head = sq->sqe_head;
        submitted++;

        if (prev_failed) {
            _emu_push_cqe(ring, sqe->user_data, -ECANCELED);
            if (!(sqe->flags & IOSQE_IO_LINK)) prev_failed = 0;
            continue;
        }

        int res = 0;
        if (sqe->opcode == IORING_OP_WRITEV) {
            const struct iovec *iov = (const struct iovec *)(uintptr_t)sqe->addr;
            ssize_t r = pwritev(sqe->fd, iov, (int)sqe->len, (off_t)sqe->off);
            res = (r < 0) ? -errno : (int)r;
        } else if (sqe->opcode == IORING_OP_FSYNC) {
            int r = (sqe->fsync_flags & IORING_FSYNC_DATASYNC) ? fdatasync(sqe->fd) : fsync(sqe->fd);
            res = (r < 0) ? -errno : 0;
        } else if (sqe->opcode == IORING_OP_ACCEPT) {
            struct pollfd pfd = { .fd = sqe->fd, .events = POLLIN };
            poll(&pfd, 1, 10);
            int r = accept(sqe->fd, (struct sockaddr *)(uintptr_t)sqe->addr, (socklen_t *)(uintptr_t)sqe->off);
            res = (r < 0) ? -errno : r;
        } else if (sqe->opcode == IORING_OP_RECV) {
            ssize_t r = recv(sqe->fd, (void *)(uintptr_t)sqe->addr, sqe->len, (int)sqe->msg_flags);
            res = (r < 0) ? -errno : (int)r;
        } else if (sqe->opcode == IORING_OP_SEND) {
            ssize_t r = send(sqe->fd, (const void *)(uintptr_t)sqe->addr, sqe->len, (int)sqe->msg_flags | MSG_NOSIGNAL);
            res = (r < 0) ? -errno : (int)r;
        }
        _emu_push_cqe(ring, sqe->user_data, res);
        if (res < 0 && (sqe->flags & IOSQE_IO_LINK)) {
            prev_failed = 1;
        } else {
            prev_failed = 0;
        }
    }
    return submitted;
}

static inline int io_uring_peek_cqe(struct io_uring *ring, struct io_uring_cqe **cqe_ptr) {
    struct io_uring_cq *cq = &ring->cq;
    unsigned head = *cq->khead;
    unsigned tail = __atomic_load_n(cq->ktail, __ATOMIC_ACQUIRE);
    if (head == tail) {
        *cqe_ptr = NULL;
        return -EAGAIN;
    }
    *cqe_ptr = &cq->cqes[head & *cq->kring_mask];
    return 0;
}

static inline int io_uring_wait_cqe(struct io_uring *ring, struct io_uring_cqe **cqe_ptr) {
    if (io_uring_peek_cqe(ring, cqe_ptr) == 0) return 0;
    if (ring->emulated) {
        io_uring_submit(ring);
        return io_uring_peek_cqe(ring, cqe_ptr);
    }
    int ret = (int)syscall(__NR_io_uring_enter, ring->ring_fd, 0, 1, IORING_ENTER_GETEVENTS, NULL, 0);
    if (ret < 0) return -errno;
    return io_uring_peek_cqe(ring, cqe_ptr);
}

static inline int io_uring_wait_cqe_timeout(struct io_uring *ring, struct io_uring_cqe **cqe_ptr,
                                            struct __kernel_timespec *ts) {
    if (io_uring_peek_cqe(ring, cqe_ptr) == 0) return 0;
    if (!ring->emulated && ts != NULL) {
        int timeout_ms = (int)(ts->tv_sec * 1000LL + ts->tv_nsec / 1000000LL);
        if (timeout_ms == 0 && ts->tv_nsec > 0) timeout_ms = 1;
        struct pollfd pfd = { .fd = ring->ring_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr == 0) return -ETIME;
        if (pr < 0) return -errno;
    }
    return io_uring_wait_cqe(ring, cqe_ptr);
}

static inline unsigned io_uring_peek_batch_cqe(struct io_uring *ring, struct io_uring_cqe **cqes, unsigned count) {
    struct io_uring_cq *cq = &ring->cq;
    unsigned head = *cq->khead;
    unsigned tail = __atomic_load_n(cq->ktail, __ATOMIC_ACQUIRE);
    unsigned ready = tail - head;
    if (ready > count) ready = count;
    for (unsigned i = 0; i < ready; i++) {
        cqes[i] = &cq->cqes[(head + i) & *cq->kring_mask];
    }
    return ready;
}

static inline void io_uring_cq_advance(struct io_uring *ring, unsigned nr) {
    if (nr > 0) {
        __atomic_store_n(ring->cq.khead, *ring->cq.khead + nr, __ATOMIC_RELEASE);
    }
}

static inline void io_uring_cqe_seen(struct io_uring *ring, struct io_uring_cqe *cqe) {
    if (cqe) io_uring_cq_advance(ring, 1);
}

static inline void io_uring_sqe_set_data(struct io_uring_sqe *sqe, void *data) {
    sqe->user_data = (uintptr_t)data;
}

static inline void *io_uring_cqe_get_data(const struct io_uring_cqe *cqe) {
    return (void *)(uintptr_t)cqe->user_data;
}

static inline void io_uring_prep_writev(struct io_uring_sqe *sqe, int fd,
                                        const struct iovec *iovecs, unsigned nr_vecs, off_t offset) {
    sqe->opcode = IORING_OP_WRITEV;
    sqe->fd = fd;
    sqe->off = (uint64_t)offset;
    sqe->addr = (uint64_t)(uintptr_t)iovecs;
    sqe->len = nr_vecs;
}

static inline void io_uring_prep_fsync(struct io_uring_sqe *sqe, int fd, unsigned fsync_flags) {
    sqe->opcode = IORING_OP_FSYNC;
    sqe->fd = fd;
    sqe->fsync_flags = fsync_flags;
}

static inline void io_uring_prep_accept(struct io_uring_sqe *sqe, int fd,
                                        struct sockaddr *addr, socklen_t *addrlen, int flags) {
    sqe->opcode = IORING_OP_ACCEPT;
    sqe->fd = fd;
    sqe->addr = (uint64_t)(uintptr_t)addr;
    sqe->off = (uint64_t)(uintptr_t)addrlen;
    sqe->accept_flags = (uint32_t)flags;
}

static inline void io_uring_prep_recv(struct io_uring_sqe *sqe, int sockfd,
                                      void *buf, size_t len, int flags) {
    sqe->opcode = IORING_OP_RECV;
    sqe->fd = sockfd;
    sqe->addr = (uint64_t)(uintptr_t)buf;
    sqe->len = (uint32_t)len;
    sqe->msg_flags = (uint32_t)flags;
}

static inline void io_uring_prep_send(struct io_uring_sqe *sqe, int sockfd,
                                      const void *buf, size_t len, int flags) {
    sqe->opcode = IORING_OP_SEND;
    sqe->fd = sockfd;
    sqe->addr = (uint64_t)(uintptr_t)buf;
    sqe->len = (uint32_t)len;
    sqe->msg_flags = (uint32_t)flags;
}

#endif /* __has_include(<liburing.h>) */
#endif /* __KVS_LIBURING_COMPAT_H__ */
