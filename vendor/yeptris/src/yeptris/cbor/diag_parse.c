/* diag_parse.c — RFC 8949 s8 diagnostic notation parser
 * (yeptris_cbor_diag_parse, #1998): ONE diagnostic data item -> ONE
 * CBOR data item.
 *
 * The notation the emitter writes, plus the other spellings s8/s8.1
 * define: h'..' / b32'..' / h32'..' / b64'..' byte-string literals
 * (unpadded; either case; base64url alphabet accepted), [_ ...] /
 * {_ ...} / (_ ...) indefinite forms, ''_ / ""_ / (_ '') / (_ ""),
 * encoding indicators (ignored, except the float width hints _1/_2/_3
 * which select half/single/double), JSON string escapes with \uXXXX
 * surrogate pairs, JSON whitespace between tokens, no comments.
 *
 * Output shape: canonical CBOR — minimal integer/length heads,
 * preferred float widths (s4.2.2), definite containers for [...] and
 * {...}, indefinite containers preserved for [_ ...] / {_ ...}, and
 * string chunk structure preserved inside (_ ...) / ''_ / ""_. A
 * canonical input x round-trips byte-exactly:
 * yeptris_cbor_diag_parse(yeptris_cbor_diag(x)) == x.
 *
 * The parser is recursive with the DOM depth guard (YEP_DOM_MAX_DEPTH
 * frames: containers and tags each count one) bounding C stack use.
 * Container children are written after a one-byte placeholder head and
 * the minimal head is spliced in on close (memmove, once per item).
 */

#include "cbor.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/cbor.h>

#include "../common/error.h"
#include "../encoding/encoding.h"
#include "../parse/numbers.h"
#include "encode_priv.h"

typedef struct {
    unsigned char* p;
    size_t len;
    size_t cap;
} dparse_buf;

typedef struct {
    const char* p;
    size_t len;
    size_t i;
    YeptrisStatus status;
    dparse_buf out;
    int depth;
} dparse;

static int dp_err(dparse* d, YeptrisStatus st, size_t at, const char* msg) {
    d->status = st;
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, at, "%s at byte %zu", msg, at);
    return 0;
}

static int dp_value(dparse* d);

/* ---- the output buffer ----------------------------------------------- */

static int dp_room(dparse* d, size_t more) {
    if (more <= d->out.cap - d->out.len) {
        return 1;
    }
    size_t need = d->out.len + more;
    if (need < d->out.len) { /* size_t overflow */
        return dp_err(d, YEPTRIS_ERROR_MEMORY, d->i, "diagnostic parse output too large");
    }
    size_t cap = d->out.cap ? d->out.cap : 64;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    unsigned char* np = (unsigned char*)realloc(d->out.p, cap);
    if (np == NULL) {
        return dp_err(d, YEPTRIS_ERROR_MEMORY, d->i, "out of memory");
    }
    d->out.p = np;
    d->out.cap = cap;
    return 1;
}

static int dp_bytes(dparse* d, const void* s, size_t n) {
    if (n == 0) {
        return 1;
    }
    if (!dp_room(d, n)) {
        return 0;
    }
    memcpy(d->out.p + d->out.len, s, n);
    d->out.len += n;
    return 1;
}

static int dp_byte(dparse* d, unsigned char b) {
    return dp_bytes(d, &b, 1);
}

static int dp_put_head(dparse* d, uint8_t mt, uint64_t arg) {
    unsigned char head[9];
    size_t pos = 0;
    yep_cbor_put_head(head, &pos, mt, arg);
    return dp_bytes(d, head, pos);
}

static int dp_put_float(dparse* d, double v, uint8_t width) {
    unsigned char tmp[9];
    size_t pos = 0;
    yep_cbor_put_float(tmp, &pos, v, width);
    return dp_bytes(d, tmp, pos);
}

/* Replaces the one-byte placeholder at `at` with the minimal head of
 * (mt, arg), shifting the bytes after it right by headlen - 1. */
