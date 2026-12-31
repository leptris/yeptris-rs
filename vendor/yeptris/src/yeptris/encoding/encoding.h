/* encoding.h — the encoding front-end (TODO.impl/05).
 *
 * MECE law: charset truth lives ONLY here. The scan layer receives a
 * buffer guaranteed valid UTF-8 and never re-validates; output is always
 * UTF-8 (the libleptris serialization guarantee).
 *
 * Zero-copy policy: UTF-8 input is validated in place and borrowed;
 * non-UTF-8 input is transcoded once (into a buffer allocated via the
 * caller's allocator — item 07/11 re-home it into the document arena).
 *
 * v1 scope decisions (recorded in TODO.impl/05): validation is scalar
 * with a SWAR ASCII fast path — the SIMD kernel lands only if item 06's
 * profiles demand it; transcoding rejects ill-formed input (strict) —
 * compat replacement policy arrives with the parse-options item (10).
 */
#ifndef YEP_ENCODING_H
#define YEP_ENCODING_H

#include <stddef.h>
#include <stdint.h>
#include <string.h> /* memcpy: the windowed word loads below */

#include "memory/allocator.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    YEP_ENC_UNKNOWN = 0,
    YEP_ENC_UTF8,
    YEP_ENC_UTF16LE,
    YEP_ENC_UTF16BE,
    YEP_ENC_UTF32LE,
    YEP_ENC_UTF32BE,
} yep_encoding;

/* Sniffs a byte-order mark. Sets *out (UNKNOWN when none) and returns the
 * BOM length in bytes (0 when none). Partial BOMs at end-of-input match
 * nothing. UTF-32LE is checked before UTF-16LE (FF FE 00 00 is both).
 * out may be NULL. */
size_t yep_bom_sniff(const unsigned char* p, size_t len, yep_encoding* out);

/* Validates UTF-8: 1 when [p, p+len) is well-formed (no overlongs, no
 * surrogates, no > U+10FFFF, no truncation), else 0 with *err_pos set to
 * the offset of the first offending byte (err_pos may be NULL). */
int yep_utf8_validate(const unsigned char* p, size_t len, size_t* err_pos);

/* The span face of the same well-formedness check (#1818): a JSON string
 * content (or its tail from the first non-ASCII byte) validated in place
 * by the walk that delimited it. The span must begin on a sequence
 * boundary — an ASCII byte or a sequence's lead byte — which a string
 * content guarantees at its first non-ASCII byte (everything before it is
 * ASCII, and the closing quote is ASCII, so no valid sequence crosses
 * either end). Verdict-only: no err_pos (the authoritative walk re-runs
 * on the reject route). The rules are yep_utf8_validate's, one DFA. */
int yep_utf8_validate_span(const unsigned char* p, size_t len);

/* The well-formedness gate for a caller that holds the input window
 * (#1935 remainder): a pure-ASCII span is well-formed by construction, and
 * SWAR word tests answer a span up to 32 bytes in registers — the CBOR
 * decode validates every text string in the corpus, and the validator's
 * call frame plus its per-byte ASCII tail was 10-13% of that lane. Any
 * high byte, or a span past the window, defers to yep_utf8_validate — the
 * authority, and the only place a rejection is decided (err_pos
 * included). `end` bounds the loads: a word may be read only while it
 * sits inside [p, end). */
#if defined(__GNUC__) || defined(__clang__)
#define YEP_UTF8_SPAN_INLINE __attribute__((always_inline)) inline
#elif defined(_MSC_VER)
#define YEP_UTF8_SPAN_INLINE __forceinline
#else
#define YEP_UTF8_SPAN_INLINE inline
#endif
static YEP_UTF8_SPAN_INLINE int yep_utf8_span_ok(const unsigned char* p, size_t len,
                                                 const unsigned char* end) {
    if (len == 0) {
        return 1;
    }
    if (len > 32u || (len <= 16u && (size_t)(end - p) < 16u)) {
        return yep_utf8_validate(p, len, NULL);
    }
    /* A span up to 32 bytes is answered from its own bytes: the head and
     * tail 16-byte windows cover [0, len) and each sits inside the span,
     * so an unmasked high-bit test is exact (the old masked form paid
     * variable-shift lane masks, and every span past 16 bytes — the
     * corpus's timestamps and e-mails — took the validator call). A
     * shorter span (<= 16) cannot use the unmasked test: the bytes past
     * it are the container's own (binary CBOR heads carry high bits),
     * so its lanes are masked. Any high byte defers to the authority. */
    uint64_t w0;
    uint64_t w1;
    memcpy(&w0, p, 8);
    memcpy(&w1, p + 8, 8);
    if (len > 16u) {
        uint64_t hi = w0 | w1;
        memcpy(&w0, p + len - 16u, 8);
        memcpy(&w1, p + len - 8u, 8);
        hi |= w0 | w1;
        if ((hi & 0x8080808080808080ull) != 0) {
            return yep_utf8_validate(p, len, NULL);
        }
        return 1;
    }
    size_t n0 = len < 8u ? len : 8u;
    size_t n1 = len > 8u ? len - 8u : 0u;
    uint64_t m0 = 0x8080808080808080ull >> (64u - 8u * (unsigned)n0);
    uint64_t m1 = n1 != 0u ? (0x8080808080808080ull >> (64u - 8u * (unsigned)n1)) : 0u;
    if (((w0 & m0) | (w1 & m1)) != 0) {
        return yep_utf8_validate(p, len, NULL);
    }
    return 1;
}

