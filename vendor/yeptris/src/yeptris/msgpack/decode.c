/* decode.c — MessagePack decode over the shared DOM (#1949).
 *
 * Bytes -> the same DOM JSON builds, one item per call (trailing bytes
 * are "too much data"; concatenated items walk through decode_sax's
 * consumed or yeptris_msgpack_decode_sequence). The walk is iterative —
 * the decoder's own frame stack hosts the nesting, so the C stack never
 * rides the input depth.
 *
 * Representation ledger (documented divergences from MessagePack's
 * model, pinned by test/unit/test_msgpack.cpp):
 * - uint64 values past INT64_MAX materialize as shortest-double FLOAT
 *   text (the number-kernel shape-2 contract; the width does not
 *   survive the DOM). Negative integers all fit int64.
 * - float32 widens to double; float64 stays; non-finite values render
 *   "NaN"/"Infinity"/"-Infinity"
 * - str and bin are indistinguishable post-DOM (tag-STR scalars,
 *   zero-copy spans); encode emits str for valid UTF-8, bin otherwise
 * - ext items map to the node's tag field as "ext:N" (N the signed
 *   8-bit type in decimal, outermost first) and the payload to the
 *   scalar bytes; the standard timestamp ext (-1) stays tag+bytes
 *   (never a typed node — code its payload with the public timestamp
 *   helpers). STRICT rejects a well-formed timestamp payload that is
 *   not in its shortest form (a 64-bit payload that fits 32, a 96-bit
 *   payload that fits 64); a malformed ext:-1 payload stays opaque
 *   bytes in both modes (the DOM contract)
 * - non-string map keys: STRICT rejects (string key required); lenient
 *   materializes diagnostic text for SCALAR keys — decimal integers,
 *   shortest floats, true/false/null, h'hex' for bin,
 *   ext(N):h'hex' for ext — while array/map keys reject in both modes
 * - duplicate keys: all pairs materialize (the JSON DOM path's rule —
 *   no deduplication; lookups see the first match)
 * - STRICT additionally rejects non-minimal widths: every integer,
 *   str, bin, array, map, and ext must use its shortest encoding
 *   (positive integers unsigned, negatives signed; fix* forms where
 *   they exist), and a well-formed timestamp ext payload must use its
 *   shortest timestamp form (#1999)
 *
 * The SAX sink is the public yeptris_msgpack_sax (struct layout shared
 * with the DOM sink); the DOM sink below is the default.
 */
#include "msgpack.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/msgpack.h>
#include <yeptris/resolve.h>

#include "../common/error.h"
#include "../doc.h"
#include "../emit/float/api.h"
#include "../encoding/encoding.h"
#include "../memory/allocator.h"

#define YEP_MP_MAX_ARG_BYTES 8

typedef struct {
    uint64_t rem;      /* items left; maps count 2*pairs */
    uint64_t consumed; /* items landed (the key/value parity) */
    uint8_t is_map;
} yep_mframe;

typedef struct {
    const unsigned char* p;
    size_t len;
    size_t i;
    int strict;
    YeptrisStatus status;
    const yeptris_msgpack_sax* s;
    yep_mframe frame[YEP_DOM_MAX_DEPTH];
    int depth;
} yep_mdec;

static void mp_fail(yep_mdec* c, yep_err_code code, const char* msg) {
    yep_error_set(yep_error_tls(), code, 0, 0, c->i, "%s at byte %zu", msg, c->i);
}

#define MP_REJECT(what)                                                                            \
    do {                                                                                           \
        mp_fail(c, YEP_ERR_UNEXPECTED, what);                                                      \
        c->status = YEPTRIS_ERROR_PARSE;                                                           \
        return 0;                                                                                  \
    } while (0)

/* Big-endian fixed-width argument (n = 1/2/4/8); 0 on truncation. */
static int mp_be(yep_mdec* c, size_t n, uint64_t* out) {
    if (c->len - c->i < n) {
        return 0;
    }
    uint64_t v = 0;
    for (size_t k = 0; k < n; k++) {
        v = (v << 8) | c->p[c->i + k];
    }
    c->i += n;
    *out = v;
    return 1;
}

static uint32_t mp_u64dec(uint64_t v, char* buf) {
    static const char PAIRS[] = "00010203040506070809"
                                "10111213141516171819"
                                "20212223242526272829"
                                "30313233343536373839"
                                "40414243444546474849"
                                "50515253545556575859"
                                "60616263646566676869"
                                "70717273747576777879"
                                "80818283848586878889"
                                "90919293949596979899";
    char tmp[20];
    uint32_t n = 0;
    while (v >= 100) {
        uint32_t r = (uint32_t)(v % 100u);
        v /= 100u;
        tmp[n++] = PAIRS[r * 2u + 1u];
        tmp[n++] = PAIRS[r * 2u];
    }
    if (v >= 10u) {
        tmp[n++] = PAIRS[v * 2u + 1u];
        tmp[n++] = PAIRS[v * 2u];
    } else {
        tmp[n++] = (char)('0' + (int)v);
    }
    for (uint32_t k = 0; k < n; k++) {
        buf[k] = tmp[n - 1u - k];
    }
    return n;
}

