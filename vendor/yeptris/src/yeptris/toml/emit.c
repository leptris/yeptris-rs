/* emit.c — TOML 1.0.0 emit over the shared DOM (#1997).
 *
 * DOM -> TOML 1.0.0 text for the document's first root (a table). The
 * representation ledger lives on yeptris_toml_emit in the public header;
 * this TU owns the walking and the spelling rules:
 *
 *   - layout: each table body writes key/value lines for scalars and
 *     plain arrays in DOM order, then `[table]` headers for nested
 *     mappings and `[[array-of-tables]]` headers for non-empty sequences
 *     whose elements are all mappings, in DOM order (TOML cannot return
 *     to a parent table after a child header, so subheaders always
 *     follow the body);
 *   - mappings inside arrays or inline tables are inline tables
 *     `{ a = 1 }`; arrays are single-line `[a, b]`;
 *   - keys: bare `[A-Za-z0-9_-]+`, else basic-quoted with escapes;
 *     header paths join segments with '.';
 *   - strings: valid UTF-8 required; single-line basic by default, a
 *     literal when the text holds a backslash and no single quote or
 *     control character, multiline basic when the text holds a newline
 *     (multiline literal under the same backslash rule);
 *   - integers: the DOM text verbatim when it is a valid TOML integer
 *     literal (decimal / 0x / 0o / 0b), else decoded to decimal;
 *   - floats: inf/-inf/nan for the non-finite words, a valid TOML float
 *     literal verbatim, else decoded and re-spelled shortest;
 *   - booleans: the resolver word table's true/false;
 *   - date-times: toml:* tags validated against their kind and written
 *     verbatim; a foreign timestamp whose text matches a TOML date/time
 *     grammar is written bare, else as a string;
 *   - null and aliases are UNSUPPORTED; nesting past the DOM depth
 *     guard is DEPTH.
 *
 * One growable output buffer, one recursive walk; every failure sets the
 * status + message and unwinds, so a non-OK return leaves no allocation
 * with the caller.
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/resolve.h>
#include <yeptris/toml.h>

#include "../common/error.h"
#include "../doc.h"
#include "../dom/dom.h"
#include "../emit/float/api.h"
#include "../encoding/encoding.h"
#include "../resolve/resolver.h"

#define TOML_TAG_ODT "toml:offset-datetime"
#define TOML_TAG_LDT "toml:local-datetime"
#define TOML_TAG_LD "toml:local-date"
#define TOML_TAG_LT "toml:local-time"

enum { TE_ODT = 0, TE_LDT = 1, TE_LD = 2, TE_LT = 3 };

typedef struct {
    char* p;
    size_t len;
    size_t cap;
    int oom;
    YeptrisStatus status;
    char msg[YEP_ERROR_MSG_MAX];
    const yep_dom* d;
    int compat; /* the document's resolver is the 1.1 compat family */
    yep_view path[YEP_DOM_MAX_DEPTH + 2];
} temit;

/* ---- status + output buffer ----------------------------------------- */

static int te_failf(temit* e, YeptrisStatus st, const char* fmt, ...) {
    if (e->status == YEPTRIS_OK) {
        e->status = st;
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(e->msg, sizeof e->msg, fmt, ap);
        va_end(ap);
    }
    return 0;
}

static int te_oom(temit* e) {
    e->oom = 1;
    return te_failf(e, YEPTRIS_ERROR_MEMORY, "toml emit: out of memory");
}

static int te_reserve(temit* e, size_t extra) {
    if (e->oom) {
        return 0;
    }
    if (e->len > SIZE_MAX - 2 || extra > SIZE_MAX - e->len - 2) {
        return te_oom(e);
    }
    size_t need = e->len + extra + 1;
    if (need <= e->cap) {
        return 1;
    }
    size_t cap = e->cap != 0 ? e->cap : 64;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            return te_oom(e);
        }
        cap *= 2;
    }
    char* np = realloc(e->p, cap);
    if (np == NULL) {
        return te_oom(e);
    }
    e->p = np;
    e->cap = cap;
    return 1;
}

static int te_put(temit* e, const char* s, size_t n) {
    if (n == 0) {
        return 1;
    }
    if (!te_reserve(e, n)) {
        return 0;
    }
    memcpy(e->p + e->len, s, n);
    e->len += n;
    e->p[e->len] = '\0';
    return 1;
}

static int te_putc(temit* e, char c) {
    return te_put(e, &c, 1);
}

static int te_put_hex_escape(temit* e, unsigned char c) {
    static const char hexdig[] = "0123456789ABCDEF";
    char b[6];
    b[0] = '\\';
    b[1] = 'u';
    b[2] = '0';
    b[3] = '0';
    b[4] = hexdig[(c >> 4) & 0x0Fu];
    b[5] = hexdig[c & 0x0Fu];
    return te_put(e, b, sizeof b);
}

/* ---- strings --------------------------------------------------------- */

/* Single-line basic string body: every byte that must be escaped, escaped;
 * the rest copied verbatim (UTF-8 was validated by the caller). */
