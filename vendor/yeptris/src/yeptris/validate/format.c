/* format.c — the JSON Schema 2020-12 format assertion vocabulary (#1996).
 *
 * The published format attributes (validation spec section 7.3), each
 * a syntactic check over the instance string: 1 valid, 0 invalid, -1
 * not a recognized format attribute. The caller (jsonschema.c) decides
 * the unknown-format verdict from the dialect: ignored under a forced
 * assertion in the format-annotation vocabulary, a diagnostic under the
 * format-assertion vocabulary (spec 7.2.3).
 *
 * The checks are syntactic only (spec 7.2.2): no network, no files, no
 * DNS. They follow the cited RFCs:
 *   date-time / date / time / duration   RFC 3339 (section 5.6 + App. A)
 *   email / idn-email                    RFC 5321/5322 dot-atom + RFC 6531
 *   hostname / idn-hostname              RFC 1123 + RFC 5890-5893 + UTS 46
 *   ipv4 / ipv6                          RFC 2673 / RFC 4291 / RFC 3986
 *   uri / uri-reference                  RFC 3986
 *   iri / iri-reference                  RFC 3987
 *   uuid                                 RFC 4122
 *   uri-template                         RFC 6570
 *   json-pointer                         RFC 6901
 *   relative-json-pointer                draft-handrews-relative-json-pointer
 *   regex                                ECMA-262 pattern grammar (non-unicode)
 *
 * IDNA (idn-hostname, hostname's A-labels, idn-email's domain) rides
 * the generated Unicode 13.0.0 tables in idna_props.inc: the RFC 5892
 * derived property, the RFC 5892 Appendix A contextual rules, the RFC
 * 5893 Bidi rule, and RFC 3492 Punycode (decode + canonical re-encode).
 */
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "internal.h"

#include "idna_props.inc"

#define F_LEN(a) (sizeof(a) / sizeof((a)[0]))

static int f_digit(char c) {
    return c >= '0' && c <= '9';
}

static int f_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static int f_alnum(char c) {
    return f_alpha(c) || f_digit(c);
}

static int f_hex(char c) {
    return f_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* ---- UTF-8 ------------------------------------------------------------- */

/* Decodes one code point at *pos; 0 ok, -1 invalid/overlong. */
static int f_utf8_next(const char* s, size_t n, size_t* pos, uint32_t* cp) {
    size_t i = *pos;
    if (i >= n) {
        return -1;
    }
    unsigned char b = (unsigned char)s[i];
    if (b < 0x80) {
        *cp = b;
        *pos = i + 1;
        return 0;
    }
    int need = 0;
    uint32_t v = 0;
    if ((b & 0xE0) == 0xC0) {
        need = 1;
        v = b & 0x1Fu;
    } else if ((b & 0xF0) == 0xE0) {
        need = 2;
        v = b & 0x0Fu;
    } else if ((b & 0xF8) == 0xF0) {
        need = 3;
        v = b & 0x07u;
    } else {
        return -1;
    }
    if (i + (size_t)need >= n) {
        return -1;
    }
    for (int k = 1; k <= need; k++) {
        unsigned char c = (unsigned char)s[i + (size_t)k];
        if ((c & 0xC0) != 0x80) {
            return -1;
        }
        v = (v << 6) | (uint32_t)(c & 0x3F);
    }
    if ((need == 1 && v < 0x80) || (need == 2 && v < 0x800) || (need == 3 && v < 0x10000)) {
        return -1; /* overlong */
    }
    if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
        return -1;
    }
    *cp = v;
    *pos = i + (size_t)need + 1;
    return 0;
}

/* ---- sorted range tables ----------------------------------------------- */

static int f_in_ranges(const uint32_t* t, size_t pairs, uint32_t cp) {
    size_t lo = 0, hi = pairs;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (t[mid * 2 + 1] < cp) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo < pairs && t[lo * 2] <= cp && cp <= t[lo * 2 + 1];
}

/* Sorted (lo, hi, class) triples: the class of cp, `dflt` when absent. */
static uint32_t f_triple_class(const uint32_t* t, size_t triples, uint32_t cp, uint32_t dflt) {
    size_t lo = 0, hi = triples;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (t[mid * 3 + 1] < cp) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo < triples && t[lo * 3] <= cp && cp <= t[lo * 3 + 1]) {
        return t[lo * 3 + 2];
    }
    return dflt;
}

/* ---- json-pointer (RFC 6901) ------------------------------------------- */

static int fmt_json_pointer(const char* s, size_t n) {
    if (n == 0) {
        return 1;
    }
    if (s[0] != '/') {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '~') {
            if (i + 1 >= n || (s[i + 1] != '0' && s[i + 1] != '1')) {
                return 0;
            }
            i++;
        }
    }
    return 1;
}

/* relative-json-pointer (draft-handrews-relative-json-pointer):
 * non-negative-integer ( "#" / json-pointer ). */
static int fmt_relative_json_pointer(const char* s, size_t n) {
    if (n == 0 || !f_digit(s[0])) {
        return 0;
    }
    size_t i = 1;
    if (s[0] != '0') {
        while (i < n && f_digit(s[i])) {
            i++;
        }
    }
    if (i == n) {
        return 1;
    }
    if (s[i] == '#') {
        return i + 1 == n;
    }
    if (s[i] == '/') {
        return fmt_json_pointer(s + i, n - i);
    }
    return 0;
}

/* ---- uuid (RFC 4122) ---------------------------------------------------- */

static int fmt_uuid(const char* s, size_t n) {
    if (n != 36) {
        return 0;
    }
    for (size_t i = 0; i < 36; i++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') {
                return 0;
            }
        } else if (!f_hex(s[i])) {
            return 0;
        }
    }
    return 1;
}

/* ---- ipv4 / ipv6 -------------------------------------------------------- */

static int fmt_ipv4(const char* s, size_t n) {
    int parts = 0, digits = 0, val = 0;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (f_digit(c)) {
            if (digits == 0 && c == '0' && i + 1 < n && f_digit(s[i + 1])) {
                return 0; /* a leading zero is not a dec-octet */
            }
            val = val * 10 + (c - '0');
            if (++digits > 3 || val > 255) {
                return 0;
            }
        } else if (c == '.') {
            if (digits == 0 || ++parts > 3) {
                return 0;
            }
            digits = 0;
            val = 0;
        } else {
            return 0;
        }
    }
    return parts == 3 && digits > 0;
}

/* One side of an IPv6 address ("h16:h16:..." possibly ending in an
 * embedded IPv4address, which counts as two groups). 1 ok. */
static int ipv6_side(const char* s, size_t n, int* groups, int* seen_v4) {
    *groups = 0;
    if (n == 0) {
        return 1;
    }
    size_t i = 0;
    for (;;) {
        size_t j = i;
        while (j < n && s[j] != ':') {
            j++;
        }
        size_t gl = j - i;
        if (gl == 0) {
            return 0;
        }
        int has_dot = 0;
        for (size_t k = i; k < j; k++) {
            if (s[k] == '.') {
                has_dot = 1;
                break;
            }
        }
        if (has_dot) {
            if (j != n || !fmt_ipv4(s + i, gl)) {
                return 0;
            }
            *groups += 2;
            *seen_v4 = 1;
        } else {
            if (gl > 4) {
                return 0;
            }
            for (size_t k = i; k < j; k++) {
                if (!f_hex(s[k])) {
                    return 0;
                }
            }
            (*groups)++;
        }
        if (j == n) {
            return 1;
        }
        i = j + 1;
        if (i == n) {
            return 0; /* a trailing ':' */
        }
    }
}

