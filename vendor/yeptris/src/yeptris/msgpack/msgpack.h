/* msgpack.h — the MessagePack codec's internal interface (#1949).
 * The public surface is <yeptris/msgpack.h>. */
#ifndef YEP_MSGPACK_H
#define YEP_MSGPACK_H

#include <stddef.h>
#include <stdint.h>

#include "../dom/dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One MessagePack item: bytes -> the shared DOM. consumed (may be
 * NULL): when given, returns the item's byte extent and TRAILING BYTES
 * ARE NOT an error (the sequence loop steps on them); NULL keeps the
 * one-item contract. */
int yep_msgpack_decode_dom(yep_dom* d, const unsigned char* p, size_t len, int strict,
                           size_t* consumed);

/* ---- the timestamp extension (ext type -1) payload codec (#1999) ----
 * The spec's three payload forms live once, in timestamp.c:
 * timestamp 32 (4 bytes: big-endian 32-bit unsigned seconds, nanos 0),
 * timestamp 64 (8 bytes: 30-bit nanoseconds in the high bits, 34-bit
 * unsigned seconds in the low bits) and timestamp 96 (12 bytes: 32-bit
 * unsigned nanoseconds, then 64-bit signed seconds). Nanoseconds must
 * not exceed 999999999 in the 64- and 96-bit forms. */
#define YEP_MP_TIMESTAMP_NANOS_MAX 999999999u
#define YEP_MP_TIMESTAMP_MAX_LEN 12u

/* 1 = well-formed payload (length 4/8/12, nanoseconds within range);
 * writes *seconds and *nanos (both non-NULL by contract). 0 = malformed
 * (nothing written). */
int yep_msgpack_timestamp_decode(const unsigned char* p, size_t len, int64_t* seconds,
                                 uint32_t* nanos);

/* Writes the shortest payload for (seconds, nanos) into out (capacity
 * >= YEP_MP_TIMESTAMP_MAX_LEN; nanos <= NANOS_MAX by contract) and
 * returns its byte count (4, 8, or 12). */
size_t yep_msgpack_timestamp_encode(int64_t seconds, uint32_t nanos, unsigned char* out);

/* 1 when the payload satisfies the STRICT profile's timestamp rule:
 * either not a well-formed timestamp (opaque bytes — the DOM keeps
 * every ext:-1 payload as bytes, e.g. a 2-byte one), or a well-formed
 * timestamp in its shortest form. 0 = well-formed but wider than the
 * encoder would emit (timestamp 64 that fits 32, timestamp 96 that
 * fits 64). */
int yep_msgpack_timestamp_minimal(const unsigned char* p, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* YEP_MSGPACK_H */
