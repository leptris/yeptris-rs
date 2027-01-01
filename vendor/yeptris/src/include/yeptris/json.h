/* json.h — strict JSON mode (TODO.impl/08C/21).
 *
 * YAML 1.2 strictly contains JSON, but users of json-c-shaped APIs
 * want RFC 8259 semantics exactly: this entry validates the whole
 * input against the strict grammar (scan/json.c is the one truth)
 * before the engine runs, so an accepted input is guaranteed to be
 * pure JSON and every invalid one fails with the violation offset.
 * Charset note: JSON strings allow DEL and forbid raw C0 — the
 * opposite corner of YAML c-printable — so this path validates
 * UTF-8 well-formedness only, never the printable set.
 */
#ifndef YEPTRIS_JSON_H
#define YEPTRIS_JSON_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/parse.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Parses one strict-JSON document. Same contract as yeptris_parse:
 * a YeptrisDocument handle (queries via the DOM API) or NULL with
 * *st set; violations carry the byte offset via yeptris_last_error. */
YEPTRIS_API YeptrisDocument yeptris_parse_json(const char* data, size_t len, YeptrisStatus* st);

/* ---- The strict-JSON options face (#2032) --------------------------------
 *
 * yeptris_parse_json_ex is the RFC 8259 face with caller options: duplicate
 * keys rejected by default (with a structured error carrying both key
 * spans and the JSON Pointer of the containing object), raw source-token
 * retention, an opt-in non-finite literal policy, a BOM/encoding policy
 * and byte/depth limits. yeptris_parse_json keeps its legacy behaviour
 * (duplicate pairs kept in place, BOM rejected, no options) byte-identical.
 *
 * Options struct versioning (the size-versioned options law): every field
 * after `size` is read ONLY when the caller's struct is large enough for
 * that field (its own offsetof + sizeof gate); a shorter struct keeps the
 * defaults for every field it does not cover. A NULL opts, or a
 * zero-initialized struct, selects the defaults: duplicate keys REJECTED,
 * non-finite literals rejected, BOM rejected, raw tokens off, the library
 * default depth and byte limits. Unknown flag bits, a non-zero reserved
 * field or an out-of-range bom_policy fail with YEPTRIS_ERROR_ARG.
 *
 * Structured error detail: yeptris_json_last_error() reports the detail
 * of the most recent strict-JSON face failure on the calling thread — from
 * yeptris_parse_json_ex, yeptris_parse_json or yeptris_json_pull_new_ex.
 * A successful call on any of those faces clears the pending detail. */

/* Byte-order-mark policy (default YEPTRIS_JSON_BOM_REJECT). */
typedef enum {
    YEPTRIS_JSON_BOM_REJECT = 0,    /* RFC 8259: a BOM is not whitespace; reject at offset 0 */
    YEPTRIS_JSON_BOM_SKIP_UTF8 = 1, /* accept and skip one leading UTF-8 BOM (EF BB BF) */
    YEPTRIS_JSON_BOM_TRANSCODE = 2, /* sniff UTF-8/UTF-16LE/BE/UTF-32LE/BE BOM and transcode to
                                     * UTF-8; BOM-less input is read as UTF-8 */
} YeptrisJsonBomPolicy;

enum {
    YEPTRIS_JSON_F_RAW_TOKENS = 1u << 0,           /* keep each scalar's raw source lexeme
                                                    * (yeptris_node_raw) */
    YEPTRIS_JSON_F_ALLOW_NONFINITE = 1u << 1,      /* accept NaN, Infinity, -Infinity, +Infinity
                                                    * literals */
    YEPTRIS_JSON_F_ALLOW_DUPLICATE_KEYS = 1u << 2, /* keep duplicate pairs (legacy model);
                                                    * default rejects */
};

/* Size-versioned per-parse options: initialize with
 * {sizeof(YeptrisJsonParseOptions)}; NULL or all-zero = the defaults. */
typedef struct YeptrisJsonParseOptions {
    uint32_t size;       /* sizeof(YeptrisJsonParseOptions) */
    uint32_t flags;      /* YEPTRIS_JSON_F_*; unknown bits -> YEPTRIS_ERROR_ARG */
    int max_depth;       /* 0 = library default; exceeded -> YEPTRIS_ERROR_DEPTH + detail
                          * ERR_DEPTH. The default is the strict grammar's container cap, 255
                          * nested containers; values above 255 are clamped to 255. */
    size_t max_bytes;    /* 0 = library default (YEP_JSON_LEN_MAX); len > max_bytes ->
                          * YEPTRIS_ERROR_LIMIT + detail ERR_LIMIT */
    uint32_t bom_policy; /* YeptrisJsonBomPolicy */
    uint32_t reserved;   /* must be 0 */
} YeptrisJsonParseOptions;