static int fmt_ipv6(const char* s, size_t n) {
    size_t dpos = n;
    for (size_t i = 0; i + 1 < n; i++) {
        if (s[i] == ':' && s[i + 1] == ':') {
            dpos = i;
            break;
        }
    }
    if (dpos == n) {
        int g = 0, v4 = 0;
        return ipv6_side(s, n, &g, &v4) && g == 8;
    }
    for (size_t i = dpos + 2; i + 1 < n; i++) {
        if (s[i] == ':' && s[i + 1] == ':') {
            return 0; /* a second "::" */
        }
    }
    int lg = 0, lv4 = 0, rg = 0, rv4 = 0;
    if (!ipv6_side(s, dpos, &lg, &lv4) || !ipv6_side(s + dpos + 2, n - dpos - 2, &rg, &rv4)) {
        return 0;
    }
    if (lv4) {
        return 0; /* the embedded IPv4 must end the address */
    }
    return lg + rg <= 7; /* "::" stands for at least one group */
}

/* ---- dates, times, durations (RFC 3339) --------------------------------- */

static int f_two_digits(const char* s, size_t n, size_t at, int* out) {
    if (at + 1 >= n || !f_digit(s[at]) || !f_digit(s[at + 1])) {
        return 0;
    }
    *out = (s[at] - '0') * 10 + (s[at + 1] - '0');
    return 1;
}

static int f_leap(int y) {
    return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

/* A full-date at s[0..10): YYYY-MM-DD, a real Gregorian date. */
static int fmt_date_at(const char* s, size_t n, int* ok) {
    *ok = 0;
    if (n != 10 || s[4] != '-' || s[7] != '-') {
        return 0;
    }
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (!f_digit(s[i])) {
            return 0;
        }
    }
    int y = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
    int m = 0, d = 0;
    f_two_digits(s, n, 5, &m);
    f_two_digits(s, n, 8, &d);
    if (m < 1 || m > 12 || d < 1) {
        return 0;
    }
    static const int mdays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int lim = mdays[m - 1] + (m == 2 && f_leap(y) ? 1 : 0);
    if (d > lim) {
        return 0;
    }
    *ok = 1;
    return 1;
}

/* A full-time at s[0..n): HH:MM:SS[.digits](Z|z|+HH:MM|-HH:MM) with the
 * RFC 3339 leap-second rule (second 60 only at 23:59 UTC). */
static int fmt_time_at(const char* s, size_t n) {
    if (n < 9) {
        return 0;
    }
    int hh = 0, mm = 0, ss = 0;
    if (!f_two_digits(s, n, 0, &hh) || s[2] != ':' || !f_two_digits(s, n, 3, &mm) || s[5] != ':' ||
        !f_two_digits(s, n, 6, &ss)) {
        return 0;
    }
    if (hh > 23 || mm > 59 || ss > 60) {
        return 0;
    }
    size_t i = 8;
    if (i < n && s[i] == '.') {
        i++;
        size_t start = i;
        while (i < n && f_digit(s[i])) {
            i++;
        }
        if (i == start) {
            return 0; /* a fraction with no digits */
        }
    }
    if (i >= n) {
        return 0; /* the offset is required */
    }
    int off_min = 0;
    if (s[i] == 'Z' || s[i] == 'z') {
        if (i + 1 != n) {
            return 0;
        }
    } else if (s[i] == '+' || s[i] == '-') {
        int oh = 0, om = 0;
        if (i + 6 != n || !f_two_digits(s, n, i + 1, &oh) || s[i + 3] != ':' ||
            !f_two_digits(s, n, i + 4, &om)) {
            return 0;
        }
        if (oh > 23 || om > 59) {
            return 0;
        }
        off_min = oh * 60 + om;
        if (s[i] == '-') {
            off_min = -off_min;
        }
    } else {
        return 0;
    }
    if (ss == 60) {
        /* leap seconds exist only at 23:59:60 UTC: the local minute
         * (hh:mm) minus the offset lands on 23:59 */
        int utc = hh * 60 + mm - off_min;
        utc %= 1440;
        if (utc < 0) {
            utc += 1440;
        }
        if (utc != 23 * 60 + 59) {
            return 0;
        }
    }
    return 1;
}

static int fmt_date(const char* s, size_t n) {
    int ok = 0;
    fmt_date_at(s, n, &ok);
    return ok;
}

static int fmt_time(const char* s, size_t n) {
    return fmt_time_at(s, n);
}

static int fmt_date_time(const char* s, size_t n) {
    int ok = 0;
    if (n < 11 || (s[10] != 'T' && s[10] != 't')) {
        return 0;
    }
    if (!fmt_date_at(s, 10, &ok) || !ok) {
        return 0;
    }
    return fmt_time_at(s + 11, n - 11);
}

/* duration: RFC 3339 Appendix A ABNF:
 *   dur-second = 1*DIGIT "S"
 *   dur-minute = 1*DIGIT "M" [dur-second]
 *   dur-hour   = 1*DIGIT "H" [dur-minute]
 *   dur-time   = "T" (dur-hour / dur-minute / dur-second)
 *   dur-day    = 1*DIGIT "D"
 *   dur-week   = 1*DIGIT "W"
 *   dur-month  = 1*DIGIT "M" [dur-day]
 *   dur-year   = 1*DIGIT "Y" [dur-month]
 *   dur-date   = (dur-day / dur-month / dur-year) [dur-time]
 *   duration   = "P" (dur-date / dur-time / dur-week)
 * Each parser returns the new offset, or (size_t)-1 on mismatch. */
#define F_NONE (~(size_t)0)

static size_t dur_digits(const char* s, size_t n, size_t p) {
    size_t start = p;
    while (p < n && f_digit(s[p])) {
        p++;
    }
    return p == start ? F_NONE : p;
}

static size_t dur_sec(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'S') {
        return F_NONE;
    }
    return p + 1;
}

static size_t dur_min(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'M') {
        return F_NONE;
    }
    p++;
    size_t q = dur_sec(s, n, p);
    return q != F_NONE ? q : p;
}

static size_t dur_hour(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'H') {
        return F_NONE;
    }
    p++;
    size_t q = dur_min(s, n, p);
    return q != F_NONE ? q : p;
}

static size_t dur_time(const char* s, size_t n, size_t p) {
    if (p >= n || s[p] != 'T') {
        return F_NONE;
    }
    p++;
    size_t q = dur_hour(s, n, p);
    if (q != F_NONE) {
        return q;
    }
    q = dur_min(s, n, p);
    if (q != F_NONE) {
        return q;
    }
    return dur_sec(s, n, p);
}

static size_t dur_day(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'D') {
        return F_NONE;
    }
    return p + 1;
}

static size_t dur_week(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'W') {
        return F_NONE;
    }
    return p + 1;
}

static size_t dur_month(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'M') {
        return F_NONE;
    }
    p++;
    size_t q = dur_day(s, n, p);
    return q != F_NONE ? q : p;
}

static size_t dur_year(const char* s, size_t n, size_t p) {
    p = dur_digits(s, n, p);
    if (p == F_NONE || p >= n || s[p] != 'Y') {
        return F_NONE;
    }
    p++;
    size_t q = dur_month(s, n, p);
    return q != F_NONE ? q : p;
}

static size_t dur_date(const char* s, size_t n, size_t p) {
    size_t q = dur_day(s, n, p);
    if (q == F_NONE) {
        q = dur_month(s, n, p);
    }
    if (q == F_NONE) {
        q = dur_year(s, n, p);
    }
    if (q == F_NONE) {
        return F_NONE;
    }
    size_t r = dur_time(s, n, q);
    return r != F_NONE ? r : q;
}

static int fmt_duration(const char* s, size_t n) {
    if (n < 2 || s[0] != 'P') {
        return 0;
    }
    size_t p = 1;
    if (s[p] == 'T') {
        return dur_time(s, n, p) == n;
    }
    size_t q = dur_date(s, n, p);
    if (q == n) {
        return 1;
    }
    return dur_week(s, n, p) == n;
}

