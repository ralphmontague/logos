// Logos stdlib — the io_uring interface of thread_uring.c, over epoll, for the
// targets whose kernel does not give applications io_uring (Android: EACCES;
// ADR 0068). The Logos side (std.rt.fiber.reactor, thread, std.io.net,
// std.io.linux.uring) sees the same functions and opaque pointers; this file
// keeps the submission and completion queues in user space.
//
// An operation on a descriptor that can wait (a socket, a pipe, an eventfd, a
// terminal) is parked until epoll says the descriptor is ready, then done with
// the non-blocking form of its call; an operation on a regular file (which
// epoll refuses, EPERM) is done at once, as io_uring's worker would. connect
// is done at once (blocking): see the note at its case. A timeout is a
// deadline that bounds epoll_wait.

#define _GNU_SOURCE 1  // accept4, preadv, pwritev
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

enum { OP_NOP, OP_READ, OP_WRITE, OP_READV, OP_WRITEV, OP_OPENAT, OP_CLOSE, OP_FSYNC,
       OP_ACCEPT, OP_RECV, OP_SEND, OP_CONNECT, OP_POLL, OP_POLL_MULTI, OP_TIMEOUT,
       OP_CANCEL, OP_RECVMSG, OP_SENDMSG, OP_UNLINKAT, OP_MKDIRAT, OP_RENAMEAT };

struct logos_sqe {
    uint8_t  op;
    int      fd;
    void    *buf;       // buffer, iovec array, path, sockaddr, timespec, msghdr
    void    *aux;       // accept's addrlen; renameat's new path
    uint32_t len;       // bytes, iovec count, mode, poll mask, addrlen
    int      flags;
    int64_t  off;       // file offset; a cancel's target user_data
    uint64_t user_data;
};

struct logos_cqe {
    uint64_t user_data;
    int32_t  res;
    uint32_t flags;
};

// A parked operation, or a pending timeout (fd = -1).
struct logos_wait {
    struct logos_sqe  sqe;
    uint32_t          events;     // EPOLLIN / EPOLLOUT wanted
    int64_t           deadline;   // ns, CLOCK_MONOTONIC (timeouts)
    struct logos_wait *next;
};

struct logos_ring {
    int               epfd;
    unsigned          entries;
    struct logos_sqe *sq;         // entries
    unsigned          sq_len;
    struct logos_cqe *cq;         // cq_cap, a ring
    unsigned          cq_cap, cq_head, cq_len;
    struct logos_wait *waits;     // parked operations and timeouts
    int              *armed;      // per fd: the events registered with epoll (grown)
    int               armed_cap;
};

#define LOGOS_CQE_F_MORE 2u       // IORING_CQE_F_MORE

static int64_t now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int post(struct logos_ring *r, uint64_t ud, int32_t res, uint32_t flags) {
    if (r->cq_len == r->cq_cap) {
        unsigned cap = r->cq_cap * 2;
        struct logos_cqe *cq = malloc(sizeof *cq * cap);
        if (!cq) return -ENOMEM;
        for (unsigned i = 0; i < r->cq_len; i++) cq[i] = r->cq[(r->cq_head + i) % r->cq_cap];
        free(r->cq);
        r->cq = cq; r->cq_cap = cap; r->cq_head = 0;
    }
    struct logos_cqe *c = &r->cq[(r->cq_head + r->cq_len) % r->cq_cap];
    c->user_data = ud; c->res = res; c->flags = flags;
    r->cq_len++;
    return 0;
}

// What a parked operation waits for, 0 for none (it is done at once).
static uint32_t wants(const struct logos_sqe *s) {
    switch (s->op) {
    case OP_READ: case OP_READV: case OP_ACCEPT: case OP_RECV: case OP_RECVMSG: return EPOLLIN;
    case OP_WRITE: case OP_WRITEV: case OP_SEND: case OP_SENDMSG: return EPOLLOUT;
    case OP_POLL: case OP_POLL_MULTI:
        return (s->len & POLLIN ? EPOLLIN : 0) | (s->len & POLLOUT ? EPOLLOUT : 0)
             | (s->len & POLLPRI ? EPOLLPRI : 0);
    default: return 0;
    }
}

