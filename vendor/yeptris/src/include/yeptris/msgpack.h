/* msgpack.h — the MessagePack wire face (#1949).
 *
 * MessagePack is the binary JSON of the wire ecosystem: decode builds
 * the same DOM yeptris_parse_json builds, so every query, emit, and
 * binding API applies unchanged, and encode reads that DOM directly.
 * The surface compiles only when the library was built with
 * YEPTRIS_WITH_MSGPACK (the default).
 *
 * Representation ledger (the full ledger is in src/yeptris/msgpack/
 * decode.c; pinned by test/unit/test_msgpack.cpp):
 * - nil/true/false are the null/bool scalars; integers are INT scalars —
 *   uint64 values past INT64_MAX materialize as shortest-double FLOAT
 *   text (the number-kernel shape-2 contract; the 64-bit width does not
 *   survive the DOM)
 * - float32 widens to double, float64 stays; non-finite values render
 *   as the "NaN"/"Infinity"/"-Infinity" words (encode reads them back)
 * - str, bin and ext payloads are zero-copy spans into buf (tag-STR
 *   scalars). str validates UTF-8 (YEPTRIS_ERROR_ENCODING); bin and
 *   text are indistinguishable post-DOM — encode emits a str when the
 *   bytes are valid UTF-8, a bin otherwise
 * - ext items map to the node's tag field as "ext:N" (N the signed
 *   8-bit extension type in decimal, e.g. "ext:-1"), the payload as the
 *   scalar bytes; the standard timestamp ext (-1) stays tag+bytes in
 *   the DOM (never a typed node — code its payload with the timestamp
 *   helpers below). STRICT rejects a well-formed timestamp payload
 *   that is not in its shortest form (a 64-bit payload that fits 32, a
 *   96-bit payload that fits 64), and encode re-emits a well-formed
 *   timestamp payload in its shortest form; a malformed ext:-1 payload
 *   stays opaque bytes in both modes. Encode splits "ext:N" back into
 *   an ext item; any other tag text is YEPTRIS_ERROR_UNSUPPORTED
 * - non-string map keys: STRICT rejects (string key required); lenient
 *   materializes diagnostic text for SCALAR keys (decimal integers,
 *   shortest floats, true/false/null, h'hex' for bin,
 *   ext(N):h'hex' for ext) — array/map keys reject in both modes
 * - duplicate keys: all pairs materialize (the JSON DOM path's rule;
 *   lookups see the first match)
 */
#ifndef YEPTRIS_MSGPACK_H
#define YEPTRIS_MSGPACK_H

#include <stddef.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Flags. */
#define YEPTRIS_MSGPACK_STRICT                                                                     \
    0x1u /* decode: reject non-minimal widths                                                      \
            (integer, str, bin, array, map, ext),                                                  \
            non-minimal timestamp ext payloads, and                                                \
            non-string map keys (the deterministic                                                 \
            input profile) */
#define YEPTRIS_MSGPACK_CANONICAL                                                                  \
    0x2u /* encode: minimal widths, map keys sorted                                                \
            bytewise on their encoded forms (the                                                   \
            deterministic output profile) */

/* Decodes ONE MessagePack item. buf must remain valid for the lifetime
 * of the returned document (string, binary, and ext payloads are
 * borrowed zero-copy views). Trailing bytes after the item are an
 * error — walk a concatenated stream with yeptris_msgpack_decode_sax
 * (consumed != NULL) or yeptris_msgpack_decode_sequence.
 *
 * On failure returns NULL; *status (may be NULL) receives the code
 * (YEPTRIS_ERROR_PARSE malformed/truncated input, YEPTRIS_ERROR_ENCODING
 * ill-formed UTF-8 in str, YEPTRIS_ERROR_DEPTH nesting,
 * YEPTRIS_ERROR_MEMORY) and yeptris_last_error() carries the message
 * with the byte offset.
 *
 * Memory: the caller owns the document; yeptris_document_free releases
 * everything in one call. */
YEPTRIS_API YeptrisDocument yeptris_msgpack_decode(const void* buf, size_t len, uint32_t opts,
                                                   YeptrisStatus* status);

