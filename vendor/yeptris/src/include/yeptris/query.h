/* query.h — JSON Pointer (RFC 6901) and JSON Patch (RFC 6902) + JSON
 * Merge Patch (RFC 7396), issues #1944 and #1946.
 *
 * The pointer resolver is ONE SSOT: yeptris_tape_at_pointer walks the
 * strict JSON tape's records (no tree, no re-parse) and
 * yeptris_document_at_pointer walks a parsed document (a lazy JSON-tape
 * document resolves on its tape WITHOUT materializing; every other
 * document walks the DOM). The two routes run the same tokenizer and the
 * same verdict rules, and answer the same kind and the same bytes (the
 * route law): a pointer has exactly one answer however the document was
 * built.
 *
 * The patch faces build on that resolver and on the document's JSON
 * image (yeptris_serialize_json): the patch runs on a scratch copy and
 * the caller's document is replaced only when every operation succeeded
 * (the atomicity law), so a failing operation leaves the document
 * untouched.
 */
#ifndef YEPTRIS_QUERY_H
#define YEPTRIS_QUERY_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/tape.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The value kind a JSON pointer names (JSON's seven kinds; a YAML
 * scalar the JSON face has no type for — a timestamp, a binary, a
 * custom tag — answers STRING with its content bytes). Appending only:
 * bindings hard-code these values (test_abi). */
typedef enum {
    YEPTRIS_POINTER_NULL = 0,
    YEPTRIS_POINTER_BOOL = 1,
    YEPTRIS_POINTER_INT = 2,
    YEPTRIS_POINTER_FLOAT = 3,
    YEPTRIS_POINTER_STRING = 4,
    YEPTRIS_POINTER_SEQUENCE = 5,
    YEPTRIS_POINTER_MAPPING = 6,
} YeptrisPointerKind;

/* The resolved value view. Borrowed from the source tape's buffer or the
 * document (see the two resolvers for the lifetime), except a STRING
 * the TAPE route had to unescape: that one sits in a heap buffer and
 * `owned` is 1 — release it with yeptris_pointer_view_free.
 *
 * STRING   str/str_len: the DECODED bytes (escape sequences resolved;
 *          the same bytes on both routes). str is NULL only when
 *          str_len is 0 (the empty string).
 * INT      i64: the value when exact is 1; exact is 0 when the digits
 *          exceed int64 (f64 is then the approximate value and
 *          str/str_len carry the number's source text).
 * FLOAT    f64; str/str_len carry the number's source text (exact is 0).
 * BOOL     b: 0 or 1.
 * SEQUENCE / MAPPING / NULL: no payload.
 * Any other field is zero.
 *
 * Layout: the leading bytes are pinned (test_abi); reserved padding is
 * zero and must not be read. */
typedef struct yeptris_pointer_view {
    uint8_t kind;      /* YeptrisPointerKind */
    uint8_t owned;     /* 1: str is a heap allocation — yeptris_pointer_view_free */
    uint8_t exact;     /* INT: 1 = i64 holds the value, 0 = digits beyond int64 */
    uint8_t b;         /* BOOL: 0 or 1 */
    uint32_t reserved; /* 0 — never read */
    const char* str;
    size_t str_len;
    int64_t i64;
    double f64;
} YeptrisPointerView;
#if defined(__cplusplus)
static_assert(offsetof(YeptrisPointerView, str) == 8, "pointer view layout pinned");
static_assert(offsetof(YeptrisPointerView, i64) ==
                  offsetof(YeptrisPointerView, str) + sizeof(const char*) + sizeof(size_t),
              "pointer view: the 64-bit payload follows str/str_len with no padding");
#else
YEPTRIS_CT_ASSERT(offsetof(YeptrisPointerView, str) == 8);
YEPTRIS_CT_ASSERT(offsetof(YeptrisPointerView, i64) ==
                  offsetof(YeptrisPointerView, str) + sizeof(const char*) + sizeof(size_t));
#endif

/* Releases the view's owned buffer (owned == 1) and zeroes the view.
 * A no-op on a borrowing view (owned == 0) and on NULL; every view
 * (zeroed or filled) is safe to pass. */
