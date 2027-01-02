// Wrappers for liburing inline helpers so Logos can extern them.
// liburing exposes most prep/seen functions as static inline — they can't
// be linked directly.  These thin C wrappers give them real symbol entries.

#include <liburing.h>
#include <poll.h>      // POLLIN
#include <signal.h>    // SIGPIPE
#include <fcntl.h>     // O_* constants
#include <stddef.h>

// ── Valgrind interop ──────────────────────────────────────────────────────
// io_uring completions are KERNEL writes into user buffers; memcheck cannot
// observe them, so every byte a read/recv/readv completion produces stays
// "uninitialised" and taints everything derived from it (~10M false errors
// on a fixture-driven test). Mark the destination buffer DEFINED at prep
// time: the CQE carries no buffer pointer, and between prep and reap nothing
// else touches the buffer's definedness, so prep-side marking is equivalent
// to completion-side marking for memcheck — the kernel's write is invisible
// to it either way. The client request is a no-op outside valgrind (a few
// cycles), so it runs unconditionally. Only kernel-WRITE targets need this
// (read/readv/recv/accept); write-side ops don't taint anything.
#if defined(__has_include)
# if __has_include(<valgrind/memcheck.h>)
#  include <valgrind/memcheck.h>
# endif
#endif
#ifdef VALGRIND_MAKE_MEM_DEFINED
# define LOGOS_VG_MAKE_MEM_DEFINED(buf, len) \
    ((void)VALGRIND_MAKE_MEM_DEFINED((buf), (len)))
#else
# define LOGOS_VG_MAKE_MEM_DEFINED(buf, len) ((void)0)
#endif

// ── Existing fiber reactor helpers ────────────────────────────────────────

void logos_uring_prep_poll_add(struct io_uring_sqe *sqe, int fd, int mask)
{
    io_uring_prep_poll_add(sqe, fd, mask);
}

void logos_uring_sqe_set_data64(struct io_uring_sqe *sqe, uint64_t data)
{
    io_uring_sqe_set_data64(sqe, data);
}

void logos_uring_cqe_seen(struct io_uring *ring, struct io_uring_cqe *cqe)
{
    io_uring_cqe_seen(ring, cqe);
}

int logos_uring_wait_cqe(struct io_uring *ring, struct io_uring_cqe **cqe_ptr)
{
    return io_uring_wait_cqe(ring, cqe_ptr);
}

int logos_uring_peek_cqe(struct io_uring *ring, struct io_uring_cqe **cqe_ptr)
{
    return io_uring_peek_cqe(ring, cqe_ptr);
}

// ── IoRing (std.io_uring) — init / prep / submit / wait / free ────────────

// Size of struct io_uring so Logos can alloc the right amount of memory.
int logos_io_uring_sizeof(void)
{
    return (int)sizeof(struct io_uring);
}

// Initialize the ring.  Returns 0 on success, negative errno on failure.
// A write to a socket or a pipe whose reader is gone fails with EPIPE rather than killing the
// process, once an async runtime is made (what Rust's runtime does for every program): left at
// its default only, a handler the program installed is kept.
void logos_io_ignore_sigpipe(void)
{
    struct sigaction old;
    if (sigaction(SIGPIPE, NULL, &old) == 0 && old.sa_handler == SIG_DFL && !(old.sa_flags & SA_SIGINFO))
        signal(SIGPIPE, SIG_IGN);
}

int logos_io_uring_init(int entries, struct io_uring *ring)
{
    logos_io_ignore_sigpipe();
    return io_uring_queue_init(entries, ring, 0);
}

// Tear down the ring (unmaps, closes fd).
void logos_io_uring_exit(struct io_uring *ring)
{
    io_uring_queue_exit(ring);
}

// Get a free SQE slot.  Returns NULL if the ring is full.
struct io_uring_sqe *logos_io_uring_get_sqe(struct io_uring *ring)
{
    return io_uring_get_sqe(ring);
}

// Prepare a read SQE.
void logos_io_uring_prep_read(struct io_uring_sqe *sqe,
                               int fd, void *buf, unsigned nbytes,
                               long long offset)
{
    io_uring_prep_read(sqe, fd, buf, nbytes, (__u64)offset);
    LOGOS_VG_MAKE_MEM_DEFINED(buf, nbytes);
}

// Prepare a write SQE.
void logos_io_uring_prep_write(struct io_uring_sqe *sqe,
                                int fd, const void *buf, unsigned nbytes,
                                long long offset)
{
    io_uring_prep_write(sqe, fd, buf, nbytes, (__u64)offset);
}

