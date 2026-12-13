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

#ifdef __cplusplus
}
#endif

#endif /* YEP_ENCODING_H */
