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
// is started non-blocking and parked until the socket is writable. A timeout
// is a deadline that bounds epoll_wait; the timeouts are kept in a heap by
// deadline, and found by user_data (for a cancel) in a hash table.

#define _GNU_SOURCE 1  // accept4, preadv, pwritev
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>   // renameat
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
    int64_t           deadline;   // ns, CLOCK_MONOTONIC (timeouts); -1: an operation
    struct logos_wait *next;      // operations: the list of them
    size_t            hidx;       // timeouts: index in the heap
};

struct logos_ring {
    int               epfd;
    unsigned          entries;
    struct logos_sqe *sq;         // entries
    unsigned          sq_len;
    struct logos_cqe *cq;         // cq_cap, a ring
    unsigned          cq_cap, cq_head, cq_len;
    struct logos_wait *waits;     // parked operations
    int              *armed;      // per fd: the events registered with epoll (grown)
    uint64_t         *armed_id;   // per fd: the file it was (fd_id) when last seen
    int               armed_cap;
    struct logos_wait **heap;     // timeouts, a binary heap by deadline
    size_t            heap_len, heap_cap;
    struct logos_wait **tmap;     // timeouts by user_data: open addressing, TOMB for a removed one
    size_t            tmap_cap, tmap_used;
};

#define TOMB ((struct logos_wait *)1)

// ── Timeouts: the heap and the table ──────────────────────────────────────

static void heap_set(struct logos_ring *r, size_t i, struct logos_wait *w) { r->heap[i] = w; w->hidx = i; }

static void heap_up(struct logos_ring *r, size_t i) {
    struct logos_wait *w = r->heap[i];
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (r->heap[p]->deadline <= w->deadline) break;
        heap_set(r, i, r->heap[p]); i = p;
    }
    heap_set(r, i, w);
}

static void heap_down(struct logos_ring *r, size_t i) {
    struct logos_wait *w = r->heap[i];
    for (;;) {
        size_t c = 2 * i + 1;
        if (c >= r->heap_len) break;
        if (c + 1 < r->heap_len && r->heap[c + 1]->deadline < r->heap[c]->deadline) c++;
        if (w->deadline <= r->heap[c]->deadline) break;
        heap_set(r, i, r->heap[c]); i = c;
    }
    heap_set(r, i, w);
}

static size_t tmap_slot(const struct logos_ring *r, uint64_t ud) {
    uint64_t h = ud * 0x9E3779B97F4A7C15ull;
    return (size_t)(h >> 17) & (r->tmap_cap - 1);
}

static int tmap_put(struct logos_ring *r, struct logos_wait *w);

static int tmap_grow(struct logos_ring *r) {
    size_t live = 0;
    for (size_t i = 0; i < r->tmap_cap; i++) if (r->tmap[i] && r->tmap[i] != TOMB) live++;
    size_t cap = r->tmap_cap ? r->tmap_cap : 64;
    while (cap < 4 * (live + 1)) cap *= 2;
    struct logos_wait **old = r->tmap, **t = calloc(cap, sizeof *t);
    if (!t) return -ENOMEM;
    size_t oldcap = r->tmap_cap;
    r->tmap = t; r->tmap_cap = cap; r->tmap_used = 0;
    for (size_t i = 0; i < oldcap; i++) if (old[i] && old[i] != TOMB) tmap_put(r, old[i]);
    free(old);
    return 0;
}

static int tmap_put(struct logos_ring *r, struct logos_wait *w) {
    if (2 * (r->tmap_used + 1) > r->tmap_cap && tmap_grow(r) < 0) return -ENOMEM;
    size_t i = tmap_slot(r, w->sqe.user_data);
    while (r->tmap[i] && r->tmap[i] != TOMB) i = (i + 1) & (r->tmap_cap - 1);
    if (!r->tmap[i]) r->tmap_used++;
    r->tmap[i] = w;
    return 0;
}

static struct logos_wait **tmap_find(struct logos_ring *r, uint64_t ud) {
    if (!r->tmap_cap) return NULL;
    size_t i = tmap_slot(r, ud);
    while (r->tmap[i]) {
        if (r->tmap[i] != TOMB && r->tmap[i]->sqe.user_data == ud) return &r->tmap[i];
        i = (i + 1) & (r->tmap_cap - 1);
    }
    return NULL;
}

