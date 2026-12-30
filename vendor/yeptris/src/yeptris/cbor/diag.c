/* diag.c — CBOR (RFC 8949 s8) diagnostic notation emitter
 * (yeptris_cbor_diag / yeptris_cbor_diag_into, #1998).
 *
 * ONE item, well-formedness first: the walk reads the same heads and
 * applies the same rejects as decode.c (reserved additional
 * information, truncation, indefinite-chunk rules, text UTF-8, the
 * depth guard, trailing bytes) but builds no DOM — a byte-level
 * renderer, so every well-formed data item renders: map keys may be
 * containers and duplicate keys are all shown (the DOM decode face's
 * key/duplicate ledger is a DOM limitation, not a CBOR one). Depth
 * counts containers and tags alike; decode's 64-link DOM tagbuf cap is
 * not applied because no DOM tag chain is built.
 *
 * Surface ledger (pinned by test/unit/test_cbor_diag.cpp):
 * - integers: full unsigned/negative range in decimal (mt 1 renders
 *   -1-arg, so 0x3bffffffffffffffff is -18446744073709551616)
 * - floats: the value through the shared shortest-round-trip printer
 *   (yep_d2s_shortest: two-digit exponents, ".0" on integral values);
 *   NaN / Infinity / -Infinity for the non-finite values; the wire
 *   width (half/single/double) is not indicated — s8.1's encoding
 *   indicators are optional and not emitted
 * - byte strings: h'<lowercase hex>'; text strings: JSON escapes with
 *   printable non-ASCII emitted as UTF-8 (YEPTRIS_CBOR_DIAG_ASCII
 *   selects the ASCII-only \uXXXX / surrogate-pair form)
 * - indefinite lengths: [_ ...], {_ ...}, the chunk form
 *   (_ h'..', h'..') / (_ "..", ".."), and ''_ / ""_ for the
 *   zero-chunk indefinite strings (s8.1's reserved spellings)
 * - tags: N(content), chains nested N(M(content))
 * - simple values: false / true / null / undefined / simple(N)
 *
 * Two passes share one walk: a counting pass (buf == NULL) then a
 * write pass into an exact-size buffer — no growth, no second walk
 * code path.
 */

#include "cbor.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/cbor.h>

#include "../common/error.h"
#include "../emit/float/api.h"
#include "../encoding/encoding.h"
#include "encode_priv.h"

/* ---- the text sink: count, or write into an exact-cap buffer ------- */

typedef struct {
    char* buf;  /* NULL: count only */
    size_t cap; /* bytes writable in buf */
    size_t len; /* bytes produced so far */
} cdiag_out;

static void dw_bytes(cdiag_out* w, const char* s, size_t n) {
    if (w->buf != NULL && w->len + n <= w->cap) {
        memcpy(w->buf + w->len, s, n);
    }
    w->len += n;
}

static void dw_ch(cdiag_out* w, char ch) {
    if (w->buf != NULL && w->len < w->cap) {
        w->buf[w->len] = ch;
    }
    w->len++;
}

static void dw_lit(cdiag_out* w, const char* s) {
    dw_bytes(w, s, strlen(s));
}

static uint32_t diag_u64dec(uint64_t v, char* buf) {
    char tmp[20];
    uint32_t n = 0;
    do {
        tmp[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v != 0);
    for (uint32_t k = 0; k < n; k++) {
        buf[k] = tmp[n - 1u - k];
    }
    return n;
}

/* ---- the walk ------------------------------------------------------- */

typedef struct {
    const unsigned char* p;
    size_t len;
    size_t i;
    uint32_t opts;
    YeptrisStatus status;
    cdiag_out* w;
    int depth;
} cdiag;

static int diag_err(cdiag* c, YeptrisStatus st, size_t at, const char* msg) {
    c->status = st;
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, at, "%s at byte %zu", msg, at);
    return 0;
}

static int diag_item(cdiag* c);

/* The head's argument (decode.c's cbor_arg contract: ai 0-23 inline,
 * 24-27 a 1/2/4/8-byte big-endian value, 28-30 reserved — never
 * well-formed; ai 31 is the caller's). */
static int diag_arg(cdiag* c, uint8_t ai, size_t at, uint64_t* val) {
    static const uint8_t nbytes[4] = {1, 2, 4, 8};
    if (ai >= 28) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, at, "reserved additional information (28-30)");
    }
    uint64_t v = ai;
    if (ai >= 24) {
        size_t n = nbytes[ai - 24];
        if (c->len - c->i < n) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated head");
        }
        v = 0;
        for (size_t k = 0; k < n; k++) {
            v = (v << 8) | c->p[c->i + k];
        }
        c->i += n;
    }
    *val = v;
    return 1;
}