/* Structured error codes of the strict-JSON faces. */
typedef enum {
    YEPTRIS_JSON_ERR_NONE = 0,
    YEPTRIS_JSON_ERR_SYNTAX = 1,
    YEPTRIS_JSON_ERR_DUPLICATE_KEY = 2,
    YEPTRIS_JSON_ERR_NONFINITE = 3,
    YEPTRIS_JSON_ERR_BOM = 4,
    YEPTRIS_JSON_ERR_ENCODING = 5,
    YEPTRIS_JSON_ERR_DEPTH = 6,
    YEPTRIS_JSON_ERR_LIMIT = 7,
} YeptrisJsonErrorCode;

/* Structured detail of a strict-JSON face failure (yeptris_json_last_error).
 *
 * Position: offset is the byte offset of the error in the buffer the face
 * parsed — the caller's input after any BOM the policy skipped/stripped,
 * or the document/puller-owned transcoded UTF-8 buffer after BOM TRANSCODE
 * (see the header of yeptris_parse_json_ex). line/col are 1-based (0/0
 * when unknown, e.g. an encoding failure of a transcoded source or a
 * whole-document byte limit). first_/dup_ spans and path are non-zero for
 * YEPTRIS_JSON_ERR_DUPLICATE_KEY and zero/"" for every other code.
 *
 * Duplicate semantics: keys compare by their DECODED content at every
 * object level ("a" and "\u0061" are duplicates); the first duplicate in
 * document order wins. offset == dup_off; line/col sit on the duplicate
 * key's opening quote; first_len/dup_len include the surrounding double
 * quotes exactly as in the source; path is the RFC 6901 JSON Pointer of
 * the CONTAINING object ("" at the root; "~" -> "~0", "/" -> "~1"),
 * truncated at a component boundary when longer than the 256-byte slot and
 * always NUL-terminated. */
typedef struct YeptrisJsonError {
    uint32_t code;               /* YeptrisJsonErrorCode */
    uint32_t line, col;          /* 1-based position of the error (0/0 when unknown) */
    size_t offset;               /* byte offset of the error in the buffer the face parsed */
    size_t first_off, first_len; /* duplicate key: raw span of the FIRST occurrence's key token
                                  * (quotes included, as in the source) */
    size_t dup_off, dup_len;     /* duplicate key: raw span of the OFFENDING occurrence's key
                                  * token */
    char path[256]; /* RFC 6901 JSON Pointer to the CONTAINING object ("" at the root); ~ -> ~0,
                     * / -> ~1; truncated at a component boundary if longer, always NUL-terminated
                     */
} YeptrisJsonError;

/* Parses one strict-JSON document with options (NULL opts = defaults).
 * Returns a YeptrisDocument handle (queries via the DOM API) or NULL on
 * failure with *st (may be NULL) set. The accepted grammar is RFC 8259
 * exactly (tabs are whitespace; no comments, no trailing commas, no single
 * quotes, no other non-standard literals). Documents parsed with
 * YEPTRIS_JSON_F_RAW_TOKENS keep every scalar's raw source lexeme for
 * yeptris_node_raw (dom.h).
 *
 * BOM policy (see YeptrisJsonBomPolicy): REJECT fails with status
 * YEPTRIS_ERROR_PARSE, detail code YEPTRIS_JSON_ERR_BOM and offset 0 when
 * the input opens with a BOM. SKIP_UTF8 skips one leading UTF-8 BOM and is
 * a no-op on anything else. TRANSCODE reuses the engine's encoding layer
 * (yep_bom_sniff + the UTF-16/32 transcoder): a UTF-16/32 BOM transcodes
 * into a document-owned UTF-8 buffer — raw tokens and error offsets then
 * live in THAT buffer — and BOM-less input is read as UTF-8. Transcode
 * failures yield YEPTRIS_ERROR_ENCODING with detail code
 * YEPTRIS_JSON_ERR_ENCODING. Whenever a BOM is skipped/stripped the face
 * parses the bytes after it, so offsets index that parsed buffer.
 *
 * Non-finite literals (YEPTRIS_JSON_F_ALLOW_NONFINITE): NaN, Infinity,
 * -Infinity and +Infinity are accepted at value positions and represented
 * as a plain scalar whose value is the engine's YAML non-finite spelling
 * (".nan", ".inf", "-.inf"; +Infinity -> ".inf") so the YAML resolver
 * types it float and the typed accessors/emitters behave consistently;
 * with RAW_TOKENS yeptris_node_raw returns the original JSON word. When
 * disallowed, such a word at a value position fails with
 * YEPTRIS_ERROR_PARSE and detail code YEPTRIS_JSON_ERR_NONFINITE.
 *
 * Duplicate keys: rejected by default with status YEPTRIS_ERROR_PARSE and
 * detail code YEPTRIS_JSON_ERR_DUPLICATE_KEY (see YeptrisJsonError).
 * With YEPTRIS_JSON_F_ALLOW_DUPLICATE_KEYS duplicate pairs are kept in
 * order exactly as legacy yeptris_parse_json does (both pairs in the
 * mapping; map_get first wins).
 *
 * Limits: len > max_bytes (or the default YEP_JSON_LEN_MAX) fails with
 * YEPTRIS_ERROR_LIMIT and detail code YEPTRIS_JSON_ERR_LIMIT (offset 0);
 * nesting past max_depth fails with YEPTRIS_ERROR_DEPTH and detail code
 * YEPTRIS_JSON_ERR_DEPTH at the offending opener.
 *
 * Memory: the returned document borrows `data` zero-copy exactly like
 * yeptris_parse_json (scalar values and raw tokens are views into the
 * input, or into the document-owned transcoded buffer under BOM
 * TRANSCODE); free it with yeptris_document_free. */