static int timer_add(struct logos_ring *r, struct logos_wait *w) {
    if (r->heap_len == r->heap_cap) {
        size_t cap = r->heap_cap ? r->heap_cap * 2 : 64;
        struct logos_wait **h = realloc(r->heap, cap * sizeof *h);
        if (!h) return -ENOMEM;
        r->heap = h; r->heap_cap = cap;
    }
    if (tmap_put(r, w) < 0) return -ENOMEM;
    heap_set(r, r->heap_len++, w);
    heap_up(r, w->hidx);
    return 0;
}

// Takes w out of the heap and the table (it is freed by the caller).
static void timer_remove(struct logos_ring *r, struct logos_wait *w) {
    struct logos_wait **e = tmap_find(r, w->sqe.user_data);
    while (e && *e != w) {   // another timeout with the same user_data: keep looking past it
        size_t i = (size_t)(e - r->tmap);
        e = NULL;
        for (size_t j = (i + 1) & (r->tmap_cap - 1); r->tmap[j]; j = (j + 1) & (r->tmap_cap - 1))
            if (r->tmap[j] == w) { e = &r->tmap[j]; break; }
    }
    if (e) *e = TOMB;
    size_t i = w->hidx, last = --r->heap_len;
    if (i != last) {
        heap_set(r, i, r->heap[last]);
        heap_up(r, i);
        heap_down(r, r->heap[i]->hidx);
    }
}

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

// A descriptor's file, as far as fstat tells (0: none): a number closed and opened again names
// another file, which the kernel took out of the epoll set with the old one.
static uint64_t fd_id(int fd) {
    struct stat st;
    if (fstat(fd, &st) < 0) return 0;
    return ((uint64_t)st.st_dev << 40) ^ (uint64_t)st.st_ino ^ 1;
}

static int grow_armed(struct logos_ring *r, int fd) {
    if (fd < r->armed_cap) return 0;
    int cap = r->armed_cap ? r->armed_cap : 64;
    while (cap <= fd) cap *= 2;
    int *a = realloc(r->armed, sizeof(int) * (size_t)cap);
    if (!a) return -ENOMEM;
    r->armed = a;
    uint64_t *id = realloc(r->armed_id, sizeof(uint64_t) * (size_t)cap);
    if (!id) return -ENOMEM;
    r->armed_id = id;
    memset(a + r->armed_cap, 0, sizeof(int) * (size_t)(cap - r->armed_cap));
    memset(id + r->armed_cap, 0, sizeof(uint64_t) * (size_t)(cap - r->armed_cap));
    r->armed_cap = cap;
    return 0;
}

// Before an operation parks on fd: if the number names another file than the one its parked
// operations and its registration were for (closed and opened again meanwhile), those operations
// complete with -EBADF (their file is gone; io_uring's would go on with it, but nothing can reach
// it here) and the registration is forgotten.
static void reconcile(struct logos_ring *r, int fd) {
    if (fd < 0 || grow_armed(r, fd) < 0) return;
    uint64_t id = fd_id(fd);
    if (r->armed_id[fd] == id) return;
    for (struct logos_wait **pw = &r->waits; *pw;) {
        struct logos_wait *w = *pw;
        if (w->sqe.fd == fd) { post(r, w->sqe.user_data, -EBADF, 0); *pw = w->next; free(w); }
        else pw = &w->next;
    }
    r->armed[fd] = 0;
    r->armed_id[fd] = id;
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
        if (w->sqe.fd == fd) {
            ev |= w->events;
            if (w->sqe.op == OP_POLL_MULTI) et = EPOLLET;
        }
    if (ev) ev |= et;
    if (grow_armed(r, fd) < 0) return -ENOMEM;
    int was = r->armed[fd];
    if ((int)ev == was) return 0;
    struct epoll_event e = { .events = ev, .data.fd = fd };
    int rc;
    if (!ev)       rc = epoll_ctl(r->epfd, EPOLL_CTL_DEL, fd, NULL);
    else if (!was) rc = epoll_ctl(r->epfd, EPOLL_CTL_ADD, fd, &e);
    else           rc = epoll_ctl(r->epfd, EPOLL_CTL_MOD, fd, &e);
    if (rc < 0 && ev && was && errno == ENOENT) rc = epoll_ctl(r->epfd, EPOLL_CTL_ADD, fd, &e);   // gone with a close
    if (rc < 0 && !ev && errno == ENOENT) rc = 0;
    if (rc < 0 && ev) return -errno;
    r->armed[fd] = (int)ev;
    return 0;
}