/* ---- IDNA 2008 (RFC 5892 / 5893) and the UTS 46 mapping subset ---------- */

static int idna_pvalid(uint32_t cp) {
    return f_in_ranges(IDNA_PVALID, F_LEN(IDNA_PVALID) / 2, cp);
}

static int idna_mark(uint32_t cp) {
    return f_in_ranges(IDNA_MARK, F_LEN(IDNA_MARK) / 2, cp);
}

static int idna_virama(uint32_t cp) {
    return f_in_ranges(IDNA_VIRAMA, F_LEN(IDNA_VIRAMA) / 2, cp);
}

static int idna_greek(uint32_t cp) {
    return f_in_ranges(IDNA_SCRIPT_GREEK, F_LEN(IDNA_SCRIPT_GREEK) / 2, cp);
}

static int idna_hebrew(uint32_t cp) {
    return f_in_ranges(IDNA_SCRIPT_HEBREW, F_LEN(IDNA_SCRIPT_HEBREW) / 2, cp);
}

static int idna_kana_han(uint32_t cp) {
    return f_in_ranges(IDNA_SCRIPT_HIRAGANA, F_LEN(IDNA_SCRIPT_HIRAGANA) / 2, cp) ||
           f_in_ranges(IDNA_SCRIPT_KATAKANA, F_LEN(IDNA_SCRIPT_KATAKANA) / 2, cp) ||
           f_in_ranges(IDNA_SCRIPT_HAN, F_LEN(IDNA_SCRIPT_HAN) / 2, cp);
}

static uint32_t idna_bidi_class(uint32_t cp) {
    return f_triple_class(IDNA_BIDI, F_LEN(IDNA_BIDI) / 3, cp, 0);
}

static uint32_t idna_join_type(uint32_t cp) {
    return f_triple_class(IDNA_JOIN, F_LEN(IDNA_JOIN) / 3, cp, 0);
}

static int idna_is_contextj(uint32_t cp) {
    return cp == 0x200C || cp == 0x200D;
}

static int idna_is_contexto(uint32_t cp) {
    return cp == 0x00B7 || cp == 0x0375 || cp == 0x05F3 || cp == 0x05F4 || cp == 0x30FB ||
           (cp >= 0x0660 && cp <= 0x0669) || (cp >= 0x06F0 && cp <= 0x06F9);
}

/* ---- Punycode (RFC 3492) ------------------------------------------------ */

static int pc_digit(uint32_t cp) {
    if (cp >= 'a' && cp <= 'z') {
        return (int)(cp - 'a');
    }
    if (cp >= 'A' && cp <= 'Z') {
        return (int)(cp - 'A');
    }
    if (cp >= '0' && cp <= '9') {
        return (int)(cp - '0') + 26;
    }
    return -1;
}

static uint32_t pc_adapt(uint32_t delta, uint32_t numpoints, int first) {
    delta = first ? delta / 700 : delta / 2;
    delta += delta / numpoints;
    uint32_t k = 0;
    while (delta > ((36 - 1) * 26) / 2) {
        delta /= 35;
        k += 36;
    }
    return k + ((36 - 1 + 1) * delta) / (delta + 38);
}

/* Decodes the punycode body in[0..n) into code points (cap bound). */
static int pc_decode(const uint32_t* in, size_t n, uint32_t* out, size_t cap, size_t* out_n) {
    size_t delim = n;
    for (size_t i = 0; i < n; i++) {
        if (in[i] == '-') {
            delim = i; /* the LAST delimiter */
        }
    }
    size_t b = 0, pos = 0;
    if (delim < n) {
        if (delim > cap) {
            return 0;
        }
        for (size_t i = 0; i < delim; i++) {
            if (in[i] >= 0x80) {
                return 0;
            }
            out[b++] = in[i];
        }
        pos = delim + 1;
    }
    uint32_t ncp = 128, i = 0, bias = 72;
    while (pos < n) {
        uint32_t oldi = i, w = 1;
        for (uint32_t k = 36;; k += 36) {
            if (pos >= n) {
                return 0;
            }
            int d = pc_digit(in[pos++]);
            if (d < 0 || (uint32_t)d > (0x7FFFFFFFu - i) / w) {
                return 0;
            }
            i += (uint32_t)d * w;
            uint32_t t = k <= bias ? 1 : (k >= bias + 26 ? 26 : k - bias);
            if ((uint32_t)d < t) {
                break;
            }
            if (w > 0x7FFFFFFFu / (36 - t)) {
                return 0;
            }
            w *= 36 - t;
        }
        size_t outn = b + 1;
        bias = pc_adapt(i - oldi, (uint32_t)outn, oldi == 0);
        if (i / outn > 0x10FFFFu - ncp) {
            return 0;
        }
        ncp += (uint32_t)(i / outn); /* fits: checked against 0x10FFFF - ncp */
        i %= (uint32_t)outn;
        if (ncp > 0x10FFFF || (ncp >= 0xD800 && ncp <= 0xDFFF)) {
            return 0;
        }
        if (b >= cap) {
            return 0;
        }
        for (size_t k = b; k > (size_t)i; k--) {
            out[k] = out[k - 1];
        }
        out[i] = ncp;
        b++;
        i++;
    }
    *out_n = b;
    return 1;
}

/* Encodes code points into a lowercase punycode body. */
static int pc_encode(const uint32_t* in, size_t n, char* out, size_t cap, size_t* out_n) {
    size_t o = 0;
    uint32_t b = 0;
    for (size_t i = 0; i < n; i++) {
        if (in[i] < 0x80) {
            if (o >= cap) {
                return 0;
            }
            out[o++] = (char)in[i];
            b++;
        }
    }
    if (b > 0) {
        if (o >= cap) {
            return 0;
        }
        out[o++] = '-';
    }
    uint32_t h = b, ncp = 128, delta = 0, bias = 72;
    while (h < n) {
        uint32_t m = 0xFFFFFFFFu;
        for (size_t i = 0; i < n; i++) {
            if (in[i] >= ncp && in[i] < m) {
                m = in[i];
            }
        }
        if (m == 0xFFFFFFFFu || m - ncp > (0x7FFFFFFFu - delta) / (h + 1)) {
            return 0;
        }
        delta += (m - ncp) * (h + 1);
        ncp = m;
        for (size_t i = 0; i < n; i++) {
            if (in[i] < ncp) {
                if (++delta == 0) {
                    return 0;
                }
            } else if (in[i] == ncp) {
                uint32_t q = delta;
                for (uint32_t k = 36;; k += 36) {
                    uint32_t t = k <= bias ? 1 : (k >= bias + 26 ? 26 : k - bias);
                    if (q < t) {
                        break;
                    }
                    uint32_t d = t + (q - t) % (36 - t);
                    if (o >= cap) {
                        return 0;
                    }
                    out[o++] = (char)(d < 26 ? 'a' + d : '0' + (d - 26));
                    q = (q - t) / (36 - t);
                }
                if (o >= cap) {
                    return 0;
                }
                out[o++] = (char)(q < 26 ? 'a' + q : '0' + (q - 26));
                bias = pc_adapt(delta, h + 1, h == b);
                delta = 0;
                h++;
            }
        }
        delta++;
        ncp++;
    }
    *out_n = o;
    return 1;
}

/* ---- IDNA label validation ---------------------------------------------- */

#define IDNA_MAX_CPS 64 /* one label's U-label code points (A-label <= 63 octets) */
#define IDNA_MAX_LABELS 128

/* ZWNJ context (RFC 5892 Appendix A.1): preceded by Virama, or the
 * joining-type pattern {L,D} T* ZWNJ T* {R,D}. */
