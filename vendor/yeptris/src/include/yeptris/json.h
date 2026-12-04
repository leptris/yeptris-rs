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