// Re-register fd with epoll for the union of what its parked operations want.
// Returns -EPERM for a regular file (epoll does not take one).
static int rearm(struct logos_ring *r, int fd) {
    // A multishot poll posts one completion per wakeup of the descriptor, as
    // io_uring's does: edge-triggered. Level-triggered, the thread reactor's
    // drain of the completions (which reads its eventfd only afterwards)
    // would find a new one on every pass.
    uint32_t ev = 0, et = 0;
    for (struct logos_wait *w = r->waits; w; w = w->next)
        if (w->sqe.fd == fd && w->deadline < 0) {
            ev |= w->events;
            if (w->sqe.op == OP_POLL_MULTI) et = EPOLLET;
        }
    if (ev) ev |= et;
    if (fd >= r->armed_cap) {
        int cap = r->armed_cap ? r->armed_cap : 64;
        while (cap <= fd) cap *= 2;
        int *a = realloc(r->armed, sizeof(int) * (size_t)cap);
        if (!a) return -ENOMEM;
        memset(a + r->armed_cap, 0, sizeof(int) * (size_t)(cap - r->armed_cap));
        r->armed = a; r->armed_cap = cap;
    }
    int was = r->armed[fd];
    if ((int)ev == was) return 0;
    struct epoll_event e = { .events = ev, .data.fd = fd };
    int rc;
    if (!ev)       rc = epoll_ctl(r->epfd, EPOLL_CTL_DEL, fd, NULL);
    else if (!was) rc = epoll_ctl(r->epfd, EPOLL_CTL_ADD, fd, &e);
    else           rc = epoll_ctl(r->epfd, EPOLL_CTL_MOD, fd, &e);
    if (rc < 0 && ev) return -errno;
    r->armed[fd] = (int)ev;
    return 0;
}

// Do the call of an operation now. Returns its result, or -EAGAIN when a
// descriptor that said it was ready was not (the operation stays parked).
static int32_t perform(const struct logos_sqe *s, int nonblock) {
    ssize_t n;
    int dw = nonblock ? MSG_DONTWAIT : 0;
    switch (s->op) {
    case OP_NOP: return 0;
    case OP_READ:
        if (s->off == -1 || nonblock) n = read(s->fd, s->buf, s->len);
        else { n = pread(s->fd, s->buf, s->len, s->off); if (n < 0 && errno == ESPIPE) n = read(s->fd, s->buf, s->len); }
        break;
    case OP_WRITE:
        if (s->off == -1 || nonblock) n = write(s->fd, s->buf, s->len);
        else { n = pwrite(s->fd, s->buf, s->len, s->off); if (n < 0 && errno == ESPIPE) n = write(s->fd, s->buf, s->len); }
        break;
    case OP_READV:
        if (s->off == -1 || nonblock) n = readv(s->fd, s->buf, (int)s->len);
        else { n = preadv(s->fd, s->buf, (int)s->len, s->off); if (n < 0 && errno == ESPIPE) n = readv(s->fd, s->buf, (int)s->len); }
        break;
    case OP_WRITEV:
        if (s->off == -1 || nonblock) n = writev(s->fd, s->buf, (int)s->len);
        else { n = pwritev(s->fd, s->buf, (int)s->len, s->off); if (n < 0 && errno == ESPIPE) n = writev(s->fd, s->buf, (int)s->len); }
        break;
    case OP_OPENAT: n = openat(s->fd, s->buf, s->flags | O_CLOEXEC, (mode_t)s->len); break;
    case OP_CLOSE:  n = close(s->fd); break;
    case OP_FSYNC:  n = fsync(s->fd); break;
    case OP_UNLINKAT: n = unlinkat(AT_FDCWD, s->buf, s->flags); break;
    case OP_MKDIRAT:  n = mkdirat(AT_FDCWD, s->buf, (mode_t)s->len); break;
    case OP_RENAMEAT: n = renameat(AT_FDCWD, s->buf, AT_FDCWD, s->aux); break;
    case OP_ACCEPT:
        n = accept4(s->fd, s->buf, s->aux, s->flags);
        break;
    case OP_RECV: n = recv(s->fd, s->buf, s->len, s->flags | dw); break;
    case OP_SEND: n = send(s->fd, s->buf, s->len, s->flags | dw); break;
    case OP_RECVMSG: n = recvmsg(s->fd, s->buf, s->flags | dw); break;
    case OP_SENDMSG: n = sendmsg(s->fd, s->buf, s->flags | dw); break;
    // connect: done at once and blocking. A non-blocking connect would need
    // the socket's O_NONBLOCK, which the Logos side does not expect to find
    // set afterwards; a connection on the loopback or the LAN completes in the
    // kernel's handshake time.
    case OP_CONNECT: n = connect(s->fd, s->buf, (socklen_t)s->len); break;
    default: return -EINVAL;
    }
    return n < 0 ? -errno : (int32_t)n;
}