static int idna_zwnj_ok(const uint32_t* cps, size_t n, size_t i) {
    if (i > 0 && idna_virama(cps[i - 1])) {
        return 1;
    }
    size_t k = i;
    int left = 0;
    while (k > 0) {
        k--;
        uint32_t jt = idna_join_type(cps[k]);
        if (jt == 4) {
            continue; /* T (transparent) */
        }
        left = jt == 1 || jt == 2; /* L or D */
        break;
    }
    if (!left) {
        return 0;
    }
    k = i + 1;
    while (k < n) {
        uint32_t jt = idna_join_type(cps[k]);
        if (jt == 4) {
            k++;
            continue;
        }
        return jt == 3 || jt == 2; /* R or D */
    }
    return 0;
}

/* A U-label (mapped + decoded code points): RFC 5891 4.2.3.2 hyphen
 * and mark rules, RFC 5892 character classes + Appendix A context. */
static int idna_u_label_ok(const uint32_t* cps, size_t n) {
    if (n == 0 || idna_mark(cps[0])) {
        return 0;
    }
    if (cps[0] == '-' || cps[n - 1] == '-') {
        return 0;
    }
    if (n >= 4 && cps[2] == '-' && cps[3] == '-') {
        return 0; /* "--" in the 3rd and 4th positions is reserved for A-labels */
    }
    int has_kana_han = 0, has_arabic_indic = 0, has_ext_arabic_indic = 0;
    for (size_t i = 0; i < n; i++) {
        uint32_t c = cps[i];
        if (!idna_pvalid(c) && !idna_is_contextj(c) && !idna_is_contexto(c)) {
            return 0;
        }
        if (idna_kana_han(c)) {
            has_kana_han = 1;
        }
        if (c >= 0x0660 && c <= 0x0669) {
            has_arabic_indic = 1;
        }
        if (c >= 0x06F0 && c <= 0x06F9) {
            has_ext_arabic_indic = 1;
        }
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t c = cps[i];
        switch (c) {
        case 0x00B7: /* MIDDLE DOT: between two 'l's */
            if (!(i > 0 && cps[i - 1] == 'l' && i + 1 < n && cps[i + 1] == 'l')) {
                return 0;
            }
            break;
        case 0x0375: /* GREEK KERAIA: followed by a Greek character */
            if (!(i + 1 < n && idna_greek(cps[i + 1]))) {
                return 0;
            }
            break;
        case 0x05F3: /* HEBREW GERESH */
        case 0x05F4: /* HEBREW GERSHAYIM: preceded by a Hebrew character */
            if (!(i > 0 && idna_hebrew(cps[i - 1]))) {
                return 0;
            }
            break;
        case 0x30FB: /* KATAKANA MIDDLE DOT: label has Hiragana, Katakana or Han */
            if (!has_kana_han) {
                return 0;
            }
            break;
        case 0x200C: /* ZWNJ */
            if (!idna_zwnj_ok(cps, n, i)) {
                return 0;
            }
            break;
        case 0x200D: /* ZWJ: preceded by a Virama */
            if (!(i > 0 && idna_virama(cps[i - 1]))) {
                return 0;
            }
            break;
        default:
            if (c >= 0x0660 && c <= 0x0669 && has_ext_arabic_indic) {
                return 0;
            }
            if (c >= 0x06F0 && c <= 0x06F9 && has_arabic_indic) {
                return 0;
            }
            break;
        }
    }
    return 1;
}

/* The A-label (lowercase ASCII "xn--...") path: decode, require a
 * non-ASCII U-label, require the canonical re-encode, then the U-label
 * rules. On success the decoded U-label is left in `dec`. */
static int idna_a_label_ok(const uint32_t* label, size_t n, uint32_t* dec, size_t* dn_out) {
    if (n <= 4 || n > 63) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        if (label[i] >= 0x80) {
            return 0;
        }
    }
    size_t dn = 0;
    if (!pc_decode(label + 4, n - 4, dec, IDNA_MAX_CPS, &dn) || dn == 0) {
        return 0;
    }
    int non_ascii = 0;
    for (size_t i = 0; i < dn; i++) {
        if (dec[i] >= 0x80) {
            non_ascii = 1;
        }
    }
    if (!non_ascii) {
        return 0; /* an A-label must decode to a U-label, not bare ASCII */
    }
    char enc[128];
    size_t en = 0;
    if (!pc_encode(dec, dn, enc, sizeof(enc), &en) || en != n - 4) {
        return 0;
    }
    for (size_t i = 0; i < en; i++) {
        if ((uint32_t)(unsigned char)enc[i] != label[4 + i]) {
            return 0; /* non-canonical punycode */
        }
    }
    if (!idna_u_label_ok(dec, dn)) {
        return 0;
    }
    *dn_out = dn;
    return 1;
}

/* Builds the A-label of a validated U-label: the ASCII label itself, or
 * "xn--" + punycode. Fails past 63 octets. */
static int idna_u_to_a(const uint32_t* cps, size_t n, char* out, size_t cap, size_t* olen) {
    int non_ascii = 0;
    for (size_t i = 0; i < n; i++) {
        if (cps[i] >= 0x80) {
            non_ascii = 1;
        }
    }
    if (!non_ascii) {
        if (n > cap) {
            return 0;
        }
        for (size_t i = 0; i < n; i++) {
            out[i] = (char)cps[i];
        }
        *olen = n;
        return 1;
    }
    char enc[128];
    size_t en = 0;
    if (!pc_encode(cps, n, enc, sizeof(enc), &en) || en + 4 > cap) {
        return 0;
    }
    memcpy(out, "xn--", 4);
    memcpy(out + 4, enc, en);
    *olen = en + 4;
    return 1;
}

/* RFC 5893 Bidi rule on one label (only called when the domain name is
 * a Bidi domain name). Bidi classes: 0 L, 1 R, 2 AL, 3 AN, 4 EN,
 * 5 NSM, 6 ES, 7 CS, 8 ET, 9 ON, 10 BN. */
static int idna_label_bidi_ok(const uint32_t* cps, size_t n) {
    if (n == 0) {
        return 0;
    }
    uint32_t first = idna_bidi_class(cps[0]);
    if (first == 1 || first == 2) { /* RTL label */
        int has_en = 0, has_an = 0;
        uint32_t last = first;
        for (size_t i = 0; i < n; i++) {
            uint32_t b = idna_bidi_class(cps[i]);
            if (b == 5) {
                continue;
            }
            if (!(b == 1 || b == 2 || b == 3 || b == 4 || b == 6 || b == 7 || b == 8 || b == 9 ||
                  b == 10)) {
                return 0;
            }
            last = b;
            if (b == 4) {
                has_en = 1;
            }
            if (b == 3) {
                has_an = 1;
            }
        }
        if (has_en && has_an) {
            return 0; /* no EN alongside AN */
        }
        return last == 1 || last == 2 || last == 3 || last == 4;
    }
    if (first != 0) {
        return 0; /* the first character must be L, R or AL */
    }
    uint32_t last = first;
    for (size_t i = 0; i < n; i++) {
        uint32_t b = idna_bidi_class(cps[i]);
        if (b == 5) {
            continue;
        }
        if (!(b == 0 || b == 4 || b == 6 || b == 7 || b == 8 || b == 9 || b == 10)) {
            return 0;
        }
        last = b;
    }
    return last == 0 || last == 4; /* ends with L or EN */
}

/* One host label, raw (already split out of the name): maps per the
 * UTS 46 subset, validates (A-label or U-label), and returns whether
 * the label is RTL (for the domain-level Bidi gate) and its A-label
 * length. `ascii_only` refuses non-ASCII input (the hostname format).
 * 1 valid. */