/* Rendered text (literals and diagnostics). */
static int mp_text_node(yep_mdec* c, const char* text, uint32_t n, uint8_t tag_id, int is_key) {
    if (!c->s->text(c->s->ctx, text, n, tag_id, is_key, NULL, 0)) {
        c->status = YEPTRIS_ERROR_MEMORY;
        return 0;
    }
    return 1;
}

static int mp_int_node(yep_mdec* c, int negative, uint64_t mag, int is_key) {
    if (!c->s->int_val(c->s->ctx, negative, mag, is_key, NULL, 0)) {
        c->status = YEPTRIS_ERROR_MEMORY;
        return 0;
    }
    return 1;
}

static int mp_float_node(yep_mdec* c, double dv, int is_key) {
    if (!c->s->float_val(c->s->ctx, dv, is_key, NULL, 0)) {
        c->status = YEPTRIS_ERROR_MEMORY;
        return 0;
    }
    return 1;
}

static int mp_span_node(yep_mdec* c, const unsigned char* p, uint32_t n, int is_bytes, int is_key,
                        const char* tag, uint32_t tag_len) {
    int ok = is_bytes ? c->s->bytes_val(c->s->ctx, p, n, 1, is_key, tag, tag_len)
                      : c->s->str_val(c->s->ctx, p, n, 1, is_key, tag, tag_len);
    if (!ok) {
        c->status = YEPTRIS_ERROR_MEMORY;
        return 0;
    }
    return 1;
}

static int mp_open(yep_mdec* c, int is_map, uint64_t cap) {
    if (c->depth >= YEP_DOM_MAX_DEPTH) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, c->i,
                      "MessagePack nesting exceeds the depth guard at byte %zu", c->i);
        c->status = YEPTRIS_ERROR_DEPTH;
        return 0;
    }
    if (!c->s->open(c->s->ctx, is_map, cap, NULL, 0)) {
        c->status = YEPTRIS_ERROR_MEMORY;
        return 0;
    }
    c->frame[c->depth].consumed = 0;
    c->depth++;
    return 1;
}

/* ---- lenient non-string map key diagnostics ------------------------- */

static int mp_key_diag_uint(yep_mdec* c, uint64_t v) {
    char buf[24];
    uint32_t n = mp_u64dec(v, buf);
    return mp_text_node(c, buf, n, 0, 1);
}

static int mp_key_diag_nint(yep_mdec* c, uint64_t mag) {
    char buf[24];
    buf[0] = '-';
    uint32_t n = 1 + mp_u64dec(mag, buf + 1);
    return mp_text_node(c, buf, n, 0, 1);
}

static int mp_key_diag_float(yep_mdec* c, double dv) {
    char buf[48];
    uint32_t n;
    if (dv != dv) {
        memcpy(buf, "NaN", 3);
        n = 3;
    } else if (dv > 1.7976931348623157e308) {
        memcpy(buf, "Infinity", 8);
        n = 8;
    } else if (dv < -1.7976931348623157e308) {
        memcpy(buf, "-Infinity", 9);
        n = 9;
    } else {
        n = (uint32_t)yep_d2s_shortest(dv, buf);
    }
    return mp_text_node(c, buf, n, 0, 1);
}

/* h'hex' with the CBOR diagnostic's fixed 48-byte window (the key text
 * truncates past what fits — lenient diagnostics are lossy by design) */
static int mp_key_diag_hex(yep_mdec* c, const unsigned char* p, uint64_t n, uint32_t prefix_len,
                           const char* prefix) {
    char buf[48];
    static const char hexd[] = "0123456789abcdef";
    uint32_t k = 0;
    for (; k < prefix_len && k + 2 < sizeof(buf); k++) {
        buf[k] = prefix[k];
    }
    uint32_t out = k;
    if (out + 2 < sizeof(buf)) {
        buf[out++] = 'h';
        buf[out++] = '\'';
        for (uint64_t j = 0; j < n && out + 2 < sizeof(buf); j++) {
            uint8_t b = p[j];
            buf[out++] = hexd[b >> 4];
            buf[out++] = hexd[b & 15];
        }
        buf[out++] = '\'';
    }
    return mp_text_node(c, buf, out, 0, 1);
}