// Start one submitted operation: complete it, park it, or arm its timeout.
static void start(struct logos_ring *r, const struct logos_sqe *s) {
    if (s->op == OP_CANCEL) {
        // io_uring's ASYNC_CANCEL: a parked operation or a timeout with the
        // target user_data completes with -ECANCELED; one already completed
        // (its completion is queued) is not found: -ENOENT, as the kernel's.
        uint64_t target = (uint64_t)s->off;
        for (struct logos_wait **pw = &r->waits; *pw; pw = &(*pw)->next) {
            struct logos_wait *w = *pw;
            if (w->sqe.user_data != target) continue;
            int fd = w->deadline < 0 ? w->sqe.fd : -1;
            *pw = w->next; free(w);
            post(r, target, -ECANCELED, 0);
            if (fd >= 0) rearm(r, fd);
            post(r, s->user_data, 0, 0);
            return;
        }
        post(r, s->user_data, -ENOENT, 0);
        return;
    }
    if (s->op == OP_TIMEOUT) {
        const int64_t *ts = s->buf;          // struct __kernel_timespec
        struct logos_wait *w = malloc(sizeof *w);
        if (!w) { post(r, s->user_data, -ENOMEM, 0); return; }
        w->sqe = *s; w->events = 0;
        w->deadline = now_ns() + ts[0] * 1000000000 + ts[1];
        w->next = r->waits; r->waits = w;
        return;
    }
    uint32_t ev = wants(s);
    if (ev) {
        struct logos_wait *w = malloc(sizeof *w);
        if (!w) { post(r, s->user_data, -ENOMEM, 0); return; }
        w->sqe = *s; w->events = ev; w->deadline = -1;
        w->next = r->waits; r->waits = w;
        int rc = rearm(r, s->fd);
        if (rc == 0) return;
        // Not pollable (a regular file): unpark and do it now.
        r->waits = w->next; free(w);
        if (rc != -EPERM) { post(r, s->user_data, rc, 0); return; }
        if (s->op == OP_POLL || s->op == OP_POLL_MULTI) {   // a file is always ready
            post(r, s->user_data, (int32_t)(s->len & (POLLIN | POLLOUT)), s->op == OP_POLL_MULTI ? LOGOS_CQE_F_MORE : 0);
            return;
        }
    }
    post(r, s->user_data, perform(s, 0), 0);
}

// Wait for events (timeout_ms: -1 forever, 0 poll) and complete what is ready.
static int progress(struct logos_ring *r, int timeout_ms) {
    int64_t now = now_ns(), soonest = -1;
    for (struct logos_wait *w = r->waits; w; w = w->next)
        if (w->deadline >= 0 && (soonest < 0 || w->deadline < soonest)) soonest = w->deadline;
    if (soonest >= 0) {
        int64_t ms = soonest <= now ? 0 : (soonest - now + 999999) / 1000000;
        if (timeout_ms < 0 || ms < timeout_ms) timeout_ms = (int)ms;
    }
    struct epoll_event ev[64];
    int n = epoll_wait(r->epfd, ev, 64, timeout_ms);
    if (n < 0 && errno != EINTR) return -errno;
    for (int i = 0; i < n; i++) {
        int fd = ev[i].data.fd;
        uint32_t got = ev[i].events;
        for (struct logos_wait **pw = &r->waits; *pw;) {
            struct logos_wait *w = *pw;
            if (w->deadline >= 0 || w->sqe.fd != fd ||
                !(got & (w->events | EPOLLERR | EPOLLHUP))) { pw = &w->next; continue; }
            const struct logos_sqe *s = &w->sqe;
            if (s->op == OP_POLL_MULTI) {
                post(r, s->user_data, (int32_t)(got & (EPOLLIN | EPOLLOUT | EPOLLPRI | EPOLLERR | EPOLLHUP)), LOGOS_CQE_F_MORE);
                pw = &w->next;
                continue;
            }
            int32_t res = s->op == OP_POLL
                ? (int32_t)(got & (EPOLLIN | EPOLLOUT | EPOLLPRI | EPOLLERR | EPOLLHUP))
                : perform(s, 1);
            if (res == -EAGAIN) { pw = &w->next; continue; }
            post(r, s->user_data, res, 0);
            *pw = w->next; free(w);
        }
        rearm(r, fd);
    }
    now = now_ns();
    for (struct logos_wait **pw = &r->waits; *pw;) {
        struct logos_wait *w = *pw;
        if (w->deadline >= 0 && w->deadline <= now) {
            post(r, w->sqe.user_data, -ETIME, 0);
            *pw = w->next; free(w);
        } else pw = &w->next;
    }
    return 0;
}