static int idna_label_check(const uint32_t* raw, size_t rn, int ascii_only, int* rtl_out,
                            size_t* alen_out) {
    uint32_t m[IDNA_MAX_CPS];
    size_t mn = 0;
    for (size_t i = 0; i < rn; i++) {
        uint32_t c = raw[i];
        if (c >= 0x80 && ascii_only) {
            return 0;
        }
        if (c >= 'A' && c <= 'Z') {
            c += 0x20;
        } else if (c >= 0xFF01 && c <= 0xFF5E) {
            if (ascii_only) {
                return 0;
            }
            c -= 0xFEE0;
        } else if (c == 0x200B || c == 0x00AD || c == 0x2060 || c == 0xFEFF) {
            continue; /* UTS 46 ignored code points */
        }
        if (mn >= IDNA_MAX_CPS) {
            return 0;
        }
        m[mn++] = c;
    }
    if (mn == 0 || mn > 63) {
        return 0;
    }
    uint32_t u[IDNA_MAX_CPS];
    size_t un = 0;
    char alabel[128];
    size_t alen = 0;
    int is_ace = mn >= 4 && m[0] == 'x' && m[1] == 'n' && m[2] == '-' && m[3] == '-';
    if (is_ace) {
        if (!idna_a_label_ok(m, mn, u, &un)) {
            return 0;
        }
        alen = mn;
    } else {
        if (!idna_u_label_ok(m, mn)) {
            return 0;
        }
        if (!idna_u_to_a(m, mn, alabel, sizeof(alabel), &alen) || alen > 63) {
            return 0;
        }
        memcpy(u, m, mn * sizeof(uint32_t));
        un = mn;
    }
    int rtl = 0;
    for (size_t i = 0; i < un; i++) {
        uint32_t b = idna_bidi_class(u[i]);
        if (b == 1 || b == 2 || b == 3) {
            rtl = 1;
        }
    }
    *rtl_out = rtl;
    *alen_out = alen;
    return 1;
}

/* A host name under RFC 5890-5893 / UTS 46: labels split on '.' (and
 * the IDN full-stop variants unless ascii_only), each validated, the
 * total A-label length bounded at 253, and the RFC 5893 Bidi rule
 * applied when any label is RTL. 1 valid. */
static int idna_name_ok(const char* s, size_t n, int ascii_only) {
    if (n == 0) {
        return 0;
    }
    /* pass 1: split + per-label validity + length + RTL discovery */
    size_t total = 0;
    int labels = 0, any_rtl = 0;
    uint32_t cur[IDNA_MAX_CPS];
    size_t cn = 0;
    size_t pos = 0;
    while (pos <= n) {
        uint32_t cp = 0;
        int at_end = 0;
        if (pos == n) {
            at_end = 1;
        } else if (f_utf8_next(s, n, &pos, &cp) != 0) {
            return 0;
        } else if (cp == '.' || (!ascii_only && (cp == 0x3002 || cp == 0xFF0E || cp == 0xFF61))) {
            /* a separator closes the label; a trailing one leaves an
             * empty final label for the next round */
        } else {
            if (cn >= IDNA_MAX_CPS) {
                return 0;
            }
            cur[cn++] = cp;
            continue;
        }
        {
            int rtl = 0;
            size_t alen = 0;
            if (!idna_label_check(cur, cn, ascii_only, &rtl, &alen)) {
                return 0;
            }
            cn = 0;
            labels++;
            if (labels > IDNA_MAX_LABELS) {
                return 0;
            }
            total += alen + (labels > 1 ? 1 : 0);
            if (total > 253) {
                return 0;
            }
            any_rtl |= rtl;
            if (at_end) {
                break;
            }
        }
    }
    if (labels == 0) {
        return 0;
    }
    if (!any_rtl) {
        return 1;
    }
    /* pass 2: the Bidi rule over every label of the Bidi domain name */
    cn = 0;
    pos = 0;
    while (pos <= n) {
        uint32_t cp = 0;
        int at_end = 0;
        if (pos == n) {
            at_end = 1;
        } else if (f_utf8_next(s, n, &pos, &cp) != 0) {
            return 0;
        } else if (cp == '.' || (!ascii_only && (cp == 0x3002 || cp == 0xFF0E || cp == 0xFF61))) {
            /* separator */
        } else {
            cur[cn++] = cp;
            continue;
        }
        {
            int rtl = 0;
            size_t alen = 0;
            if (!idna_label_check(cur, cn, ascii_only, &rtl, &alen)) {
                return 0;
            }
            /* recover the U-label for the bidi rule */
            uint32_t m[IDNA_MAX_CPS];
            size_t mn = 0;
            for (size_t i = 0; i < cn; i++) {
                uint32_t c = cur[i];
                if (c >= 'A' && c <= 'Z') {
                    c += 0x20;
                } else if (c >= 0xFF01 && c <= 0xFF5E) {
                    c -= 0xFEE0;
                } else if (c == 0x200B || c == 0x00AD || c == 0x2060 || c == 0xFEFF) {
                    continue;
                }
                m[mn++] = c;
            }
            uint32_t u[IDNA_MAX_CPS];
            size_t un = 0;
            if (mn >= 4 && m[0] == 'x' && m[1] == 'n' && m[2] == '-' && m[3] == '-') {
                if (!idna_a_label_ok(m, mn, u, &un)) {
                    return 0;
                }
            } else {
                memcpy(u, m, mn * sizeof(uint32_t));
                un = mn;
            }
            if (!idna_label_bidi_ok(u, un)) {
                return 0;
            }
            cn = 0;
            if (at_end) {
                break;
            }
        }
    }
    return 1;
}

static int fmt_hostname(const char* s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)s[i] >= 0x80) {
            return 0;
        }
    }
    return idna_name_ok(s, n, 1);
}

static int fmt_idn_hostname(const char* s, size_t n) {
    return idna_name_ok(s, n, 0);
}

/* ---- email / idn-email --------------------------------------------------- */

static int email_atext(unsigned char c, int intl) {
    if (intl && c >= 0x80) {
        return 1; /* UTF8-non-ascii (RFC 6531) */
    }
    if (f_alnum((char)c)) {
        return 1;
    }
    switch (c) {
    case '!':
    case '#':
    case '$':
    case '%':
    case '&':
    case '\'':
    case '*':
    case '+':
    case '-':
    case '/':
    case '=':
    case '?':
    case '^':
    case '_':
    case '`':
    case '{':
    case '|':
    case '}':
    case '~':
        return 1;
    default:
        return 0;
    }
}

/* Verifies the local part s[0..n): dot-atom or quoted-string. */
static int email_local_ok(const char* s, size_t n, int intl) {
    if (n == 0 || n > 64) {
        return 0;
    }
    if (s[0] == '"') {
        size_t i = 1;
        for (;;) {
            if (i >= n) {
                return 0; /* unclosed quote */
            }
            unsigned char c = (unsigned char)s[i];
            if (c == '"') {
                return i + 1 == n; /* the closing quote must end the local part */
            }
            if (c == '\\') {
                if (i + 1 >= n) {
                    return 0;
                }
                unsigned char e = (unsigned char)s[i + 1];
                if (e < 0x20 || e > 0x7E) {
                    return 0; /* quoted-pair: a printable ASCII character */
                }
                i += 2;
                continue;
            }
            if (c == 0x20 || c == 0x21 || (c >= 0x23 && c <= 0x5B) || (c >= 0x5D && c <= 0x7E) ||
                (intl && c >= 0x80)) {
                i++;
                continue;
            }
            return 0;
        }
    }
    size_t atom = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (atom == 0) {
                return 0; /* a leading dot or two dots */
            }
            atom = 0;
            continue;
        }
        if (!email_atext(c, intl)) {
            return 0;
        }
        atom++;
    }
    return atom > 0; /* no trailing dot */
}

