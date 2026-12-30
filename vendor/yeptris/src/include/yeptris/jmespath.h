/* jmespath.h — the JMESPath query face (issue #1945).
 *
 * One compiled expression (the query module's flat IR: a node array over
 * pooled name/literal bytes) is evaluated in ONE C pass directly over
 * either a strict/lenient JSON tape (records walked in place — no tree,
 * no re-parse) or a parsed document's DOM (the YAML leg). Both routes
 * answer the same value and the same bytes (the route law): a compiled
 * expression has one answer however the document was built.
 *
 * The language surface is the JMESPath specification
 * (https://jmespath.org/specification.html): identifiers, raw strings,
 * JSON literals, sub-expressions, index/slice expressions, list/hash
 * wildcards and projections, flatten, filters (comparators, `&&`, `||`,
 * `!`, parentheses), pipes, multi-select lists/hashes, `@`, expression
 * references `&`, and the built-in functions (abs, avg, ceil, contains,
 * ends_with, floor, join, keys, length, map, max, max_by, merge, min,
 * min_by, not_null, reverse, sort, sort_by, starts_with, sum, to_array,
 * to_number, to_string, type, values). Compile-time checks: syntax,
 * unknown function names and arity; runtime checks: argument types and
 * the slice step (the compliance suite's five error classes, each its
 * own appended YeptrisStatus).
 *
 * Results are an immutable value tree (handle-indexed, root = 0):
 * scalar views, per-element handles, object member bytes and handles,
 * a bulk scalar read for an array (the value-sequence form), and the
 * compact JSON serialization. A result BORROWS the source for the bytes
 * it did not construct (the tape's source buffer or the document's
 * regions) — free the result before the tape/document. Literal strings
 * are copied into the result, so the compiled expression may be freed
 * before the result.
 */
#ifndef YEPTRIS_JMESPATH_H
#define YEPTRIS_JMESPATH_H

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
    YEPTRIS_JMES_NULL = 0,
    YEPTRIS_JMES_BOOL = 1,
    YEPTRIS_JMES_NUMBER = 2,
    YEPTRIS_JMES_STRING = 3,
    YEPTRIS_JMES_ARRAY = 4,
    YEPTRIS_JMES_OBJECT = 5,
} YeptrisJmesKind;

/* The compiled expression and the result are opaque handles. */
typedef struct yeptris_jmespath yeptris_jmespath;
typedef struct yeptris_jmes_result yeptris_jmes_result;

/* A value handle inside one result; 0 is the result root. */
typedef uint32_t YeptrisJmesHandle;
#define YEPTRIS_JMES_NONE UINT32_MAX

/* One value's view. Borrowed from the result (valid until
 * yeptris_jmes_result_free). Layout pinned by test_abi.
 *
 * NULL     no payload.
 * BOOL     b is 0 or 1.
 * NUMBER   is_int == 1: i64 holds the exact integer, f64 its double
 *          value. is_int == 0: f64 holds the double value (i64 is 0).
 * STRING   str/str_len are the decoded UTF-8 bytes; str is NULL only
 *          when str_len is 0.
 * ARRAY    count is the element count (searched by yeptris_jmes_array_*).
 * OBJECT   count is the member count (searched by yeptris_jmes_object_*).
 * Every other field is zero. */
typedef struct yeptris_jmes_value {
    uint8_t kind;     /* YeptrisJmesKind */
    uint8_t b;        /* BOOL: 0 or 1 */
    uint8_t is_int;   /* NUMBER: 1 = i64 is exact, 0 = f64 only */
    uint8_t reserved; /* 0 — never read */
    int64_t i64;
    double f64;
    const char* str;
    size_t str_len;
    size_t count;
} YeptrisJmesValue;

/* Compiles a JMESPath expression. Returns the compiled handle, or NULL
 * with *st set:
 *   YEPTRIS_OK — compiled.
 *   YEPTRIS_ERROR_ARG — NULL expr (with any len), or len beyond the
 *     32-bit IR span limit.
 *   YEPTRIS_ERROR_JMESPATH_SYNTAX — lexical or syntax error (also the
 *     empty expression); yeptris_last_error() carries the message and
 *     1-based byte column (line 1).
 *   YEPTRIS_ERROR_JMESPATH_UNKNOWN_FUNCTION — the name is not in the
 *     built-in table.
 *   YEPTRIS_ERROR_JMESPATH_ARITY — wrong argument count for a built-in.
 *   YEPTRIS_ERROR_MEMORY — allocation failure.
 * The compiled expression is immutable and safe to share read-only
 * across threads; free it with yeptris_jmespath_free. */
YEPTRIS_API yeptris_jmespath* yeptris_jmespath_compile(const char* expr, size_t len,
                                                       YeptrisStatus* st);
YEPTRIS_API void yeptris_jmespath_free(yeptris_jmespath* expr);

