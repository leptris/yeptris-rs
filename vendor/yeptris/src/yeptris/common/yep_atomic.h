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

#endif /* YEP_ATOMIC_H */