static int mp_key_diag_ext(yep_mdec* c, int8_t type, const unsigned char* p, uint64_t n) {
    char prefix[32];
    memcpy(prefix, "ext(", 4);
    uint32_t pl = 4;
    if (type < 0) {
        prefix[pl++] = '-';
        pl += mp_u64dec((uint64_t)(-(int)type), prefix + pl);
    } else {
        pl += mp_u64dec((uint64_t)type, prefix + pl);
    }
    prefix[pl++] = ')';
    prefix[pl++] = ':';
    return mp_key_diag_hex(c, p, n, pl, prefix);
}

/* ---- items ---------------------------------------------------------- */

/* A str/bin span: UTF-8 validates text chunks; lenient binary keys
 * materialize as diagnostics, strict keys were gated at the item head. */
static int mp_string_item(yep_mdec* c, int is_bytes, size_t n, int is_key) {
    if (n > c->len - c->i) {
        MP_REJECT("truncated string");
    }
    if (!is_bytes && !yep_utf8_span_ok(c->p + c->i, n, c->p + c->len)) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, c->i,
                      "ill-formed UTF-8 in str at byte %zu", c->i);
        c->status = YEPTRIS_ERROR_ENCODING;
        return 0;
    }
    if (is_key && is_bytes) {
        int ok = mp_key_diag_hex(c, c->p + c->i, (uint64_t)n, 0, NULL);
        c->i += n;
        return ok;
    }
    int ok = mp_span_node(c, c->p + c->i, (uint32_t)n, is_bytes, is_key, NULL, 0);
    c->i += n;
    return ok;
}

/* An ext item (type byte then payload): "ext:N" tag on bytes_val. */
static int mp_ext_item(yep_mdec* c, size_t n, int is_key) {
    if (c->len - c->i < 1) {
        MP_REJECT("truncated ext type");
    }
    int8_t type = (int8_t)c->p[c->i++];
    if (n > c->len - c->i) {
        MP_REJECT("truncated ext payload");
    }
    /* the timestamp extension (#1999): a well-formed payload must be in
     * its shortest form under STRICT; malformed payloads stay opaque */
    if (c->strict && type == -1 && !yep_msgpack_timestamp_minimal(c->p + c->i, (size_t)n)) {
        MP_REJECT("non-minimal timestamp ext");
    }
    if (is_key) {
        int ok = mp_key_diag_ext(c, type, c->p + c->i, (uint64_t)n);
        c->i += n;
        return ok;
    }
    char tagbuf[24];
    memcpy(tagbuf, "ext:", 4);
    uint32_t tl = 4;
    if (type < 0) {
        tagbuf[tl++] = '-';
        tl += mp_u64dec((uint64_t)(-(int)type), tagbuf + tl);
    } else {
        tl += mp_u64dec((uint64_t)type, tagbuf + tl);
    }
    int ok = mp_span_node(c, c->p + c->i, (uint32_t)n, 1, 0, tagbuf, tl);
    c->i += n;
    return ok;
}

/* Decodes ONE item: scalar creates+places the node, container opens and
 * pushes a frame. Returns 1 item consumed/started, 0 failure. */