/* ---- c-printable (YAML 1.2.2 [1]) — THE CHARSET SSOT -------------------
 *
 *     c-printable ::= #x9 | #xA | #xD
 *                   | [#x20-#x7E] | #x85 | [#xA0-#xD7FF]
 *                   | [#xE000-#xFFFD] | [#x10000-#x10FFFF]
 *
 * encoding/ is the only module that decides what a YAML stream may carry
 * (the architecture laws: charset lives here and nowhere else). The
 * validator below enforces it on INPUT; scan/'s plain-safety walk and
 * dq-forced predicate consult the SAME two predicates on OUTPUT, so the
 * emitter can never write a code point its own parser rejects (#1877: a
 * builder-made scalar with DEL or a C1 control rode plain, single-quoted,
 * literal and folded — and the document came back status 4).
 *
 * Both are static inline: the validator calls them per byte and per
 * sequence, and the emit-side walks call them per byte on their slow arms. */

/* The ASCII half, by byte: TAB, LF, CR, and [#x20-#x7E]. */
static inline int yep_ascii_printable(unsigned char b) {
    return b == 0x09u || b == 0x0Au || b == 0x0Du || (b >= 0x20u && b <= 0x7Eu);
}

/* The non-ASCII half, by code point (well-formedness is already settled:
 * surrogates, overlongs and > U+10FFFF never reach this). */
static inline int yep_cp_printable(uint32_t cp) {
    return cp == 0x85u || (cp >= 0xA0u && cp <= 0xFFFDu) || cp >= 0x10000u;
}

/* Well-formed UTF-8 AND the YAML 1.2 c-printable charset: raw C0
 * controls except TAB/LF/CR, DEL, C1 except NEL, U+FFFE/U+FFFF are
 * rejected (charset SSOT — encoding/ is the only place that decides). */
int yep_printable_validate(const unsigned char* p, size_t len, size_t* err_pos);

/* Transcodes UTF-16/32 (any endianness) into freshly allocated UTF-8.
 * On success returns 0, stores the buffer (owned by the caller, freed
 * with the allocator) and its length. Errors: -1 allocation failure,
 * -2 ill-formed input with *err_pos at the offending unit offset. */
int yep_transcode_to_utf8(const yep_allocator* sys, yep_encoding enc, const unsigned char* src,
                          size_t len, unsigned char** out, size_t* out_len, size_t* err_pos);

/* ---- output transcoding (#1951) -----------------------------------------
 *
 * The emitter writes UTF-8; the UTF-16 output options transcode at the
 * flush (libyaml's yaml_emitter_set_encoding writes the same three
 * encodings). The BOM rule is libyaml's: a non-UTF-8 stream OPENS with
 * its BOM — UTF-16LE FF FE, UTF-16BE FE FF (yaml_emitter_emit_stream_start's
 * yaml_emitter_write_bom, U+FEFF in the target encoding) — and UTF-8
 * emits none. The encoder is stateful so a streaming flush may cut the
 * UTF-8 at ANY byte: an incomplete sequence is carried to the next
 * chunk. MECE: charset truth lives here; emit/ only asks for the bytes. */

typedef struct yep_utf16_writer {
    int big_endian;  /* 1 = UTF-16BE, 0 = UTF-16LE */
    int bom_pending; /* the BOM rides the first emitted chunk */
    uint32_t cp;     /* in-progress code point (the UTF-8 decode accumulator) */
    uint32_t min;    /* the shortest well-formed value for the sequence in flight */
    uint32_t need;   /* continuation bytes still owed (0 = between code points) */
} yep_utf16_writer;

/* The worst-case UTF-16 bytes for an n-byte UTF-8 chunk: 2x (an ASCII
 * byte is one 16-bit unit), the two-byte BOM, and room for a sequence
 * carried in from the previous chunk. SIZE_MAX on overflow. */
size_t yep_utf16_room(size_t len);

void yep_utf16_writer_init(yep_utf16_writer* w, int big_endian);

/* Encodes the UTF-8 chunk [src, src+len) into dst, which must hold
 * yep_utf16_room(len) bytes; writes the BOM on the first call.
 * *out_len is the byte count written (0 when the chunk ended mid
 * sequence and nothing complete is ready). Returns 0 on success, -1 on
 * a short dst / size overflow, -2 on ill-formed UTF-8 (*err_pos names
 * the offending byte — the emitter's own output is well-formed by
 * construction, so -2 is a "cannot happen" guard). */
int yep_utf16_encode(yep_utf16_writer* w, const unsigned char* src, size_t len, unsigned char* dst,
                     size_t dst_cap, size_t* out_len, size_t* err_pos);

/* The whole-buffer form: allocates yep_utf16_room(len) bytes through
 * sys (the caller frees through the same allocator; the block carries
 * a spare byte past *out_len), writes the BOM + the encoded bytes.
 * Returns 0 ok, -1 allocation failure / overflow, -2 ill-formed UTF-8
 * (or a truncated final sequence). */
int yep_utf8_to_utf16(const yep_allocator* sys, int big_endian, const unsigned char* src,
                      size_t len, unsigned char** out, size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* YEP_ENCODING_H */