static int dp_splice_head(dparse* d, size_t at, uint8_t mt, uint64_t arg) {
    unsigned char head[9];
    size_t pos = 0;
    yep_cbor_put_head(head, &pos, mt, arg);
    if (pos == 1) {
        d->out.p[at] = head[0];
        return 1;
    }
    size_t extra = pos - 1;
    if (!dp_room(d, extra)) {
        return 0;
    }
    memmove(d->out.p + at + pos, d->out.p + at + 1, d->out.len - at - 1);
    memcpy(d->out.p + at, head, pos);
    d->out.len += extra;
    return 1;
}

/* ---- lexical helpers --------------------------------------------------- */

static void dp_ws(dparse* d) {
    while (d->i < d->len) {
        char ch = d->p[d->i];
        if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') {
            break;
        }
        d->i++;
    }
}

static int dp_alnum(char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

static int dp_ind_char(char ch) {
    return dp_alnum(ch) || ch == '_';
}

/* s8.1 encoding indicator: "_" plus zero or more alphanumerics or
 * underscores. Returns the decimal digit right after the underscore
 * (0..9), -1 for an indicator without a digit, -2 when there is no
 * indicator. */
static int dp_indicator(dparse* d) {
    if (d->i >= d->len || d->p[d->i] != '_') {
        return -2;
    }
    d->i++;
    int digit = -1;
    if (d->i < d->len && d->p[d->i] >= '0' && d->p[d->i] <= '9') {
        digit = d->p[d->i] - '0';
    }
    while (d->i < d->len && dp_ind_char(d->p[d->i])) {
        d->i++;
    }
    return digit;
}

/* A word whose next character may not continue it as an identifier
 * (an indicator underscore is not part of the word). */
static int dp_word(dparse* d, const char* w) {
    size_t n = strlen(w);
    if (d->len - d->i < n || memcmp(d->p + d->i, w, n) != 0) {
        return 0;
    }
    if (d->i + n < d->len && dp_alnum(d->p[d->i + n])) {
        return 0;
    }
    return 1;
}

static int dp_hexval(char ch) {
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static int dp_b64val(char ch) {
    if (ch >= 'A' && ch <= 'Z') {
        return ch - 'A';
    }
    if (ch >= 'a' && ch <= 'z') {
        return ch - 'a' + 26;
    }
    if (ch >= '0' && ch <= '9') {
        return ch - '0' + 52;
    }
    if (ch == '+' || ch == '-') {
        return 62;
    }
    if (ch == '/' || ch == '_') {
        return 63;
    }
    return -1;
}

static int dp_b32val(char ch, int hex_alpha) {
    if (hex_alpha) {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'A' && ch <= 'V') {
            return ch - 'A' + 10;
        }
        if (ch >= 'a' && ch <= 'v') {
            return ch - 'a' + 10;
        }
        return -1;
    }
    if (ch >= 'A' && ch <= 'Z') {
        return ch - 'A';
    }
    if (ch >= 'a' && ch <= 'z') {
        return ch - 'a';
    }
    if (ch >= '2' && ch <= '7') {
        return ch - '2' + 26;
    }
    return -1;
}

/* ---- strings ----------------------------------------------------------- */

static int dp_utf8_put(dparse* d, uint32_t cp) {
    unsigned char b[4];
    size_t n;
    if (cp <= 0x7fu) {
        b[0] = (unsigned char)cp;
        n = 1;
    } else if (cp <= 0x7ffu) {
        b[0] = (unsigned char)(0xc0u | (cp >> 6));
        b[1] = (unsigned char)(0x80u | (cp & 0x3fu));
        n = 2;
    } else if (cp <= 0xffffu) {
        b[0] = (unsigned char)(0xe0u | (cp >> 12));
        b[1] = (unsigned char)(0x80u | ((cp >> 6) & 0x3fu));
        b[2] = (unsigned char)(0x80u | (cp & 0x3fu));
        n = 3;
    } else {
        b[0] = (unsigned char)(0xf0u | (cp >> 18));
        b[1] = (unsigned char)(0x80u | ((cp >> 12) & 0x3fu));
        b[2] = (unsigned char)(0x80u | ((cp >> 6) & 0x3fu));
        b[3] = (unsigned char)(0x80u | (cp & 0x3fu));
        n = 4;
    }
    return dp_bytes(d, b, n);
}

static int dp_hex4(dparse* d, uint32_t* out) {
    if (d->len - d->i < 4) {
        return 0;
    }
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        int h = dp_hexval(d->p[d->i + (size_t)k]);
        if (h < 0) {
            return 0;
        }
        v = (v << 4) | (uint32_t)h;
    }
    d->i += 4;
    *out = v;
    return 1;
}