// Prepare an openat SQE.  Use dirfd=-100 (AT_FDCWD) for relative-to-cwd.
void logos_io_uring_prep_openat(struct io_uring_sqe *sqe,
                                 int dirfd, const char *path,
                                 int flags, unsigned mode)
{
    io_uring_prep_openat(sqe, dirfd, path, flags, mode);
}

// Prepare a close SQE.
void logos_io_uring_prep_close(struct io_uring_sqe *sqe, int fd)
{
    io_uring_prep_close(sqe, fd);
}

// Prepare an fsync SQE (data and metadata).
void logos_io_uring_prep_fsync(struct io_uring_sqe *sqe, int fd)
{
    io_uring_prep_fsync(sqe, fd, 0);
}

// Submit all pending SQEs and wait for at least wait_nr completions.
// Returns number of SQEs submitted, or negative errno on error.
int logos_io_uring_submit_and_wait(struct io_uring *ring, int wait_nr)
{
    return io_uring_submit_and_wait(ring, (unsigned)wait_nr);
}

// Peek at the oldest unread CQE without blocking.
// Returns 0 and sets *cqe on success; returns -EAGAIN if none ready.
int logos_io_uring_peek_cqe2(struct io_uring *ring, struct io_uring_cqe **cqe)
{
    return io_uring_peek_cqe(ring, cqe);
}

// Block until at least one CQE is available.
int logos_io_uring_wait_cqe2(struct io_uring *ring, struct io_uring_cqe **cqe)
{
    return io_uring_wait_cqe(ring, cqe);
}

// Read the result field from a CQE (negative = -errno, non-negative = success).
int logos_io_uring_cqe_result(struct io_uring_cqe *cqe)
{
    return cqe->res;
}

// Mark a CQE as consumed so the kernel can reuse that slot.
void logos_io_uring_cqe_advance(struct io_uring *ring, struct io_uring_cqe *cqe)
{
    io_uring_cqe_seen(ring, cqe);
}

// ── Socket ops for the fiber reactor (accept/recv/send/connect) ───────────

void logos_io_uring_prep_accept(struct io_uring_sqe *sqe, int fd,
                                 void *addr, void *addrlen, int flags)
{
    io_uring_prep_accept(sqe, fd, (struct sockaddr *)addr,
                         (socklen_t *)addrlen, flags);
    // The kernel fills addr/addrlen on completion — same invisible-write
    // class as the read buffers above.
    if (addr && addrlen)
        LOGOS_VG_MAKE_MEM_DEFINED(addr, *(socklen_t *)addrlen);
    if (addrlen)
        LOGOS_VG_MAKE_MEM_DEFINED(addrlen, sizeof(socklen_t));
}

void logos_io_uring_prep_recv(struct io_uring_sqe *sqe, int fd,
                               void *buf, unsigned nbytes, int flags)
{
    io_uring_prep_recv(sqe, fd, buf, nbytes, flags);
    LOGOS_VG_MAKE_MEM_DEFINED(buf, nbytes);
}

void logos_io_uring_prep_send(struct io_uring_sqe *sqe, int fd,
                               const void *buf, unsigned nbytes, int flags)
{
    io_uring_prep_send(sqe, fd, buf, nbytes, flags);
}

void logos_io_uring_prep_connect(struct io_uring_sqe *sqe, int fd,
                                  const void *addr, int addrlen)
{
    io_uring_prep_connect(sqe, fd, (const struct sockaddr *)addr,
                          (socklen_t)addrlen);
}

// Retrieve the 64-bit user_data that was attached to a CQE via
// logos_uring_sqe_set_data64.  The reactor stores the waiting fiber
// pointer there, so it can re-enqueue the fiber when the CQE arrives.
uint64_t logos_io_uring_cqe_user_data(struct io_uring_cqe *cqe)
{
    return io_uring_cqe_get_data64(cqe);
}

// The CQE's flags: IORING_CQE_F_MORE (2) says a multishot request stays armed.
unsigned logos_io_uring_cqe_flags(struct io_uring_cqe *cqe)
{
    return cqe->flags;
}

// Prepare a no-op SQE — generates a CQE with res=0.  Useful for unit
// tests of the reactor that don't depend on a real fd being ready.
void logos_io_uring_prep_nop(struct io_uring_sqe *sqe)
{
    io_uring_prep_nop(sqe);
}

// Prepare a multishot poll SQE.  Each level-triggered readability event
// generates a CQE (kernel keeps the poll armed).  Used by the thread
// reactor to watch its cross-thread notify eventfd while also blocking
// on real fiber I/O CQEs in the same ring.
void logos_io_uring_prep_poll_multishot(struct io_uring_sqe *sqe, int fd, int mask)
{
    io_uring_prep_poll_multishot(sqe, fd, (unsigned)mask);
}