YEPTRIS_API void yeptris_pointer_view_free(YeptrisPointerView* view);

/* Resolves an RFC 6901 JSON Pointer over a strict (or lenient) JSON
 * tape from yeptris_parse_json_tape. No tree, no re-parse: the walk
 * steps through the tape's records directly (O(pointer length) for
 * mappings, O(index) for an array element — the tape has no index
 * table).
 *
 * Pointer syntax (validated up front over the whole pointer): the
 * empty pointer is the whole document; otherwise the pointer must begin
 * with '/' and every '~' must be followed by '0' or '1' (RFC 6901 §3-§4;
 * "~2", a trailing '~' and a pointer not starting with '/' are
 * YEPTRIS_ERROR_ARG).
 *
 * Reference tokens: `~1` is '/', `~0` is '~', decoded in ONE pass
 * ("~01" is the two-byte string "~1"). On a mapping the token matches a
 * member name (the FIRST matching key wins); on a sequence the token
 * must be an RFC 6901 array index — "0" or [1-9][0-9]*, no sign, no
 * leading zero — and in range. "01", "-1", "1e0" and "-" name nothing on
 * a sequence; "0" on a mapping is the member named "0".
 *
 * Statuses:
 *   YEPTRIS_OK — *out filled.
 *   YEPTRIS_ERROR_NOT_FOUND — the pointer is well-formed but names no
 *     value: a missing member, an index at or past the end, a
 *     non-index token on a sequence, a step through a scalar, or a
 *     tape with no root. *out is zeroed.
 *   YEPTRIS_ERROR_ARG — NULL tape or out, NULL ptr with len > 0, or
 *     malformed pointer syntax. *out is zeroed.
 *   YEPTRIS_ERROR_MEMORY — the view's heap decode of an escaped string.
 *   YEPTRIS_ERROR_PARSE — a lenient tape's deferred NUM record does not
 *     re-scan as a number (a strict tape never answers this).
 *
 * Memory: the view borrows the tape's source buffer (tape->_src), or
 * owns the heap buffer of an unescaped (t->owned == 1) — release with
 * yeptris_pointer_view_free before the tape's source dies. */
YEPTRIS_API YeptrisStatus yeptris_tape_at_pointer(const yeptris_json_tape* tape, const char* ptr,
                                                  size_t len, YeptrisPointerView* out);

/* Resolves an RFC 6901 JSON Pointer over a parsed or built document.
 *
 * The route: a document that still carries its LAZY JSON TAPE (the
 * record a strict yeptris_parse_json leaves behind: lazy_kind 0)
 * resolves on that tape with NO materialization — the tree is never
 * built and no allocation is made (a strict JSON tape carries the JSON
 * model 1:1). Every other document — the DOM is materialized, the
 * document was built by the builder or decoded from CBOR or parsed as
 * YAML (its lazy record tape is the YAML tape, which replays to a DOM)
 * — resolves over the DOM with the same semantics. Both routes answer
 * the same kind and the same bytes (the route law; STRING views are
 * the decoded content on both — the DOM's arena/input bytes, or the
 * tape span with escapes resolved).
 *
 * On a YAML document the lookup runs over the tree: a mapping key
 * matches when its SCALAR content equals the decoded token (the first
 * matching key wins; a non-scalar key never matches); an alias node
 * resolves to its target; a scalar answers the DOM's parse-time tag
 * (INT/FLOAT/BOOL/NULL; a timestamp, binary or custom-tagged scalar is
 * STRING with its content bytes).
 *
 * Statuses are yeptris_tape_at_pointer's: OK, NOT_FOUND (a document
 * with no root answers NOT_FOUND for every pointer), ARG (NULL doc or
 * out, malformed pointer syntax), MEMORY.
 *
 * Memory: the view borrows the document (or its source buffer) — valid
 * until yeptris_document_free, or until a lazy document's tree is
 * materialized on another thread (the tape is dropped then); copy what
 * must outlive either. */