/* A definite text string literal at '"'. */
static int dp_text_string(dparse* d) {
    size_t at = d->i;
    d->i++;
    size_t ph = d->out.len;
    if (!dp_byte(d, 0)) {
        return 0;
    }
    for (;;) {
        if (d->i >= d->len) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated text string");
        }
        unsigned char ch = (unsigned char)d->p[d->i];
        if (ch == '"') {
            d->i++;
            break;
        }
        if (ch == '\\') {
            size_t esc = d->i;
            d->i++;
            if (d->i >= d->len) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, esc, "unterminated escape sequence");
            }
            char e = d->p[d->i++];
            switch (e) {
            case '"':
            case '\\':
            case '/':
                if (!dp_byte(d, (unsigned char)e)) {
                    return 0;
                }
                break;
            case 'b':
                if (!dp_byte(d, 0x08)) {
                    return 0;
                }
                break;
            case 'f':
                if (!dp_byte(d, 0x0c)) {
                    return 0;
                }
                break;
            case 'n':
                if (!dp_byte(d, 0x0a)) {
                    return 0;
                }
                break;
            case 'r':
                if (!dp_byte(d, 0x0d)) {
                    return 0;
                }
                break;
            case 't':
                if (!dp_byte(d, 0x09)) {
                    return 0;
                }
                break;
            case 'u': {
                uint32_t cp = 0;
                if (!dp_hex4(d, &cp)) {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, esc, "invalid \\u escape");
                }
                if (cp >= 0xd800u && cp <= 0xdbffu) {
                    if (d->len - d->i < 2 || d->p[d->i] != '\\' || d->p[d->i + 1] != 'u') {
                        return dp_err(d, YEPTRIS_ERROR_PARSE, esc,
                                      "lone high surrogate in \\u escape");
                    }
                    d->i += 2;
                    uint32_t lo = 0;
                    if (!dp_hex4(d, &lo) || lo < 0xdc00u || lo > 0xdfffu) {
                        return dp_err(d, YEPTRIS_ERROR_PARSE, esc,
                                      "lone high surrogate in \\u escape");
                    }
                    cp = 0x10000u + ((cp - 0xd800u) << 10) + (lo - 0xdc00u);
                } else if (cp >= 0xdc00u && cp <= 0xdfffu) {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, esc, "lone low surrogate in \\u escape");
                }
                if (!dp_utf8_put(d, cp)) {
                    return 0;
                }
                break;
            }
            default:
                return dp_err(d, YEPTRIS_ERROR_PARSE, esc, "invalid escape sequence");
            }
            continue;
        }
        if (ch < 0x20u) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, d->i,
                          "unescaped control character in text string");
        }
        if (!dp_byte(d, ch)) {
            return 0;
        }
        d->i++;
    }
    size_t n = d->out.len - ph - 1;
    if (!yep_utf8_validate(d->out.p + ph + 1, n, NULL)) {
        return dp_err(d, YEPTRIS_ERROR_ENCODING, at, "ill-formed UTF-8 in text string");
    }
    return dp_splice_head(d, ph, 3, (uint64_t)n);
}

/* A byte string literal: h'..' (4-bit symbols), b32'..' (5-bit,
 * base32 alphabet), h32'..' (5-bit, base32hex) or b64'..' (6-bit,
 * base64 / base64url) — RFC 4648 without padding. */