// Prepare a writev SQE.  `iovecs` points to an array of struct iovec
// (two fields: iov_base, iov_len).  The array must remain valid until
// the CQE is posted — the parked fiber's stack is the natural holder.
void logos_io_uring_prep_writev(struct io_uring_sqe *sqe, int fd,
                                 const void *iovecs, unsigned nr_vecs,
                                 long long offset)
{
    io_uring_prep_writev(sqe, fd, (const struct iovec *)iovecs,
                         nr_vecs, (__u64)offset);
}

// Prepare a readv SQE (companion to writev above).
void logos_io_uring_prep_readv(struct io_uring_sqe *sqe, int fd,
                                void *iovecs, unsigned nr_vecs,
                                long long offset)
{
    io_uring_prep_readv(sqe, fd, (struct iovec *)iovecs,
                        nr_vecs, (__u64)offset);
    {
        const struct iovec *iov = (const struct iovec *)iovecs;
        for (unsigned i = 0; i < nr_vecs; i++)
            LOGOS_VG_MAKE_MEM_DEFINED(iov[i].iov_base, iov[i].iov_len);
    }
}

// Prepare a recvmsg SQE: a datagram and its sender's address into what the
// `struct msghdr` at `msg` names (ADR 0069 R5, UDP recv_from). The header,
// its iovecs and its name buffer must stay valid until the CQE is posted.
void logos_io_uring_prep_recvmsg(struct io_uring_sqe *sqe, int fd, void *msg,
                                 int flags)
{
    io_uring_prep_recvmsg(sqe, fd, (struct msghdr *)msg, (unsigned)flags);
    {
        const struct msghdr *m = (const struct msghdr *)msg;
        for (size_t i = 0; i < m->msg_iovlen; i++)
            LOGOS_VG_MAKE_MEM_DEFINED(m->msg_iov[i].iov_base, m->msg_iov[i].iov_len);
        if (m->msg_name) LOGOS_VG_MAKE_MEM_DEFINED(m->msg_name, m->msg_namelen);
    }
}

// Prepare a sendmsg SQE (UDP send_to): the header names the destination.
void logos_io_uring_prep_sendmsg(struct io_uring_sqe *sqe, int fd,
                                 const void *msg, int flags)
{
    io_uring_prep_sendmsg(sqe, fd, (const struct msghdr *)msg, (unsigned)flags);
}

// Prepare unlinkat / mkdirat / renameat SQEs on paths relative to the
// working directory (ADR 0069 R5: remove_file, remove_dir, create_dir,
// rename). The NUL-terminated paths must stay valid until the CQE is posted.
void logos_io_uring_prep_unlinkat(struct io_uring_sqe *sqe, const char *path, int flags)
{
    io_uring_prep_unlinkat(sqe, AT_FDCWD, path, flags);
}

void logos_io_uring_prep_mkdirat(struct io_uring_sqe *sqe, const char *path, unsigned mode)
{
    io_uring_prep_mkdirat(sqe, AT_FDCWD, path, (mode_t)mode);
}

void logos_io_uring_prep_renameat(struct io_uring_sqe *sqe, const char *from, const char *to)
{
    io_uring_prep_renameat(sqe, AT_FDCWD, from, AT_FDCWD, to, 0);
}

// Prepare a timeout SQE.  `ts` points to a struct __kernel_timespec
// (two int64_t fields: tv_sec, tv_nsec).  With count=0 and flags=0 the
// timer fires once after the relative interval elapses; the CQE result
// is -ETIME on expiry.  The timespec must remain valid until the CQE
// is posted — callers typically hold it on a parked fiber's stack.
void logos_io_uring_prep_timeout(struct io_uring_sqe *sqe,
                                  void *ts, unsigned count, unsigned flags)
{
    io_uring_prep_timeout(sqe, (struct __kernel_timespec *)ts, count, flags);
}

// Prepare an ASYNC_CANCEL of the operation whose user_data is `user_data`
// (ADR 0069 D5: dropping an I/O future with its operation in flight). The
// cancelled operation completes with -ECANCELED (or with its result, if it
// finished first); the cancel's own completion carries 0, -ENOENT or -EALREADY.
void logos_io_uring_prep_cancel64(struct io_uring_sqe *sqe, long long user_data, int flags)
{
    io_uring_prep_cancel64(sqe, (__u64)user_data, flags);
}