YEPTRIS_API YeptrisStatus yeptris_document_at_pointer(YeptrisDocument doc, const char* ptr,
                                                      size_t len, YeptrisPointerView* out);

/* Applies an RFC 6902 JSON Patch document to `doc`, atomically.
 *
 * `patch_json`/`len` is the patch document: a JSON array of operation
 * objects — "op" (add | remove | replace | move | copy | test), "path"
 * (a JSON Pointer string), "from" (move/copy), "value" (add/replace/
 * test). Unrecognized members are ignored (RFC 6902 §4); a missing or
 * wrong-typed member fails that operation. Operations apply in order.
 *
 * THE ATOMICITY LAW. Every operation runs against a scratch copy of the
 * document; the caller's document is replaced only when ALL operations
 * succeeded. A failing operation leaves `doc` exactly as it was — the
 * same tree, the same nodes, the same handles, nothing freed.
 *
 * THE COPY LAW. On success the document's contents are REPLACED: the
 * tree, its node ids and its node handles are new. Any YeptrisNode
 * handle, YeptrisPointerView or borrowed string taken from `doc`
 * before the call is stale afterwards — re-fetch from the document's
 * root. The document handle itself stays valid; its schema becomes
 * YEPTRIS_SCHEMA_12_CORE (the JSON image's schema). (The DOM's nodes
 * live in one contiguous pool with stable internal ids and no free
 * list; a swap of the document's contents is the only sound
 * replacement shape.)
 *
 * THE SHAPE LAW. The document must have a JSON image: its first
 * document is serialized exactly as yeptris_serialize_json writes it
 * and the patch runs on that JSON document, so after success `doc`
 * holds that one JSON document (a multi-document stream's other
 * documents, and YAML-only properties — tags, anchors, styles — do not
 * survive the round-trip). The patch face is a JSON face.
 *
 * Returns YEPTRIS_OK, or (with *st set to the same value when non-NULL):
 *   YEPTRIS_ERROR_ARG — NULL doc/patch, or a document with no JSON
 *     image (empty, or unserializable: a non-string key, an exotic
 *     scalar, ...). Document untouched.
 *   YEPTRIS_ERROR_PARSE — patch_json is not JSON, or its root is not an
 *     array. Document untouched.
 *   YEPTRIS_ERROR_PATCH — an operation could not be applied: an unknown
 *     "op", a missing or wrong-typed "path"/"from"/"value", a missing
 *     parent or absent target, an out-of-range index, a non-index token
 *     on an array, a `test` mismatch, a "move" into the moved value's
 *     own descendant, or a root "remove". yeptris_last_error() names
 *     the operation index and path ("op 2 (/foo/1): ..."). Document
 *     untouched.
 *   YEPTRIS_ERROR_MEMORY — allocation failure. Document untouched. */
YEPTRIS_API YeptrisStatus yeptris_json_patch(YeptrisDocument doc, const char* patch_json,
                                             size_t len, YeptrisStatus* st);

/* Applies an RFC 7396 JSON Merge Patch to `doc`, atomically.
 *
 * `patch_json`/`len` is any JSON value. Recursively: an object patch
 * merges member by member against the target — a member whose value is
 * null DELETES the member from the target object, an object member
 * merges recursively, any other value replaces; a non-object patch
 * replaces the target wholesale (so a `null` patch yields a `null`
 * document). A target that is not an object is replaced by an empty
 * object before the patch's members apply (RFC 7396 §2's pseudocode).
 *
 * Same atomicity and copy laws as yeptris_json_patch; the statuses are
 * the same minus PATCH (a merge patch's operations cannot fail):
 * YEPTRIS_OK, YEPTRIS_ERROR_ARG (NULL doc/patch, no JSON image),
 * YEPTRIS_ERROR_PARSE (patch_json is not JSON), YEPTRIS_ERROR_MEMORY. */
YEPTRIS_API YeptrisStatus yeptris_json_merge_patch(YeptrisDocument doc, const char* patch_json,
                                                   size_t len, YeptrisStatus* st);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_QUERY_H */