static int dp_byte_string(dparse* d) {
    size_t at = d->i;
    int width;
    int alpha; /* 0 hex, 1 base32, 2 base32hex, 3 base64 */
    if (d->p[d->i] == 'h') {
        if (d->len - d->i >= 2 && d->p[d->i + 1] == '\'') {
            width = 4;
            alpha = 0;
            d->i += 2;
        } else if (d->len - d->i >= 4 && memcmp(d->p + d->i, "h32'", 4) == 0) {
            width = 5;
            alpha = 2;
            d->i += 4;
        } else {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "expected h'...' byte string");
        }
    } else { /* 'b' */
        if (d->len - d->i >= 4 && memcmp(d->p + d->i, "b32'", 4) == 0) {
            width = 5;
            alpha = 1;
            d->i += 4;
        } else if (d->len - d->i >= 4 && memcmp(d->p + d->i, "b64'", 4) == 0) {
            width = 6;
            alpha = 3;
            d->i += 4;
        } else {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "expected b32'...' or b64'...' byte string");
        }
    }
    size_t ph = d->out.len;
    if (!dp_byte(d, 0)) {
        return 0;
    }
    uint32_t acc = 0;
    int bits = 0;
    for (;;) {
        if (d->i >= d->len) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated byte string");
        }
        char ch = d->p[d->i];
        if (ch == '\'') {
            d->i++;
            break;
        }
        int v;
        if (alpha == 0) {
            v = dp_hexval(ch);
        } else if (alpha == 3) {
            v = dp_b64val(ch);
        } else {
            v = dp_b32val(ch, alpha == 2);
        }
        if (v < 0) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "invalid digit in byte string");
        }
        d->i++;
        acc = (acc << width) | (uint32_t)v;
        bits += width;
        if (bits >= 8) {
            bits -= 8;
            if (!dp_byte(d, (unsigned char)((acc >> bits) & 0xffu))) {
                return 0;
            }
            acc &= bits != 0 ? ((1u << bits) - 1u) : 0u;
        }
    }
    if (bits >= width) {
        return dp_err(d, YEPTRIS_ERROR_PARSE, at, "truncated symbol group in byte string");
    }
    if (bits > 0 && acc != 0) {
        return dp_err(d, YEPTRIS_ERROR_PARSE, at, "non-zero padding bits in byte string");
    }
    size_t n = d->out.len - ph - 1;
    return dp_splice_head(d, ph, 2, (uint64_t)n);
}

/* ---- scalars ----------------------------------------------------------- */

static int dp_float_value(dparse* d, double dv, size_t at) {
    int ind = dp_indicator(d);
    uint8_t width = yep_cbor_float_width(dv);
    if (ind >= 1 && ind <= 3) {
        uint8_t want = ind == 1 ? 2u : ind == 2 ? 4u : 8u;
        if (want < width) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at,
                          "value does not fit the indicated float width");
        }
        width = want;
    }
    return dp_put_float(d, dv, width);
}

static int dp_simple(dparse* d) {
    size_t at = d->i;
    if (dp_word(d, "false")) {
        d->i += 5;
        (void)dp_indicator(d);
        return dp_byte(d, 0xf4);
    }
    if (dp_word(d, "true")) {
        d->i += 4;
        (void)dp_indicator(d);
        return dp_byte(d, 0xf5);
    }
    if (dp_word(d, "null")) {
        d->i += 4;
        (void)dp_indicator(d);
        return dp_byte(d, 0xf6);
    }
    if (dp_word(d, "undefined")) {
        d->i += 9;
        (void)dp_indicator(d);
        return dp_byte(d, 0xf7);
    }
    if (dp_word(d, "NaN")) {
        d->i += 3;
        return dp_float_value(d, (double)NAN, at);
    }
    if (dp_word(d, "Infinity")) {
        d->i += 8;
        return dp_float_value(d, (double)INFINITY, at);
    }
    if (d->len - d->i > 7 && memcmp(d->p + d->i, "simple(", 7) == 0) {
        d->i += 7;
        size_t s0 = d->i;
        uint32_t v = 0;
        int ndig = 0;
        while (d->i < d->len && d->p[d->i] >= '0' && d->p[d->i] <= '9') {
            if (v <= 255u) {
                v = v * 10u + (uint32_t)(d->p[d->i] - '0');
            }
            ndig++;
            d->i++;
        }
        if (ndig == 0 || d->i >= d->len || d->p[d->i] != ')') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, s0, "malformed simple(N)");
        }
        d->i++;
        if (v > 255u || (v >= 20u && v < 32u)) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "invalid simple value");
        }
        (void)dp_indicator(d);
        if (v < 24u) {
            return dp_byte(d, (unsigned char)(0xe0u | v));
        }
        if (!dp_byte(d, 0xf8)) {
            return 0;
        }
        return dp_byte(d, (unsigned char)v);
    }
    return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unexpected character");
}

