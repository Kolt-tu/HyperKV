#include "nty_coroutine.h"
#include <sys/eventfd.h>
#include <netinet/in.h>
#include <sys/socket.h>

pthread_key_t global_sched_key;
static pthread_once_t sched_key_once = PTHREAD_ONCE_INIT;

static void nty_sched_key_destructor(void *data) {
    free(data);
}

static void nty_sched_key_creator(void) {
    pthread_key_create(&global_sched_key, nty_sched_key_destructor);
}

/* Red-Black Tree Comparators for Sleeping and Waiting Coroutines */
static inline int nty_coroutine_sleep_cmp(nty_coroutine *c1, nty_coroutine *c2) {
    if (c1->sleep_usecs < c2->sleep_usecs) return -1;
    if (c1->sleep_usecs > c2->sleep_usecs) return 1;
    if ((uintptr_t)c1 < (uintptr_t)c2) return -1;
    if ((uintptr_t)c1 > (uintptr_t)c2) return 1;
    return 0;
}

static inline int nty_coroutine_wait_cmp(nty_coroutine *c1, nty_coroutine *c2) {
    if (c1->fd < c2->fd) return -1;
    if (c1->fd > c2->fd) return 1;
    return 0;
}

RB_GENERATE(_nty_coroutine_rbtree_sleep, _nty_coroutine, sleep_node, nty_coroutine_sleep_cmp);
RB_GENERATE(_nty_coroutine_rbtree_wait, _nty_coroutine, wait_node, nty_coroutine_wait_cmp);

/* Epoller functions */
int nty_epoller_create(void) {
    return epoll_create(1024);
}

int nty_epoller_wait(struct timespec t) {
    nty_schedule *sched = nty_coroutine_get_sched();
    if (!sched) return -1;
    int timeout_ms = (int)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
    return epoll_wait(sched->poller_fd, sched->eventlist, NTY_CO_MAX_EVENTS, timeout_ms);
}

int nty_epoller_ev_register_trigger(void) {
    nty_schedule *sched = nty_coroutine_get_sched();
    if (!sched) return -1;
    if (!sched->eventfd) {
        sched->eventfd = eventfd(0, EFD_NONBLOCK);
        assert(sched->eventfd != -1);
    }
    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = sched->eventfd;
    return epoll_ctl(sched->poller_fd, EPOLL_CTL_ADD, sched->eventfd, &ev);
}

/* Schedule Management */
static int nty_schedule_create(int stack_size) {
    int sched_stack_size = stack_size ? stack_size : NTY_CO_MAX_STACKSIZE;
    nty_schedule *sched = (nty_schedule *)calloc(1, sizeof(nty_schedule));
    if (!sched) return -1;

    assert(pthread_setspecific(global_sched_key, sched) == 0);

    sched->poller_fd = nty_epoller_create();
    if (sched->poller_fd == -1) {
        free(sched);
        return -2;
    }

    nty_epoller_ev_register_trigger();

    sched->stack_size = sched_stack_size;
    sched->page_size = getpagesize();
    sched->spawned_coroutines = 0;
    sched->default_timeout = 3000000u; /* 3s default timeout */

    RB_INIT(&sched->sleeping);
    RB_INIT(&sched->waiting);
    TAILQ_INIT(&sched->ready);
    TAILQ_INIT(&sched->defer);
    LIST_INIT(&sched->busy);

    sched->birth = nty_coroutine_usec_now();
    return 0;
}