static int mp_item(yep_mdec* c) {
    if (c->i >= c->len) {
        MP_REJECT("truncated item");
    }
    uint8_t b = c->p[c->i++];
    int key_slot = 0;
    if (c->depth > 0 && c->frame[c->depth - 1].is_map && c->frame[c->depth - 1].consumed % 2 == 0) {
        key_slot = 1;
    }
    if (key_slot && c->strict) {
        /* strict keys are text strings only (fixstr / str8 / str16 / str32) */
        int is_str = (b >= 0xa0 && b <= 0xbf) || b == 0xd9 || b == 0xda || b == 0xdb;
        if (!is_str) {
            MP_REJECT("string key required");
        }
    }

    if (b <= 0x7f) { /* positive fixint */
        if (key_slot) {
            return mp_key_diag_uint(c, b) ? 1 : 0;
        }
        return mp_int_node(c, 0, b, 0) ? 1 : 0;
    }
    if (b >= 0xe0) { /* negative fixint */
        uint64_t mag = (uint64_t)(0x100u - (unsigned)b);
        if (key_slot) {
            return mp_key_diag_nint(c, mag) ? 1 : 0;
        }
        return mp_int_node(c, 1, mag, 0) ? 1 : 0;
    }
    if (b >= 0x80 && b <= 0x8f) { /* fixmap */
        uint64_t pairs = b & 0x0f;
        if (key_slot) {
            MP_REJECT("structure as map key");
        }
        if (pairs * 2 > c->len - c->i) {
            MP_REJECT("map overruns the input");
        }
        if (!mp_open(c, 1, pairs * 2)) {
            return 0;
        }
        c->frame[c->depth - 1].rem = pairs * 2;
        c->frame[c->depth - 1].is_map = 1;
        return 1;
    }
    if (b >= 0x90 && b <= 0x9f) { /* fixarray */
        uint64_t n = b & 0x0f;
        if (key_slot) {
            MP_REJECT("structure as map key");
        }
        if (n > c->len - c->i) {
            MP_REJECT("array overruns the input");
        }
        if (!mp_open(c, 0, n)) {
            return 0;
        }
        c->frame[c->depth - 1].rem = n;
        c->frame[c->depth - 1].is_map = 0;
        return 1;
    }
    if (b >= 0xa0 && b <= 0xbf) { /* fixstr */
        return mp_string_item(c, 0, b & 0x1f, key_slot);
    }

    /* 0xc0..0xdf: the typed heads */
    switch (b) {
    case 0xc0: /* nil */
        if (key_slot) {
            return mp_text_node(c, "null", 4, 0, 1) ? 1 : 0;
        }
        return mp_text_node(c, "null", 4, YEPTRIS_TAG_NULL, 0) ? 1 : 0;
    case 0xc1:
        MP_REJECT("reserved byte 0xc1");
    case 0xc2: /* false */
        if (key_slot) {
            return mp_text_node(c, "false", 5, 0, 1) ? 1 : 0;
        }
        return mp_text_node(c, "false", 5, YEPTRIS_TAG_BOOL, 0) ? 1 : 0;
    case 0xc3: /* true */
        if (key_slot) {
            return mp_text_node(c, "true", 4, 0, 1) ? 1 : 0;
        }
        return mp_text_node(c, "true", 4, YEPTRIS_TAG_BOOL, 0) ? 1 : 0;
    case 0xc4:
    case 0xc5:
    case 0xc6: { /* bin 8/16/32 */
        uint64_t n = 0;
        size_t w = b == 0xc4 ? 1 : b == 0xc5 ? 2 : 4;
        if (!mp_be(c, w, &n)) {
            MP_REJECT("truncated bin length");
        }
        if (c->strict && w > 1 && n <= (w == 2 ? 0xffu : 0xffffu)) {
            MP_REJECT("non-minimal bin length");
        }
        return mp_string_item(c, 1, (size_t)n, key_slot);
    }
    case 0xc7:
    case 0xc8:
    case 0xc9: { /* ext 8/16/32 */
        uint64_t n = 0;
        size_t w = b == 0xc7 ? 1 : b == 0xc8 ? 2 : 4;
        if (!mp_be(c, w, &n)) {
            MP_REJECT("truncated ext length");
        }
        if (c->strict) {
            if (w > 1 && n <= (w == 2 ? 0xffu : 0xffffu)) {
                MP_REJECT("non-minimal ext length");
            }
            if (n == 1 || n == 2 || n == 4 || n == 8 || n == 16) {
                MP_REJECT("non-minimal ext encoding"); /* fixextN exists */
            }
        }
        return mp_ext_item(c, (size_t)n, key_slot);
    }
    case 0xca: { /* float 32 */
        uint64_t w = 0;
        if (!mp_be(c, 4, &w)) {
            MP_REJECT("truncated float32");
        }
        uint32_t bits = (uint32_t)w;
        float f;
        memcpy(&f, &bits, sizeof(f));
        if (key_slot) {
            return mp_key_diag_float(c, (double)f) ? 1 : 0;
        }
        return mp_float_node(c, (double)f, 0) ? 1 : 0;
    }
    case 0xcb: { /* float 64 */
        uint64_t w = 0;
        if (!mp_be(c, 8, &w)) {
            MP_REJECT("truncated float64");
        }
        double dv;
        memcpy(&dv, &w, sizeof(dv));
        if (key_slot) {
            return mp_key_diag_float(c, dv) ? 1 : 0;
        }
        return mp_float_node(c, dv, 0) ? 1 : 0;
    }
    case 0xcc: { /* uint 8 */
        uint64_t v = 0;
        if (!mp_be(c, 1, &v)) {
            MP_REJECT("truncated uint8");
        }
        if (c->strict && v <= 0x7f) {
            MP_REJECT("non-minimal integer encoding");
        }
        if (key_slot) {
            return mp_key_diag_uint(c, v) ? 1 : 0;
        }
        return mp_int_node(c, 0, v, 0) ? 1 : 0;
    }
    case 0xcd: { /* uint 16 */
        uint64_t v = 0;
        if (!mp_be(c, 2, &v)) {
            MP_REJECT("truncated uint16");
        }
        if (c->strict && v <= 0xff) {
            MP_REJECT("non-minimal integer encoding");
        }
        if (key_slot) {
            return mp_key_diag_uint(c, v) ? 1 : 0;
        }
        return mp_int_node(c, 0, v, 0) ? 1 : 0;
    }
    case 0xce: { /* uint 32 */
        uint64_t v = 0;
        if (!mp_be(c, 4, &v)) {
            MP_REJECT("truncated uint32");
        }
        if (c->strict && v <= 0xffff) {
            MP_REJECT("non-minimal integer encoding");
        }
        if (key_slot) {
            return mp_key_diag_uint(c, v) ? 1 : 0;
        }
        return mp_int_node(c, 0, v, 0) ? 1 : 0;
    }
    case 0xcf: { /* uint 64 */
        uint64_t v = 0;
        if (!mp_be(c, 8, &v)) {
            MP_REJECT("truncated uint64");
        }
        if (c->strict && v <= 0xffffffffull) {
            MP_REJECT("non-minimal integer encoding");
        }
        if (v <= (uint64_t)INT64_MAX) {
            if (key_slot) {
                return mp_key_diag_uint(c, v) ? 1 : 0;
            }
            return mp_int_node(c, 0, v, 0) ? 1 : 0;
        }
        /* past int64: shortest-double FLOAT text (the shape-2 contract) */
        if (key_slot) {
            return mp_key_diag_float(c, (double)v) ? 1 : 0;
        }
        return mp_float_node(c, (double)v, 0) ? 1 : 0;
    }
    case 0xd0:
    case 0xd1:
    case 0xd2:
    case 0xd3: { /* int 8/16/32/64 */
        uint64_t w = 0;
        size_t nb = b == 0xd0 ? 1 : b == 0xd1 ? 2 : b == 0xd2 ? 4 : 8;
        if (!mp_be(c, nb, &w)) {
            MP_REJECT("truncated int");
        }
        int64_t iv;
        if (nb == 1) {
            iv = (int8_t)(uint8_t)w;
            if (c->strict && iv >= -32) {
                MP_REJECT("non-minimal integer encoding");
            }
        } else if (nb == 2) {
            iv = (int16_t)(uint16_t)w;
            if (c->strict && iv >= -128) {
                MP_REJECT("non-minimal integer encoding");
            }
        } else if (nb == 4) {
            iv = (int32_t)(uint32_t)w;
            if (c->strict && iv >= -32768) {
                MP_REJECT("non-minimal integer encoding");
            }
        } else {
            iv = (int64_t)w;
            if (c->strict && iv >= -2147483648ll) {
                MP_REJECT("non-minimal integer encoding");
            }
        }
        if (iv < 0) {
            uint64_t mag = (uint64_t)0 - (uint64_t)iv;
            if (key_slot) {
                return mp_key_diag_nint(c, mag) ? 1 : 0;
            }
            return mp_int_node(c, 1, mag, 0) ? 1 : 0;
        }
        if (key_slot) {
            return mp_key_diag_uint(c, (uint64_t)iv) ? 1 : 0;
        }
        return mp_int_node(c, 0, (uint64_t)iv, 0) ? 1 : 0;
    }
    case 0xd4:
    case 0xd5:
    case 0xd6:
    case 0xd7:
    case 0xd8: { /* fixext 1/2/4/8/16 */
        static const size_t lens[5] = {1, 2, 4, 8, 16};
        return mp_ext_item(c, lens[b - 0xd4], key_slot);
    }
    case 0xd9:
    case 0xda:
    case 0xdb: { /* str 8/16/32 */
        uint64_t n = 0;
        size_t w = b == 0xd9 ? 1 : b == 0xda ? 2 : 4;
        if (!mp_be(c, w, &n)) {
            MP_REJECT("truncated str length");
        }
        if (c->strict) {
            if ((w == 1 && n <= 31) || (w == 2 && n <= 0xff) || (w == 4 && n <= 0xffff)) {
                MP_REJECT("non-minimal str length");
            }
        }
        return mp_string_item(c, 0, (size_t)n, key_slot);
    }
    case 0xdc:
    case 0xdd: { /* array 16/32 */
        uint64_t n = 0;
        size_t w = b == 0xdc ? 2 : 4;
        if (!mp_be(c, w, &n)) {
            MP_REJECT("truncated array length");
        }
        if (c->strict && ((w == 2 && n <= 15) || (w == 4 && n <= 0xffff))) {
            MP_REJECT("non-minimal array length");
        }
        if (key_slot) {
            MP_REJECT("structure as map key");
        }
        if (n > c->len - c->i) {
            MP_REJECT("array overruns the input");
        }
        if (!mp_open(c, 0, n)) {
            return 0;
        }
        c->frame[c->depth - 1].rem = n;
        c->frame[c->depth - 1].is_map = 0;
        return 1;
    }
    case 0xde:
    case 0xdf: { /* map 16/32 */
        uint64_t n = 0;
        size_t w = b == 0xde ? 2 : 4;
        if (!mp_be(c, w, &n)) {
            MP_REJECT("truncated map length");
        }
        if (c->strict && ((w == 2 && n <= 15) || (w == 4 && n <= 0xffff))) {
            MP_REJECT("non-minimal map length");
        }
        if (key_slot) {
            MP_REJECT("structure as map key");
        }
        if (n > (c->len - c->i) / 2) {
            MP_REJECT("map overruns the input");
        }
        if (!mp_open(c, 1, n * 2)) {
            return 0;
        }
        c->frame[c->depth - 1].rem = n * 2;
        c->frame[c->depth - 1].is_map = 1;
        return 1;
    }
    default:
        MP_REJECT("reserved byte");
    }
}