/* Evaluates a compiled expression over a strict or lenient JSON tape
 * from yeptris_parse_json_tape. The walk steps the tape's records in
 * place — no tree, no re-parse, no column materialization — and only
 * the selected records are decoded (O(n) over the queried subset).
 *
 * `out` receives a new result on YEPTRIS_OK; NULL otherwise (with *out
 * set to NULL when out is non-NULL). The result borrows the tape's
 * source buffer for strings drawn from the document (keep it alive;
 * free the result first). Statuses:
 *   YEPTRIS_OK
 *   YEPTRIS_ERROR_ARG — NULL tape/expr/out, or a tape with no root.
 *   YEPTRIS_ERROR_PARSE — a lenient tape's deferred NUM span does not
 *     re-scan as a number.
 *   YEPTRIS_ERROR_JMESPATH_TYPE — a function argument's type disagrees
 *     with its signature (invalid-type).
 *   YEPTRIS_ERROR_JMESPATH_VALUE — a slice step of zero (invalid-value).
 *   YEPTRIS_ERROR_MEMORY, YEPTRIS_ERROR_DEPTH (value nesting beyond the
 *     walk's guard).
 * Evaluation is single-threaded per call; the tape/source is read-only
 * and may be shared. */
YEPTRIS_API YeptrisStatus yeptris_tape_jmespath_eval(const yeptris_json_tape* tape,
                                                     const yeptris_jmespath* expr,
                                                     yeptris_jmes_result** out);

/* Evaluates a compiled expression over a parsed or built document (the
 * YAML leg). A document that still carries its LAZY JSON TAPE (the
 * record a strict yeptris_parse_json leaves behind) evaluates on that
 * tape with NO materialization; every other document — the tree is
 * materialized, built by the builder, decoded from CBOR, or parsed as
 * YAML — evaluates over the DOM with the same semantics. Both routes
 * answer the same value and the same bytes (the route law). The result
 * borrows the document (or its source buffer) for borrowed string
 * bytes — free the result before yeptris_document_free. Statuses are
 * yeptris_tape_jmespath_eval's (ARG also for a document with no root
 * document, or a DOM that fails to materialize). */
YEPTRIS_API YeptrisStatus yeptris_document_jmespath_eval(YeptrisDocument doc,
                                                         const yeptris_jmespath* expr,
                                                         yeptris_jmes_result** out);

YEPTRIS_API void yeptris_jmes_result_free(yeptris_jmes_result* r);

/* The result's root handle (0), or YEPTRIS_JMES_NONE on NULL. */
YEPTRIS_API YeptrisJmesHandle yeptris_jmes_result_root(const yeptris_jmes_result* r);

/* Fills `out` with the value at handle `h`. Returns YEPTRIS_OK, or
 * YEPTRIS_ERROR_ARG (NULL result/out, or h out of range). */
YEPTRIS_API YeptrisStatus yeptris_jmes_value(const yeptris_jmes_result* r, YeptrisJmesHandle h,
                                             YeptrisJmesValue* out);

/* Array element handle at `index`; YEPTRIS_JMES_NONE when h is not an
 * array or the index is out of range. O(1). */
YEPTRIS_API YeptrisJmesHandle yeptris_jmes_array_at(const yeptris_jmes_result* r,
                                                    YeptrisJmesHandle h, size_t index);

/* The bulk value-sequence read: fills out[0..min(cap, count)) with the
 * array's scalar/value views (the columnar read of a projection's
 * rows: kind + payload per row in one call) and returns the array's
 * element count. out may be NULL / cap 0 to query the count. Returns 0
 * when h is not an array. */
YEPTRIS_API size_t yeptris_jmes_array_values(const yeptris_jmes_result* r, YeptrisJmesHandle h,
                                             YeptrisJmesValue* out, size_t cap);

/* Object member i (0-based, in member order): sets key and key_len to
 * the member name bytes (borrowed from the result; NULL with 0 length for
 * the empty name) and *value to its handle. Returns 1 when in range,
 * 0 otherwise. O(1). */
YEPTRIS_API int yeptris_jmes_object_at(const yeptris_jmes_result* r, YeptrisJmesHandle h,
                                       size_t index, const char** key, size_t* key_len,
                                       YeptrisJmesHandle* value);

/* Object member lookup by name (decoded bytes): the value handle, or
 * YEPTRIS_JMES_NONE when h is not an object or no member matches.
 * (A member whose value is null answers its handle, not NONE.) */
YEPTRIS_API YeptrisJmesHandle yeptris_jmes_object_get(const yeptris_jmes_result* r,
                                                      YeptrisJmesHandle h, const char* key,
                                                      size_t key_len);

/* Serializes the whole result as compact strict JSON (the same spelling
 * as yeptris_serialize_json: JSON escapes, the one float printer).
 * Returns a malloc'd NUL-terminated buffer (caller frees) with *len set
 * (may be NULL), or NULL on NULL result / allocation failure. */
YEPTRIS_API char* yeptris_jmes_result_json(const yeptris_jmes_result* r, size_t* len);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_JMESPATH_H */