typedef struct {
    size_t start;
    size_t end;
    int is_float;
    int neg;
    int overflow;
    uint64_t mag;
} dp_num;

/* JSON number grammar: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
static int dp_number_token(dparse* d, dp_num* out) {
    size_t at = d->i;
    size_t k = d->i;
    const char* p = d->p;
    size_t len = d->len;
    int neg = 0;
    if (p[k] == '-') {
        neg = 1;
        k++;
    }
    if (k >= len || p[k] < '0' || p[k] > '9') {
        return dp_err(d, YEPTRIS_ERROR_PARSE, at, "invalid number");
    }
    int overflow = 0;
    uint64_t mag = 0;
    if (p[k] == '0') {
        k++;
        if (k < len && p[k] >= '0' && p[k] <= '9') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "leading zero in number");
        }
    } else {
        while (k < len && p[k] >= '0' && p[k] <= '9') {
            unsigned dig = (unsigned)(p[k] - '0');
            if (!overflow) {
                if (mag > (UINT64_MAX - (uint64_t)dig) / 10u) {
                    overflow = 1;
                } else {
                    mag = mag * 10u + (uint64_t)dig;
                }
            }
            k++;
        }
    }
    int flt = 0;
    if (k < len && p[k] == '.') {
        flt = 1;
        k++;
        if (k >= len || p[k] < '0' || p[k] > '9') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "invalid fraction in number");
        }
        while (k < len && p[k] >= '0' && p[k] <= '9') {
            k++;
        }
    }
    if (k < len && (p[k] == 'e' || p[k] == 'E')) {
        flt = 1;
        k++;
        if (k < len && (p[k] == '+' || p[k] == '-')) {
            k++;
        }
        if (k >= len || p[k] < '0' || p[k] > '9') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "invalid exponent in number");
        }
        while (k < len && p[k] >= '0' && p[k] <= '9') {
            k++;
        }
    }
    out->start = at;
    out->end = k;
    out->is_float = flt;
    out->neg = neg;
    out->overflow = overflow;
    out->mag = overflow ? 0 : mag;
    d->i = k;
    return 1;
}

/* A number, or a tag N(content) when an unsigned integer is followed
 * by "(". */
static int dp_number(dparse* d) {
    dp_num n;
    if (!dp_number_token(d, &n)) {
        return 0;
    }
    dp_ws(d);
    if (!n.is_float && !n.neg && d->i < d->len && d->p[d->i] == '(') {
        if (n.overflow) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, n.start, "tag number out of range");
        }
        d->i++;
        if (d->depth >= YEP_DOM_MAX_DEPTH) {
            return dp_err(d, YEPTRIS_ERROR_DEPTH, n.start, "CBOR nesting exceeds the depth guard");
        }
        d->depth++;
        if (!dp_put_head(d, 6, n.mag)) {
            return 0;
        }
        if (!dp_value(d)) {
            return 0;
        }
        dp_ws(d);
        if (d->i >= d->len || d->p[d->i] != ')') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, n.start, "expected ')' after tag content");
        }
        d->i++;
        d->depth--;
        (void)dp_indicator(d);
        return 1;
    }
    /* not a tag: the indicator (if any) binds directly after the token */
    d->i = n.end;
    if (n.is_float) {
        if (n.end - n.start > 1024u) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, n.start, "number too long");
        }
        double dv = 0;
        if (yep_num_f64(d->p + n.start, (uint32_t)(n.end - n.start), &dv) != 0 || !isfinite(dv)) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, n.start, "float out of range");
        }
        return dp_float_value(d, dv, n.start);
    }
    if (n.neg) {
        if (n.overflow) {
            /* -2^64 is the one decimal magnitude past uint64: -1-arg
             * with arg = UINT64_MAX */
            static const char BIG[] = "18446744073709551616";
            if (n.end - n.start != 21u || memcmp(d->p + n.start + 1, BIG, 20) != 0) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, n.start, "integer out of range");
            }
            if (!dp_put_head(d, 1, UINT64_MAX)) {
                return 0;
            }
        } else if (n.mag == 0) {
            if (!dp_put_head(d, 0, 0)) { /* -0 is the integer zero */
                return 0;
            }
        } else if (!dp_put_head(d, 1, n.mag - 1)) {
            return 0;
        }
    } else {
        if (n.overflow) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, n.start, "integer out of range");
        }
        if (!dp_put_head(d, 0, n.mag)) {
            return 0;
        }
    }
    (void)dp_indicator(d);
    return 1;
}

