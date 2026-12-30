/* timestamp.c — the MessagePack timestamp extension (ext type -1) codec
 * (#1999).
 *
 * The MessagePack spec's timestamp extension defines three payload forms
 * (the item's type byte is -1; the payload is the ext item's bytes):
 *
 *   timestamp 32 — 4 bytes: seconds since the Unix epoch in a big-endian
 *                  32-bit unsigned integer; nanoseconds are 0.
 *                  Item head: 0xd6 0xff (fixext 4, type -1).
 *   timestamp 64 — 8 bytes: one big-endian 64-bit word carrying
 *                  nanoseconds in the high 30 bits and seconds in the low
 *                  34 bits (unsigned). Item head: 0xd7 0xff (fixext 8).
 *   timestamp 96 — 12 bytes: nanoseconds in a big-endian 32-bit unsigned
 *                  integer, then seconds in a big-endian 64-bit signed
 *                  integer. Item head: 0xc7 0x0c 0xff (ext 8, length 12).
 *
 * In the 64- and 96-bit forms nanoseconds must not exceed 999999999.
 * The DOM keeps ext:-1 as tag + payload bytes (zero-copy; decode never
 * materializes a typed timestamp node) — these helpers code the payload
 * alone, and the head above is fixed per form.
 *
 * One truth table, three readers:
 * - yeptris_msgpack_timestamp_parts decodes a payload;
 * - yeptris_msgpack_timestamp_encode emits the shortest form — the
 *   spec's serialization rule: timestamp 32 when nanoseconds are 0 and
 *   seconds fit an unsigned 32-bit integer, timestamp 64 when
 *   0 <= seconds < 2^34, timestamp 96 otherwise (negative seconds or
 *   seconds >= 2^34);
 * - decode.c's STRICT check and encode.c's ext:-1 emission reuse the
 *   internal helpers: a well-formed timestamp must arrive in its
 *   shortest form under STRICT (and encode re-emits it in that form),
 *   while malformed ext:-1 payloads stay opaque bytes both ways.
 */
#include "msgpack.h"

#include <string.h>

#include <yeptris/msgpack.h>

#include "../common/error.h"

/* The 32-bit form's unsigned seconds ceiling and the 64-bit form's
 * 34-bit unsigned seconds ceiling (2^34 - 1). */
#define TS_SEC32_MAX INT64_C(0xffffffff)
#define TS_SEC64_MAX INT64_C(0x3ffffffff)
#define TS_SEC64_MASK UINT64_C(0x3ffffffff)

/* Big-endian fixed-width loads/stores (the timestamp wire is big-endian). */
static uint32_t ts_be32(const unsigned char* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t ts_be64(const unsigned char* p) {
    return ((uint64_t)ts_be32(p) << 32) | (uint64_t)ts_be32(p + 4);
}

static void ts_put32(unsigned char* p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static void ts_put64(unsigned char* p, uint64_t v) {
    ts_put32(p, (uint32_t)(v >> 32));
    ts_put32(p + 4, (uint32_t)v);
}

int yep_msgpack_timestamp_decode(const unsigned char* p, size_t len, int64_t* seconds,
                                 uint32_t* nanos) {
    if (len == 4) {
        *seconds = (int64_t)ts_be32(p);
        *nanos = 0;
        return 1;
    }
    if (len == 8) {
        uint64_t data = ts_be64(p);
        uint32_t ns = (uint32_t)(data >> 34);
        if (ns > YEP_MP_TIMESTAMP_NANOS_MAX) {
            return 0;
        }
        *seconds = (int64_t)(data & TS_SEC64_MASK);
        *nanos = ns;
        return 1;
    }
    if (len == 12) {
        uint32_t ns = ts_be32(p);
        if (ns > YEP_MP_TIMESTAMP_NANOS_MAX) {
            return 0;
        }
        uint64_t raw = ts_be64(p + 4);
        int64_t sec;
        /* the 64-bit signed field is two's complement: reinterpret the
         * assembled bit pattern as int64_t (memcpy keeps it portable) */
        memcpy(&sec, &raw, sizeof(sec));
        *seconds = sec;
        *nanos = ns;
        return 1;
    }
    return 0;
}

size_t yep_msgpack_timestamp_encode(int64_t seconds, uint32_t nanos, unsigned char* out) {
    if (nanos == 0 && seconds >= 0 && seconds <= TS_SEC32_MAX) {
        ts_put32(out, (uint32_t)seconds);
        return 4;
    }
    if (seconds >= 0 && seconds <= TS_SEC64_MAX) {
        ts_put64(out, ((uint64_t)nanos << 34) | (uint64_t)seconds);
        return 8;
    }
    ts_put32(out, nanos);
    uint64_t raw;
    memcpy(&raw, &seconds, sizeof(raw));
    ts_put64(out + 4, raw);
    return 12;
}

int yep_msgpack_timestamp_minimal(const unsigned char* p, size_t len) {
    int64_t sec;
    uint32_t ns;
    if (!yep_msgpack_timestamp_decode(p, len, &sec, &ns)) {
        return 1; /* opaque: not a well-formed timestamp — nothing to judge */
    }
    unsigned char tmp[YEP_MP_TIMESTAMP_MAX_LEN];
    return yep_msgpack_timestamp_encode(sec, ns, tmp) == len;
}

YEPTRIS_API YeptrisStatus yeptris_msgpack_timestamp_parts(const unsigned char* payload, size_t len,
                                                          int64_t* seconds, uint32_t* nanos) {
    if (payload == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "msgpack timestamp: NULL payload");
        return YEPTRIS_ERROR_ARG;
    }
    int64_t sec = 0;
    uint32_t ns = 0;
    if (!yep_msgpack_timestamp_decode(payload, len, &sec, &ns)) {
        if (len == 8 || len == 12) {
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                          "msgpack timestamp: nanoseconds exceed 999999999");
        } else {
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                          "msgpack timestamp: payload length %zu is not 4, 8, or 12", len);
        }
        return YEPTRIS_ERROR_PARSE;
    }
    if (seconds != NULL) {
        *seconds = sec;
    }
    if (nanos != NULL) {
        *nanos = ns;
    }
    return YEPTRIS_OK;
}

YEPTRIS_API YeptrisStatus yeptris_msgpack_timestamp_encode(int64_t seconds, uint32_t nanos,
                                                           unsigned char* out, size_t cap,
                                                           size_t* written) {
    unsigned char buf[YEP_MP_TIMESTAMP_MAX_LEN];
    if (nanos > YEP_MP_TIMESTAMP_NANOS_MAX) {
        if (written != NULL) {
            *written = 0;
        }
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "msgpack timestamp: nanoseconds %u exceed 999999999", (unsigned)nanos);
        return YEPTRIS_ERROR_ARG;
    }
    size_t n = yep_msgpack_timestamp_encode(seconds, nanos, buf);
    if (out == NULL) { /* sizing query: nothing written, the need reported */
        if (written != NULL) {
            *written = n;
        }
        return YEPTRIS_OK;
    }
    if (cap < n) { /* too small: nothing written, the need reported for a retry */
        if (written != NULL) {
            *written = n;
        }
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "msgpack timestamp: output buffer too small (%zu needed, %zu given)", n, cap);
        return YEPTRIS_ERROR_ARG;
    }
    memcpy(out, buf, n);
    if (written != NULL) {
        *written = n;
    }
    return YEPTRIS_OK;
}