/* ---- the DOM sink --------------------------------------------------- */

static int dom_sink_text(void* dp, const char* s, uint32_t n, uint8_t tag_id, int is_key,
                         const char* tag, uint32_t tag_len) {
    yep_dom* d = dp;
    (void)is_key;
    yep_view tag_v;
    const yep_view* tagp = NULL;
    if (tag != NULL) {
        char* dst = yep_dom_str_tail(d, tag_len);
        if (dst == NULL) {
            return 0;
        }
        memcpy(dst, tag, tag_len);
        yep_sview piece = yep_dom_str_commit(d, tag_len);
        tag_v.p = d->str + (piece.off & YEP_SV_OFF);
        tag_v.len = tag_len;
        tagp = &tag_v;
    }
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, tagp, NULL, 0, YEP_STYLE_PLAIN, 1, 0);
    if (id == UINT32_MAX) {
        return 0;
    }
    yep_dnode* node = &d->nodes[id];
    char* dst = yep_dom_str_tail(d, n);
    if (dst == NULL) {
        return 0;
    }
    if (n > 0) {
        memcpy(dst, s, n);
    }
    node->value = yep_dom_str_commit(d, n);
    node->tag_id = tag_id;
    return dom_place(d, id) == 0;
}

static int dom_sink_span(void* dp, const unsigned char* p, uint32_t n, int borrowed, int is_key,
                         const char* tag, uint32_t tag_len) {
    yep_dom* d = dp;
    (void)is_key;
    yep_view tag_v;
    const yep_view* tagp = NULL;
    if (tag != NULL) {
        char* dst = yep_dom_str_tail(d, tag_len);
        if (dst == NULL) {
            return 0;
        }
        memcpy(dst, tag, tag_len);
        yep_sview piece = yep_dom_str_commit(d, tag_len);
        tag_v.p = d->str + (piece.off & YEP_SV_OFF);
        tag_v.len = tag_len;
        tagp = &tag_v;
    }
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, tagp, NULL, 0, YEP_STYLE_DOUBLE_QUOTED, 0, 0);
    if (id == UINT32_MAX) {
        return 0;
    }
    yep_dnode* node = &d->nodes[id];
    if (borrowed) {
        node->value.off = (uint32_t)((const char*)p - d->input_base);
        node->value.len = n;
    } else if (n > 0) {
        char* dst = yep_dom_str_tail(d, n);
        if (dst == NULL) {
            return 0;
        }
        memcpy(dst, p, n);
        node->value = yep_dom_str_commit(d, n);
    }
    return dom_place(d, id) == 0;
}