/* ---- containers -------------------------------------------------------- */

static int dp_array(dparse* d) {
    size_t at = d->i;
    d->i++; /* '[' */
    if (d->depth >= YEP_DOM_MAX_DEPTH) {
        return dp_err(d, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    d->depth++;
    dp_ws(d);
    if (d->i < d->len && d->p[d->i] == '_') {
        d->i++;
        while (d->i < d->len && d->p[d->i] >= '0' && d->p[d->i] <= '9') {
            d->i++;
        }
        if (!dp_byte(d, 0x9f)) {
            return 0;
        }
        dp_ws(d);
        if (d->i >= d->len) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated array");
        }
        if (d->p[d->i] != ']') {
            for (;;) {
                if (!dp_value(d)) {
                    return 0;
                }
                dp_ws(d);
                if (d->i >= d->len) {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated array");
                }
                if (d->p[d->i] == ',') {
                    d->i++;
                    dp_ws(d);
                    if (d->i < d->len && d->p[d->i] == ']') {
                        return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "trailing comma in array");
                    }
                    continue;
                }
                if (d->p[d->i] == ']') {
                    break;
                }
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ',' or ']' in array");
            }
        }
        d->i++; /* ']' */
        if (!dp_byte(d, 0xff)) {
            return 0;
        }
    } else {
        size_t ph = d->out.len;
        if (!dp_byte(d, 0)) {
            return 0;
        }
        uint64_t count = 0;
        if (d->i < d->len && d->p[d->i] != ']') {
            for (;;) {
                if (!dp_value(d)) {
                    return 0;
                }
                count++;
                dp_ws(d);
                if (d->i >= d->len) {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated array");
                }
                if (d->p[d->i] == ',') {
                    d->i++;
                    dp_ws(d);
                    if (d->i < d->len && d->p[d->i] == ']') {
                        return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "trailing comma in array");
                    }
                    continue;
                }
                if (d->p[d->i] == ']') {
                    break;
                }
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ',' or ']' in array");
            }
        }
        if (d->i >= d->len || d->p[d->i] != ']') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated array");
        }
        d->i++; /* ']' */
        if (!dp_splice_head(d, ph, 4, count)) {
            return 0;
        }
    }
    d->depth--;
    (void)dp_indicator(d);
    return 1;
}

