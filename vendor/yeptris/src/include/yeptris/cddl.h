/* cddl.h — CDDL (RFC 8610, grammar as updated by RFC 9682) schema
 * compilation and CBOR instance validation (#2018).
 *
 * A CDDL specification is compiled ONCE into a retained schema handle
 * (the compiled-schema economy: yeptris_schema_compile's twin), then
 * validated against CBOR data items. The validator reads the CBOR
 * WIRE bytes directly — major types, additional information, tags,
 * byte vs text strings, float width, definite/indefinite lengths are
 * all visible, so representation types (#0..#7), tags (#6.N(...)),
 * bstr/tstr, and the prelude's float names discriminate exactly.
 *
 * Accepted CDDL surface (documented subset — the full RFC 8610 grammar
 * plus RFC 9682 string literals; everything else fails compilation
 * with a line/column message on yeptris_last_error()):
 *
 * - rules: `name = type`, `name /= type`, `name = grpent`, `name //= grpent`
 *   (forward references, sockets `$name` / `$$name` starting empty;
 *   the FIRST rule is the root). Redefinition with `=` of an existing
 *   name is a compile error.
 * - types: `/` choices, `(` `)` grouping, `{ }` maps, `[ ]` arrays,
 *   literal values (ints decimal/hex/binary, floats incl. hex floats,
 *   text strings with JSON escapes + RFC 9682 \u{...}, byte strings
 *   h'..' b64'..' '..'), `#`, `#N`, `#N.M` (major type / additional
 *   information; for #7 head-numbers, 0..23/32..255 are simple values
 *   and 25/26/27 are half/single/double representability), `#6.N(type)`
 *   tags, `..`/`...` ranges, controls (below), `~` unwrap, `&(...)`
 *   / `&name` enumeration, named types and generics `<t, ...>`.
 * - groups: optional commas, occurrence `? * + n*m n* *m`, member keys
 *   `bareword:`, `value:`, `type1 =>`, cut `^`, named groups, nested
 *   parenthesized groups, group choices `//`.
 * - controls: .size (bstr/tstr byte length; uint byte width bound),
 *   .bits (bstr bit positions; uint bit positions), .regexp (full-match
 *   over the shared bounded regex kernel — ECMA-compatible subset of
 *   XSD regexps), .cbor / .cborseq (embedded CBOR item / sequence),
 *   .lt .le .gt .ge .eq .ne .default (numeric and structural equality;
 *   .default implies .ne per RFC 8610 section 3.8.6), .and / .within
 *   (intersection), .plus (numeric addition), .cat / .det (string and
 *   byte-string concatenation), .feature (RFC 9165 annotation — the
 *   instance matches the target unchanged).
 * - prelude: the RFC 8610 Appendix D prelude (any, uint, nint, int,
 *   bstr/bytes, tstr/text, number, float16/32/64 + combinations,
 *   false/true/bool, nil/null, undefined, integers/bignums, the tag
 *   aliases tdate/time/decfrac/bigfloat/eb64url/eb64legacy/eb16/
 *   encoded-cbor/uri/b64url/b64legacy/regexp/mime-message/cbor-any).
 *
 * Documented omissions (compile-time "unsupported control" or
 * "unsupported syntax"): RFC 9165 .abnf/.abnfb, RFC 9682
 * non-literal head-number type expressions (`#6.<t>(...)`,
 * `#7.<t>`), CDDL modules / directives, and control operators beyond
 * the list above. `.regexp` uses the shared kernel's ECMA-262 classes
 * (XSD character-class subtraction is not supported). `.default` is
 * enforced as `.ne` per RFC 8610 (the Ruby cddl tool accepts the
 * default value; this validator rejects it). `.plus`/`.cat`/`.det`
 * evaluate literal constant operands (including generic parameters
 * bound to constants); the cross-product form over a range or open
 * numeric type is not evaluated (the match fails).
 *
 * Validation returns YEPTRIS_OK for a match, YEPTRIS_ERROR_SCHEMA for
 * a mismatch (diag filled when non-NULL, yeptris_last_error() carries
 * the path and reason), YEPTRIS_ERROR_PARSE when the CBOR input is
 * not one well-formed data item (trailing bytes fail),
 * YEPTRIS_ERROR_ENCODING for ill-formed UTF-8 in a text string,
 * YEPTRIS_ERROR_DEPTH when nesting exceeds the 1000-level guard,
 * YEPTRIS_ERROR_ARG on bad arguments, YEPTRIS_ERROR_MEMORY on
 * allocation failure. Matching is bounded (recursion depth 1000 and a
 * step budget) so a pathological schema/instance pair fails as
 * YEPTRIS_ERROR_SCHEMA with a "complexity limit exceeded" detail.
 *
 * Thread law: one compiled schema handle per thread, like documents —
 * immutable after compile, read-only sharing across threads is safe.
 * yeptris_cddl_free releases the handle and everything it owns (NULL
 * accepted). */
#ifndef YEPTRIS_CDDL_H
#define YEPTRIS_CDDL_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YEPTRIS_CDDL_PATH_MAX 256
#define YEPTRIS_CDDL_DETAIL_MAX 128

/* One mismatch description. path is a JSON Pointer over the instance
 * (/users/2/age); array elements are indexed, map pairs are keyed by
 * their text key (other scalar keys render as their diagnostic text,
 * container keys as #N). detail names the expectation — "expected
 * uint, got text", "missing required key \"age\"" — or the control
 * operator that refused. offset is the byte offset of the offending
 * CBOR item (or of the containing container for a missing member). */
typedef struct yeptris_cddl_diag {
    uint32_t offset;
    char path[YEPTRIS_CDDL_PATH_MAX];
    char detail[YEPTRIS_CDDL_DETAIL_MAX];
} yeptris_cddl_diag;

typedef struct yeptris_cddl yeptris_cddl;

/* Compiles a CDDL specification. opts is reserved: pass 0. Returns
 * NULL on failure with *status (may be NULL) set to
 * YEPTRIS_ERROR_PARSE (syntax error, an unknown type/group name, or a
 * documented omission such as an unsupported control operator),
 * YEPTRIS_ERROR_MEMORY, or YEPTRIS_ERROR_ARG; the message on
 * yeptris_last_error() carries the 1-based line/column and offset.
 * Memory: the handle owns a copy of `cddl`; free with
 * yeptris_cddl_free. */
YEPTRIS_API yeptris_cddl* yeptris_cddl_compile(const char* cddl, size_t len, uint32_t opts,
                                               YeptrisStatus* status);

YEPTRIS_API void yeptris_cddl_free(yeptris_cddl* schema);

/* Validates ONE CBOR data item (buf/len) against the schema's root
 * rule. diag (may be NULL) receives the first mismatch's path, detail
 * and byte offset. On mismatch returns YEPTRIS_ERROR_SCHEMA and sets
 * yeptris_last_error() to "<path>: <detail>" (with the offset).
 * A multi-item input (trailing bytes after the root) is a parse error
 * — CBOR sequences are not a single validatee. */
YEPTRIS_API YeptrisStatus yeptris_cddl_validate(const yeptris_cddl* schema, const void* buf,
                                                size_t len, yeptris_cddl_diag* diag);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_CDDL_H */