YEPTRIS_API YeptrisDocument yeptris_parse_json_ex(const char* data, size_t len,
                                                  const YeptrisJsonParseOptions* opts,
                                                  YeptrisStatus* st);

/* Fills *out with the detail of the most recent strict-JSON face failure
 * on the calling thread (yeptris_parse_json_ex / yeptris_parse_json /
 * yeptris_json_pull_new_ex); returns YEPTRIS_OK when a detail was
 * available, YEPTRIS_ERROR_NOT_FOUND when none (out untouched). A NULL out
 * returns YEPTRIS_ERROR_ARG. Memory: *out is caller storage; the detail is
 * copied into it. */
YEPTRIS_API YeptrisStatus yeptris_json_last_error(YeptrisJsonError* out);

/* Serializes the document's FIRST document as strict JSON (flow
 * collections, JSON escapes, shortest floats, null/true/false words).
 * Returns a malloc'd NUL-terminated buffer (caller frees) with *len
 * (may be NULL) set, or NULL on a NULL document / allocation
 * failure / zero documents / a document with no JSON spelling
 * (unserializable). */
YEPTRIS_API char* yeptris_serialize_json(YeptrisDocument doc, size_t* len);

/* The compact variant: no padding spaces (JSON.generate's shape);
 * compact == 0 is byte-identical to yeptris_serialize_json. Same
 * NULL contract, the unserializable law included. */
YEPTRIS_API char* yeptris_serialize_json_ex(YeptrisDocument doc, size_t* len, int compact);

/* The pretty variant: JSON.pretty_generate's shape — one entry per
 * line, ": " after keys, ",\n" + indent between entries, empty
 * collections inline. indent/indent_len select the indent unit
 * (NULL/0 = two spaces; the bytes are written verbatim per depth).
 * Memory: returns a malloc'd NUL-terminated buffer (caller frees)
 * with *len (may be NULL) set, or NULL on a NULL document /
 * allocation failure / zero documents. */
YEPTRIS_API char* yeptris_serialize_json_pretty(YeptrisDocument doc, size_t* len,
                                                const char* indent, size_t indent_len);

/* The JSON float printer — the ONE spelling behind every float the JSON
 * faces write (#1821). A binding that dumps doubles itself (a native
 * dump face) calls this instead of vendoring a second printer: the
 * export IS the emitter's entry (the DOM walk and the flat-tape write
 * both ride it), so an engine-side float change can never split a
 * binding's bytes from the library's.
 *
 * Byte shape: the json-gem's (json >= 2.10 — grisu2 digits + the fpconv
 * emit windows, #651): integral values carry ".0" (1.0 -> "1.0",
 * -0.0 -> "-0.0"); plain notation spans [1e-9, 1e15) (1e-7 ->
 * "0.0000001", 1e14 -> "100000000000000.0") and the signed exponent
 * covers the rest (1e15 -> "1e+15", 1e-10 -> "1e-10", 1e308 ->
 * "1e+308"). The digits round-trip exactly but are NOT always
 * shortest (grisu2: 1e23 -> "9.999999999999999e+22") —
 * JSON.generate's shape, not ryu's.
 *
 * Non-finite input is the caller's to reject: it renders the words
 * "inf"/"-inf"/"nan", which no JSON grammar accepts (the serializer
 * refuses such a document before printing).
 *
 * Memory: writes at most YEPTRIS_D2S_JSON_MAX bytes into the caller's
 * buf, never NUL-terminated (allocate MAX + 1 to terminate); returns
 * the byte count written. Allocates nothing. The longest finite
 * spelling is 28 bytes ("-0.0000000012345678901234566"). The max is a
 * number bindings allocate from — ABI, pinned by test/unit/test_abi.cpp. */
#define YEPTRIS_D2S_JSON_MAX 32
YEPTRIS_API int yeptris_d2s_json(double d, char* buf);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_JSON_H */
