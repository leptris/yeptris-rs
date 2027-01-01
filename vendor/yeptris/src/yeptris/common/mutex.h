/* mutex.h — the one lock shape for internal short-critical-section
 * mutexes (dom pool, mapindex). pthread on POSIX; SRWLOCK on Windows
 * (no trylock consumer exists — SRWLOCK's shape is a superset of what
 * we use: init/destroy/lock/unlock).
 *
 * Naming law: internal symbols are yep_*. */
#ifndef YEP_MUTEX_H
#define YEP_MUTEX_H

#include "port.h"
#include "yep_atomic.h"

static inline int yep_mutex_init(yep_mutex_raw* m) {
#if defined(_WIN32)
    InitializeSRWLock(m);
    return 0;
#else
    return pthread_mutex_init(m, NULL);
#endif
}

static inline void yep_mutex_destroy(yep_mutex_raw* m) {
#if !defined(_WIN32)
    pthread_mutex_destroy(m);
#else
    (void)m; /* SRWLOCK needs no destroy */
#endif
}

static inline void yep_mutex_lock(yep_mutex_raw* m) {
#if defined(_WIN32)
    AcquireSRWLockExclusive(m);
#else
    pthread_mutex_lock(m);
#endif
}

static inline void yep_mutex_unlock(yep_mutex_raw* m) {
#if defined(_WIN32)
    ReleaseSRWLockExclusive(m);
#else
    pthread_mutex_unlock(m);
#endif
}

/* A lazily-initialized mutex (issue #2016: the document materialization
 * lock). The parse+free lane never locks the document, so the pthread
 * init/destroy pair (~12 ns of the 0.19 us small JSON parse) moved to
 * the first lock: the state word (0 = uninitialized, 1 = initializing,
 * 2 = ready) is the one-time-init protocol and the raw mutex beside it
 * is initialized exactly once, before anyone touches it. Contenders
 * that race the first lock spin for the duration of pthread_mutex_init
 * only and then block on the real mutex as before. */
typedef struct yep_lazy_mutex {
    yep_atomic(int) state;
    yep_mutex_raw mu;
} yep_lazy_mutex;

static inline void yep_lazy_mutex_init(yep_lazy_mutex* m) {
    yep_atomic_int_store(&m->state, 0);
}

static inline void yep_lazy_mutex_destroy(yep_lazy_mutex* m) {
    if (yep_atomic_int_load(&m->state) == 2) {
        yep_mutex_destroy(&m->mu);
    }
    yep_atomic_int_store(&m->state, 0);
}

static inline void yep_lazy_mutex_lock(yep_lazy_mutex* m) {
    if (yep_atomic_int_load(&m->state) != 2) {
        if (yep_atomic_int_cas(&m->state, 0, 1)) {
            (void)yep_mutex_init(&m->mu);
            yep_atomic_int_store(&m->state, 2);
        } else {
            while (yep_atomic_int_load(&m->state) != 2) {
                /* the winner is inside yep_mutex_init: brief */
            }
        }
    }
    yep_mutex_lock(&m->mu);
}

static inline void yep_lazy_mutex_unlock(yep_lazy_mutex* m) {
    yep_mutex_unlock(&m->mu);
}

#endif /* YEP_MUTEX_H */
