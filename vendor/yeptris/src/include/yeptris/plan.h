/* plan.h — the compiled plan walk (TODO.restructure/87, yeptris#293,
 * yeptris#1947): a Descriptor-shaped plan compiled from a JSON spec,
 * applied to a parsed JSON tape or a parsed document in ONE C pass
 * producing typed COLUMNAR output — no Ruby/Python tree, no per-node
 * host dispatch.
 *
 * Slice one covered a root collection (seq, or map-of-rows) whose rows
 * are mappings of scalar leaves (int, float, str, bool). Slice two
 * (#1947) generalizes the spec:
 *
 *   - NESTED LEAF PATHS. A leaf may carry "path" (a dotted path string
 *     like "address.city" or an array of segments like
 *     ["address","city"]); with no "path" the leaf's "name" is used.
 *     A key step walks a mapping, a bracket index ("m[0]", negative
 *     from the end) walks a sequence, and a "[]" projection step
 *     iterates a sequence of values.
 *
 *   - SEQUENCE COLUMNS ("row sequences inside values"). When a leaf
 *     path contains a "[]" step (e.g. "a.b[].c" or "tags[]"), the
 *     column is a LIST column: one row slot holding zero or more
 *     values of the leaf's kind. The typed lane is flat; per row,
 *     yeptris_plan_result_seq_offs / _seq_lens give the slice
 *     (offs[row] .. offs[row]+lens[row]) into the flat typed arrays.
 *     A row whose first "[]" does not resolve to a sequence is null
 *     (nulls[row] = 1, lens 0); a present empty sequence is not null.
 *     Non-matching elements inside a sequence are skipped.
 *
 *   - OPTIONAL / DEFAULT SLOTS. A leaf may carry "optional": true
 *     (metadata, yeptris_plan_column_optional) and "default": a JSON
 *     scalar compatible with the leaf kind, applied when the leaf is
 *     missing or explicit null (a mistyped value still stays null).
 *     Defaults are supported for int/float/bool/bytes leaves; a str
 *     default is refused at compile (the tape leg's zero-copy spans
 *     live in the source buffer, and a plan-owned default has no span
 *     there).
 *
 *   - BYTES LEAVES (kind "bytes"). The lane holds result-owned byte
 *     strings: on the DOM/YAML leg a !!binary-tagged scalar is
 *     base64-decoded, any other string scalar contributes its content
 *     bytes; on the tape leg a string span's JSON escapes are decoded.
 *     yeptris_plan_result_bytes returns (ptr,len) views into result-
 *     owned storage, valid until the result is freed.
 *
 *   - The root "path" accepts the same dotted/bracket string form
 *     ("a.b[]" requires the row container at a.b to be a sequence) and
 *     array segments may carry a trailing "[]".
 *
 * The plan borrows nothing; the result borrows the tape's source
 * buffer for string spans (free the result before the tape/source) or
 * the document for DOM string views.
 */
#ifndef YEPTRIS_PLAN_H
#define YEPTRIS_PLAN_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/tape.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Column kinds (mirrors the spec's leaf "kind"). Appending only:
 * bindings hard-code these values. */
enum {
    YEP_PLAN_INT = 0,
    YEP_PLAN_FLOAT,
    YEP_PLAN_STR,
    YEP_PLAN_BOOL,
    YEP_PLAN_BYTES, /* #1947: result-owned byte strings */
};

typedef struct yeptris_plan yeptris_plan;
typedef struct yeptris_plan_result yeptris_plan_result;

/* Compiles a plan from a strict-JSON spec document:
 *
 *   {"kind":"seq","path":"items","children":[
 *      {"name":"id","kind":"int"}, {"name":"ok","kind":"bool"}, ...]}
 *
 * kind: "seq" or "map" — the ROWS container's shape at the root.
 * path: the root mapping's key holding the rows — a string, or an
 *       ARRAY of strings for a segmented (nested) path walked
 *       mapping by mapping. Empty/absent: the seq root itself.
 *       Leaf kinds: int, float, str, bool. Returns NULL with *st on
 *       a malformed spec (ARG/PARSE) or allocation failure. */
YEPTRIS_API yeptris_plan* yeptris_plan_compile(const char* spec, size_t len, YeptrisStatus* st);

YEPTRIS_API void yeptris_plan_free(yeptris_plan* plan);

YEPTRIS_API size_t yeptris_plan_column_count(const yeptris_plan* plan);
/* #1947: leaf metadata — 1/0 for an optional flag / a list column,
 * -1 for a NULL plan or an out-of-range column. */
YEPTRIS_API int yeptris_plan_column_optional(const yeptris_plan* plan, size_t col);
YEPTRIS_API int yeptris_plan_column_list(const yeptris_plan* plan, size_t col);

/* Applies the plan to a tape (from yeptris_parse_json_tape; the
 * LENIENT tape also works — NUM records convert at extraction).
 * The rows container's shape decides the rows: a SEQUENCE rows its
 * mapping children; a MAPPING rows its mapping values (the
 * map-of-records form) — unless one of the mapping's OWN keys names
 * a planned leaf, which makes the mapping itself ONE record (the
 * scalar-map leaf: rows = 1, the pairs fill the columns). An empty
 * container rows nothing. Every row fills one slot per column;
 * missing, null, mistyped, or container-valued leaves mark the slot
 * null. Returns NULL with *st on PARSE (document shape
 * disagreement) or MEMORY. */