// ── The functions of thread_uring.c ───────────────────────────────────────

int logos_io_uring_sizeof(void) { return (int)sizeof(struct logos_ring); }

int logos_io_uring_init(int entries, struct logos_ring *r) {
    memset(r, 0, sizeof *r);
    if (entries < 1) entries = 1;
    r->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (r->epfd < 0) return -errno;
    r->entries = (unsigned)entries;
    r->sq = calloc((size_t)entries, sizeof *r->sq);
    r->cq_cap = (unsigned)entries * 2;
    r->cq = calloc(r->cq_cap, sizeof *r->cq);
    if (!r->sq || !r->cq) { free(r->sq); free(r->cq); close(r->epfd); return -ENOMEM; }
    return 0;
}

void logos_io_uring_exit(struct logos_ring *r) {
    while (r->waits) { struct logos_wait *w = r->waits; r->waits = w->next; free(w); }
    free(r->sq); free(r->cq); free(r->armed);
    close(r->epfd);
}

struct logos_sqe *logos_io_uring_get_sqe(struct logos_ring *r) {
    if (r->sq_len == r->entries) return NULL;
    struct logos_sqe *s = &r->sq[r->sq_len++];
    memset(s, 0, sizeof *s);
    return s;
}

static void prep(struct logos_sqe *s, uint8_t op, int fd, void *buf, uint32_t len, int64_t off) {
    memset(s, 0, sizeof *s);
    s->op = op; s->fd = fd; s->buf = buf; s->len = len; s->off = off;
}