void nty_schedule_sched_sleepdown(nty_coroutine *co, uint64_t msecs) {
    uint64_t usecs = msecs * 1000u;
    nty_coroutine *co_tmp = RB_FIND(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
    if (co_tmp != NULL) {
        RB_REMOVE(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co_tmp);
    }
    co->sleep_usecs = nty_coroutine_diff_usecs(co->sched->birth, nty_coroutine_usec_now()) + usecs;
    while (msecs) {
        co_tmp = RB_INSERT(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
        if (co_tmp) {
            co->sleep_usecs++;
            continue;
        }
        co->status |= BIT(NTY_COROUTINE_STATUS_SLEEPING);
        break;
    }
}

void nty_schedule_desched_sleepdown(nty_coroutine *co) {
    if (co->status & BIT(NTY_COROUTINE_STATUS_SLEEPING)) {
        RB_REMOVE(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
        co->status &= CLEARBIT(NTY_COROUTINE_STATUS_SLEEPING);
        co->status |= BIT(NTY_COROUTINE_STATUS_READY);
        co->status &= CLEARBIT(NTY_COROUTINE_STATUS_EXPIRED);
    }
}

nty_coroutine *nty_schedule_search_wait(int fd) {
    nty_coroutine find_it = {0};
    find_it.fd = fd;
    nty_schedule *sched = nty_coroutine_get_sched();
    nty_coroutine *co = RB_FIND(_nty_coroutine_rbtree_wait, &sched->waiting, &find_it);
    if (co) co->status = 0;
    return co;
}

nty_coroutine *nty_schedule_desched_wait(int fd) {
    nty_coroutine find_it = {0};
    find_it.fd = fd;
    nty_schedule *sched = nty_coroutine_get_sched();
    nty_coroutine *co = RB_FIND(_nty_coroutine_rbtree_wait, &sched->waiting, &find_it);
    if (co != NULL) {
        RB_REMOVE(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
    }
    if (co != NULL) {
        co->status = 0;
        nty_schedule_desched_sleepdown(co);
    }
    return co;
}

void nty_schedule_sched_wait(nty_coroutine *co, int fd, unsigned short events, uint64_t timeout) {
    if (co->status & BIT(NTY_COROUTINE_STATUS_WAIT_READ) ||
        co->status & BIT(NTY_COROUTINE_STATUS_WAIT_WRITE)) {
        RB_REMOVE(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
    }

    if (events & POLLIN) {
        co->status |= BIT(NTY_COROUTINE_STATUS_WAIT_READ);
    } else if (events & POLLOUT) {
        co->status |= BIT(NTY_COROUTINE_STATUS_WAIT_WRITE);
    }

    co->fd = fd;
    co->events = events;
    nty_coroutine *co_tmp = RB_INSERT(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
    assert(co_tmp == NULL);

    if (timeout == 1) return;
    if (timeout > 0) {
        nty_schedule_sched_sleepdown(co, timeout);
    }
}

void nty_schedule_cancel_event(nty_coroutine *co) {
    if (co->status & BIT(NTY_COROUTINE_STATUS_WAIT_READ)) {
        RB_REMOVE(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
        co->status &= CLEARBIT(NTY_COROUTINE_STATUS_WAIT_READ);
    } else if (co->status & BIT(NTY_COROUTINE_STATUS_WAIT_WRITE)) {
        RB_REMOVE(_nty_coroutine_rbtree_wait, &co->sched->waiting, co);
        co->status &= CLEARBIT(NTY_COROUTINE_STATUS_WAIT_WRITE);
    }
}

static nty_coroutine *nty_schedule_expired(nty_schedule *sched) {
    uint64_t t_diff_usecs = nty_coroutine_diff_usecs(sched->birth, nty_coroutine_usec_now());
    nty_coroutine *co = RB_MIN(_nty_coroutine_rbtree_sleep, &sched->sleeping);
    if (co == NULL) return NULL;

    if (co->sleep_usecs <= t_diff_usecs) {
        RB_REMOVE(_nty_coroutine_rbtree_sleep, &co->sched->sleeping, co);
        return co;
    }
    return NULL;
}

static inline int nty_schedule_isdone(nty_schedule *sched) {
    return (RB_EMPTY(&sched->waiting) &&
            LIST_EMPTY(&sched->busy) &&
            RB_EMPTY(&sched->sleeping) &&
            TAILQ_EMPTY(&sched->ready));
}

static uint64_t nty_schedule_min_timeout(nty_schedule *sched) {
    uint64_t t_diff_usecs = nty_coroutine_diff_usecs(sched->birth, nty_coroutine_usec_now());
    uint64_t min = sched->default_timeout;

    nty_coroutine *co = RB_MIN(_nty_coroutine_rbtree_sleep, &sched->sleeping);
    if (!co) return min;

    min = co->sleep_usecs;
    if (min > t_diff_usecs) {
        return min - t_diff_usecs;
    }
    return 0;
}

static int nty_schedule_epoll(nty_schedule *sched) {
    sched->num_new_events = 0;
    struct timespec t = {0, 0};
    uint64_t usecs = nty_schedule_min_timeout(sched);
    if (usecs && TAILQ_EMPTY(&sched->ready)) {
        t.tv_sec = usecs / 1000000u;
        if (t.tv_sec != 0) {
            t.tv_nsec = (usecs % 1000000u) * 1000u;
        } else {
            t.tv_nsec = usecs * 1000u;
        }
    } else {
        t.tv_sec = 0;
        t.tv_nsec = 0;
    }

    int nready = 0;
    while (1) {
        nready = nty_epoller_wait(t);
        if (nready == -1) {
            if (errno == EINTR) return 0;
            return -1;
        }
        break;
    }
    sched->nevents = 0;
    sched->num_new_events = nready;
    return 0;
}

void nty_schedule_run(void) {
    nty_schedule *sched = nty_coroutine_get_sched();
    if (sched == NULL) return;

    while (!nty_schedule_isdone(sched)) {
        /* 1. Expired sleeping coroutines */
        nty_coroutine *expired = NULL;
        while ((expired = nty_schedule_expired(sched)) != NULL) {
            nty_coroutine_resume(expired);
        }

        /* 2. Ready queue */
        nty_coroutine *last_co_ready = TAILQ_LAST(&sched->ready, _nty_coroutine_queue);
        while (!TAILQ_EMPTY(&sched->ready)) {
            nty_coroutine *co = TAILQ_FIRST(&sched->ready);
            TAILQ_REMOVE(&sched->ready, co, ready_next);
            if (co->status & BIT(NTY_COROUTINE_STATUS_FDEOF)) {
                nty_coroutine_free(co);
                break;
            }
            nty_coroutine_resume(co);
            if (co == last_co_ready) break;
        }

        /* 3. Epoll I/O multiplexing */
        nty_schedule_epoll(sched);
        while (sched->num_new_events) {
            int idx = --sched->num_new_events;
            struct epoll_event *ev = sched->eventlist + idx;
            int fd = ev->data.fd;
            int is_eof = ev->events & EPOLLHUP;
            if (is_eof) errno = ECONNRESET;

            nty_coroutine *co = nty_schedule_search_wait(fd);
            if (co != NULL) {
                if (is_eof) {
                    co->status |= BIT(NTY_COROUTINE_STATUS_FDEOF);
                }
                nty_coroutine_resume(co);
            }
        }
    }
}

/* Coroutine Context & Lifecycle */
static void _exec(void *lt) {
    nty_coroutine *co = (nty_coroutine *)lt;
    co->func(co->arg);
    co->status |= (BIT(NTY_COROUTINE_STATUS_EXITED) | BIT(NTY_COROUTINE_STATUS_FDEOF) | BIT(NTY_COROUTINE_STATUS_DETACH));
    nty_coroutine_yield(co);
}

static void nty_coroutine_init(nty_coroutine *co) {
    getcontext(&co->ctx);
    co->ctx.uc_stack.ss_sp = co->stack;
    co->ctx.uc_stack.ss_size = co->stack_size;
    co->ctx.uc_link = &co->sched->ctx;
    makecontext(&co->ctx, (void (*)(void))_exec, 1, (void *)co);
    co->status = BIT(NTY_COROUTINE_STATUS_READY);
}

void nty_coroutine_free(nty_coroutine *co) {
    if (co == NULL) return;
    co->sched->spawned_coroutines--;
    if (co->stack) {
        free(co->stack);
        co->stack = NULL;
    }
    free(co);
}

int nty_coroutine_create(nty_coroutine **new_co, proc_coroutine func, void *arg) {
    assert(pthread_once(&sched_key_once, nty_sched_key_creator) == 0);
    nty_schedule *sched = nty_coroutine_get_sched();
    if (sched == NULL) {
        nty_schedule_create(0);
        sched = nty_coroutine_get_sched();
        if (sched == NULL) return -1;
    }

    nty_coroutine *co = calloc(1, sizeof(nty_coroutine));
    if (co == NULL) return -2;

    if (posix_memalign(&co->stack, getpagesize(), sched->stack_size) != 0) {
        free(co);
        return -3;
    }

    co->sched = sched;
    co->stack_size = sched->stack_size;
    co->status = BIT(NTY_COROUTINE_STATUS_NEW);
    co->id = sched->spawned_coroutines++;
    co->func = func;
    co->arg = arg;
    co->fd = -1;
    co->events = 0;

    *new_co = co;
    TAILQ_INSERT_TAIL(&co->sched->ready, co, ready_next);
    return 0;
}

void nty_coroutine_yield(nty_coroutine *co) {
    co->ops = 0;
    swapcontext(&co->ctx, &co->sched->ctx);
}

int nty_coroutine_resume(nty_coroutine *co) {
    if (co->status & BIT(NTY_COROUTINE_STATUS_NEW)) {
        nty_coroutine_init(co);
    }

    nty_schedule *sched = co->sched;
    sched->curr_thread = co;
    swapcontext(&sched->ctx, &co->ctx);
    sched->curr_thread = NULL;

    if (co->status & BIT(NTY_COROUTINE_STATUS_EXITED)) {
        if (co->status & BIT(NTY_COROUTINE_STATUS_DETACH)) {
            nty_coroutine_free(co);
        }
        return -1;
    }
    return 0;
}

void nty_coroutine_sleep(uint64_t msecs) {
    nty_coroutine *co = nty_coroutine_get_sched()->curr_thread;
    if (co == NULL) return;
    if (msecs == 0) {
        TAILQ_INSERT_TAIL(&co->sched->ready, co, ready_next);
        nty_coroutine_yield(co);
    } else {
        nty_schedule_sched_sleepdown(co, msecs);
        nty_coroutine_yield(co);
    }
}

/* Coroutine Non-Blocking Socket API */
static uint32_t nty_pollevents_2_epoll(short events) {
    uint32_t e = 0;
    if (events & POLLIN)  e |= EPOLLIN;
    if (events & POLLOUT) e |= EPOLLOUT;
    if (events & POLLHUP) e |= EPOLLHUP;
    if (events & POLLERR) e |= EPOLLERR;
    return e;
}

static int nty_poll_inner(struct pollfd *fds, nfds_t nfds, int timeout) {
    if (timeout == 0) return poll(fds, nfds, timeout);
    if (timeout < 0) timeout = INT_MAX;

    nty_schedule *sched = nty_coroutine_get_sched();
    if (!sched || !sched->curr_thread) return poll(fds, nfds, timeout);
    nty_coroutine *co = sched->curr_thread;

    for (nfds_t i = 0; i < nfds; i++) {
        struct epoll_event ev;
        ev.events = nty_pollevents_2_epoll(fds[i].events);
        ev.data.fd = fds[i].fd;
        if (epoll_ctl(sched->poller_fd, EPOLL_CTL_ADD, fds[i].fd, &ev) < 0) {
            if (errno == EEXIST) {
                epoll_ctl(sched->poller_fd, EPOLL_CTL_MOD, fds[i].fd, &ev);
            }
        }
        nty_schedule_sched_wait(co, fds[i].fd, fds[i].events, timeout);
    }

    nty_coroutine_yield(co);

    for (nfds_t i = 0; i < nfds; i++) {
        struct epoll_event ev;
        ev.events = nty_pollevents_2_epoll(fds[i].events);
        ev.data.fd = fds[i].fd;
        epoll_ctl(sched->poller_fd, EPOLL_CTL_DEL, fds[i].fd, &ev);
        nty_schedule_desched_wait(fds[i].fd);
    }
    return nfds;
}

int nty_socket(int domain, int type, int protocol) {
    int fd = socket(domain, type, protocol);
    if (fd == -1) return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int reuse = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    return fd;
}

int nty_accept(int fd, struct sockaddr *addr, socklen_t *len) {
    int sockfd = -1;
    while (1) {
        sockfd = accept(fd, addr, len);
        if (sockfd >= 0) break;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;

        struct pollfd fds;
        fds.fd = fd;
        fds.events = POLLIN | POLLERR | POLLHUP;
        nty_poll_inner(&fds, 1, 1);
    }
    int flags = fcntl(sockfd, F_GETFL, 0);
    fcntl(sockfd, F_SETFL, flags | O_NONBLOCK);
    int one = 1;
    setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return sockfd;
}

ssize_t nty_recv(int fd, void *buf, size_t len, int flags) {
    while (1) {
        ssize_t ret = recv(fd, buf, len, flags);
        if (ret >= 0) return ret;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return ret;

        struct pollfd fds;
        fds.fd = fd;
        fds.events = POLLIN | POLLERR | POLLHUP;
        nty_poll_inner(&fds, 1, 1);
    }
}

ssize_t nty_send(int fd, const void *buf, size_t len, int flags) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t ret = send(fd, (const char *)buf + sent, len - sent, flags | MSG_NOSIGNAL);
        if (ret > 0) {
            sent += (size_t)ret;
            if (sent == len) break;
            continue;
        }
        if (ret == 0) return (ssize_t)sent;
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -1;

        struct pollfd fds;
        fds.fd = fd;
        fds.events = POLLOUT | POLLERR | POLLHUP;
        nty_poll_inner(&fds, 1, 1);
    }
    return (ssize_t)sent;
}

int nty_close(int fd) {
    return close(fd);
}

int nty_connect(int fd, struct sockaddr *name, socklen_t namelen) {
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    while (1) {
        int ret = connect(fd, name, namelen);
        if (ret == 0) return 0;
        if (errno == EISCONN) return 0;
        if (errno == EAGAIN || errno == EINPROGRESS || errno == EALREADY) {
            struct pollfd fds;
            fds.fd = fd;
            fds.events = POLLOUT | POLLERR | POLLHUP;
            nty_poll_inner(&fds, 1, 1);
            int err = 0;
            socklen_t errlen = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &errlen);
            if (err == 0) return 0;
            errno = err;
            return -1;
        }
        return ret;
    }
}

int init_hook(void) {
    return 0;
}