/* The SAX decode face: yeptris_msgpack_decode's grammar driving
 * consumer callbacks — items land as they parse, no document, no
 * nodes. Items arrive in encoding order; map items set is_key on the
 * key half. Strings and binary payloads (borrowed=1) point INTO buf —
 * keep it valid while you hold them. The `tag`/`tag_len` pair is
 * non-NULL only for ext items, delivered through bytes_val as
 * "ext:N" (N the signed 8-bit type in decimal; callback-call-local).
 * open's cap is the expected item count (maps count pairs*2). close
 * fires after the last child.
 *
 * Every callback returns 0 on sink failure — the decode then reports
 * YEPTRIS_ERROR_MEMORY — and may raise through host languages; the
 * decoder owns no host state across them. All seven callbacks and sax
 * itself must be non-NULL (YEPTRIS_ERROR_ARG otherwise): the loop
 * dispatches unconditionally.
 *
 * consumed == NULL: trailing bytes after the one item fail
 * YEPTRIS_ERROR_PARSE. consumed != NULL: on success it receives the
 * byte count of the items decoded — walk a concatenated MessagePack
 * stream by advancing buf by it. On failure *status (may be NULL)
 * carries the code and yeptris_last_error() the message with the byte
 * offset.
 *
 * Memory: none — the decoder allocates nothing. */
typedef struct yeptris_msgpack_sax {
    void* ctx;
    int (*text)(void* ctx, const char* s, uint32_t n, uint8_t tag_id, int is_key, const char* tag,
                uint32_t tag_len);
    int (*int_val)(void* ctx, int negative, uint64_t mag, int is_key, const char* tag,
                   uint32_t tag_len);
    int (*float_val)(void* ctx, double dv, int is_key, const char* tag, uint32_t tag_len);
    int (*str_val)(void* ctx, const unsigned char* p, uint32_t n, int borrowed, int is_key,
                   const char* tag, uint32_t tag_len);
    int (*bytes_val)(void* ctx, const unsigned char* p, uint32_t n, int borrowed, int is_key,
                     const char* tag, uint32_t tag_len);
    int (*open)(void* ctx, int is_map, uint64_t cap, const char* tag, uint32_t tag_len);
    int (*close)(void* ctx, int is_map);
} yeptris_msgpack_sax;

YEPTRIS_API YeptrisStatus yeptris_msgpack_decode_sax(const void* buf, size_t len, uint32_t opts,
                                                     const yeptris_msgpack_sax* sax,
                                                     size_t* consumed, YeptrisStatus* status);

/* Concatenated MessagePack items (the stream framing has no delimiters):
 * iterates the buffer, one document per item; the callback OWNS each
 * item (free it with yeptris_document_free) and its nonzero return
 * aborts the iteration. Returns the item count delivered so far. An
 * empty sequence is valid (0 items). A truncated or malformed trailing
 * item fails YEPTRIS_ERROR_PARSE with the item index and byte offset
 * on the error channel. opts: decode flags. */
typedef int (*yeptris_msgpack_item_cb)(void* ctx, YeptrisDocument item, size_t index);
YEPTRIS_API size_t yeptris_msgpack_decode_sequence(const void* buf, size_t len, uint32_t opts,
                                                   yeptris_msgpack_item_cb cb, void* ctx,
                                                   YeptrisStatus* status);

/* Encodes n documents as concatenated items: the raw concatenation of
 * each document's encoding (opts as yeptris_msgpack_encode_into).
 * buf == NULL: the exact byte count. Otherwise writes at most cap and
 * returns the count; a too-small cap writes nothing and returns the
 * need. Returns 0 on a NULL items entry or an unencodable document. */
YEPTRIS_API size_t yeptris_msgpack_encode_sequence_into(YeptrisDocument* items, size_t n,
                                                        uint32_t opts, void* buf, size_t cap);

/* Convenience: the sequence in a malloc'd buffer — caller frees. */
YEPTRIS_API void* yeptris_msgpack_encode_sequence(YeptrisDocument* items, size_t n, uint32_t opts,
                                                  size_t* len);