static int dom_sink_open(void* dp, int is_map, uint64_t cap, const char* tag, uint32_t tag_len) {
    yep_dom* d = dp;
    (void)cap;
    yep_view tag_v;
    const yep_view* tagp = NULL;
    if (tag != NULL) {
        char* dst = yep_dom_str_tail(d, tag_len);
        if (dst == NULL) {
            return 0;
        }
        memcpy(dst, tag, tag_len);
        yep_sview piece = yep_dom_str_commit(d, tag_len);
        tag_v.p = d->str + (piece.off & YEP_SV_OFF);
        tag_v.len = tag_len;
        tagp = &tag_v;
    }
    uint32_t id =
        dom_open_node(d, is_map ? YEP_DOM_MAPPING : YEP_DOM_SEQUENCE, tagp, NULL, 0, 0, 0, 1);
    if (id == UINT32_MAX) {
        return 0;
    }
    if (dom_place(d, id) != 0) {
        return 0;
    }
    d->map_pending_key[d->depth] = 0;
    d->stack[d->depth++] = id;
    return 1;
}

static int dom_sink_close(void* dp, int is_map) {
    yep_dom* d = dp;
    (void)is_map;
    d->depth--;
    return 1;
}

static int dom_sink_int(void* dp, int negative, uint64_t mag, int is_key, const char* tag,
                        uint32_t tag_len) {
    (void)is_key;
    yep_dom* d = dp;
    yep_view tag_v;
    const yep_view* tagp = NULL;
    if (tag != NULL) {
        char* tdst = yep_dom_str_tail(d, tag_len);
        if (tdst == NULL) {
            return 0;
        }
        memcpy(tdst, tag, tag_len);
        yep_sview piece = yep_dom_str_commit(d, tag_len);
        tag_v.p = d->str + (piece.off & YEP_SV_OFF);
        tag_v.len = tag_len;
        tagp = &tag_v;
    }
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, tagp, NULL, 0, YEP_STYLE_PLAIN, 1, 0);
    if (id == UINT32_MAX) {
        return 0;
    }
    yep_dnode* node = &d->nodes[id];
    char* dst = yep_dom_str_tail(d, 21); /* '-' plus twenty digits */
    if (dst == NULL) {
        return 0;
    }
    uint32_t n = 0;
    if (negative) {
        dst[n++] = '-';
    }
    n += mp_u64dec(mag, dst + n);
    node->value = yep_dom_str_commit(d, n);
    node->tag_id = YEPTRIS_TAG_INT;
    return dom_place(d, id) == 0;
}