static int te_put_basic_body(temit* e, const char* p, size_t n) {
    size_t run = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        const char* esc = NULL;
        size_t esclen = 0;
        switch (c) {
        case '"':
            esc = "\\\"";
            esclen = 2;
            break;
        case '\\':
            esc = "\\\\";
            esclen = 2;
            break;
        case '\b':
            esc = "\\b";
            esclen = 2;
            break;
        case '\t':
            esc = "\\t";
            esclen = 2;
            break;
        case '\n':
            esc = "\\n";
            esclen = 2;
            break;
        case '\f':
            esc = "\\f";
            esclen = 2;
            break;
        case '\r':
            esc = "\\r";
            esclen = 2;
            break;
        default:
            break;
        }
        if (esc == NULL && (c < 0x20 || c == 0x7F)) {
            if (run > 0) {
                if (!te_put(e, p + i - run, run)) {
                    return 0;
                }
                run = 0;
            }
            if (!te_put_hex_escape(e, c)) {
                return 0;
            }
            continue;
        }
        if (esc == NULL) {
            run++;
            continue;
        }
        if (run > 0) {
            if (!te_put(e, p + i - run, run)) {
                return 0;
            }
            run = 0;
        }
        if (!te_put(e, esc, esclen)) {
            return 0;
        }
    }
    if (run > 0 && !te_put(e, p + n - run, run)) {
        return 0;
    }
    return 1;
}

/* Multiline basic string body: LF stays raw; every backslash is escaped
 * (so no line-ending-backslash rule can fire); a run of three or more
 * quotation marks is escaped quote by quote (a raw triple would close the
 * string); one or two raw quotes — including at the end, where they merge
 * with the closing delimiter into a legal 4/5-quote run — pass through. */
static int te_put_ml_basic_body(temit* e, const char* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)p[i];
        if (c == '"') {
            size_t k = 1;
            while (i + k < n && p[i + k] == '"') {
                k++;
            }
            if (k >= 3) {
                for (size_t j = 0; j < k; j++) {
                    if (!te_put(e, "\\\"", 2)) {
                        return 0;
                    }
                }
            } else if (!te_put(e, p + i, k)) {
                return 0;
            }
            i += k;
            continue;
        }
        if (c == '\n') {
            if (!te_putc(e, '\n')) {
                return 0;
            }
        } else if (c == '\\') {
            if (!te_put(e, "\\\\", 2)) {
                return 0;
            }
        } else if (c == '\b') {
            if (!te_put(e, "\\b", 2)) {
                return 0;
            }
        } else if (c == '\t') {
            if (!te_put(e, "\\t", 2)) {
                return 0;
            }
        } else if (c == '\f') {
            if (!te_put(e, "\\f", 2)) {
                return 0;
            }
        } else if (c == '\r') {
            if (!te_put(e, "\\r", 2)) {
                return 0;
            }
        } else if (c < 0x20 || c == 0x7F) {
            if (!te_put_hex_escape(e, c)) {
                return 0;
            }
        } else if (!te_putc(e, (char)c)) {
            return 0;
        }
        i++;
    }
    return 1;
}

/* A single-line literal '...' takes the bytes raw: no single quote and no
 * control character other than tab. */
static int te_literal_ok_single(const char* p, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\'' || c == 0x7F || (c < 0x20 && c != '\t')) {
            return 0;
        }
    }
    return 1;
}

/* A multiline literal '''...''' takes the bytes raw: no run of three
 * apostrophes and no control character other than tab and LF. */
static int te_literal_ok_multi(const char* p, size_t n) {
    size_t quotes = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\'') {
            quotes++;
            if (quotes >= 3) {
                return 0;
            }
        } else {
            quotes = 0;
        }
        if (c == 0x7F || (c < 0x20 && c != '\t' && c != '\n')) {
            return 0;
        }
    }
    return 1;
}

static int te_put_string(temit* e, const char* p, uint32_t n32) {
    size_t n = (size_t)n32;
    if (n > 0 && !yep_utf8_validate((const unsigned char*)p, n, NULL)) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED, "toml emit: string is not valid UTF-8");
    }
    int has_nl = 0;
    int has_bs = 0;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == '\n') {
            has_nl = 1;
        } else if (p[i] == '\\') {
            has_bs = 1;
        }
    }
    if (!has_nl) {
        if (has_bs && te_literal_ok_single(p, n)) {
            if (!te_putc(e, '\'') || !te_put(e, p, n)) {
                return 0;
            }
            return te_putc(e, '\'');
        }
        if (!te_putc(e, '"') || !te_put_basic_body(e, p, n)) {
            return 0;
        }
        return te_putc(e, '"');
    }
    if (has_bs && te_literal_ok_multi(p, n)) {
        if (!te_put(e, "'''\n", 4) || !te_put(e, p, n)) {
            return 0;
        }
        return te_put(e, "'''", 3);
    }
    if (!te_put(e, "\"\"\"\n", 4) || !te_put_ml_basic_body(e, p, n)) {
        return 0;
    }
    return te_put(e, "\"\"\"", 3);
}

/* ---- keys ------------------------------------------------------------ */

static int te_bare_key_ok(const char* p, size_t n) {
    if (n == 0) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static int te_put_key(temit* e, yep_view k) {
    if (te_bare_key_ok(k.p, (size_t)k.len)) {
        return te_put(e, k.p, (size_t)k.len);
    }
    if (k.len > 0 && !yep_utf8_validate((const unsigned char*)k.p, (size_t)k.len, NULL)) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED, "toml emit: key is not valid UTF-8");
    }
    if (!te_putc(e, '"') || !te_put_basic_body(e, k.p, (size_t)k.len)) {
        return 0;
    }
    return te_putc(e, '"');
}

static int te_put_path(temit* e, const yep_view* segs, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && !te_putc(e, '.')) {
            return 0;
        }
        if (!te_put_key(e, segs[i])) {
            return 0;
        }
    }
    return 1;
}

/* ---- numbers --------------------------------------------------------- */

static int te_toml_base_digit(unsigned char c) {
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'f') {
        return (int)(c - 'a' + 10);
    }
    if (c >= 'A' && c <= 'F') {
        return (int)(c - 'A' + 10);
    }
    return -1;
}