static void diag_hex4(cdiag_out* w, uint32_t v) {
    static const char H[] = "0123456789abcdef";
    char buf[6];
    buf[0] = '\\';
    buf[1] = 'u';
    buf[2] = H[(v >> 12) & 15u];
    buf[3] = H[(v >> 8) & 15u];
    buf[4] = H[(v >> 4) & 15u];
    buf[5] = H[v & 15u];
    dw_bytes(w, buf, 6);
}

/* JSON string escapes over a UTF-8-validated span. Non-ASCII bytes
 * pass through verbatim unless YEPTRIS_CBOR_DIAG_ASCII asks for the
 * \uXXXX form (surrogate pairs past the BMP). */
static void diag_text_escape(cdiag* c, const unsigned char* s, size_t n) {
    cdiag_out* w = c->w;
    int ascii = (c->opts & YEPTRIS_CBOR_DIAG_ASCII) != 0;
    size_t k = 0;
    while (k < n) {
        unsigned char b = s[k];
        switch (b) {
        case '"':
            dw_lit(w, "\\\"");
            k++;
            continue;
        case '\\':
            dw_lit(w, "\\\\");
            k++;
            continue;
        case 0x08:
            dw_lit(w, "\\b");
            k++;
            continue;
        case 0x0c:
            dw_lit(w, "\\f");
            k++;
            continue;
        case 0x0a:
            dw_lit(w, "\\n");
            k++;
            continue;
        case 0x0d:
            dw_lit(w, "\\r");
            k++;
            continue;
        case 0x09:
            dw_lit(w, "\\t");
            k++;
            continue;
        default:
            break;
        }
        if (b < 0x20u) {
            diag_hex4(w, (uint32_t)b); /* \u00xx */
            k++;
            continue;
        }
        if (b < 0x80u || !ascii) {
            dw_ch(w, (char)b);
            k++;
            continue;
        }
        /* ASCII-only mode: the span was validated UTF-8, so the lead
         * byte's length form is exact and the continuation bytes exist */
        uint32_t cp = 0;
        size_t adv = 1;
        if ((b & 0xe0u) == 0xc0u) {
            cp = (uint32_t)(b & 0x1fu);
            adv = 2;
        } else if ((b & 0xf0u) == 0xe0u) {
            cp = (uint32_t)(b & 0x0fu);
            adv = 3;
        } else {
            cp = (uint32_t)(b & 0x07u);
            adv = 4;
        }
        for (size_t j = 1; j < adv; j++) {
            cp = (cp << 6) | (uint32_t)(s[k + j] & 0x3fu);
        }
        if (cp >= 0x10000u) {
            uint32_t u = cp - 0x10000u;
            diag_hex4(w, 0xd800u + (u >> 10));
            diag_hex4(w, 0xdc00u + (u & 0x3ffu));
        } else {
            diag_hex4(w, cp);
        }
        k += adv;
    }
}

static void diag_hex_span(cdiag_out* w, const unsigned char* s, size_t n) {
    static const char H[] = "0123456789abcdef";
    dw_lit(w, "h'");
    for (size_t k = 0; k < n; k++) {
        dw_ch(w, H[s[k] >> 4]);
        dw_ch(w, H[s[k] & 15u]);
    }
    dw_ch(w, '\'');
}

static void diag_float_emit(cdiag* c, double dv) {
    char buf[32];
    size_t n;
    if (dv != dv) {
        memcpy(buf, "NaN", 3);
        n = 3;
    } else if (dv == (double)INFINITY) {
        memcpy(buf, "Infinity", 8);
        n = 8;
    } else if (dv == -(double)INFINITY) {
        memcpy(buf, "-Infinity", 9);
        n = 9;
    } else {
        int k = yep_d2s_shortest(dv, buf);
        if (k <= 0) { /* unreachable for a finite double; never emit nothing */
            memcpy(buf, "0.0", 3);
            k = 3;
        }
        n = (size_t)k;
    }
    dw_bytes(c->w, buf, n);
}

/* major type 7: simple values and floats (decode.c's arm, verbatim
 * rejects: the two-byte form refuses values below 32). */