static int dom_sink_float(void* dp, double dv, int is_key, const char* tag, uint32_t tag_len) {
    char buf[48];
    (void)is_key;
    uint32_t n;
    if (dv != dv) {
        memcpy(buf, "NaN", 3);
        n = 3;
    } else if (dv > 1.7976931348623157e308) {
        memcpy(buf, "Infinity", 8);
        n = 8;
    } else if (dv < -1.7976931348623157e308) {
        memcpy(buf, "-Infinity", 9);
        n = 9;
    } else {
        n = (uint32_t)yep_d2s_shortest(dv, buf);
    }
    return dom_sink_text(dp, buf, n, YEPTRIS_TAG_FLOAT, is_key, tag, tag_len);
}

static const yeptris_msgpack_sax yep_msgpack_dom_sink_impl = {
    NULL,          dom_sink_text, dom_sink_int,  dom_sink_float,
    dom_sink_span, dom_sink_span, dom_sink_open, dom_sink_close,
};

/* The generic engine: the grammar driving `sink`. Same reject/
 * encoding/depth semantics as the DOM entry. */
static int yep_msgpack_decode_gen(const unsigned char* p, size_t len, int strict, size_t* consumed,
                                  const yeptris_msgpack_sax* sink) {
    yep_mdec c;
    /* field init, not memset: the struct carries the 1000-deep frame
     * stack (~24 KB) and every slot is written by mp_open before it is
     * read, so the stack itself needs no zero-init. */
    c.p = p;
    c.len = len;
    c.i = 0;
    c.strict = strict;
    c.status = YEPTRIS_OK;
    c.s = sink;
    c.depth = 0;
    int done_top = 0;
    int rc;
    for (;;) {
        if (c.depth == 0) {
            if (done_top) {
                if (c.i != len && consumed == NULL) {
                    mp_fail(&c, YEP_ERR_UNEXPECTED, "trailing bytes after the item");
                    rc = YEPTRIS_ERROR_PARSE;
                    goto done;
                }
                if (consumed != NULL) {
                    *consumed = c.i;
                }
                rc = YEPTRIS_OK;
                goto done;
            }
            if (mp_item(&c) == 0) {
                rc = (int)c.status;
                goto done;
            }
            done_top = 1;
            continue;
        }
        yep_mframe* fr = &c.frame[c.depth - 1];
        if (fr->rem == 0) {
            if (!c.s->close(c.s->ctx, fr->is_map)) {
                rc = YEPTRIS_ERROR_MEMORY;
                goto done;
            }
            c.depth--;
            continue;
        }
        size_t parent = (size_t)(c.depth - 1);
        if (mp_item(&c) == 0) {
            rc = (int)c.status;
            goto done;
        }
        c.frame[parent].consumed++;
        c.frame[parent].rem--;
    }
done:
    return rc;
}

static int yep_msgpack_decode_dom_sink(void* dp, const unsigned char* p, size_t len, int strict,
                                       size_t* consumed) {
    yeptris_msgpack_sax s = yep_msgpack_dom_sink_impl;
    s.ctx = dp;
    return yep_msgpack_decode_gen(p, len, strict, consumed, &s);
}

int yep_msgpack_decode_dom(yep_dom* d, const unsigned char* p, size_t len, int strict,
                           size_t* consumed) {
    return yep_msgpack_decode_dom_sink(d, p, len, strict, consumed);
}

static YeptrisDocument mp_wrap(yep_dom* dom, const void* buf, const yep_allocator* sys) {
    yeptris_document* d = yep_alloc(sys, sizeof(yeptris_document));
    if (d == NULL) {
        yep_dom_destroy(dom);
        return NULL;
    }
    yep_lazy_mutex_init(&d->lazy_mu);
    d->dom = dom;
    d->sys = sys;
    d->schema = YEPTRIS_SCHEMA_12_CORE;
    d->transcoded = NULL;
    d->transcoded_len = 0;
    d->input = (const char*)buf;
    d->finish_pool = NULL;
    d->lazy_tape = NULL; /* field-by-field ctor: no garbage for free */
    d->lazy_kind = 0;
    d->lazy_input_ascii = 0; /* MessagePack doms keep the gates armed */
    return (YeptrisDocument)d;
}

