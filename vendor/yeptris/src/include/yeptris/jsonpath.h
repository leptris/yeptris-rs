/* jsonpath.h — the JSONPath query face (RFC 9535, issue #1978).
 *
 * One compiled query (the query module's flat IR: a node array over
 * pooled name/literal bytes plus flat segment/selector arrays) is
 * evaluated in ONE C pass directly over either a strict/lenient JSON
 * tape (records walked in place — no tree, no re-parse) or a parsed
 * document's DOM (the YAML leg). Both routes answer the same nodelist
 * and the same bytes (the route law): a compiled query has one answer
 * however the document was built.
 *
 * The language surface is RFC 9535: the root identifier `$`, the
 * current-node identifier `@`, child and descendant segments, the name
 * (`['x']`, `.x`), wildcard (`[*]`, `.*`), index (`[n]`, negative),
 * slice (`[start:end:step]`, negative step, step 0 empty) and filter
 * (`[? ... ]`) selectors, the logical operators (`&&`, `||`, `!`,
 * parentheses), comparisons (`==`, `!=`, `<`, `<=`, `>`, `>=`) with the
 * RFC's Nothing/empty-nodelist rules, and the five function extensions
 * (`length()`, `count()`, `match()`, `search()`, `value()`) with the
 * RFC's well-typedness rules checked at compile time. A query is
 * well-formed and valid independent of the document; every validity
 * error is a compile-time status. Normalized Paths (RFC 9535 §2.7) are
 * reported per selected node.
 *
 * match()/search() compile their RFC 9485 I-Regexp through the engine's
 * bounded regex kernel (common/regexp.c): anchors `^`/`$` are ordinary
 * characters, `.` is `[^\n\r]`, alternation, character classes, ranges,
 * the quantifiers, and the Unicode general categories (`\p{L}`, `\p{Lu}`,
 * ... / `\P{...}`) are supported; the kernel's documented limits apply
 * (a pattern over 1024 bytes, literal non-ASCII quantifiers binding
 * byte-wise, and property classes inside a bracket class truncating to
 * Latin-1 are treated as non-conforming — LogicalFalse).
 *
 * Results are nodelists: the immutable value tree mirrors the JMESPath
 * face (handle-indexed, root = 0 is the nodelist ARRAY), plus the
 * Normalized Path of each selected node and the compact JSON
 * serialization of the nodelist. A result BORROWS the source for the
 * bytes it did not construct (the tape's source buffer or the
 * document's regions) — free the result before the tape/document.
 */
#ifndef YEPTRIS_JSONPATH_H
#define YEPTRIS_JSONPATH_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/tape.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The value kinds (JSON's six). Appending only: bindings hard-code
 * these values (test_abi). */
typedef enum {
    YEPTRIS_JSONPATH_NULL = 0,
    YEPTRIS_JSONPATH_BOOL = 1,
    YEPTRIS_JSONPATH_NUMBER = 2,
    YEPTRIS_JSONPATH_STRING = 3,
    YEPTRIS_JSONPATH_ARRAY = 4,
    YEPTRIS_JSONPATH_OBJECT = 5,
} YeptrisJsonPathKind;

/* The compiled query and the result are opaque handles. */
typedef struct yeptris_jsonpath yeptris_jsonpath;
typedef struct yeptris_jsonpath_result yeptris_jsonpath_result;

/* A value handle inside one result; 0 is the result root (the nodelist
 * array). */
typedef uint32_t YeptrisJsonPathHandle;
#define YEPTRIS_JSONPATH_NONE UINT32_MAX

/* One value's view. Borrowed from the result (valid until
 * yeptris_jsonpath_result_free). Layout pinned by test_abi.
 *
 * NULL     no payload.
 * BOOL     b is 0 or 1.
 * NUMBER   is_int == 1: i64 holds the exact integer, f64 its double
 *          value. is_int == 0: f64 holds the double value (i64 is 0).
 * STRING   str/str_len are the decoded UTF-8 bytes; str is NULL only
 *          when str_len is 0.
 * ARRAY    count is the element count (searched by
 *          yeptris_jsonpath_array_*).
 * OBJECT   count is the member count (searched by
 *          yeptris_jsonpath_object_*).
 * Every other field is zero. */