void logos_io_uring_prep_nop(struct logos_sqe *s) { prep(s, OP_NOP, -1, NULL, 0, 0); }
void logos_io_uring_prep_read(struct logos_sqe *s, int fd, void *buf, unsigned n, long long off) { prep(s, OP_READ, fd, buf, n, off); }
void logos_io_uring_prep_write(struct logos_sqe *s, int fd, const void *buf, unsigned n, long long off) { prep(s, OP_WRITE, fd, (void *)buf, n, off); }
void logos_io_uring_prep_readv(struct logos_sqe *s, int fd, void *iov, unsigned nr, long long off) { prep(s, OP_READV, fd, iov, nr, off); }
void logos_io_uring_prep_writev(struct logos_sqe *s, int fd, const void *iov, unsigned nr, long long off) { prep(s, OP_WRITEV, fd, (void *)iov, nr, off); }
void logos_io_uring_prep_openat(struct logos_sqe *s, int dirfd, const char *path, int flags, unsigned mode) { prep(s, OP_OPENAT, dirfd, (void *)path, mode, 0); s->flags = flags; }
void logos_io_uring_prep_close(struct logos_sqe *s, int fd) { prep(s, OP_CLOSE, fd, NULL, 0, 0); }
void logos_io_uring_prep_fsync(struct logos_sqe *s, int fd) { prep(s, OP_FSYNC, fd, NULL, 0, 0); }
void logos_io_uring_prep_accept(struct logos_sqe *s, int fd, void *addr, void *addrlen, int flags) { prep(s, OP_ACCEPT, fd, addr, 0, 0); s->aux = addrlen; s->flags = flags; }
void logos_io_uring_prep_recv(struct logos_sqe *s, int fd, void *buf, unsigned n, int flags) { prep(s, OP_RECV, fd, buf, n, 0); s->flags = flags; }
void logos_io_uring_prep_send(struct logos_sqe *s, int fd, const void *buf, unsigned n, int flags) { prep(s, OP_SEND, fd, (void *)buf, n, 0); s->flags = flags; }
void logos_io_uring_prep_recvmsg(struct logos_sqe *s, int fd, void *msg, int flags) { prep(s, OP_RECVMSG, fd, msg, 0, 0); s->flags = flags; }
void logos_io_uring_prep_sendmsg(struct logos_sqe *s, int fd, const void *msg, int flags) { prep(s, OP_SENDMSG, fd, (void *)msg, 0, 0); s->flags = flags; }
void logos_io_uring_prep_unlinkat(struct logos_sqe *s, const char *path, int flags) { prep(s, OP_UNLINKAT, -1, (void *)path, 0, 0); s->flags = flags; }
void logos_io_uring_prep_mkdirat(struct logos_sqe *s, const char *path, unsigned mode) { prep(s, OP_MKDIRAT, -1, (void *)path, mode, 0); }
void logos_io_uring_prep_renameat(struct logos_sqe *s, const char *from, const char *to) { prep(s, OP_RENAMEAT, -1, (void *)from, 0, 0); s->aux = (void *)to; }
void logos_io_uring_prep_connect(struct logos_sqe *s, int fd, const void *addr, int addrlen) { prep(s, OP_CONNECT, fd, (void *)addr, (uint32_t)addrlen, 0); }
void logos_io_uring_prep_poll_multishot(struct logos_sqe *s, int fd, int mask) { prep(s, OP_POLL_MULTI, fd, NULL, (uint32_t)mask, 0); }
void logos_uring_prep_poll_add(struct logos_sqe *s, int fd, int mask) { prep(s, OP_POLL, fd, NULL, (uint32_t)mask, 0); }
void logos_io_uring_prep_timeout(struct logos_sqe *s, void *ts, unsigned count, unsigned flags) {
    (void)count; (void)flags;           // the reactor's use: a relative, one-shot timer
    prep(s, OP_TIMEOUT, -1, ts, 0, 0);
}
void logos_io_uring_prep_cancel64(struct logos_sqe *s, long long user_data, int flags) { (void)flags; prep(s, OP_CANCEL, -1, NULL, 0, user_data); }
void logos_uring_sqe_set_data64(struct logos_sqe *s, uint64_t data) { s->user_data = data; }

int logos_io_uring_submit_and_wait(struct logos_ring *r, int wait_nr) {
    unsigned n = r->sq_len;
    r->sq_len = 0;
    for (unsigned i = 0; i < n; i++) {
        struct logos_sqe s = r->sq[i];
        start(r, &s);
    }
    while (r->cq_len < (unsigned)(wait_nr < 0 ? 0 : wait_nr)) {
        int rc = progress(r, -1);
        if (rc < 0) return rc;
    }
    return (int)n;
}

int logos_io_uring_peek_cqe2(struct logos_ring *r, struct logos_cqe **cqe) {
    if (!r->cq_len) progress(r, 0);
    if (!r->cq_len) { *cqe = NULL; return -EAGAIN; }
    *cqe = &r->cq[r->cq_head];
    return 0;
}

int logos_io_uring_wait_cqe2(struct logos_ring *r, struct logos_cqe **cqe) {
    while (!r->cq_len) {
        int rc = progress(r, -1);
        if (rc < 0) return rc;
    }
    *cqe = &r->cq[r->cq_head];
    return 0;
}

int logos_uring_peek_cqe(struct logos_ring *r, struct logos_cqe **c) { return logos_io_uring_peek_cqe2(r, c); }
int logos_uring_wait_cqe(struct logos_ring *r, struct logos_cqe **c) { return logos_io_uring_wait_cqe2(r, c); }

int logos_io_uring_cqe_result(struct logos_cqe *c) { return c->res; }
uint64_t logos_io_uring_cqe_user_data(struct logos_cqe *c) { return c->user_data; }

void logos_io_uring_cqe_advance(struct logos_ring *r, struct logos_cqe *c) {
    (void)c;                             // always the head: the oldest one handed out
    if (!r->cq_len) return;
    r->cq_head = (r->cq_head + 1) % r->cq_cap;
    r->cq_len--;
}
void logos_uring_cqe_seen(struct logos_ring *r, struct logos_cqe *c) { logos_io_uring_cqe_advance(r, c); }