// Do the call of an operation now. Returns its result, or -EAGAIN when a
// descriptor that said it was ready was not (the operation stays parked).
// A call on a descriptor epoll said was ready, made so that it cannot block the thread (another
// reader can take what made it ready): the socket calls with MSG_DONTWAIT, anything else (a pipe,
// accept's listener) with O_NONBLOCK set for the call.
static ssize_t nb_call(const struct logos_sqe *s);

static int32_t perform(const struct logos_sqe *s, int nonblock) {
    ssize_t n;
    int dw = nonblock ? MSG_DONTWAIT : 0;
    if (nonblock) switch (s->op) {
        case OP_READ: case OP_WRITE: case OP_READV: case OP_WRITEV: case OP_ACCEPT: case OP_CONNECT:
            n = nb_call(s);
            return n < 0 ? -errno : (int32_t)n;
        default: break;
    }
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
    // MSG_NOSIGNAL: a peer that closed gives EPIPE, not the signal (io_uring's send does the same).
    case OP_SEND: n = send(s->fd, s->buf, s->len, s->flags | dw | MSG_NOSIGNAL); break;
    case OP_RECVMSG: n = recvmsg(s->fd, s->buf, s->flags | dw); break;
    case OP_SENDMSG: n = sendmsg(s->fd, s->buf, s->flags | dw | MSG_NOSIGNAL); break;
    default: return -EINVAL;   // OP_CONNECT is started in start() and finished in nb_call
    }
    return n < 0 ? -errno : (int32_t)n;
}