typedef struct yeptris_jsonpath_value {
    uint8_t kind;     /* YeptrisJsonPathKind */
    uint8_t b;        /* BOOL: 0 or 1 */
    uint8_t is_int;   /* NUMBER: 1 = i64 is exact, 0 = f64 only */
    uint8_t reserved; /* 0 — never read */
    int64_t i64;
    double f64;
    const char* str;
    size_t str_len;
    size_t count;
} YeptrisJsonPathValue;

/* Compiles a JSONPath query. Returns the compiled handle, or NULL with
 * *st set:
 *   YEPTRIS_OK — compiled.
 *   YEPTRIS_ERROR_ARG — NULL expr, or len beyond the 32-bit span limit.
 *   YEPTRIS_ERROR_JSONPATH_SYNTAX — the query is not well-formed (also
 *     the empty query, a non-UTF-8 query, a trailing/leading blank, an
 *     invalid string escape or surrogate, a malformed number or
 *     selector); yeptris_last_error() carries the message and 1-based
 *     byte column (line 1).
 *   YEPTRIS_ERROR_JSONPATH_UNKNOWN_FUNCTION — the function name is not
 *     in the built-in table.
 *   YEPTRIS_ERROR_JSONPATH_ARITY — wrong argument count for a built-in.
 *   YEPTRIS_ERROR_JSONPATH_TYPE — a function expression is not
 *     well-typed for the context in which it occurs (RFC 9535 §2.4.3).
 *   YEPTRIS_ERROR_JSONPATH_VALUE — an index selector or slice bound is
 *     outside the I-JSON exact integer range [-(2^53)+1, (2^53)-1]
 *     (RFC 9535 §2.1).
 *   YEPTRIS_ERROR_MEMORY — allocation failure.
 * The compiled query is immutable and safe to share read-only across
 * threads; free it with yeptris_jsonpath_free. */
YEPTRIS_API yeptris_jsonpath* yeptris_jsonpath_compile(const char* expr, size_t len,
                                                       YeptrisStatus* st);
YEPTRIS_API void yeptris_jsonpath_free(yeptris_jsonpath* expr);

/* Evaluates a compiled query over a strict or lenient JSON tape from
 * yeptris_parse_json_tape. The walk steps the tape's records in place —
 * no tree, no re-parse, no column materialization — and only the
 * selected records are decoded (O(n) over the queried subset).
 *
 * `out` receives a new result on YEPTRIS_OK; NULL otherwise (with *out
 * set to NULL when out is non-NULL). The result borrows the tape's
 * source buffer for strings drawn from the document (keep it alive;
 * free the result first). Statuses:
 *   YEPTRIS_OK
 *   YEPTRIS_ERROR_ARG — NULL tape/expr/out, or a tape with no root.
 *   YEPTRIS_ERROR_PARSE — a lenient tape's deferred NUM span does not
 *     re-scan as a number.
 *   YEPTRIS_ERROR_MEMORY, YEPTRIS_ERROR_DEPTH (nesting beyond the
 *     walk's guard).
 * Evaluation is single-threaded per call; the tape/source is read-only
 * and may be shared. */
YEPTRIS_API YeptrisStatus yeptris_tape_jsonpath_eval(const yeptris_json_tape* tape,
                                                     const yeptris_jsonpath* expr,
                                                     yeptris_jsonpath_result** out);

/* Evaluates a compiled query over a parsed or built document (the YAML
 * leg). A document that still carries its LAZY JSON TAPE (the record a
 * strict yeptris_parse_json leaves behind) evaluates on that tape with
 * NO materialization; every other document — the tree is materialized,
 * built by the builder, decoded from CBOR, or parsed as YAML —
 * evaluates over the DOM with the same semantics. Both routes answer
 * the same nodelist and the same bytes (the route law). The result
 * borrows the document (or its source buffer) for borrowed string
 * bytes — free the result before yeptris_document_free. Statuses are
 * yeptris_tape_jsonpath_eval's (ARG also for a document with no root
 * document, or a DOM that fails to materialize). */
