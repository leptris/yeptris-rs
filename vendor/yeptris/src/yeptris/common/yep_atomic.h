/* yep_atomic.h — the one-time-init caches' atomic accesses (acquire load,
 * release store) on every supported toolchain.
 *
 * The lazy caches (cpu.c's feature snapshot and CPU count, simd_text.c's
 * kernel table, to_json.c's MJ_DEBUG verdict) are C11 atomics wherever the
 * compiler has <stdatomic.h>. GCC before 4.9 implements the rest of C11 but
 * not that header — and defines no __STDC_NO_ATOMICS__ to say so. That is the
 * compiler the manylinux2014 cross images still build the aarch64, armv7l,
 * ppc64le and s390x wheels with (4.8.5; the x86_64/i686 images carry
 * devtoolset). There the same operations ride the __atomic_* generic builtins
 * (GCC 4.7+), which lower to the same inline instructions with no libatomic
 * call for every cached type (aarch64: ldarh/stlrh on the 2-byte snapshot,
 * ldar/stlr on the word and the pointer).
 *
 * Every cache is write-once with an identical value, so the fallback's
 * plain-typed storage keeps the same contract: concurrent first uses are
 * benign.
 */
#ifndef YEP_ATOMIC_H
#define YEP_ATOMIC_H

/* C++ translation units include this header through doc.h -> mutex.h
 * (test_alloc_fail.cpp and other C++ tests): C11's _Atomic(T) is not a
 * C++ keyword, so the C++ branch rides <atomic> (std::atomic has the
 * same lock-free operations on every supported compiler, MSVC included). */
#if defined(__cplusplus)
#include <atomic>
#define yep_atomic(T) std::atomic<T>
#define yep_atomic_load(p, out) (*(out) = (p)->load(std::memory_order_acquire))
#define yep_atomic_store(p, v) (p)->store(*(v), std::memory_order_release)
static inline int yep_atomic_int_load(yep_atomic(int) * p) {
    return p->load(std::memory_order_acquire);
}
static inline void yep_atomic_int_store(yep_atomic(int) * p, int v) {
    p->store(v, std::memory_order_release);
}
static inline int yep_atomic_int_cas(yep_atomic(int) * p, int expected, int desired) {
    return p->compare_exchange_strong(expected, desired, std::memory_order_acq_rel,
                                      std::memory_order_acquire) != 0;
}
#else
#if defined(__GNUC__) && !defined(__clang__) &&                                                    \
    (__GNUC__ < 4 || (__GNUC__ == 4 && __GNUC_MINOR__ < 9))
#define YEP_ATOMIC_GCC_BUILTINS 1
#endif

/* yep_atomic(T) names an object of type T whose accesses go through the
 * pair below: yep_atomic(int), yep_atomic(yep_cpu_features),
 * yep_atomic(const yep_text_kernels*) (an atomic POINTER — the parenthesized
 * form keeps the qualifier off the pointee). Static zero initialization is
 * the unset state; a nonzero initial value is a plain constant initializer. */
#ifdef YEP_ATOMIC_GCC_BUILTINS
#define yep_atomic(T) T
#else
#include <stdatomic.h>
#define yep_atomic(T) _Atomic(T)
#endif

/* yep_atomic_load(&cache, &out): out receives the value (acquire).
 * yep_atomic_store(&cache, &value): the cache receives *value (release). */
#ifdef YEP_ATOMIC_GCC_BUILTINS
#define yep_atomic_load(p, out) __atomic_load((p), (out), __ATOMIC_ACQUIRE)
#define yep_atomic_store(p, v) __atomic_store((p), (v), __ATOMIC_RELEASE)
#else
#define yep_atomic_load(p, out) (*(out) = atomic_load_explicit((p), memory_order_acquire))
#define yep_atomic_store(p, v) atomic_store_explicit((p), *(v), memory_order_release)
#endif

/* Int atomics for the lazy document lock's one-time init protocol
 * (issue #2016): load (acquire), store (release), and a strong
 * compare-and-swap (acq_rel on success, acquire on failure) that
 * returns nonzero when the swap happened. */
#ifdef YEP_ATOMIC_GCC_BUILTINS
static inline int yep_atomic_int_load(yep_atomic(int) * p) {
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
}
static inline void yep_atomic_int_store(yep_atomic(int) * p, int v) {
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
}
static inline int yep_atomic_int_cas(yep_atomic(int) * p, int expected, int desired) {
    return __atomic_compare_exchange_n(p, &expected, desired, 0, __ATOMIC_ACQ_REL,
                                       __ATOMIC_ACQUIRE) != 0;
}
#else
static inline int yep_atomic_int_load(yep_atomic(int) * p) {
    return atomic_load_explicit(p, memory_order_acquire);
}
static inline void yep_atomic_int_store(yep_atomic(int) * p, int v) {
    atomic_store_explicit(p, v, memory_order_release);
}
static inline int yep_atomic_int_cas(yep_atomic(int) * p, int expected, int desired) {
    return atomic_compare_exchange_strong_explicit(p, &expected, desired, memory_order_acq_rel,
                                                   memory_order_acquire) != 0;
}
#endif

#endif /* __cplusplus */

#endif /* YEP_ATOMIC_H */
