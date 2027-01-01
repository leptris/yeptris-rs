/* simd_text.c — dispatch: pick the best kernel table once (atomic-lazy,
 * the yep_cpu_detect pattern). The ISA TUs are compiled by CMake with the
 * right -m flags on their architectures; the guards here mirror theirs so
 * every extern resolves on every platform.
 */

#include "simd_text.h"
#include "cpu.h"
#include "port.h"
#include "yep_atomic.h"

extern const yep_text_kernels yep_text_kernels_scalar;

#if defined(YEP_ARCH_X86)
extern const yep_text_kernels yep_text_kernels_avx2;
extern const yep_text_kernels yep_text_kernels_avx512;
#endif
#if defined(YEP_ARCH_AARCH64)
extern const yep_text_kernels yep_text_kernels_neon;
#endif
#if defined(__wasm_simd128__)
extern const yep_text_kernels yep_text_kernels_wasm;
#endif

static const yep_text_kernels* yep_text_pick(void) {
    yep_cpu_features cpu = yep_cpu_detect();
    /* arm64-MSVC has no ISA branch: port.h keeps MSVC off the
     * GCC/clang NEON TUs, so it dispatches straight to scalar */
    (void)cpu;
#if defined(YEP_ARCH_X86)
    if (cpu.avx512) {
        return &yep_text_kernels_avx512;
    }
    if (cpu.avx2) {
        return &yep_text_kernels_avx2;
    }
#endif
#if defined(YEP_ARCH_AARCH64)
    if (cpu.neon) {
        return &yep_text_kernels_neon;
    }
#endif
#if defined(__wasm_simd128__)
    return &yep_text_kernels_wasm; /* the emscripten -msimd128 build */
#endif
    return &yep_text_kernels_scalar;
}

static yep_atomic(const yep_text_kernels*) yep_text_cached;

const yep_text_kernels* yep_text_active(void) {
    const yep_text_kernels* k;
    yep_atomic_load(&yep_text_cached, &k);
    if (k == NULL) {
        k = yep_text_pick();
        yep_atomic_store(&yep_text_cached, &k);
    }
    return k;
}