/* DIGIT *( DIGIT / "_" DIGIT ): underscores only between digits; leading
 * zeros allowed (TOML's zero-prefixable-int). */
static int te_digit_run_between(const char* s, size_t n, size_t* ip) {
    size_t i = *ip;
    if (i >= n || s[i] < '0' || s[i] > '9') {
        return 0;
    }
    i++;
    while (i < n) {
        if (s[i] >= '0' && s[i] <= '9') {
            i++;
        } else if (s[i] == '_') {
            if (i + 1 >= n || s[i + 1] < '0' || s[i + 1] > '9') {
                return 0;
            }
            i++;
        } else {
            break;
        }
    }
    *ip = i;
    return 1;
}

/* TOML dec-int's unsigned part: 0 / digit1-9 *( digit / "_" digit ) —
 * no leading zeros, no underscore next to the leading zero. */
static int te_dec_int_part(const char* s, size_t n, size_t* ip) {
    size_t i = *ip;
    if (i >= n || s[i] < '0' || s[i] > '9') {
        return 0;
    }
    if (s[i] == '0') {
        i++;
        if (i < n && ((s[i] >= '0' && s[i] <= '9') || s[i] == '_')) {
            return 0;
        }
        *ip = i;
        return 1;
    }
    return te_digit_run_between(s, n, ip);
}

/* A full TOML integer literal: dec-int (optional sign) / 0x / 0o / 0b
 * (no sign, underscore only between digits). */
static int te_toml_int_token(const char* s, size_t n) {
    if (n == 0) {
        return 0;
    }
    size_t i = 0;
    if (s[0] == '+' || s[0] == '-') {
        i = 1;
        if (i >= n) {
            return 0;
        }
    }
    if (i == 0 && n >= 3 && s[0] == '0' && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
        int base = s[1] == 'x' ? 16 : (s[1] == 'o' ? 8 : 2);
        size_t d = 2;
        if (s[d] == '_') {
            return 0;
        }
        int prev_digit = 0;
        for (; d < n; d++) {
            unsigned char c = (unsigned char)s[d];
            if (c == '_') {
                if (!prev_digit || d + 1 >= n) {
                    return 0;
                }
                prev_digit = 0;
                continue;
            }
            int v = te_toml_base_digit(c);
            if (v < 0 || v >= base) {
                return 0;
            }
            prev_digit = 1;
        }
        return prev_digit;
    }
    if (!te_dec_int_part(s, n, &i)) {
        return 0;
    }
    return i == n;
}

/* A full TOML float literal: dec-int followed by a fraction and/or an
 * exponent (the exponent may carry leading zeros). */
static int te_toml_float_token(const char* s, size_t n) {
    if (n == 0) {
        return 0;
    }
    size_t i = 0;
    if (s[0] == '+' || s[0] == '-') {
        i = 1;
        if (i >= n) {
            return 0;
        }
    }
    if (!te_dec_int_part(s, n, &i)) {
        return 0;
    }
    int has = 0;
    if (i < n && s[i] == '.') {
        has = 1;
        i++;
        if (!te_digit_run_between(s, n, &i)) {
            return 0;
        }
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        has = 1;
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) {
            i++;
        }
        if (!te_digit_run_between(s, n, &i)) {
            return 0;
        }
    }
    return has && i == n;
}

/* The non-finite words the DOM may carry: the TOML parse face's
 * "Infinity"/"-Infinity"/"NaN", YAML's ".inf"/"-.inf"/".nan" (and case
 * variants, through yep_tag_float_word), and the TOML words themselves.
 * Returns the TOML spelling ("inf"/"-inf"/"nan") or NULL. */
static const char* te_float_special_word(const char* p, uint32_t n) {
    const char* yw = yep_tag_float_word(p, n);
    if (yw != NULL) {
        if (yw[0] == '-') {
            return "-inf";
        }
        return yw[1] == 'i' ? "inf" : "nan";
    }
    static const struct {
        const char* text;
        const char* word;
    } words[] = {
        {"Infinity", "inf"}, {"-Infinity", "-inf"}, {"+Infinity", "inf"}, {"NaN", "nan"},
        {"+NaN", "nan"},     {"-NaN", "nan"},       {"inf", "inf"},       {"+inf", "inf"},
        {"-inf", "-inf"},    {"nan", "nan"},        {"+nan", "nan"},      {"-nan", "nan"},
    };
    for (size_t i = 0; i < sizeof words / sizeof words[0]; i++) {
        size_t wl = strlen(words[i].text);
        if ((size_t)n == wl && memcmp(p, words[i].text, wl) == 0) {
            return words[i].word;
        }
    }
    return NULL;
}

static int te_parse_double(const char* p, uint32_t n, double* out) {
    if (n == 0 || n > (1u << 20)) {
        return 0;
    }
    char stackbuf[128];
    char* buf = stackbuf;
    if ((size_t)n + 1 > sizeof stackbuf) {
        buf = malloc((size_t)n + 1);
        if (buf == NULL) {
            return 0;
        }
    }
    size_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == '_') {
            continue; /* YAML 1.1 digit separators */
        }
        buf[k++] = p[i];
    }
    buf[k] = '\0';
    char* end = NULL;
    double d = strtod(buf, &end);
    int ok = k > 0 && end != NULL && *end == '\0' && end != buf;
    if (buf != stackbuf) {
        free(buf);
    }
    if (!ok) {
        return 0;
    }
    *out = d;
    return 1;
}

/* ---- date/time grammar (mirrors the parse face's validator) ---------- */

