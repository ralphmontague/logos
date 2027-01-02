// Logos stdlib — the per-thread pointers of the fiber runtime and the
// cross-thread wake hook, in C for the targets without hand-written
// assembly (ADR 0068). fiber_ctx.S holds the same for x86-64.
#include <stdatomic.h>

static __thread void *logos_sched_tls;
static __thread void *logos_thread_tls;
static __thread void *logos_user_tls;
static __thread void *logos_reactor_tls;
static __thread void *logos_loop_exec_tls;
static _Atomic(void *) logos_xwake_fn;

void *logos_sched_get(void) { return logos_sched_tls; }
void logos_sched_set(void *p) { logos_sched_tls = p; }
void *logos_thread_get(void) { return logos_thread_tls; }
void logos_thread_set(void *p) { logos_thread_tls = p; }
void *logos_user_tls_get(void) { return logos_user_tls; }
void logos_user_tls_set(void *p) { logos_user_tls = p; }
void *logos_reactor_get(void) { return logos_reactor_tls; }
void logos_reactor_set(void *p) { logos_reactor_tls = p; }
void *logos_loop_exec_get(void) { return logos_loop_exec_tls; }
void logos_loop_exec_set(void *p) { logos_loop_exec_tls = p; }
void *logos_xwake_get(void) { return atomic_load_explicit(&logos_xwake_fn, memory_order_acquire); }
void logos_xwake_set(void *p) { atomic_store_explicit(&logos_xwake_fn, p, memory_order_release); }