static int email_domain_ok(const char* s, size_t n, int intl) {
    if (n == 0) {
        return 0;
    }
    if (s[0] == '[') {
        if (n < 3 || s[n - 1] != ']') {
            return 0;
        }
        const char* in = s + 1;
        size_t inl = n - 2;
        if (inl >= 5 && (in[0] == 'I' || in[0] == 'i') && (in[1] == 'P' || in[1] == 'p') &&
            (in[2] == 'V' || in[2] == 'v') && (in[3] == '6' || in[3] == '6') && in[4] == ':') {
            return fmt_ipv6(in + 5, inl - 5);
        }
        return fmt_ipv4(in, inl);
    }
    if (intl) {
        return idna_name_ok(s, n, 0);
    }
    return fmt_hostname(s, n) ? 1 : 0;
}

/* Splits the address at '@' (a quoted local part may contain '@'): the
 * local part is [0..at), the domain (at..n). */
static int email_find_at(const char* s, size_t n) {
    if (n == 0) {
        return -1;
    }
    if (s[0] == '"') {
        size_t i = 1;
        while (i < n) {
            if (s[i] == '\\') {
                i += 2;
                continue;
            }
            if (s[i] == '"') {
                break;
            }
            i++;
        }
        if (i + 1 < n && s[i] == '"' && s[i + 1] == '@') {
            return (int)(i + 1);
        }
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '@') {
            return (int)i;
        }
    }
    return -1;
}

static int fmt_email_common(const char* s, size_t n, int intl) {
    int at = email_find_at(s, n);
    if (at <= 0) {
        return 0;
    }
    return email_local_ok(s, (size_t)at, intl) &&
           email_domain_ok(s + at + 1, n - (size_t)at - 1, intl);
}

static int fmt_email(const char* s, size_t n) {
    return fmt_email_common(s, n, 0);
}

static int fmt_idn_email(const char* s, size_t n) {
    return fmt_email_common(s, n, 1);
}

/* ---- uri / uri-reference / iri / iri-reference (RFC 3986 / 3987) -------- */

static int uri_unreserved(unsigned char c) {
    return f_alnum((char)c) || c == '-' || c == '.' || c == '_' || c == '~';
}

static int uri_subdelim(unsigned char c) {
    switch (c) {
    case '!':
    case '$':
    case '&':
    case '\'':
    case '(':
    case ')':
    case '*':
    case '+':
    case ',':
    case ';':
    case '=':
        return 1;
    default:
        return 0;
    }
}

/* Validates one component's characters: pct-encoded triplets, the
 * given extra ASCII sets and (for IRIs) the non-ASCII ucschar/iprivate
 * scalars. Returns 0 ok, -1 invalid. */
static int uri_scan_component(const char* s, size_t n, int iri, int allow_colon_at, int allow_slash,
                              int allow_query) {
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x80) {
            if (!iri) {
                return -1;
            }
            size_t p = i;
            uint32_t cp = 0;
            if (f_utf8_next(s, n, &p, &cp) != 0 || cp < 0xA0) {
                return -1;
            }
            i = p;
            continue;
        }
        if (c == '%') {
            if (i + 2 >= n || !f_hex(s[i + 1]) || !f_hex(s[i + 2])) {
                return -1;
            }
            i += 3;
            continue;
        }
        if (uri_unreserved(c) || uri_subdelim(c)) {
            i++;
            continue;
        }
        if (allow_colon_at && (c == ':' || c == '@')) {
            i++;
            continue;
        }
        if (allow_slash && c == '/') {
            i++;
            continue;
        }
        if (allow_query && (c == '?' || c == '/')) {
            i++;
            continue;
        }
        return -1;
    }
    return 0;
}

/* A host [:]port pair inside an authority. */
static int uri_hostport_ok(const char* s, size_t n, int iri) {
    if (n == 0) {
        return 1; /* an empty authority ("file:///x", "//") is valid */
    }
    if (s[0] == '[') {
        size_t close = 0;
        int found = 0;
        for (size_t i = 1; i < n; i++) {
            if (s[i] == ']') {
                close = i;
                found = 1;
                break;
            }
        }
        if (!found) {
            return 0;
        }
        const char* lit = s + 1;
        size_t ln = close - 1;
        int lit_ok = 0;
        if (ln > 0 && (lit[0] == 'v' || lit[0] == 'V')) {
            /* IPvFuture: "v" 1*HEXDIG "." 1*( unreserved / sub-delims / ":" ) */
            size_t i = 1;
            size_t hd = 0;
            while (i < ln && f_hex(lit[i])) {
                i++;
                hd++;
            }
            if (hd > 0 && i < ln && lit[i] == '.') {
                i++;
                size_t rest = 0;
                while (i < ln) {
                    unsigned char c = (unsigned char)lit[i];
                    if (uri_unreserved(c) || uri_subdelim(c) || c == ':') {
                        i++;
                        rest++;
                    } else {
                        break;
                    }
                }
                lit_ok = rest > 0 && i == ln;
            }
        } else {
            lit_ok = fmt_ipv6(lit, ln);
        }
        if (!lit_ok) {
            return 0;
        }
        size_t i = close + 1;
        if (i == n) {
            return 1;
        }
        if (s[i] != ':') {
            return 0;
        }
        for (size_t k = i + 1; k < n; k++) {
            if (!f_digit(s[k])) {
                return 0;
            }
        }
        return 1;
    }
    /* reg-name [ ":" port ]: a ':' ends the host, but '[' ']' are only
     * allowed around an IP-literal */
    size_t colon = n;
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '[' || s[i] == ']') {
            return 0;
        }
        if (s[i] == ':' && colon == n) {
            colon = i;
        }
    }
    if (uri_scan_component(s, colon, iri, 0, 0, 0) != 0) {
        return 0; /* the host: unreserved / pct / sub-delims (+ ucschar) */
    }
    for (size_t i = colon + 1; i < n; i++) {
        if (!f_digit(s[i])) {
            return 0;
        }
    }
    return 1;
}

/* The RFC 3986 URI / RFC 3987 IRI parse. require_scheme: an absolute
 * URI/IRI ("uri"/"iri"); otherwise a URI-reference ("uri-reference"/
 * "iri-reference"). 1 valid. */
static int uri_check(const char* s, size_t n, int iri, int require_scheme) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) {
            return 0;
        }
        switch (c) {
        case ' ':
        case '"':
        case '<':
        case '>':
        case '\\':
        case '^':
        case '`':
        case '{':
        case '|':
        case '}':
            return 0; /* never allowed in any component */
        default:
            break;
        }
    }
    if (iri) {
        size_t p = 0;
        while (p < n) {
            uint32_t cp = 0;
            if (f_utf8_next(s, n, &p, &cp) != 0) {
                return 0;
            }
            if (cp >= 0x80 && cp < 0xA0) {
                return 0; /* C1 control: not ucschar */
            }
        }
    }
    size_t i = 0;
    int have_scheme = 0;
    if (n > 0 && f_alpha(s[0])) {
        size_t j = 1;
        while (j < n && (f_alnum(s[j]) || s[j] == '+' || s[j] == '-' || s[j] == '.')) {
            j++;
        }
        if (j < n && s[j] == ':') {
            have_scheme = 1;
            i = j + 1;
        }
    }
    if (require_scheme && !have_scheme) {
        return 0;
    }
    int path_rootless = 0;
    if (i + 1 < n && s[i] == '/' && s[i + 1] == '/') {
        /* authority */
        size_t a = i + 2;
        size_t e = a;
        while (e < n && s[e] != '/' && s[e] != '?' && s[e] != '#') {
            e++;
        }
        size_t at = e;
        for (size_t k = a; k < e; k++) {
            if (s[k] == '@') {
                at = k;
                break;
            }
        }
        if (at < e) {
            /* userinfo: unreserved / pct / sub-delims / ":" */
            if (uri_scan_component(s + a, at - a, iri, 1, 0, 0) != 0) {
                return 0;
            }
            for (size_t k = at + 1; k < e; k++) {
                if (s[k] == '@') {
                    return 0;
                }
            }
            if (!uri_hostport_ok(s + at + 1, e - at - 1, iri)) {
                return 0;
            }
        } else if (!uri_hostport_ok(s + a, e - a, iri)) {
            return 0;
        }
        i = e;
    } else if (!have_scheme && i < n && s[i] != '/' && s[i] != '?' && s[i] != '#') {
        path_rootless = 1;
    }
    /* path */
    {
        size_t e = i;
        while (e < n && s[e] != '?' && s[e] != '#') {
            e++;
        }
        if (path_rootless) {
            /* a relative-path reference's first segment cannot contain ':' */
            for (size_t k = i; k < e && s[k] != '/'; k++) {
                if (s[k] == ':') {
                    return 0;
                }
            }
        }
        if (uri_scan_component(s + i, e - i, iri, 1, 1, 0) != 0) {
            return 0;
        }
        i = e;
    }
    if (i < n && s[i] == '?') {
        size_t e = i + 1;
        while (e < n && s[e] != '#') {
            e++;
        }
        if (uri_scan_component(s + i + 1, e - i - 1, iri, 1, 0, 1) != 0) {
            return 0;
        }
        i = e;
    }
    if (i < n && s[i] == '#') {
        if (uri_scan_component(s + i + 1, n - i - 1, iri, 1, 0, 1) != 0) {
            return 0;
        }
        i = n;
    }
    return i == n;
}