static int te_digit_n(const char* s, size_t n, size_t* ip, int count, uint32_t* out) {
    size_t i = *ip;
    if (i + (size_t)count > n) {
        return 0;
    }
    uint32_t v = 0;
    for (int k = 0; k < count; k++) {
        unsigned char c = (unsigned char)s[i + (size_t)k];
        if (c < '0' || c > '9') {
            return 0;
        }
        v = v * 10u + (uint32_t)(c - '0');
    }
    *ip = i + (size_t)count;
    *out = v;
    return 1;
}

static int te_days_in_month(uint32_t y, uint32_t m) {
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) {
        return 0;
    }
    if (m == 2 && ((y % 4u == 0 && y % 100u != 0) || y % 400u == 0)) {
        return 29;
    }
    return (int)days[m - 1];
}

static int te_dt_date(const char* s, size_t n, size_t* ip) {
    size_t i = *ip;
    uint32_t y = 0, mo = 0, d = 0;
    if (!te_digit_n(s, n, &i, 4, &y)) {
        return 0;
    }
    if (i >= n || s[i] != '-') {
        return 0;
    }
    i++;
    if (!te_digit_n(s, n, &i, 2, &mo) || mo < 1 || mo > 12) {
        return 0;
    }
    if (i >= n || s[i] != '-') {
        return 0;
    }
    i++;
    if (!te_digit_n(s, n, &i, 2, &d) || d < 1 || d > (uint32_t)te_days_in_month(y, mo)) {
        return 0;
    }
    *ip = i;
    return 1;
}

static int te_dt_time(const char* s, size_t n, size_t* ip) {
    size_t i = *ip;
    uint32_t hh = 0, mm = 0, ss = 0;
    if (!te_digit_n(s, n, &i, 2, &hh) || hh > 23) {
        return 0;
    }
    if (i >= n || s[i] != ':') {
        return 0;
    }
    i++;
    if (!te_digit_n(s, n, &i, 2, &mm) || mm > 59) {
        return 0;
    }
    if (i >= n || s[i] != ':') {
        return 0;
    }
    i++;
    if (!te_digit_n(s, n, &i, 2, &ss) || ss > 59) {
        return 0;
    }
    if (i < n && s[i] == '.') {
        i++;
        if (i >= n || s[i] < '0' || s[i] > '9') {
            return 0;
        }
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            i++;
        }
    }
    *ip = i;
    return 1;
}

static int te_dt_offset(const char* s, size_t n, size_t* ip, int* has) {
    size_t i = *ip;
    *has = 0;
    if (i >= n) {
        return 1;
    }
    if (s[i] == 'Z' || s[i] == 'z') {
        *ip = i + 1;
        *has = 1;
        return 1;
    }
    if (s[i] == '+' || s[i] == '-') {
        uint32_t hh = 0, mm = 0;
        i++;
        if (!te_digit_n(s, n, &i, 2, &hh) || hh > 23) {
            return 0;
        }
        if (i >= n || s[i] != ':') {
            return 0;
        }
        i++;
        if (!te_digit_n(s, n, &i, 2, &mm) || mm > 59) {
            return 0;
        }
        *ip = i;
        *has = 1;
        return 1;
    }
    return 1;
}

static int te_looks_time_at(const char* s, size_t n, size_t at) {
    if (at + 3 > n) {
        return 0;
    }
    return s[at] >= '0' && s[at] <= '9' && s[at + 1] >= '0' && s[at + 1] <= '9' && s[at + 2] == ':';
}

/* The four TOML date/time kinds (TE_*) for a full span, or -1. */
static int te_datetime_kind(const char* s, size_t n) {
    if (n == 0) {
        return -1;
    }
    size_t i = 0;
    if (n >= 5 && s[4] == '-' && s[0] >= '0' && s[0] <= '9' && s[1] >= '0' && s[1] <= '9' &&
        s[2] >= '0' && s[2] <= '9' && s[3] >= '0' && s[3] <= '9') {
        if (!te_dt_date(s, n, &i)) {
            return -1;
        }
        int has_time = 0;
        if (i < n && (s[i] == 'T' || s[i] == 't')) {
            i++;
            has_time = 1;
        } else if (i < n && s[i] == ' ' && te_looks_time_at(s, n, i + 1)) {
            i++;
            has_time = 1;
        }
        if (!has_time) {
            return i == n ? TE_LD : -1;
        }
        if (!te_dt_time(s, n, &i)) {
            return -1;
        }
        int off = 0;
        if (!te_dt_offset(s, n, &i, &off)) {
            return -1;
        }
        if (i != n) {
            return -1;
        }
        return off ? TE_ODT : TE_LDT;
    }
    if (!te_dt_time(s, n, &i)) {
        return -1;
    }
    return i == n ? TE_LT : -1;
}

static int te_toml_tag_kind(const char* p, uint32_t n) {
    static const struct {
        const char* tag;
        int kind;
    } tags[] = {
        {TOML_TAG_ODT, TE_ODT},
        {TOML_TAG_LDT, TE_LDT},
        {TOML_TAG_LD, TE_LD},
        {TOML_TAG_LT, TE_LT},
    };
    for (size_t i = 0; i < sizeof tags / sizeof tags[0]; i++) {
        size_t tl = strlen(tags[i].tag);
        if ((size_t)n == tl && memcmp(p, tags[i].tag, tl) == 0) {
            return tags[i].kind;
        }
    }
    return -1;
}

/* ---- scalar spellings ------------------------------------------------ */

/* One radix digit accumulated with the int64 magnitude limit. */
static int te_acc_i64(uint64_t* acc, uint64_t limit, uint64_t base, uint64_t d) {
    if (*acc > (limit - d) / base) {
        return 0;
    }
    *acc = *acc * base + d;
    return 1;
}