static int diag_simple(cdiag* c, uint8_t ai, size_t at) {
    cdiag_out* w = c->w;
    switch (ai) {
    case 20:
        dw_lit(w, "false");
        return 1;
    case 21:
        dw_lit(w, "true");
        return 1;
    case 22:
        dw_lit(w, "null");
        return 1;
    case 23:
        dw_lit(w, "undefined");
        return 1;
    case 24: {
        if (c->len - c->i < 1) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated simple value");
        }
        uint64_t v = c->p[c->i++];
        if (v < 32) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "two-byte simple value below 32");
        }
        char buf[16];
        memcpy(buf, "simple(", 7);
        uint32_t n = 7 + diag_u64dec(v, buf + 7);
        buf[n++] = ')';
        dw_bytes(w, buf, n);
        return 1;
    }
    case 25: {
        if (c->len - c->i < 2) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated half float");
        }
        uint16_t h = (uint16_t)((c->p[c->i] << 8) | c->p[c->i + 1]);
        c->i += 2;
        diag_float_emit(c, yep_cbor_half_to_double(h));
        return 1;
    }
    case 26: {
        if (c->len - c->i < 4) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated single float");
        }
        uint32_t bits = ((uint32_t)c->p[c->i] << 24) | ((uint32_t)c->p[c->i + 1] << 16) |
                        ((uint32_t)c->p[c->i + 2] << 8) | (uint32_t)c->p[c->i + 3];
        float f;
        c->i += 4;
        memcpy(&f, &bits, sizeof(f));
        diag_float_emit(c, (double)f);
        return 1;
    }
    case 27: {
        if (c->len - c->i < 8) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated double float");
        }
        uint64_t bits = 0;
        for (int k = 0; k < 8; k++) {
            bits = (bits << 8) | c->p[c->i + (size_t)k];
        }
        double dv = 0;
        c->i += 8;
        memcpy(&dv, &bits, sizeof(dv));
        diag_float_emit(c, dv);
        return 1;
    }
    default:
        break;
    }
    if (ai < 20) { /* simple value 0..19 */
        char buf[16];
        memcpy(buf, "simple(", 7);
        uint32_t n = 7 + diag_u64dec(ai, buf + 7);
        buf[n++] = ')';
        dw_bytes(w, buf, n);
        return 1;
    }
    return diag_err(c, YEPTRIS_ERROR_PARSE, at, "reserved additional information (28-30)");
}

static int diag_bytes(cdiag* c, uint64_t n, size_t at) {
    if (n > c->len - c->i) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated string");
    }
    diag_hex_span(c->w, c->p + c->i, (size_t)n);
    c->i += (size_t)n;
    return 1;
}

static int diag_text(cdiag* c, uint64_t n, size_t at) {
    if (n > c->len - c->i) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, at, "truncated string");
    }
    const unsigned char* s = c->p + c->i;
    if (!yep_utf8_span_ok(s, (size_t)n, c->p + c->len)) {
        return diag_err(c, YEPTRIS_ERROR_ENCODING, at, "ill-formed UTF-8 in text string");
    }
    dw_ch(c->w, '"');
    diag_text_escape(c, s, (size_t)n);
    dw_ch(c->w, '"');
    c->i += (size_t)n;
    return 1;
}

/* Indefinite-length byte (is_text 0) or text (is_text 1) string. Zero
 * chunks render as the s8.1 reserved ''_ / ""_ spellings; otherwise
 * the chunk structure of the input is preserved in (_ ...) form. */
static int diag_indef_string(cdiag* c, int is_text, size_t at) {
    cdiag_out* w = c->w;
    if (c->i >= c->len) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, at, "unterminated indefinite-length string");
    }
    if (c->p[c->i] == 0xff) {
        c->i++;
        dw_lit(w, is_text ? "\"\"" : "''");
        dw_ch(w, '_');
        return 1;
    }
    dw_lit(w, "(_ ");
    int first = 1;
    for (;;) {
        if (c->i >= c->len) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "unterminated indefinite-length string");
        }
        uint8_t ib = c->p[c->i];
        if (ib == 0xff) {
            c->i++;
            break;
        }
        if ((ib >> 5) != (is_text ? 3 : 2) || (ib & 0x1f) == 31) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at,
                            "indefinite-length string chunk must be definite, same major type");
        }
        size_t cat = c->i;
        c->i++;
        uint64_t n = 0;
        if (!diag_arg(c, (uint8_t)(ib & 0x1f), cat, &n)) {
            return 0;
        }
        if (n > c->len - c->i) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, cat, "truncated string chunk");
        }
        if (is_text && !yep_utf8_validate(c->p + c->i, (size_t)n, NULL)) {
            return diag_err(c, YEPTRIS_ERROR_ENCODING, c->i, "ill-formed UTF-8 in text string");
        }
        if (!first) {
            dw_lit(w, ", ");
        }
        first = 0;
        if (is_text) {
            dw_ch(w, '"');
            diag_text_escape(c, c->p + c->i, (size_t)n);
            dw_ch(w, '"');
        } else {
            diag_hex_span(w, c->p + c->i, (size_t)n);
        }
        c->i += (size_t)n;
    }
    dw_ch(w, ')');
    return 1;
}

