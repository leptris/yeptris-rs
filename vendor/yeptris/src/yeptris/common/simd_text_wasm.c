/* simd_text_wasm.c — wasm SIMD128 kernels (issue #2016).
 *
 * The emscripten build (the yeptris-ts bundle) compiles every source
 * TU; with -msimd128 the compiler defines __wasm_simd128__ and this TU
 * exports the wasm kernel table, which simd_text.c's dispatch prefers
 * over the scalar fallback. Without the flag the file compiles empty
 * and the dispatch never names the table — the scalar table stands.
 *
 * The table is the scalar reference member for member except the JSON
 * string-arm stop scan (json_str_find), which rides the 128-bit vector
 * unit: one v128 load per 16 bytes, equality/unsigned-less masks OR'd,
 * i8x16.bitmask for the lane bits. Bit-identical to the scalar
 * reference (the differential suite pins the ISA tables on host; the
 * wasm table is the same kernel shape). */

#include "port.h" /* defines YEP_ARCH_* — must precede the guard below */

#if defined(__wasm_simd128__)

#include <stdint.h>
#include <wasm_simd128.h>

#include "simd_text.h"

#define YEP_WASM_CHUNK 16

static ptrdiff_t yep_wasm_json_str_find(const char* s, size_t len, int reject_high) {
    size_t i = 0;
    const v128_t dq = wasm_i8x16_splat('"');
    const v128_t bs = wasm_i8x16_splat('\\');
    const v128_t k20 = wasm_i8x16_splat(0x20);
    const v128_t k80 = wasm_i8x16_splat((char)-128);
    const v128_t hsel = wasm_i8x16_splat(reject_high ? (char)-1 : (char)0);
    for (; i + YEP_WASM_CHUNK <= len; i += YEP_WASM_CHUNK) {
        v128_t v = wasm_v128_load((const void*)(s + i));
        v128_t m = wasm_v128_or(wasm_v128_or(wasm_i8x16_eq(v, dq), wasm_i8x16_eq(v, bs)),
                                wasm_u8x16_lt(v, k20));
        /* high class: unsigned v >= 0x80 (the lane has either bit 7
         * set or not, so NOT(v < 0x80) is exact) */
        v128_t hi = wasm_v128_not(wasm_u8x16_lt(v, k80));
        m = wasm_v128_or(m, wasm_v128_and(hi, hsel));
        int bits = wasm_i8x16_bitmask(m);
        if (bits != 0) {
            return (ptrdiff_t)(i + (size_t)__builtin_ctz((uint32_t)bits));
        }
    }
    ptrdiff_t r = yep_text_json_str_find_scalar(s + i, len - i, reject_high);
    return r < 0 ? r : (ptrdiff_t)i + r;
}

/* the stage-1 scalar reference lives in scan/json.c (the grammar
 * home); the table carries it so dispatch stays one point */
extern int yep_json_stage1_scalar(const char* p, size_t len, uint32_t* idx, size_t* nidx,
                                  unsigned* flags);
extern int yep_json_stage1_masks_scalar(const char* p, size_t len, struct yep_s1_block* blocks,
                                        size_t* nblocks, unsigned* flags);

const yep_text_kernels yep_text_kernels_wasm = {
    yep_text_contains_scalar,     yep_text_find_scalar,         yep_text_find3_scalar,
    yep_text_count_char_scalar,   yep_text_count3_scalar,       yep_text_copy_count3_scalar,
    yep_text_find_not_scalar,     yep_text_stopset_find_scalar, yep_text_quote_scan_scalar,
    yep_text_scan_stats_scalar,   yep_text_qbc_find_scalar,     yep_text_gate_scan_scalar,
    yep_text_line_facts_scalar,   yep_text_json_chunk_scalar,   yep_json_stage1_scalar,
    yep_json_stage1_masks_scalar, yep_wasm_json_str_find,
};

#endif /* __wasm_simd128__ */
