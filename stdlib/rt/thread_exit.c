// Logos stdlib — work to do when a thread exits (ADR 0069 R7: a thread's loop driver, reactor and
// loop executor, made by its first block_on, are given back when it exits).
//
// One pthread key whose value is the thread's list of (function, argument); its destructor runs
// them, newest first, when the thread exits through pthread_exit or by returning from its start
// function. The main thread's list is not run: the process is ending.
#include <pthread.h>
#include <stdlib.h>

struct logos_exit_item {
    void (*fn)(void *);
    void *arg;
    struct logos_exit_item *next;
};

static pthread_key_t logos_exit_key;
static pthread_once_t logos_exit_once = PTHREAD_ONCE_INIT;

static void logos_exit_run(void *p) {
    struct logos_exit_item *it = p;
    while (it) {
        struct logos_exit_item *next = it->next;
        it->fn(it->arg);
        free(it);
        it = next;
    }
}

static void logos_exit_init(void) { (void)pthread_key_create(&logos_exit_key, logos_exit_run); }

// Runs fn(arg) when the calling thread exits; 0, or -1 if out of memory.
int logos_thread_at_exit(void (*fn)(void *), void *arg) {
    (void)pthread_once(&logos_exit_once, logos_exit_init);
    struct logos_exit_item *it = malloc(sizeof *it);
    if (!it) return -1;
    it->fn = fn;
    it->arg = arg;
    it->next = pthread_getspecific(logos_exit_key);
    return pthread_setspecific(logos_exit_key, it) == 0 ? 0 : -1;
}
