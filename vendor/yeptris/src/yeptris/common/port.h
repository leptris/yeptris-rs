/* port.h — portability shims only; nothing YAML-specific lives here.
 *
 * Naming law: public API symbols are yeptris_*; internal symbols are yep_*.
 */
#ifndef YEP_PORT_H
#define YEP_PORT_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define YEP_UNUSED(x) ((void)(x))

#define YEP_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* Thread-local storage for the per-thread error channel (error.c): the
 * C11 keyword is GCC 4.9+ — the manylinux2014 cross images still compile
 * with 4.8.5, where the GNU __thread extension has the same shape for C
 * objects. */
#if defined(__GNUC__) && !defined(__clang__) &&                                                    \
    (__GNUC__ < 4 || (__GNUC__ == 4 && __GNUC_MINOR__ < 9))
#define YEP_THREAD_LOCAL __thread
#else
#define YEP_THREAD_LOCAL _Thread_local
#endif

/* The out-of-line switch for a helper a hot loop calls on its COLD arm
 * only: inlined, the helper's body lands in every caller expansion and
 * spills the hot path's registers (the writer's #1490 lesson; the tape
 * walk's #1818 UTF-8 span validator). MSVC has no GNU attributes —
 * __declspec(noinline) is the same switch. */
#if defined(_MSC_VER) && !defined(__clang__)
#define YEP_NOINLINE __declspec(noinline)
#elif defined(__GNUC__) || defined(__clang__)
#define YEP_NOINLINE __attribute__((noinline))
#else
#define YEP_NOINLINE
#endif

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static inline unsigned yep_popcount32(uint32_t v) {
    return (unsigned)__popcnt(v);
}
static inline unsigned yep_ctz32(uint32_t v) {
    unsigned long i;
    _BitScanForward(&i, v);
    return (unsigned)i;
}
#else
static inline unsigned yep_popcount32(uint32_t v) {
    return (unsigned)__builtin_popcount(v);
}
static inline unsigned yep_ctz32(uint32_t v) {
    return (unsigned)__builtin_ctz(v);
}
#endif
/* Count-set bits of a u64 (the AVX-512 kernel masks' popcount). MSVC's
 * 32-bit x86 has no __popcnt64 — split words like yep_ctz64. */
static inline unsigned yep_popcount64(uint64_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
#if defined(_M_X64)
    return (unsigned)__popcnt64(v);
#else
    return (unsigned)(__popcnt((unsigned long)(uint32_t)v) +
                      __popcnt((unsigned long)(uint32_t)(v >> 32)));
#endif
#else
    return (unsigned)__builtin_popcountll(v);
#endif
}

/* Count-trailing-zeros of a nonzero u64. clang/gcc have the builtin;
 * MSVC spells it _BitScanForward64 (the windows leg pinned this) —
 * 64-bit targets only: 32-bit x86 MSVC has no 64-bit scan intrinsic
 * (the win32 wheel leg hit the unresolved external), so scan the low
 * word first and the high word offset by 32 otherwise. */
static inline unsigned yep_ctz64(uint64_t v) {
#if defined(_MSC_VER) && !defined(__clang__)
    unsigned long i;
#if defined(_M_X64) || defined(_M_ARM64)
    _BitScanForward64(&i, v);
    return (unsigned)i;
#else
    if ((uint32_t)v != 0) {
        _BitScanForward(&i, (unsigned long)(uint32_t)v);
        return (unsigned)i;
    }
    _BitScanForward(&i, (unsigned long)(uint32_t)(v >> 32));
    return (unsigned)i + 32;
#endif
#else
    return (unsigned)__builtin_ctzll(v);
#endif
}

/* Canonical little-endian word order for the SWAR walks: the kernels'
 * constants, lane shifts and ctz64 lane extraction are written for LE
 * lane order (byte 0 in bits 0..7). On a big-endian host (s390x) the
 * word is byte-swapped right after the load so the same arithmetic
 * applies. On LE hosts yep_le* is the identity — zero cost. */
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) &&                                    \
    __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
static inline uint64_t yep_le64(uint64_t v) {
    return __builtin_bswap64(v);
}
static inline uint32_t yep_le32(uint32_t v) {
    return __builtin_bswap32(v);
}
static inline uint16_t yep_le16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}
#else
static inline uint64_t yep_le64(uint64_t v) {
    return v;
}
static inline uint32_t yep_le32(uint32_t v) {
    return v;
}
static inline uint16_t yep_le16(uint16_t v) {
    return v;
}
#endif

/* A 64-bit word loaded from p with its first byte in the low lane
 * (the LE-canonical form every SWAR bit trick and ctz lane index
 * assumes). */
static inline uint64_t yep_load_le64(const char* p) {
    uint64_t w;
    memcpy(&w, p, sizeof(w));
    return yep_le64(w);
}

/* The 32-bit twin (the packed four-byte literal compares). */
static inline uint32_t yep_load_le32(const char* p) {
    uint32_t w;
    memcpy(&w, p, sizeof(w));
    return yep_le32(w);
}

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
/* SRWLOCK: the pthread_mutex stand-in on Windows — one shared shape
 * for the pool/mapindex locks (common/mutex.h wraps the calls). */
#include <synchapi.h>
typedef SRWLOCK yep_mutex_raw;
#else
#include <pthread.h>
typedef pthread_mutex_t yep_mutex_raw;
#endif

/* Architecture gates for the AOT SIMD TUs (TODO.impl/04). Both sides of
 * every extern pairing (TU and dispatch) use the same guards, so the link
 * always resolves regardless of which TUs CMake compiled. */
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#define YEP_ARCH_X86 1
#endif
/* _M_ARM64 excluded under MSVC: this TU family speaks GCC/clang NEON
 * (vector initializers, __attribute__) — MSVC-ARM64 defines __ARM_NEON
 * but cannot compile it, so Windows-ARM64 builds ride the scalar
 * kernels (a clang-cl build is the follow-up). clang-cl keeps the
 * NEON gate: it accepts the GNU-isms. */
#if (defined(__aarch64__) || defined(__ARM_NEON) || defined(_M_ARM64)) &&                          \
    !(defined(_MSC_VER) && !defined(__clang__))
#define YEP_ARCH_AARCH64 1
#endif

#endif /* YEP_PORT_H */