static int fmt_uri(const char* s, size_t n) {
    return uri_check(s, n, 0, 1);
}

static int fmt_uri_reference(const char* s, size_t n) {
    return uri_check(s, n, 0, 0);
}

static int fmt_iri(const char* s, size_t n) {
    return uri_check(s, n, 1, 1);
}

static int fmt_iri_reference(const char* s, size_t n) {
    return uri_check(s, n, 1, 0);
}

/* ---- uri-template (RFC 6570) -------------------------------------------- */

static int tmpl_varchar(const char* s, size_t n, size_t* i) {
    if (*i >= n) {
        return 0;
    }
    char c = s[*i];
    if (f_alnum(c) || c == '_') {
        (*i)++;
        return 1;
    }
    if (c == '%' && *i + 2 < n && f_hex(s[*i + 1]) && f_hex(s[*i + 2])) {
        *i += 3;
        return 1;
    }
    return 0;
}

static int tmpl_varspec(const char* s, size_t n, size_t* i) {
    if (!tmpl_varchar(s, n, i)) {
        return 0;
    }
    for (;;) {
        if (*i < n && s[*i] == '.') {
            (*i)++;
            if (!tmpl_varchar(s, n, i)) {
                return 0; /* a trailing or doubled dot */
            }
            continue;
        }
        if (*i < n) {
            /* adjacent varchars need no separator: ALPHA / DIGIT / "_" /
             * pct-encoded */
            char c = s[*i];
            if ((f_alnum(c) && c != '%') || c == '_' || c == '%') {
                if (!tmpl_varchar(s, n, i)) {
                    return 0;
                }
                continue;
            }
        }
        break;
    }
    if (*i < n && s[*i] == '*') {
        (*i)++;
        return 1;
    }
    if (*i < n && s[*i] == ':') {
        (*i)++;
        size_t start = *i;
        if (*i >= n || s[*i] < '1' || s[*i] > '9') {
            return 0; /* max-length: 1-4 digits, no leading zero */
        }
        (*i)++;
        for (int k = 0; k < 3 && *i < n && f_digit(s[*i]); k++) {
            (*i)++;
        }
        return *i > start && (*i >= n || !f_digit(s[*i]));
    }
    return 1;
}

static int fmt_uri_template(const char* s, size_t n) {
    /* literals: %x21 / %x23-24 / %x26-27 / %x28-3B / %x3D / %x3F-5B /
     * %x5D / %x5F / %x61-7A / %x7E / ucschar / iprivate / pct-encoded
     * (the ABNF's %x27 apostrophe is admitted per errata / the suite) */
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        if (c == '{') {
            i++;
            if (i < n && strchr("+#./;?&=,!@|", s[i]) != NULL) {
                i++;
            }
            if (!tmpl_varspec(s, n, &i)) {
                return 0;
            }
            while (i < n && s[i] == ',') {
                i++;
                if (!tmpl_varspec(s, n, &i)) {
                    return 0;
                }
            }
            if (i >= n || s[i] != '}') {
                return 0;
            }
            i++;
            continue;
        }
        if (c == '}') {
            return 0;
        }
        if (c == '%') {
            if (i + 2 >= n || !f_hex(s[i + 1]) || !f_hex(s[i + 2])) {
                return 0;
            }
            i += 3;
            continue;
        }
        if (c >= 0x80) {
            size_t p = i;
            uint32_t cp = 0;
            if (f_utf8_next(s, n, &p, &cp) != 0 || cp < 0xA0) {
                return 0;
            }
            i = p;
            continue;
        }
        if (c == 0x21 || (c >= 0x23 && c <= 0x24) || c == 0x26 || c == 0x27 ||
            (c >= 0x28 && c <= 0x3B) || c == 0x3D || (c >= 0x3F && c <= 0x5B) || c == 0x5D ||
            c == 0x5F || (c >= 0x61 && c <= 0x7A) || c == 0x7E) {
            i++;
            continue;
        }
        return 0;
    }
    return 1;
}

/* ---- regex: the ECMA-262 pattern grammar (non-unicode) ------------------ */

typedef struct {
    const char* s;
    size_t n;
    size_t i;
} re_scan;

static int re_atom(re_scan* r);

/* An escape after '\' (r->i at the character after the backslash).
 * On success advances and sets *single (1) with *cp for a literal
 * character, or *single (0) for a class escape / assertion. */
static int re_escape(re_scan* r, int* single, uint32_t* cp) {
    *single = 0;
    if (r->i >= r->n) {
        return 0;
    }
    unsigned char c = (unsigned char)r->s[r->i];
    if (f_digit((char)c)) {
        r->i++;
        while (r->i < r->n && f_digit(r->s[r->i])) {
            r->i++;
        }
        return 1; /* backreference */
    }
    if (c == 'k' && r->i + 1 < r->n && r->s[r->i + 1] == '<') {
        size_t j = r->i + 2;
        while (j < r->n && r->s[j] != '>') {
            j++;
        }
        if (j >= r->n) {
            return 0;
        }
        r->i = j + 1;
        return 1; /* named backreference */
    }
    if (c == 'c') {
        if (r->i + 1 < r->n && f_alpha(r->s[r->i + 1])) {
            r->i += 2;
            return 1;
        }
        return 0;
    }
    if (c == 'x') {
        if (r->i + 2 < r->n && f_hex(r->s[r->i + 1]) && f_hex(r->s[r->i + 2])) {
            r->i += 3;
            return 1;
        }
        return 0;
    }
    if (c == 'u') {
        if (r->i + 1 < r->n && r->s[r->i + 1] == '{') {
            size_t j = r->i + 2;
            size_t cnt = 0;
            while (j < r->n && f_hex(r->s[j])) {
                j++;
                cnt++;
            }
            if (cnt > 0 && j < r->n && r->s[j] == '}') {
                r->i = j + 1;
                return 1;
            }
            return 0;
        }
        if (r->i + 4 < r->n && f_hex(r->s[r->i + 1]) && f_hex(r->s[r->i + 2]) &&
            f_hex(r->s[r->i + 3]) && f_hex(r->s[r->i + 4])) {
            r->i += 5;
            return 1;
        }
        return 0;
    }
    if (c == 'p' || c == 'P') {
        if (r->i + 1 < r->n && r->s[r->i + 1] == '{') {
            size_t j = r->i + 2;
            while (j < r->n && r->s[j] != '}') {
                j++;
            }
            if (j >= r->n) {
                return 0;
            }
            r->i = j + 1;
            return 1;
        }
        return 0;
    }
    switch (c) {
    case 'd':
    case 'D':
    case 's':
    case 'S':
    case 'w':
    case 'W':
    case 'b':
    case 'B':
    case 'f':
    case 'n':
    case 'r':
    case 't':
    case 'v':
        r->i++;
        return 1; /* a class escape or an assertion */
    default:
        break;
    }
    if (c >= 0x80) {
        r->i++;
        return 1;
    }
    if (f_alpha((char)c)) {
        return 0; /* an unknown letter escape (\a, ...) is not ECMA-262 */
    }
    *single = 1;
    *cp = c;
    r->i++;
    return 1; /* identity escape of a punctuation character */
}