static int64_t te_signed_mag(uint64_t acc, int neg) {
    if (neg) {
        return acc == (uint64_t)INT64_MAX + 1u ? INT64_MIN : -(int64_t)acc;
    }
    return (int64_t)acc;
}

/* The psych/YAML 1.1 integer forms the resolver's compat reader accepts
 * without an int64 range check (digit separators, leading-0 octal, 0b,
 * sexagesimal; 0x/0o included for completeness): decoded here with the
 * range enforced, matching yep_tag_int64's compat grammar. Returns 1 and
 * *out when the text is such a form and fits the 64-bit signed range. */
static int te_decode_compat_int(const char* p, uint32_t n, int64_t* out) {
    char buf[64];
    if (n == 0 || n >= sizeof buf) {
        return 0;
    }
    size_t k = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == '_' || p[i] == ',') {
            continue;
        }
        buf[k++] = p[i];
    }
    buf[k] = '\0';
    size_t i = 0;
    int neg = 0;
    if (buf[i] == '-' || buf[i] == '+') {
        neg = buf[i] == '-';
        i++;
    }
    if (i >= k) {
        return 0;
    }
    uint64_t limit = neg ? (uint64_t)INT64_MAX + 1u : (uint64_t)INT64_MAX;
    uint64_t acc = 0;
    if (k - i > 2 && buf[i] == '0' &&
        (buf[i + 1] == 'x' || buf[i + 1] == 'o' || buf[i + 1] == 'b')) {
        uint64_t base = buf[i + 1] == 'x' ? 16u : (buf[i + 1] == 'o' ? 8u : 2u);
        for (size_t j = i + 2; j < k; j++) {
            int d = te_toml_base_digit((unsigned char)buf[j]);
            if (d < 0 || (uint64_t)d >= base || !te_acc_i64(&acc, limit, base, (uint64_t)d)) {
                return 0;
            }
        }
        *out = te_signed_mag(acc, neg);
        return 1;
    }
    int has_colon = 0;
    for (size_t j = i; j < k; j++) {
        if (buf[j] == ':') {
            has_colon = 1;
            break;
        }
    }
    if (has_colon) {
        size_t j = i;
        int first = 1;
        int groups = 0;
        while (j < k) {
            size_t start = j;
            while (j < k && buf[j] >= '0' && buf[j] <= '9') {
                j++;
            }
            size_t gd = j - start;
            if (gd == 0 || (!first && gd > 2)) {
                return 0;
            }
            uint64_t g = 0;
            for (size_t t = start; t < j; t++) {
                g = g * 10u + (uint64_t)(buf[t] - '0');
            }
            if (first) {
                if (!te_acc_i64(&acc, limit, 1u, g)) {
                    return 0;
                }
            } else {
                if (g > 59u || !te_acc_i64(&acc, limit, 60u, g)) {
                    return 0;
                }
                groups++;
            }
            first = 0;
            if (j < k) {
                if (buf[j] != ':') {
                    return 0;
                }
                j++;
                if (j == k) {
                    return 0;
                }
            }
        }
        if (groups < 1) {
            return 0;
        }
        *out = te_signed_mag(acc, neg);
        return 1;
    }
    uint64_t base = 10u;
    size_t dstart = i;
    if (k - i >= 2 && buf[i] == '0') {
        base = 8u; /* leading-0 octal */
        dstart = i + 1;
    }
    for (size_t j = dstart; j < k; j++) {
        if (buf[j] < '0' || buf[j] > '9') {
            return 0;
        }
        uint64_t d = (uint64_t)(buf[j] - '0');
        if (d >= base || !te_acc_i64(&acc, limit, base, d)) {
            return 0;
        }
    }
    *out = te_signed_mag(acc, neg);
    return 1;
}

static int te_put_int(temit* e, const char* p, uint32_t n) {
    /* Range first: a syntactically valid literal still has to fit TOML's
     * 64-bit signed integer (an out-of-range token would emit a document
     * the parse face rejects). The document's resolver family decides the
     * digit forms; the strict reader range-checks the core-12 ones, the
     * compat decoder the psych-only ones. */
    int64_t v = 0;
    int ok = e->compat ? te_decode_compat_int(p, n, &v) : (yep_tag_int64(p, n, 0, &v) == 0);
    if (!ok) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                        "toml emit: integer is not a TOML literal and does not fit a 64-bit signed "
                        "integer");
    }
    if (te_toml_int_token(p, (size_t)n)) {
        return te_put(e, p, (size_t)n);
    }
    char buf[24];
    int len = snprintf(buf, sizeof buf, "%lld", (long long)v);
    if (len <= 0 || (size_t)len >= sizeof buf) {
        return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: integer formatting failed");
    }
    return te_put(e, buf, (size_t)len);
}

static int te_put_float(temit* e, const char* p, uint32_t n) {
    const char* word = te_float_special_word(p, n);
    if (word != NULL) {
        return te_put(e, word, strlen(word));
    }
    if (te_toml_float_token(p, (size_t)n)) {
        return te_put(e, p, (size_t)n);
    }
    double d = 0.0;
    if (!te_parse_double(p, n, &d)) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED, "toml emit: float text is not a number");
    }
    if (d != d) {
        return te_put(e, "nan", 3);
    }
    if (d > 1.7976931348623157e308) {
        return te_put(e, "inf", 3);
    }
    if (d < -1.7976931348623157e308) {
        return te_put(e, "-inf", 4);
    }
    char buf[32];
    int len = yep_d2s_shortest(d, buf);
    if (len <= 0 || len >= (int)sizeof buf) {
        return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: float printer failed");
    }
    if (te_toml_float_token(buf, (size_t)len)) {
        return te_put(e, buf, (size_t)len);
    }
    if (len <= (int)sizeof buf - 3 && memchr(buf, '.', (size_t)len) == NULL &&
        memchr(buf, 'e', (size_t)len) == NULL && memchr(buf, 'E', (size_t)len) == NULL) {
        buf[len++] = '.';
        buf[len++] = '0';
        if (te_toml_float_token(buf, (size_t)len)) {
            return te_put(e, buf, (size_t)len);
        }
    }
    return te_failf(e, YEPTRIS_ERROR_INTERNAL,
                    "toml emit: float printer produced an invalid token");
}