static int dp_map(dparse* d) {
    size_t at = d->i;
    d->i++; /* '{' */
    if (d->depth >= YEP_DOM_MAX_DEPTH) {
        return dp_err(d, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    d->depth++;
    dp_ws(d);
    if (d->i < d->len && d->p[d->i] == '_') {
        d->i++;
        while (d->i < d->len && d->p[d->i] >= '0' && d->p[d->i] <= '9') {
            d->i++;
        }
        if (!dp_byte(d, 0xbf)) {
            return 0;
        }
        dp_ws(d);
        if (d->i >= d->len) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated map");
        }
        if (d->p[d->i] != '}') {
            for (;;) {
                if (!dp_value(d)) { /* key */
                    return 0;
                }
                dp_ws(d);
                if (d->i >= d->len || d->p[d->i] != ':') {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ':' in map");
                }
                d->i++;
                if (!dp_value(d)) { /* value */
                    return 0;
                }
                dp_ws(d);
                if (d->i >= d->len) {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated map");
                }
                if (d->p[d->i] == ',') {
                    d->i++;
                    dp_ws(d);
                    if (d->i < d->len && d->p[d->i] == '}') {
                        return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "trailing comma in map");
                    }
                    continue;
                }
                if (d->p[d->i] == '}') {
                    break;
                }
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ',' or '}' in map");
            }
        }
        d->i++; /* '}' */
        if (!dp_byte(d, 0xff)) {
            return 0;
        }
    } else {
        size_t ph = d->out.len;
        if (!dp_byte(d, 0)) {
            return 0;
        }
        uint64_t pairs = 0;
        if (d->i < d->len && d->p[d->i] != '}') {
            for (;;) {
                if (!dp_value(d)) {
                    return 0;
                }
                dp_ws(d);
                if (d->i >= d->len || d->p[d->i] != ':') {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ':' in map");
                }
                d->i++;
                if (!dp_value(d)) {
                    return 0;
                }
                pairs++;
                dp_ws(d);
                if (d->i >= d->len) {
                    return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated map");
                }
                if (d->p[d->i] == ',') {
                    d->i++;
                    dp_ws(d);
                    if (d->i < d->len && d->p[d->i] == '}') {
                        return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "trailing comma in map");
                    }
                    continue;
                }
                if (d->p[d->i] == '}') {
                    break;
                }
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ',' or '}' in map");
            }
        }
        if (d->i >= d->len || d->p[d->i] != '}') {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated map");
        }
        d->i++; /* '}' */
        if (!dp_splice_head(d, ph, 5, pairs)) {
            return 0;
        }
    }
    d->depth--;
    (void)dp_indicator(d);
    return 1;
}

/* The s8.1 chunk form: (_ h'0123', h'4567') / (_ "foo", "bar"), with
 * the s8.1 empty-chunk spellings (_ '') and (_ "") accepted. At least
 * one chunk is required — (_ ) is ambiguous. */
static int dp_paren_string(dparse* d) {
    size_t at = d->i;
    d->i++; /* '(' */
    if (d->depth >= YEP_DOM_MAX_DEPTH) {
        return dp_err(d, YEPTRIS_ERROR_DEPTH, at, "CBOR nesting exceeds the depth guard");
    }
    d->depth++;
    dp_ws(d);
    if (d->i >= d->len || d->p[d->i] != '_') {
        return dp_err(d, YEPTRIS_ERROR_PARSE, at,
                      "expected '_' after '(' (the (_ ...) chunk form)");
    }
    d->i++;
    while (d->i < d->len && d->p[d->i] >= '0' && d->p[d->i] <= '9') {
        d->i++;
    }
    dp_ws(d);
    size_t ph = d->out.len;
    if (!dp_byte(d, 0)) {
        return 0;
    }
    int kind = 0; /* 1 = byte string chunks, 2 = text string chunks */
    int first = 1;
    int after_comma = 0;
    for (;;) {
        dp_ws(d);
        if (d->i >= d->len) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated (_ ...) string");
        }
        char ch = d->p[d->i];
        if (ch == ')') {
            if (first) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, at, "(_ ) is ambiguous");
            }
            if (after_comma) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "trailing comma in string chunks");
            }
            d->i++;
            break;
        }
        if (ch == '"') {
            if (kind == 1) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "mixed byte and text string chunks");
            }
            kind = 2;
            if (!dp_text_string(d)) {
                return 0;
            }
        } else if (ch == 'h' || ch == 'b') {
            if (kind == 2) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "mixed byte and text string chunks");
            }
            kind = 1;
            if (!dp_byte_string(d)) {
                return 0;
            }
        } else if (ch == '\'' && d->len - d->i >= 2 && d->p[d->i + 1] == '\'') {
            /* the s8.1 spelling for an empty byte-string chunk */
            if (kind == 2) {
                return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "mixed byte and text string chunks");
            }
            kind = 1;
            d->i += 2;
            if (!dp_byte(d, 0x40)) {
                return 0;
            }
        } else {
            return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected a string chunk in (_ ...)");
        }
        first = 0;
        after_comma = 0;
        dp_ws(d);
        if (d->i >= d->len) {
            return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unterminated (_ ...) string");
        }
        if (d->p[d->i] == ',') {
            d->i++;
            after_comma = 1;
            continue;
        }
        if (d->p[d->i] == ')') {
            d->i++;
            break;
        }
        return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "expected ',' or ')' in (_ ...) string");
    }
    d->out.p[ph] = kind == 2 ? 0x7f : 0x5f;
    if (!dp_byte(d, 0xff)) {
        return 0;
    }
    d->depth--;
    (void)dp_indicator(d);
    return 1;
}