static ssize_t nb_call(const struct logos_sqe *s) {
    if (s->op == OP_CONNECT) {   // writable: the connection is made, or it failed
        int err = 0; socklen_t el = sizeof err;
        if (getsockopt(s->fd, SOL_SOCKET, SO_ERROR, &err, &el) < 0) err = errno;
        if (err == EINPROGRESS || err == EALREADY) { errno = EAGAIN; return -1; }
        fcntl(s->fd, F_SETFL, s->flags);   // as it was before the connect
        if (err) { errno = err; return -1; }
        return 0;
    }
    ssize_t n = -1;
    switch (s->op) {   // a socket first: no flag of the descriptor changes
    case OP_READ:  n = recv(s->fd, s->buf, s->len, MSG_DONTWAIT); break;
    case OP_WRITE: n = send(s->fd, s->buf, s->len, MSG_DONTWAIT | MSG_NOSIGNAL); break;
    case OP_READV: case OP_WRITEV: {
        struct msghdr m; memset(&m, 0, sizeof m);
        m.msg_iov = s->buf; m.msg_iovlen = s->len;
        n = s->op == OP_READV ? recvmsg(s->fd, &m, MSG_DONTWAIT) : sendmsg(s->fd, &m, MSG_DONTWAIT | MSG_NOSIGNAL);
        break;
    }
    default: errno = ENOTSOCK; break;
    }
    if (n >= 0 || errno != ENOTSOCK) return n;
    int fl = fcntl(s->fd, F_GETFL);
    if (fl < 0) return -1;
    if (!(fl & O_NONBLOCK)) fcntl(s->fd, F_SETFL, fl | O_NONBLOCK);
    switch (s->op) {
    case OP_READ:   n = read(s->fd, s->buf, s->len); break;
    case OP_WRITE:  n = write(s->fd, s->buf, s->len); break;
    case OP_READV:  n = readv(s->fd, s->buf, (int)s->len); break;
    case OP_WRITEV: n = writev(s->fd, s->buf, (int)s->len); break;
    default:        n = accept4(s->fd, s->buf, s->aux, s->flags); break;
    }
    int e = errno;
    if (!(fl & O_NONBLOCK)) fcntl(s->fd, F_SETFL, fl);
    errno = e;
    return n;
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
            int fd = w->sqe.fd;
            if (w->sqe.op == OP_CONNECT) fcntl(fd, F_SETFL, w->sqe.flags);   // as it was
            *pw = w->next; free(w);
            post(r, target, -ECANCELED, 0);
            rearm(r, fd);
            post(r, s->user_data, 0, 0);
            return;
        }
        struct logos_wait **e = tmap_find(r, target);
        if (e) {
            struct logos_wait *w = *e;
            timer_remove(r, w); free(w);
            post(r, target, -ECANCELED, 0);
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
        w->sqe = *s; w->events = 0; w->next = NULL;
        // Saturating: a timeout of i64::MAX ns overflowed to a negative deadline, read as none.
        int64_t now = now_ns(), sec = ts[0] < 0 ? 0 : ts[0], nsec = ts[1] < 0 ? 0 : ts[1];
        if (sec >= (INT64_MAX - now) / 1000000000 - 1) w->deadline = INT64_MAX;
        else w->deadline = now + sec * 1000000000 + nsec;
        if (timer_add(r, w) < 0) { free(w); post(r, s->user_data, -ENOMEM, 0); }
        return;
    }
    if (s->op == OP_CONNECT) {
        // Non-blocking, then parked until writable; the socket's flags are put back when it is
        // done (the Logos side keeps its sockets blocking).
        int fl = fcntl(s->fd, F_GETFL);
        if (fl < 0) { post(r, s->user_data, -errno, 0); return; }
        if (!(fl & O_NONBLOCK)) fcntl(s->fd, F_SETFL, fl | O_NONBLOCK);
        int rc = connect(s->fd, s->buf, (socklen_t)s->len);
        int err = rc < 0 ? errno : 0;
        if (err != EINPROGRESS) {
            if (!(fl & O_NONBLOCK)) fcntl(s->fd, F_SETFL, fl);
            post(r, s->user_data, -err, 0);
            return;
        }
        reconcile(r, s->fd);
        struct logos_wait *w = malloc(sizeof *w);
        if (!w) { fcntl(s->fd, F_SETFL, fl); post(r, s->user_data, -ENOMEM, 0); return; }
        w->sqe = *s; w->sqe.flags = fl; w->events = EPOLLOUT; w->deadline = -1;
        w->next = r->waits; r->waits = w;
        int arc = rearm(r, s->fd);
        if (arc < 0) { r->waits = w->next; free(w); fcntl(s->fd, F_SETFL, fl); post(r, s->user_data, arc, 0); }
        return;
    }
    uint32_t ev = wants(s);
    if (ev) {
        reconcile(r, s->fd);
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
    int64_t now = now_ns(), soonest = r->heap_len ? r->heap[0]->deadline : -1;
    if (soonest >= 0) {
        int64_t ms = soonest <= now ? 0 : (soonest - now + 999999) / 1000000;
        if (ms > INT32_MAX) ms = INT32_MAX;   // a wait of weeks: woken again before the deadline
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
            if (w->sqe.fd != fd ||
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
    while (r->heap_len && r->heap[0]->deadline <= now) {
        struct logos_wait *w = r->heap[0];
        timer_remove(r, w);
        post(r, w->sqe.user_data, -ETIME, 0);
        free(w);
    }
    return 0;
}

// ── The functions of thread_uring.c ───────────────────────────────────────

int logos_io_uring_sizeof(void) { return (int)sizeof(struct logos_ring); }

// A write to a socket or a pipe whose reader is gone fails with EPIPE rather than killing the
// process, once an async runtime is made (what Rust's runtime does for every program): left at
// its default only, a handler the program installed is kept.
void logos_io_ignore_sigpipe(void) {
    struct sigaction old;
    if (sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL && !(old.sa_flags & SA_SIGINFO))
        signal(SIGPIPE, SIG_IGN);
}

int logos_io_uring_init(int entries, struct logos_ring *r) {
    logos_io_ignore_sigpipe();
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
    for (size_t i = 0; i < r->heap_len; i++) free(r->heap[i]);
    free(r->heap); free(r->tmap); free(r->armed_id);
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
unsigned logos_io_uring_cqe_flags(struct logos_cqe *c) { return c->flags; }

void logos_io_uring_cqe_advance(struct logos_ring *r, struct logos_cqe *c) {
    (void)c;                             // always the head: the oldest one handed out
    if (!r->cq_len) return;
    r->cq_head = (r->cq_head + 1) % r->cq_cap;
    r->cq_len--;
}
void logos_uring_cqe_seen(struct logos_ring *r, struct logos_cqe *c) { logos_io_uring_cqe_advance(r, c); }