static int te_put_bool(temit* e, const char* p, uint32_t n) {
    int bv = yep_tag_bool_value(p, n);
    if (bv < 0) {
        return te_put_string(e, p, n);
    }
    return te_put(e, bv ? "true" : "false", bv ? 4 : 5);
}

static int te_put_timestamp(temit* e, yep_view v, yep_view tag) {
    int want = te_toml_tag_kind(tag.p, tag.len);
    if (want >= 0) {
        if (te_datetime_kind(v.p, (size_t)v.len) != want) {
            return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                            "toml emit: malformed toml date-time value");
        }
        return te_put(e, v.p, (size_t)v.len);
    }
    if (tag.len >= 5 && tag.p != NULL && memcmp(tag.p, "toml:", 5) == 0) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED, "toml emit: unknown toml date-time tag");
    }
    if (te_datetime_kind(v.p, (size_t)v.len) >= 0) {
        return te_put(e, v.p, (size_t)v.len); /* a foreign timestamp in a TOML form */
    }
    return te_put_string(e, v.p, v.len);
}

static int te_emit_scalar(temit* e, const yep_dnode* n) {
    const yep_dom* d = e->d;
    yep_view v = yep_dom_view(d, n->value);
    switch (n->tag_id) {
    case YEPTRIS_TAG_INT:
        return te_put_int(e, v.p, v.len);
    case YEPTRIS_TAG_FLOAT:
        return te_put_float(e, v.p, v.len);
    case YEPTRIS_TAG_BOOL:
        return te_put_bool(e, v.p, v.len);
    case YEPTRIS_TAG_TIMESTAMP:
        return te_put_timestamp(e, v, yep_dom_view(d, n->tag));
    case YEPTRIS_TAG_NULL:
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                        "toml emit: null values have no TOML representation");
    case YEPTRIS_TAG_STR:
    default:
        return te_put_string(e, v.p, v.len);
    }
}

/* ---- mapping pairs: gather + duplicate-key gate ---------------------- */

/* Collects a mapping's children (key, value, ...) into a malloc'd array
 * (caller frees; NULL when the table is empty). Verifies the chain is
 * balanced and every key is a scalar (TOML keys are strings). */
static int te_gather_pairs(temit* e, uint32_t map, uint32_t** out_kids, uint32_t* out_pairs) {
    *out_kids = NULL;
    *out_pairs = 0;
    const yep_dnode* n = &e->d->nodes[map];
    if (n->kind != YEP_DOM_MAPPING) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED, "toml emit: a TOML table must be a mapping");
    }
    if ((n->count & 1u) != 0) {
        return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: unbalanced mapping chain");
    }
    uint32_t pairs = n->count / 2;
    if (pairs == 0) {
        return 1;
    }
    /* Portable size overflow guard (a constant SIZE_MAX compare against a
     * uint32_t trips -Wtype-limits on 64-bit): the multiplication wrapping
     * back to anything but `pairs` means the byte count did not fit. */
    size_t kids_bytes = (size_t)pairs * 2 * sizeof(uint32_t);
    if (kids_bytes / (2 * sizeof(uint32_t)) != (size_t)pairs) {
        return te_failf(e, YEPTRIS_ERROR_MEMORY, "toml emit: table too large");
    }
    uint32_t* kids = malloc(kids_bytes);
    if (kids == NULL) {
        return te_failf(e, YEPTRIS_ERROR_MEMORY, "toml emit: out of memory");
    }
    uint32_t c = n->first_child;
    for (uint32_t i = 0; i < pairs * 2; i++) {
        if (c == UINT32_MAX) {
            free(kids);
            return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: mapping chain short");
        }
        kids[i] = c;
        c = e->d->nodes[c].next_sibling;
    }
    if (c != UINT32_MAX) {
        free(kids);
        return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: mapping chain long");
    }
    for (uint32_t p = 0; p < pairs; p++) {
        if (e->d->nodes[kids[2 * p]].kind != YEP_DOM_SCALAR) {
            free(kids);
            return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                            "toml emit: mapping keys must be strings");
        }
    }
    *out_kids = kids;
    *out_pairs = pairs;
    return 1;
}

/* A TOML table cannot repeat a key (the parse face rejects duplicates; a
 * builder or a YAML source can carry them). Linear scan for small tables,
 * an open-addressed hash set for wide ones. */
