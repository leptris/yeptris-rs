/* cpu.c — feature detection via compiler builtins (no inline asm, no
 * platform headers). SSE2 is architectural on x86-64; NEON on AArch64.
 * Advanced flags come from __builtin_cpu_supports where available.
 */

#include "yep_atomic.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

#include "cpu.h"
#include "port.h" /* the WIN32 side's windows.h include (LEAN_AND_MEAN/NOMINMAX) */

#if defined(__x86_64__) || defined(__i386__)
#define YEP_X86 1
#endif

#if defined(__aarch64__) || defined(__ARM_NEON)
#define YEP_ARM_NEON_OK 1
#endif

/* Raw CPUID (TODO.restructure/82): __builtin_cpu_supports returned 0
 * for AVX/AVX2 on real CI Xeons (the bench artifact's kernels line
 * said scalar(sse2) — the whole kernel campaign had never run there).
 * The builtins depend on the runtime's __cpu_model initialization;
 * cpuid has no such dependency. <cpuid.h> intrinsics need no -m
 * flags; xgetbv is raw asm behind the OSXSAVE gate. */
#if defined(YEP_X86) && (defined(__GNUC__) || defined(__clang__))
#include <cpuid.h>

static uint64_t yep_xgetbv0(void) {
    uint32_t lo, hi;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((uint64_t)hi << 32) | lo;
}
#endif

static yep_cpu_features yep_cpu_compute(void) {
    yep_cpu_features f = {0};

#if defined(YEP_X86)
    f.sse2 = 1; /* architectural on x86-64 */
#if defined(__GNUC__) || defined(__clang__)
    {
        uint32_t a, b, c, d;
        if (__get_cpuid(1, &a, &b, &c, &d)) {
            f.sse3 = (c & (1u << 0)) != 0;
            f.ssse3 = (c & (1u << 9)) != 0;
            f.sse41 = (c & (1u << 19)) != 0;
            f.popcnt = (c & (1u << 23)) != 0;
            int osxsave = (c & (1u << 27)) != 0;
            int cpu_avx = (c & (1u << 28)) != 0;
            if (osxsave && cpu_avx && (yep_xgetbv0() & 0x6u) == 0x6u) {
                f.avx = 1;
            }
        }
        uint32_t a7, b7, c7, d7;
        if (__get_cpuid_count(7, 0, &a7, &b7, &c7, &d7)) {
            f.bmi1 = (b7 & (1u << 3)) != 0;
            f.bmi2 = (b7 & (1u << 8)) != 0;
            f.avx2 = f.avx && (b7 & (1u << 5)) != 0;
            /* AVX-512BW/VL (#1981): F (leaf 7 EBX bit 16), BW (bit 30)
             * and VL (bit 31) all present, and the OS saves the opmask +
             * ZMM state (XCR0 bits 5-7: 0xE6 includes the AVX 0x6 bits).
             * Never select on a partial feature set — the table's
             * kernels use 512-bit VPCMP, VPSHUFB and VPTESTMB plus the VL
             * 256-bit mask compares. */
            int avx512f = (b7 & (1u << 16)) != 0;
            int avx512bw = (b7 & (1u << 30)) != 0;
            int avx512vl = (b7 & (1u << 31)) != 0;
            if (f.avx && avx512f && avx512bw && avx512vl && (yep_xgetbv0() & 0xE6u) == 0xE6u) {
                f.avx512 = 1;
            }
        }
    }
#endif
#elif defined(YEP_ARM_NEON_OK)
    f.neon = 1;
#if defined(__ARM_FEATURE_CRC32)
    f.crc32 = 1;
#endif
#endif

    return f;
}

static yep_atomic(yep_cpu_features) yep_cpu_cached;

yep_cpu_features yep_cpu_detect(void) {
    yep_cpu_features f;
    yep_atomic_load(&yep_cpu_cached, &f);
    if (!f.detected) {
        f = yep_cpu_compute();
        f.detected = 1;
        yep_atomic_store(&yep_cpu_cached, &f);
    }
    return f;
}

int yep_cpu_count(void) {
    /* atomic-lazy (the feature snapshot's pattern): sysconf/sysctl is
     * a syscall per call — the batch parity gate (n=1 within +-2% of
     * the plain parse) cannot pay it on every entry */
    static yep_atomic(int) cached = 0;
    int n;
    yep_atomic_load(&cached, &n);
    if (n > 0) {
        return n;
    }
#if defined(_WIN32)
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    n = (int)si.dwNumberOfProcessors;
#elif defined(_SC_NPROCESSORS_ONLN)
    long sc = sysconf(_SC_NPROCESSORS_ONLN);
    n = sc < 1 ? 1 : (int)sc;
#else
    n = 1;
#endif
    if (n < 1) {
        n = 1;
    }
    if (n > 256) {
        n = 256;
    }
    yep_atomic_store(&cached, &n);
    return n;
}