YEPTRIS_API YeptrisStatus yeptris_document_jsonpath_eval(YeptrisDocument doc,
                                                         const yeptris_jsonpath* expr,
                                                         yeptris_jsonpath_result** out);

YEPTRIS_API void yeptris_jsonpath_result_free(yeptris_jsonpath_result* r);

/* The result's root handle (0, the nodelist array), or
 * YEPTRIS_JSONPATH_NONE on NULL. */
YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_result_root(const yeptris_jsonpath_result* r);

/* The number of nodes in the result nodelist (0 on NULL). The nodelist
 * is the root ARRAY value; yeptris_jsonpath_result_at is its element
 * shortcut and keeps the duplicate-node order of the query. */
YEPTRIS_API size_t yeptris_jsonpath_result_count(const yeptris_jsonpath_result* r);

/* The i-th selected node's value handle, or YEPTRIS_JSONPATH_NONE when
 * out of range. O(1). */
YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_result_at(const yeptris_jsonpath_result* r,
                                                             size_t index);

/* Fills `out` with the value at handle `h`. Returns YEPTRIS_OK, or
 * YEPTRIS_ERROR_ARG (NULL result/out, or h out of range). */
YEPTRIS_API YeptrisStatus yeptris_jsonpath_value(const yeptris_jsonpath_result* r,
                                                 YeptrisJsonPathHandle h,
                                                 YeptrisJsonPathValue* out);

/* Array element handle at `index`; YEPTRIS_JSONPATH_NONE when h is not
 * an array or the index is out of range. O(1). */
YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_array_at(const yeptris_jsonpath_result* r,
                                                            YeptrisJsonPathHandle h, size_t index);

/* The bulk value-sequence read: fills out[0..min(cap, count)) with the
 * array's scalar/value views and returns the array's element count.
 * out may be NULL / cap 0 to query the count. Returns 0 when h is not
 * an array. */
YEPTRIS_API size_t yeptris_jsonpath_array_values(const yeptris_jsonpath_result* r,
                                                 YeptrisJsonPathHandle h, YeptrisJsonPathValue* out,
                                                 size_t cap);

/* Object member i (0-based, in member order): sets key and key_len to
 * the member name bytes (borrowed from the result; NULL with 0 length
 * for the empty name) and *value to its handle. Returns 1 when in
 * range, 0 otherwise. O(1). */
YEPTRIS_API int yeptris_jsonpath_object_at(const yeptris_jsonpath_result* r,
                                           YeptrisJsonPathHandle h, size_t index, const char** key,
                                           size_t* key_len, YeptrisJsonPathHandle* value);

/* Object member lookup by name (decoded bytes): the value handle, or
 * YEPTRIS_JSONPATH_NONE when h is not an object or no member matches. */
YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_object_get(const yeptris_jsonpath_result* r,
                                                              YeptrisJsonPathHandle h,
                                                              const char* key, size_t key_len);

/* The Normalized Path (RFC 9535 §2.7) of the index-th selected node: a
 * malloc'd NUL-terminated string (caller frees) with *len set (may be
 * NULL), e.g. $['a'][0]. Returns NULL on NULL result, an out-of-range
 * index, or allocation failure. */
YEPTRIS_API char* yeptris_jsonpath_result_path(const yeptris_jsonpath_result* r, size_t index,
                                               size_t* len);

/* Serializes the whole nodelist as compact strict JSON (an array of the
 * selected values, the same spelling as yeptris_serialize_json: JSON
 * escapes, the one float printer). Returns a malloc'd NUL-terminated
 * buffer (caller frees) with *len set (may be NULL), or NULL on NULL
 * result / allocation failure. */
YEPTRIS_API char* yeptris_jsonpath_result_json(const yeptris_jsonpath_result* r, size_t* len);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_JSONPATH_H */