static int te_keys_unique(temit* e, const uint32_t* kids, uint32_t pairs) {
    const yep_dom* d = e->d;
    if (pairs <= 1) {
        return 1;
    }
    if (pairs <= 16) {
        for (uint32_t i = 1; i < pairs; i++) {
            yep_view a = yep_dom_view(d, d->nodes[kids[2 * i]].value);
            for (uint32_t j = 0; j < i; j++) {
                yep_view b = yep_dom_view(d, d->nodes[kids[2 * j]].value);
                if (a.len == b.len && (a.len == 0 || memcmp(a.p, b.p, a.len) == 0)) {
                    return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                                    "toml emit: duplicate key '%.*s' has no TOML representation",
                                    (int)(a.len < 48 ? a.len : 48), a.len > 0 ? a.p : "");
                }
            }
        }
        return 1;
    }
    size_t cap = 32;
    while (cap < (size_t)pairs * 2) {
        if (cap > SIZE_MAX / 2) {
            return te_failf(e, YEPTRIS_ERROR_MEMORY, "toml emit: table too large");
        }
        cap *= 2;
    }
    uint32_t* slots = malloc(cap * sizeof(uint32_t));
    if (slots == NULL) {
        return te_failf(e, YEPTRIS_ERROR_MEMORY, "toml emit: out of memory");
    }
    for (size_t k = 0; k < cap; k++) {
        slots[k] = UINT32_MAX;
    }
    for (uint32_t i = 0; i < pairs; i++) {
        yep_view a = yep_dom_view(d, d->nodes[kids[2 * i]].value);
        uint32_t h = 2166136261u;
        for (uint32_t k = 0; k < a.len; k++) {
            h ^= (unsigned char)a.p[k];
            h *= 16777619u;
        }
        size_t slot = (size_t)h & (cap - 1);
        for (;;) {
            uint32_t ent = slots[slot];
            if (ent == UINT32_MAX) {
                slots[slot] = i;
                break;
            }
            yep_view b = yep_dom_view(d, d->nodes[kids[2 * ent]].value);
            if (a.len == b.len && (a.len == 0 || memcmp(a.p, b.p, a.len) == 0)) {
                free(slots);
                return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                                "toml emit: duplicate key '%.*s' has no TOML representation",
                                (int)(a.len < 48 ? a.len : 48), a.len > 0 ? a.p : "");
            }
            slot = (slot + 1) & (cap - 1);
        }
    }
    free(slots);
    return 1;
}

/* ---- the walk -------------------------------------------------------- */

/* Non-empty sequence whose elements are all mappings: an
 * array-of-tables in table position. */
static int te_is_aot_seq(const yep_dom* d, uint32_t id) {
    const yep_dnode* n = &d->nodes[id];
    if (n->kind != YEP_DOM_SEQUENCE || n->count == 0) {
        return 0;
    }
    uint32_t c = n->first_child;
    for (uint32_t i = 0; i < n->count; i++) {
        if (c == UINT32_MAX || d->nodes[c].kind != YEP_DOM_MAPPING) {
            return 0;
        }
        c = d->nodes[c].next_sibling;
    }
    return 1;
}

static int te_put_header(temit* e, const yep_view* path, size_t plen, int aot) {
    if (e->len > 0 && !te_putc(e, '\n')) {
        return 0;
    }
    if (!te_putc(e, '[') || (aot && !te_putc(e, '['))) {
        return 0;
    }
    if (!te_put_path(e, path, plen)) {
        return 0;
    }
    if (!te_putc(e, ']') || (aot && !te_putc(e, ']'))) {
        return 0;
    }
    return te_putc(e, '\n');
}

static int te_emit_inline_value(temit* e, uint32_t id, int depth);
static int te_emit_inline_table(temit* e, uint32_t map, int depth);

/* Table position: key/value lines (scalars and plain arrays, DOM order),
 * then `[table]` / `[[array-of-tables]]` headers (DOM order). */
static int te_emit_table_contents(temit* e, uint32_t map, size_t plen, int depth) {
    const yep_dom* d = e->d;
    if (depth >= YEP_DOM_MAX_DEPTH) {
        return te_failf(e, YEPTRIS_ERROR_DEPTH, "toml emit: nesting exceeds the depth guard");
    }
    uint32_t* kids = NULL;
    uint32_t pairs = 0;
    if (!te_gather_pairs(e, map, &kids, &pairs)) {
        free(kids);
        return 0;
    }
    if (!te_keys_unique(e, kids, pairs)) {
        free(kids);
        return 0;
    }
    for (uint32_t i = 0; i < pairs; i++) {
        uint32_t key_id = kids[2 * i];
        uint32_t val_id = kids[2 * i + 1];
        const yep_dnode* vn = &d->nodes[val_id];
        if (vn->kind == YEP_DOM_MAPPING || te_is_aot_seq(d, val_id)) {
            continue;
        }
        if (!te_put_key(e, yep_dom_view(d, d->nodes[key_id].value)) || !te_put(e, " = ", 3) ||
            !te_emit_inline_value(e, val_id, depth + 1) || !te_putc(e, '\n')) {
            free(kids);
            return 0;
        }
    }
    for (uint32_t i = 0; i < pairs; i++) {
        uint32_t key_id = kids[2 * i];
        uint32_t val_id = kids[2 * i + 1];
        const yep_dnode* vn = &d->nodes[val_id];
        int is_map = vn->kind == YEP_DOM_MAPPING;
        int is_aot = !is_map && te_is_aot_seq(d, val_id);
        if (!is_map && !is_aot) {
            continue;
        }
        if (plen >= YEP_DOM_MAX_DEPTH) {
            free(kids);
            return te_failf(e, YEPTRIS_ERROR_DEPTH, "toml emit: nesting exceeds the depth guard");
        }
        e->path[plen] = yep_dom_view(d, d->nodes[key_id].value);
        if (is_map) {
            if (!te_put_header(e, e->path, plen + 1, 0) ||
                !te_emit_table_contents(e, val_id, plen + 1, depth + 1)) {
                free(kids);
                return 0;
            }
        } else {
            uint32_t c = vn->first_child;
            for (uint32_t k = 0; k < vn->count; k++) {
                if (c == UINT32_MAX) {
                    free(kids);
                    return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: sequence chain short");
                }
                if (!te_put_header(e, e->path, plen + 1, 1) ||
                    !te_emit_table_contents(e, c, plen + 1, depth + 1)) {
                    free(kids);
                    return 0;
                }
                c = d->nodes[c].next_sibling;
            }
            if (c != UINT32_MAX) {
                free(kids);
                return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: sequence chain long");
            }
        }
    }
    free(kids);
    return 1;
}