static int diag_array(cdiag* c, uint64_t n, size_t at) {
    if (n > c->len - c->i) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, at, "array overruns the input");
    }
    if (c->depth >= YEP_DOM_MAX_DEPTH) {
        return diag_err(c, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    c->depth++;
    dw_ch(c->w, '[');
    for (uint64_t k = 0; k < n; k++) {
        if (k > 0) {
            dw_lit(c->w, ", ");
        }
        if (!diag_item(c)) {
            return 0;
        }
    }
    dw_ch(c->w, ']');
    c->depth--;
    return 1;
}

static int diag_indef_array(cdiag* c, size_t at) {
    if (c->depth >= YEP_DOM_MAX_DEPTH) {
        return diag_err(c, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    c->depth++;
    dw_lit(c->w, "[_ ");
    int first = 1;
    for (;;) {
        if (c->i >= c->len) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "unterminated indefinite-length array");
        }
        if (c->p[c->i] == 0xff) {
            c->i++;
            break;
        }
        if (!first) {
            dw_lit(c->w, ", ");
        }
        first = 0;
        if (!diag_item(c)) {
            return 0;
        }
    }
    dw_ch(c->w, ']');
    c->depth--;
    return 1;
}

static int diag_map(cdiag* c, uint64_t pairs, size_t at) {
    if (pairs > (c->len - c->i) / 2) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, at, "map overruns the input");
    }
    if (c->depth >= YEP_DOM_MAX_DEPTH) {
        return diag_err(c, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    c->depth++;
    dw_ch(c->w, '{');
    for (uint64_t k = 0; k < pairs; k++) {
        if (k > 0) {
            dw_lit(c->w, ", ");
        }
        if (!diag_item(c)) {
            return 0;
        }
        dw_lit(c->w, ": ");
        if (!diag_item(c)) {
            return 0;
        }
    }
    dw_ch(c->w, '}');
    c->depth--;
    return 1;
}

static int diag_indef_map(cdiag* c, size_t at) {
    if (c->depth >= YEP_DOM_MAX_DEPTH) {
        return diag_err(c, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    c->depth++;
    dw_lit(c->w, "{_ ");
    uint64_t pairs = 0;
    for (;;) {
        if (c->i >= c->len) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "unterminated indefinite-length map");
        }
        if (c->p[c->i] == 0xff) {
            c->i++;
            break;
        }
        if (pairs > 0) {
            dw_lit(c->w, ", ");
        }
        if (!diag_item(c)) { /* key */
            return 0;
        }
        if (c->i >= c->len) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, at, "unterminated indefinite-length map");
        }
        if (c->p[c->i] == 0xff) {
            return diag_err(c, YEPTRIS_ERROR_PARSE, c->i,
                            "break in a map value position (odd item count)");
        }
        dw_lit(c->w, ": ");
        if (!diag_item(c)) { /* value */
            return 0;
        }
        pairs++;
    }
    dw_ch(c->w, '}');
    c->depth--;
    return 1;
}