/* A character class after '['. */
static int re_class(re_scan* r) {
    if (r->i < r->n && r->s[r->i] == '^') {
        r->i++;
    }
    int have_prev = 0;
    uint32_t prev = 0;
    while (r->i < r->n) {
        char c = r->s[r->i];
        if (c == ']') {
            r->i++;
            return 1;
        }
        if (c == '\\') {
            r->i++;
            int single = 0;
            uint32_t cp = 0;
            if (!re_escape(r, &single, &cp)) {
                return 0;
            }
            have_prev = single;
            prev = cp;
            continue;
        }
        if (c == '-' && have_prev && r->i + 1 < r->n && r->s[r->i + 1] != ']') {
            r->i++;
            uint32_t hi = 0;
            if (r->s[r->i] == '\\') {
                r->i++;
                int single = 0;
                if (!re_escape(r, &single, &hi) || !single) {
                    return 0;
                }
            } else {
                hi = (unsigned char)r->s[r->i];
                r->i++;
            }
            if (prev > hi) {
                return 0; /* a reversed range */
            }
            have_prev = 0;
            continue;
        }
        prev = (unsigned char)c;
        have_prev = 1;
        r->i++;
    }
    return 0; /* an unterminated class */
}

static int re_atom(re_scan* r) {
    if (r->i >= r->n) {
        return 0;
    }
    char c = r->s[r->i];
    if (c == '(') {
        r->i++;
        if (r->i < r->n && r->s[r->i] == '?') {
            r->i++;
            if (r->i >= r->n) {
                return 0;
            }
            char k = r->s[r->i];
            if (k == ':' || k == '=' || k == '!') {
                r->i++;
            } else if (k == '<') {
                r->i++;
                if (r->i < r->n && (r->s[r->i] == '=' || r->s[r->i] == '!')) {
                    r->i++; /* lookbehind */
                } else {
                    size_t start = r->i;
                    while (r->i < r->n &&
                           (f_alnum(r->s[r->i]) || r->s[r->i] == '_' || r->s[r->i] == '$' ||
                            (unsigned char)r->s[r->i] >= 0x80)) {
                        r->i++;
                    }
                    if (r->i == start || r->i >= r->n || r->s[r->i] != '>') {
                        return 0; /* a malformed group name */
                    }
                    r->i++;
                }
            } else {
                return 0; /* (?P<, (?#, (?i ... are not ECMA-262 */
            }
        }
        /* the group body, up to its ')' */
        int can_q = 0;
        while (r->i < r->n) {
            char b = r->s[r->i];
            if (b == ')') {
                r->i++;
                return 1;
            }
            if (b == '|') {
                r->i++;
                can_q = 0;
                continue;
            }
            if (b == '*' || b == '+' || b == '?') {
                if (!can_q) {
                    return 0;
                }
                r->i++;
                if (r->i < r->n && r->s[r->i] == '?') {
                    r->i++;
                }
                can_q = 0;
                continue;
            }
            if (b == '{') {
                size_t j = r->i + 1;
                size_t d1 = 0;
                while (j < r->n && f_digit(r->s[j])) {
                    j++;
                    d1++;
                }
                if (d1 > 0 && j < r->n && r->s[j] == ',') {
                    j++;
                    while (j < r->n && f_digit(r->s[j])) {
                        j++;
                    }
                }
                if (d1 > 0 && j < r->n && r->s[j] == '}') {
                    if (!can_q) {
                        return 0;
                    }
                    r->i = j + 1;
                    if (r->i < r->n && r->s[r->i] == '?') {
                        r->i++;
                    }
                    can_q = 0;
                    continue;
                }
            }
            if (!re_atom(r)) {
                return 0;
            }
            can_q = 1;
        }
        return 0; /* an unclosed '(' */
    }
    if (c == '[') {
        r->i++;
        return re_class(r);
    }
    if (c == '\\') {
        r->i++;
        int single = 0;
        uint32_t cp = 0;
        return re_escape(r, &single, &cp);
    }
    if (c == '.' || c == '^' || c == '$') {
        r->i++;
        return 1;
    }
    if (c == ')') {
        return 0; /* an unmatched ')' */
    }
    if (c == '*' || c == '+' || c == '?') {
        return 0; /* a quantifier with nothing to repeat */
    }
    r->i++;
    return 1;
}

static int fmt_regex(const char* s, size_t n) {
    re_scan r = {s, n, 0};
    int can_q = 0;
    while (r.i < r.n) {
        char c = r.s[r.i];
        if (c == '|') {
            r.i++;
            can_q = 0;
            continue;
        }
        if (c == '*' || c == '+' || c == '?') {
            if (!can_q) {
                return 0;
            }
            r.i++;
            if (r.i < r.n && r.s[r.i] == '?') {
                r.i++;
            }
            can_q = 0;
            continue;
        }
        if (c == '{') {
            size_t j = r.i + 1;
            size_t d1 = 0;
            while (j < r.n && f_digit(r.s[j])) {
                j++;
                d1++;
            }
            if (d1 > 0 && j < r.n && r.s[j] == ',') {
                j++;
                while (j < r.n && f_digit(r.s[j])) {
                    j++;
                }
            }
            if (d1 > 0 && j < r.n && r.s[j] == '}') {
                if (!can_q) {
                    return 0;
                }
                r.i = j + 1;
                if (r.i < r.n && r.s[r.i] == '?') {
                    r.i++;
                }
                can_q = 0;
                continue;
            }
        }
        if (!re_atom(&r)) {
            return 0;
        }
        can_q = 1;
    }
    return 1;
}

/* ---- the registry -------------------------------------------------------- */

typedef int (*yep_fmt_fn)(const char*, size_t);

static const struct {
    const char* name;
    yep_fmt_fn fn;
} yep_formats[] = {
    {"date-time", fmt_date_time},
    {"date", fmt_date},
    {"time", fmt_time},
    {"duration", fmt_duration},
    {"email", fmt_email},
    {"idn-email", fmt_idn_email},
    {"hostname", fmt_hostname},
    {"idn-hostname", fmt_idn_hostname},
    {"ipv4", fmt_ipv4},
    {"ipv6", fmt_ipv6},
    {"uri", fmt_uri},
    {"uri-reference", fmt_uri_reference},
    {"iri", fmt_iri},
    {"iri-reference", fmt_iri_reference},
    {"uuid", fmt_uuid},
    {"uri-template", fmt_uri_template},
    {"json-pointer", fmt_json_pointer},
    {"relative-json-pointer", fmt_relative_json_pointer},
    {"regex", fmt_regex},
};

int yep_js_format_check(const char* name, size_t nlen, const char* s, size_t len) {
    for (size_t i = 0; i < F_LEN(yep_formats); i++) {
        if (strlen(yep_formats[i].name) == nlen && memcmp(yep_formats[i].name, name, nlen) == 0) {
            return yep_formats[i].fn(s, len);
        }
    }
    return -1;
}