/* Value position inside an array or inline table: scalars, inline
 * arrays, inline tables. */
static int te_emit_inline_value(temit* e, uint32_t id, int depth) {
    const yep_dom* d = e->d;
    if (depth >= YEP_DOM_MAX_DEPTH) {
        return te_failf(e, YEPTRIS_ERROR_DEPTH, "toml emit: nesting exceeds the depth guard");
    }
    const yep_dnode* n = &d->nodes[id];
    if (n->kind == YEP_DOM_SCALAR) {
        return te_emit_scalar(e, n);
    }
    if (n->kind == YEP_DOM_SEQUENCE) {
        if (!te_putc(e, '[')) {
            return 0;
        }
        uint32_t c = n->first_child;
        for (uint32_t i = 0; i < n->count; i++) {
            if (c == UINT32_MAX) {
                return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: sequence chain short");
            }
            if (i > 0 && !te_put(e, ", ", 2)) {
                return 0;
            }
            if (!te_emit_inline_value(e, c, depth + 1)) {
                return 0;
            }
            c = d->nodes[c].next_sibling;
        }
        if (c != UINT32_MAX) {
            return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: sequence chain long");
        }
        return te_putc(e, ']');
    }
    if (n->kind == YEP_DOM_MAPPING) {
        return te_emit_inline_table(e, id, depth + 1);
    }
    if (n->kind == YEP_DOM_ALIAS) {
        return te_failf(e, YEPTRIS_ERROR_UNSUPPORTED,
                        "toml emit: alias values have no TOML representation");
    }
    return te_failf(e, YEPTRIS_ERROR_INTERNAL, "toml emit: unknown node kind");
}

static int te_emit_inline_table(temit* e, uint32_t map, int depth) {
    const yep_dom* d = e->d;
    if (depth >= YEP_DOM_MAX_DEPTH) {
        return te_failf(e, YEPTRIS_ERROR_DEPTH, "toml emit: nesting exceeds the depth guard");
    }
    uint32_t* kids = NULL;
    uint32_t pairs = 0;
    if (!te_gather_pairs(e, map, &kids, &pairs)) {
        free(kids);
        return 0;
    }
    if (!te_keys_unique(e, kids, pairs)) {
        free(kids);
        return 0;
    }
    if (!te_putc(e, '{')) {
        free(kids);
        return 0;
    }
    for (uint32_t i = 0; i < pairs; i++) {
        if (i == 0) {
            if (!te_putc(e, ' ')) {
                free(kids);
                return 0;
            }
        } else if (!te_put(e, ", ", 2)) {
            free(kids);
            return 0;
        }
        if (!te_put_key(e, yep_dom_view(d, d->nodes[kids[2 * i]].value)) || !te_put(e, " = ", 3) ||
            !te_emit_inline_value(e, kids[2 * i + 1], depth + 1)) {
            free(kids);
            return 0;
        }
    }
    if (pairs > 0 && !te_putc(e, ' ')) {
        free(kids);
        return 0;
    }
    free(kids);
    return te_putc(e, '}');
}

/* ---- public entry ---------------------------------------------------- */

YEPTRIS_API YeptrisStatus yeptris_toml_emit(YeptrisDocument handle, char** out, size_t* out_len) {
    if (out != NULL) {
        *out = NULL;
    }
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (handle == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "toml emit: document and out must be non-NULL");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_document* doc = (yeptris_document*)handle;
    yep_dom* d = yep_doc_dom(doc);
    if (d == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0,
                      "toml emit: the document tree could not be materialized");
        return YEPTRIS_ERROR_MEMORY;
    }
    if (d->dcount == 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "toml emit: the document has no root");
        return YEPTRIS_ERROR_ARG;
    }
    if (d->nodes[d->docs[0]].kind != YEP_DOM_MAPPING) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "toml emit: a TOML document's root must be a table");
        return YEPTRIS_ERROR_UNSUPPORTED;
    }
    temit e;
    memset(&e, 0, sizeof e);
    e.d = d;
    e.status = YEPTRIS_OK;
    e.compat = yep_dom_resolver(d) == yep_resolver_compat11() ? 1 : 0;
    int ok = te_emit_table_contents(&e, d->docs[0], 0, 0);
    if (ok && e.status == YEPTRIS_OK) {
        if (e.p == NULL) {
            e.p = malloc(1);
            if (e.p == NULL) {
                te_oom(&e);
                ok = 0;
            } else {
                e.p[0] = '\0';
            }
        } else {
            e.p[e.len] = '\0';
        }
    }
    if (!ok || e.status != YEPTRIS_OK) {
        free(e.p);
        YeptrisStatus st = e.status != YEPTRIS_OK ? e.status : YEPTRIS_ERROR_INTERNAL;
        yep_err_code code = st == YEPTRIS_ERROR_MEMORY
                                ? YEP_ERR_MEMORY
                                : (st == YEPTRIS_ERROR_DEPTH ? YEP_ERR_DEPTH : YEP_ERR_UNEXPECTED);
        yep_error_set(yep_error_tls(), code, 0, 0, 0, "%s",
                      e.msg[0] != '\0' ? e.msg : "toml emit failed");
        return st;
    }
    *out = e.p;
    if (out_len != NULL) {
        *out_len = e.len;
    }
    return YEPTRIS_OK;
}