YEPTRIS_API yeptris_plan_result*
yeptris_tape_plan_walk(const yeptris_json_tape* tape, const yeptris_plan* plan, YeptrisStatus* st);

/* The YAML/DOM leg: the same compiled plan applied to a parsed
 * yeptris document (yeptris_parse — any schema), with the same row
 * semantics as the tape walk (sequence children; mapping values; a
 * mapping whose own key names a planned leaf is ONE record). Typed
 * extraction rides the parse-time tag ids; string columns expose
 * (ptr,len) views into the document's regions (input or string
 * arena), so the RESULT BORROWS the document — free the result
 * first. Same status contract as the tape walk. */
YEPTRIS_API yeptris_plan_result*
yeptris_document_plan_walk(YeptrisDocument doc, const yeptris_plan* plan, YeptrisStatus* st);

YEPTRIS_API void yeptris_plan_result_free(yeptris_plan_result* r);

/* Result accessors: rows, and per-column kind + typed arrays. The
 * arrays hold `rows` entries; NULL markers are the per-column u8
 * bitmap (1 = null/missing). String columns expose two shapes:
 *   - the tape leg's offs/lens are RAW spans into the tape's source
 *     (JSON escapes intact; zero-copy, exactly the tape's STR spans);
 *   - yeptris_plan_result_strs is the DOM leg's decoded (ptr,len)
 *     view array (NULL on the tape leg);
 *   - yeptris_plan_result_str_view is the DECODED view for either
 *     leg (zero-copy when the span carries no escapes), the route-law
 *     face (#2022 — both legs answer the same bytes). */
YEPTRIS_API size_t yeptris_plan_result_rows(const yeptris_plan_result* r);
YEPTRIS_API int yeptris_plan_result_kind(const yeptris_plan_result* r, size_t col);
YEPTRIS_API const int64_t* yeptris_plan_result_ints(const yeptris_plan_result* r, size_t col);
YEPTRIS_API const double* yeptris_plan_result_floats(const yeptris_plan_result* r, size_t col);
YEPTRIS_API const uint32_t* yeptris_plan_result_str_offs(const yeptris_plan_result* r, size_t col);
YEPTRIS_API const uint32_t* yeptris_plan_result_str_lens(const yeptris_plan_result* r, size_t col);
/* The DOM leg's string column: rows (ptr,len) views into the
 * document (NULL on the tape leg — use the offs/lens pair there). */
typedef struct yeptris_plan_str {
    const char* p;
    size_t len;
} yeptris_plan_str;

YEPTRIS_API const yeptris_plan_str* yeptris_plan_result_strs(const yeptris_plan_result* r,
                                                             size_t col);
YEPTRIS_API const uint8_t* yeptris_plan_result_nulls(const yeptris_plan_result* r, size_t col);

/* The DECODED content of string entry `entry` in column `col`
 * (#2022). The entry index is the flat lane index: a row for a scalar
 * column, `seq_offs[row] + k` for a list column (the index
 * str_offs/str_lens/strs use). The same decoded bytes answer on BOTH
 * legs — the route law: the tape leg resolves the JSON escapes a raw
 * span carries ('\n', '\uXXXX' incl. surrogate pairs), the DOM leg
 * answers the document's own decoded scalar.
 *
 * Zero-copy: a tape-leg entry whose span carries no escape sequence
 * borrows the tape's source buffer (`owned == 0`, no allocation); a
 * DOM-leg entry always borrows the document (`owned == 0`); an
 * escaped tape span decodes into a heap buffer the view owns
 * (`owned == 1`; release with yeptris_string_view_free). A null slot
 * answers an empty borrowed view (p NULL, len 0) — check the row's
 * nulls bitmap to tell null from empty.
 *
 * Statuses: YEPTRIS_OK, YEPTRIS_ERROR_ARG (NULL r/out, out-of-range
 * col or entry, or a non-STR column), YEPTRIS_ERROR_MEMORY (the
 * escaped decode allocation failed). On failure *out is zeroed. */
YEPTRIS_API YeptrisStatus yeptris_plan_result_str_view(const yeptris_plan_result* r, size_t col,
                                                       size_t entry, YeptrisStringView* out);

/* #1947 list columns: for a list column the flat typed lanes above
 * hold sum(seq_lens) entries; per row, offs[row] is the first flat
 * entry and lens[row] the count. NULL for a scalar column, a NULL
 * result, or an out-of-range column. */
YEPTRIS_API const uint32_t* yeptris_plan_result_seq_offs(const yeptris_plan_result* r, size_t col);
YEPTRIS_API const uint32_t* yeptris_plan_result_seq_lens(const yeptris_plan_result* r, size_t col);

/* #1947 bytes columns: entries values as (ptr,len) views into storage
 * the RESULT owns — valid until yeptris_plan_result_free (both legs
 * answer the same bytes: decoded/unescaped content, !!binary decoded
 * on the DOM/YAML leg). NULL for a non-bytes column or out-of-range. */
YEPTRIS_API const yeptris_plan_str* yeptris_plan_result_bytes(const yeptris_plan_result* r,
                                                              size_t col);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_PLAN_H */