static int dp_value(dparse* d) {
    dp_ws(d);
    if (d->i >= d->len) {
        return dp_err(d, YEPTRIS_ERROR_PARSE, d->i, "unexpected end of input");
    }
    size_t at = d->i;
    char ch = d->p[d->i];
    switch (ch) {
    case '[':
        return dp_array(d);
    case '{':
        return dp_map(d);
    case '(':
        return dp_paren_string(d);
    case '"':
        if (d->len - d->i >= 3 && d->p[d->i + 1] == '"' && d->p[d->i + 2] == '_') {
            /* ""_ : the s8.1 zero-chunk indefinite text string */
            d->i += 2;
            (void)dp_indicator(d);
            if (!dp_byte(d, 0x7f)) {
                return 0;
            }
            return dp_byte(d, 0xff);
        }
        if (!dp_text_string(d)) {
            return 0;
        }
        (void)dp_indicator(d);
        return 1;
    case '\'':
        if (d->len - d->i >= 3 && d->p[d->i + 1] == '\'' && d->p[d->i + 2] == '_') {
            /* ''_ : the s8.1 zero-chunk indefinite byte string */
            d->i += 2;
            (void)dp_indicator(d);
            if (!dp_byte(d, 0x5f)) {
                return 0;
            }
            return dp_byte(d, 0xff);
        }
        return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unexpected character");
    case 'N':
        return dp_simple(d);
    case 'I':
        if (dp_word(d, "Infinity")) {
            d->i += 8;
            return dp_float_value(d, (double)INFINITY, at);
        }
        return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unexpected character");
    case '-':
        if (dp_word(d, "-Infinity")) {
            d->i += 9;
            return dp_float_value(d, -(double)INFINITY, at);
        }
        return dp_number(d);
    default:
        if (ch >= '0' && ch <= '9') {
            return dp_number(d);
        }
        if (ch == 'h' || ch == 'b') {
            if (!dp_byte_string(d)) {
                return 0;
            }
            (void)dp_indicator(d);
            return 1;
        }
        if (ch == 'f' || ch == 't' || ch == 'n' || ch == 'u' || ch == 's') {
            return dp_simple(d);
        }
        return dp_err(d, YEPTRIS_ERROR_PARSE, at, "unexpected character");
    }
}

YEPTRIS_API char* yeptris_cbor_diag_parse(const char* text, size_t len, uint32_t opts,
                                          size_t* out_len, YeptrisStatus* status) {
    if ((text == NULL && len != 0) || opts != 0) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    dparse d;
    d.p = text != NULL ? text : "";
    d.len = len;
    d.i = 0;
    d.status = YEPTRIS_OK;
    d.out.p = NULL;
    d.out.len = 0;
    d.out.cap = 0;
    d.depth = 0;
    int ok = dp_value(&d);
    if (ok) {
        dp_ws(&d);
        if (d.i != d.len) {
            ok = dp_err(&d, YEPTRIS_ERROR_PARSE, d.i, "trailing data after the data item");
        }
    }
    if (!ok) {
        free(d.out.p);
        if (status != NULL) {
            *status = d.status != YEPTRIS_OK ? d.status : YEPTRIS_ERROR_PARSE;
        }
        return NULL;
    }
    if (d.out.p == NULL) { /* a value always emits >= 1 byte; guard anyway */
        d.out.p = (unsigned char*)malloc(1);
        if (d.out.p == NULL) {
            if (status != NULL) {
                *status = YEPTRIS_ERROR_MEMORY;
            }
            return NULL;
        }
    }
    if (out_len != NULL) {
        *out_len = d.out.len;
    }
    if (status != NULL) {
        *status = YEPTRIS_OK;
    }
    return (char*)d.out.p;
}