/* Encodes the document's first root as ONE MessagePack item. buf ==
 * NULL: returns the exact byte count needed. Otherwise writes at most
 * cap bytes and returns the count written; a too-small cap writes
 * nothing and returns the needed size. Returns 0 on a NULL document or
 * an unencodable one (aliases, non-"ext:N" tag text, non-numeric
 * INT/FLOAT text) — yeptris_last_error() says why.
 *
 * Integers use the minimal width; floats use float32 when the value
 * round-trips exactly, float64 otherwise (NaN canonicalizes to the
 * float32 qNaN 0x7fc00000, sign dropped); str/bin/ext use the minimal
 * width, and a well-formed timestamp ext payload (ext:-1) re-encodes
 * in its shortest timestamp form (32 when it fits, else 64, else 96;
 * malformed ext:-1 payloads stay opaque bytes). Canonical opts sort map
 * keys bytewise on their encoded forms; without it, insertion order.
 * encode(decode(x)) is byte-stable across repeated calls. */
YEPTRIS_API size_t yeptris_msgpack_encode_into(YeptrisDocument doc, uint32_t opts, void* buf,
                                               size_t cap);

/* Convenience: encodes into a malloc'd buffer — caller frees with
 * free(). Returns NULL on failure; *len (may be NULL) receives the
 * byte count. */
YEPTRIS_API void* yeptris_msgpack_encode(YeptrisDocument doc, uint32_t opts, size_t* len);

/* ---- the timestamp extension (ext type -1) ----------------------------
 *
 * The MessagePack spec's timestamp extension defines three payload forms
 * (the ext type byte is -1; these helpers code the payload ONLY — the
 * item head is fixed per form):
 *   timestamp 32 — 4 bytes: seconds since 1970-01-01T00:00:00Z in a
 *                  big-endian 32-bit unsigned integer; nanoseconds 0.
 *                  Item head 0xd6 0xff (fixext 4, type -1).
 *   timestamp 64 — 8 bytes: nanoseconds in the high 30 bits and seconds
 *                  in the low 34 bits of one big-endian 64-bit word
 *                  (both unsigned). Item head 0xd7 0xff (fixext 8).
 *   timestamp 96 — 12 bytes: nanoseconds in a big-endian 32-bit unsigned
 *                  integer, then seconds in a big-endian 64-bit signed
 *                  integer. Item head 0xc7 0x0c 0xff (ext 8, length 12).
 * Nanoseconds must not exceed 999999999 in the 64- and 96-bit forms.
 * The DOM never interprets ext:-1 (it stays tag "ext:-1" + payload
 * bytes); these helpers decode and encode that payload.
 */

/* Decodes one timestamp payload. len must be 4, 8, or 12 and, for the
 * 64/96-bit forms, nanoseconds <= 999999999; otherwise YEPTRIS_ERROR_PARSE
 * (yeptris_last_error() says why). A NULL payload is YEPTRIS_ERROR_ARG.
 * On success *seconds (the Unix-epoch seconds) and *nanos receive the
 * decoded fields; either pointer may be NULL to discard that field.
 *
 * Memory: none — borrows payload for the call only. */
YEPTRIS_API YeptrisStatus yeptris_msgpack_timestamp_parts(const unsigned char* payload, size_t len,
                                                          int64_t* seconds, uint32_t* nanos);

/* Encodes (seconds, nanos) as the shortest timestamp payload: timestamp
 * 32 when nanoseconds are 0 and seconds fit an unsigned 32-bit integer
 * (0..2^32-1), timestamp 64 when 0 <= seconds < 2^34, timestamp 96
 * otherwise (negative seconds or seconds >= 2^34). Nanoseconds above
 * 999999999 return YEPTRIS_ERROR_ARG (nothing written, *written 0).
 *
 * out == NULL sizes: nothing is written, *written (may be NULL)
 * receives the needed payload length (4, 8, or 12), cap is ignored,
 * and the status is YEPTRIS_OK. Otherwise the payload is written when
 * cap is large enough (YEPTRIS_OK; *written receives the byte count). A
 * cap below the needed length writes nothing, stores the need in
 * *written for the retry, and returns YEPTRIS_ERROR_ARG.
 *
 * Memory: writes into out only; borrows nothing. */
YEPTRIS_API YeptrisStatus yeptris_msgpack_timestamp_encode(int64_t seconds, uint32_t nanos,
                                                           unsigned char* out, size_t cap,
                                                           size_t* written);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_MSGPACK_H */