YEPTRIS_API size_t yeptris_msgpack_decode_sequence(const void* buf, size_t len, uint32_t opts,
                                                   yeptris_msgpack_item_cb cb, void* ctx,
                                                   YeptrisStatus* status) {
    if ((buf == NULL && len != 0) || cb == NULL || (opts & ~YEPTRIS_MSGPACK_STRICT) != 0) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return 0;
    }
    int strict = (opts & YEPTRIS_MSGPACK_STRICT) != 0;
    const yep_allocator* sys = yep_system_allocator();
    const unsigned char* p = (const unsigned char*)buf;
    size_t i = 0;
    size_t count = 0;
    for (;;) {
        if (i >= len) {
            if (status != NULL) {
                *status = YEPTRIS_OK; /* an empty stream is valid */
            }
            return count;
        }
        yep_dom* dom = yep_dom_create(sys);
        if (dom == NULL) {
            if (status != NULL) {
                *status = YEPTRIS_ERROR_MEMORY;
            }
            return count;
        }
        dom->input_base = (const char*)(p + i); /* item-relative borrows */
        dom->input_len = len - i;
        size_t used = 0;
        YeptrisStatus st =
            (YeptrisStatus)yep_msgpack_decode_dom(dom, p + i, len - i, strict, &used);
        if (st != YEPTRIS_OK) {
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, i,
                          "MessagePack sequence item %zu at byte %zu is not well-formed", count, i);
            yep_dom_destroy(dom);
            if (status != NULL) {
                *status = st == YEPTRIS_ERROR_MEMORY ? st : YEPTRIS_ERROR_PARSE;
            }
            return count;
        }
        YeptrisDocument doc = mp_wrap(dom, p + i, sys);
        if (doc == NULL) {
            if (status != NULL) {
                *status = YEPTRIS_ERROR_MEMORY;
            }
            return count;
        }
        if (cb(ctx, doc, count) != 0) { /* the callback owns each item;
                                           nonzero aborts the iteration */
            if (status != NULL) {
                *status = YEPTRIS_OK;
            }
            return count;
        }
        i += used;
        count++;
    }
}

YEPTRIS_API YeptrisDocument yeptris_msgpack_decode(const void* buf, size_t len, uint32_t opts,
                                                   YeptrisStatus* status) {
    if ((buf == NULL && len != 0) || (opts & ~YEPTRIS_MSGPACK_STRICT) != 0) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    const yep_allocator* sys = yep_system_allocator();
    yep_dom* dom = yep_dom_create(sys);
    if (dom == NULL) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    dom->input_base = (const char*)buf;
    dom->input_len = len;
    /* Pre-size the node array from the input: MessagePack runs ~0.16
     * nodes per byte on mixed data; len/4 + 64 is a comfortable bound
     * (doubling still carries documents that outrun the estimate). */
    if (len >= 512u) {
        (void)dom_reserve_total(dom, (uint32_t)(len / 4u + 64u));
        yep_dom_reserve(dom, 0, (uint32_t)(len / 16u + 256u));
    }
    YeptrisStatus st = (YeptrisStatus)yep_msgpack_decode_dom(
        dom, (const unsigned char*)buf, len, (opts & YEPTRIS_MSGPACK_STRICT) != 0, NULL);
    if (st != YEPTRIS_OK) {
        yep_dom_destroy(dom);
        if (status != NULL) {
            *status = st;
        }
        return NULL;
    }
    YeptrisDocument doc = mp_wrap(dom, buf, sys);
    if (doc == NULL) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    if (status != NULL) {
        *status = YEPTRIS_OK;
    }
    return doc;
}

YEPTRIS_API YeptrisStatus yeptris_msgpack_decode_sax(const void* buf, size_t len, uint32_t opts,
                                                     const yeptris_msgpack_sax* sax,
                                                     size_t* consumed, YeptrisStatus* status) {
    if ((buf == NULL && len != 0) || sax == NULL || (opts & ~YEPTRIS_MSGPACK_STRICT) != 0 ||
        sax->text == NULL || sax->int_val == NULL || sax->float_val == NULL ||
        sax->str_val == NULL || sax->bytes_val == NULL || sax->open == NULL || sax->close == NULL) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return YEPTRIS_ERROR_ARG;
    }
    YeptrisStatus st = (YeptrisStatus)yep_msgpack_decode_gen(
        (const unsigned char*)buf, len, (opts & YEPTRIS_MSGPACK_STRICT) != 0, consumed, sax);
    if (status != NULL) {
        *status = st;
    }
    return st;
}