static int diag_tag(cdiag* c, uint64_t tag, size_t at) {
    if (c->depth >= YEP_DOM_MAX_DEPTH) {
        return diag_err(c, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    c->depth++;
    char buf[20];
    uint32_t n = diag_u64dec(tag, buf);
    dw_bytes(c->w, buf, n);
    dw_ch(c->w, '(');
    if (!diag_item(c)) {
        return 0;
    }
    dw_ch(c->w, ')');
    c->depth--;
    return 1;
}

static int diag_item(cdiag* c) {
    if (c->i >= c->len) {
        return diag_err(c, YEPTRIS_ERROR_PARSE, c->i, "truncated head");
    }
    size_t at = c->i;
    uint8_t ib = c->p[c->i++];
    uint8_t mt = (uint8_t)(ib >> 5);
    uint8_t ai = (uint8_t)(ib & 0x1fu);

    if (ai == 31) {
        switch (mt) {
        case 2:
            return diag_indef_string(c, 0, at);
        case 3:
            return diag_indef_string(c, 1, at);
        case 4:
            return diag_indef_array(c, at);
        case 5:
            return diag_indef_map(c, at);
        default:
            return diag_err(c, YEPTRIS_ERROR_PARSE, at,
                            mt == 7 ? "unexpected break code"
                                    : "additional information 31 with major type 0, 1, or 6");
        }
    }
    if (mt == 7) {
        return diag_simple(c, ai, at);
    }
    uint64_t arg = 0;
    if (!diag_arg(c, ai, at, &arg)) {
        return 0;
    }
    switch (mt) {
    case 0: {
        char buf[20];
        uint32_t n = diag_u64dec(arg, buf);
        dw_bytes(c->w, buf, n);
        return 1;
    }
    case 1: {
        if (arg == UINT64_MAX) {
            dw_lit(c->w, "-18446744073709551616");
            return 1;
        }
        char buf[21];
        buf[0] = '-';
        uint32_t n = 1 + diag_u64dec(arg + 1, buf + 1);
        dw_bytes(c->w, buf, n);
        return 1;
    }
    case 2:
        return diag_bytes(c, arg, at);
    case 3:
        return diag_text(c, arg, at);
    case 4:
        return diag_array(c, arg, at);
    case 5:
        return diag_map(c, arg, at);
    default:
        return diag_tag(c, arg, at);
    }
}

/* ---- the two passes -------------------------------------------------- */

static int diag_walk(const void* buf, size_t len, uint32_t opts, char* out, size_t cap,
                     size_t* produced, YeptrisStatus* fail) {
    cdiag c;
    c.p = (const unsigned char*)buf;
    c.len = len;
    c.i = 0;
    c.opts = opts;
    c.status = YEPTRIS_OK;
    c.depth = 0;
    cdiag_out w = {out, cap, 0};
    c.w = &w;
    int ok = diag_item(&c);
    if (ok && c.i != c.len) {
        ok = diag_err(&c, YEPTRIS_ERROR_PARSE, c.i, "trailing bytes after the data item");
    }
    if (!ok) {
        *fail = c.status;
        return 0;
    }
    *produced = w.len;
    return 1;
}

YEPTRIS_API size_t yeptris_cbor_diag_into(const void* buf, size_t len, uint32_t opts, char* out,
                                          size_t cap, YeptrisStatus* status) {
    if ((buf == NULL && len != 0) || (opts & ~YEPTRIS_CBOR_DIAG_ASCII) != 0) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return 0;
    }
    size_t need = 0;
    YeptrisStatus st = YEPTRIS_OK;
    if (!diag_walk(buf, len, opts, NULL, 0, &need, &st)) {
        if (status != NULL) {
            *status = st;
        }
        return 0;
    }
    if (out != NULL && cap >= need) {
        size_t written = 0;
        if (!diag_walk(buf, len, opts, out, cap, &written, &st) || written != need) {
            if (status != NULL) {
                *status = st != YEPTRIS_OK ? st : YEPTRIS_ERROR_INTERNAL;
            }
            return 0;
        }
        if (cap > need) {
            out[need] = '\0';
        }
    }
    if (status != NULL) {
        *status = YEPTRIS_OK;
    }
    return need;
}

YEPTRIS_API char* yeptris_cbor_diag(const void* buf, size_t len, uint32_t opts, size_t* out_len,
                                    YeptrisStatus* status) {
    if ((buf == NULL && len != 0) || (opts & ~YEPTRIS_CBOR_DIAG_ASCII) != 0) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    size_t need = 0;
    YeptrisStatus st = YEPTRIS_OK;
    if (!diag_walk(buf, len, opts, NULL, 0, &need, &st)) {
        if (status != NULL) {
            *status = st;
        }
        return NULL;
    }
    char* out = (char*)malloc(need + 1);
    if (out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0, "cbor diag: out of memory");
        if (status != NULL) {
            *status = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    size_t written = 0;
    if (!diag_walk(buf, len, opts, out, need + 1, &written, &st) || written != need) {
        free(out);
        if (status != NULL) {
            *status = st != YEPTRIS_OK ? st : YEPTRIS_ERROR_INTERNAL;
        }
        return NULL;
    }
    out[need] = '\0';
    if (out_len != NULL) {
        *out_len = need;
    }
    if (status != NULL) {
        *status = YEPTRIS_OK;
    }
    return out;
}
