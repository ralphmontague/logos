// Logos stdlib — the out-of-line atomics, in C11 for the targets without
// hand-written assembly (ADR 0068); atomic_ops.S holds them for x86-64.
// The compiler lowers calls to these names inline; the functions serve a
// call through a pointer and the metaprogram JIT. Sequentially consistent,
// as lock-prefixed x86 is.
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

int64_t logos_atomic_load64(const _Atomic int64_t *p) { return atomic_load(p); }
void logos_atomic_store64(_Atomic int64_t *p, int64_t v) { atomic_store(p, v); }
int32_t logos_atomic_load32(const _Atomic int32_t *p) { return atomic_load(p); }
void logos_atomic_store32(_Atomic int32_t *p, int32_t v) { atomic_store(p, v); }
int64_t logos_atomic_fetch_add64(_Atomic int64_t *p, int64_t v) { return atomic_fetch_add(p, v); }
int32_t logos_atomic_fetch_add32(_Atomic int32_t *p, int32_t v) { return atomic_fetch_add(p, v); }
bool logos_atomic_cas64(_Atomic int64_t *p, int64_t e, int64_t d) { return atomic_compare_exchange_strong(p, &e, d); }
bool logos_atomic_cas32(_Atomic int32_t *p, int32_t e, int32_t d) { return atomic_compare_exchange_strong(p, &e, d); }
