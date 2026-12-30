/* jsonpath_regex.c — the RFC 9485 I-Regexp bridge for match()/search().
 *
 * RFC 9535 §2.4.6-7 evaluate match()/search() with an I-Regexp
 * (RFC 9485): a restricted XSD-style regexp where `^` and `$` are
 * ordinary characters, `.` is any scalar except LF and CR, and the
 * character-property escapes `\p{...}` / `\P{...}` take the Unicode
 * general categories. This file validates the pattern against the
 * RFC 9485 ABNF and translates it into the bounded regex kernel's
 * dialect (common/regexp.c): dots become `[^\n\r]`, anchors are
 * escaped, match() is wrapped in `^(...)$` (search() stays unanchored).
 * A pattern that does not conform — or exceeds the kernel's 1024-byte
 * program budget — yields LogicalFalse, as RFC 9535 specifies for a
 * second argument that is not a conforming I-Regexp.
 */

#include <stdlib.h>
#include <string.h>

#include "common/regexp.h"
#include "query/jsonpath.h"

#define IRP_MAX_OUT 1024
#define IRP_MAX_DEPTH 64

typedef struct irp {
    const char* p;
    size_t n;
    size_t i;
    char out[IRP_MAX_OUT + 16];
    size_t on;
    int overflow;
    int depth;
} irp;

static void irp_put(irp* x, const char* s, size_t n) {
    if (x->overflow) {
        return;
    }
    if (n > (size_t)IRP_MAX_OUT - x->on) {
        x->overflow = 1;
        return;
    }
    memcpy(x->out + x->on, s, n);
    x->on += n;
}

static void irp_putc(irp* x, char c) {
    irp_put(x, &c, 1);
}

/* Decodes one UTF-8 scalar (RFC 3629); 0 on malformed input. */
static size_t irp_decode(const char* p, size_t n, size_t at, uint32_t* cp) {
    unsigned char b = (unsigned char)p[at];
    if (b < 0x80) {
        *cp = b;
        return 1;
    }
    size_t need;
    uint32_t v;
    if (b >= 0xC2 && b <= 0xDF) {
        need = 1;
        v = b & 0x1Fu;
    } else if (b >= 0xE0 && b <= 0xEF) {
        need = 2;
        v = b & 0x0Fu;
    } else if (b >= 0xF0 && b <= 0xF4) {
        need = 3;
        v = b & 0x07u;
    } else {
        return 0;
    }
    if (at + need >= n) {
        return 0;
    }
    for (size_t k = 1; k <= need; k++) {
        unsigned char cb = (unsigned char)p[at + k];
        if ((cb & 0xC0) != 0x80) {
            return 0;
        }
        v = (v << 6) | (cb & 0x3Fu);
    }
    if (need == 2 && v < 0x800) {
        return 0;
    }
    if (need == 3 && (v < 0x10000 || v > 0x10FFFF)) {
        return 0;
    }
    if (v >= 0xD800 && v <= 0xDFFF) {
        return 0;
    }
    *cp = v;
    return need + 1;
}

/* RFC 9485 NormalChar: everything except the metacharacters ( ) * + . ? [ \ ] { | }. */
static int irp_normal_char_ok(uint32_t cp) {
    if (cp <= 0x27) {
        return 1;
    }
    if (cp == ',' || cp == '-') {
        return 1;
    }
    if (cp >= 0x2F && cp <= 0x3E) {
        return 1;
    }
    if (cp >= 0x40 && cp <= 0x5A) {
        return 1;
    }
    if (cp >= 0x5E && cp <= 0x7A) {
        return 1;
    }
    if (cp >= 0x7E && cp <= 0xD7FF) {
        return 1;
    }
    return cp >= 0xE000 && cp <= 0x10FFFF;
}

/* RFC 9485 CCchar: everything except '-' (range), '[' and ']'. */
static int irp_ccchar_ok(uint32_t cp) {
    if (cp <= 0x2C) {
        return 1;
    }
    if (cp >= 0x2E && cp <= 0x5A) {
        return 1;
    }
    if (cp >= 0x5E && cp <= 0xD7FF) {
        return 1;
    }
    return cp >= 0xE000 && cp <= 0x10FFFF;
}

/* The RFC 9485 charProp grammar: exact, case-sensitive general
 * categories (the one- and two-letter forms). */
static int irp_category_ok(const char* s, size_t n) {
    if (n == 1) {
        return s[0] == 'L' || s[0] == 'M' || s[0] == 'N' || s[0] == 'P' || s[0] == 'Z' ||
               s[0] == 'S' || s[0] == 'C';
    }
    if (n != 2) {
        return 0;
    }
    switch (s[0]) {
    case 'L':
        return s[1] == 'l' || s[1] == 'm' || s[1] == 'o' || s[1] == 't' || s[1] == 'u';
    case 'M':
        return s[1] == 'c' || s[1] == 'e' || s[1] == 'n';
    case 'N':
        return s[1] == 'd' || s[1] == 'l' || s[1] == 'o';
    case 'P':
        return s[1] == 'c' || s[1] == 'd' || s[1] == 'e' || s[1] == 'f' || s[1] == 'i' ||
               s[1] == 'o' || s[1] == 's';
    case 'Z':
        return s[1] == 'l' || s[1] == 'p' || s[1] == 's';
    case 'S':
        return s[1] == 'c' || s[1] == 'k' || s[1] == 'm' || s[1] == 'o';
    case 'C':
        return s[1] == 'c' || s[1] == 'f' || s[1] == 'n' || s[1] == 'o';
    default:
        return 0;
    }
}

static int irp_single_char_ok(char e) {
    if (e >= '(' && e <= '+') {
        return 1;
    }
    if (e == '-' || e == '.' || e == '?') {
        return 1;
    }
    if (e >= '[' && e <= '^') {
        return 1;
    }
    if (e == 'n' || e == 'r' || e == 't') {
        return 1;
    }
    return e >= '{' && e <= '}';
}

/* Validates a SingleCharEsc at x->i ('\\' plus one char) and copies it
 * verbatim (the kernel treats the punctuation escapes as identity and
 * \n \r \t as their characters). */
static int irp_single_esc(irp* x) {
    if (x->i + 1 >= x->n || !irp_single_char_ok(x->p[x->i + 1])) {
        return 0;
    }
    irp_put(x, x->p + x->i, 2);
    x->i += 2;
    return 1;
}

/* Validates \p{cat} / \P{cat} at x->i and copies it verbatim. */
static int irp_cat_esc(irp* x) {
    if (x->i + 2 >= x->n || x->p[x->i] != '\\' ||
        (x->p[x->i + 1] != 'p' && x->p[x->i + 1] != 'P') || x->p[x->i + 2] != '{') {
        return 0;
    }
    size_t st = x->i;
    size_t j = x->i + 3;
    while (j < x->n && x->p[j] != '}') {
        j++;
    }
    if (j >= x->n || !irp_category_ok(x->p + st + 3, j - (st + 3))) {
        return 0;
    }
    irp_put(x, x->p + st, j + 1 - st);
    x->i = j + 1;
    return 1;
}

/* Parses a CCchar (or a charClassEsc when at a \p / \P escape); returns
 * the scalar value through *cp_out (0 for a class escape). */
static int irp_ccchar(irp* x, uint32_t* cp_out) {
    if (x->i >= x->n) {
        return 0;
    }
    if (x->p[x->i] == '\\') {
        if (x->i + 2 < x->n && (x->p[x->i + 1] == 'p' || x->p[x->i + 1] == 'P') &&
            x->p[x->i + 2] == '{') {
            *cp_out = 0;
            return irp_cat_esc(x);
        }
        char e = x->i + 1 < x->n ? x->p[x->i + 1] : '\0';
        if (!irp_single_char_ok(e)) {
            return 0;
        }
        switch (e) {
        case 'n':
            *cp_out = '\n';
            break;
        case 'r':
            *cp_out = '\r';
            break;
        case 't':
            *cp_out = '\t';
            break;
        default:
            *cp_out = (uint32_t)(unsigned char)e;
            break;
        }
        irp_put(x, x->p + x->i, 2);
        x->i += 2;
        return 1;
    }
    uint32_t cp = 0;
    size_t adv = irp_decode(x->p, x->n, x->i, &cp);
    if (adv == 0 || !irp_ccchar_ok(cp)) {
        return 0;
    }
    irp_put(x, x->p + x->i, adv);
    x->i += adv;
    *cp_out = cp;
    return 1;
}

/* charClassExpr = "[" [ "^" ] ( "-" / CCE1 ) *CCE1 [ "-" ] "]". */
static int irp_class(irp* x) {
    x->i++; /* '[' */
    irp_putc(x, '[');
    int first = 1;
    if (x->i < x->n && x->p[x->i] == '^') {
        x->i++;
        irp_putc(x, '^');
    }
    for (;;) {
        if (x->i >= x->n) {
            return 0;
        }
        if (x->p[x->i] == ']') {
            if (first) {
                return 0; /* empty class or the forbidden [^] */
            }
            x->i++;
            irp_putc(x, ']');
            return 1;
        }
        if (x->p[x->i] == '-') {
            if (first) {
                x->i++;
                irp_putc(x, '-');
                first = 0;
                continue;
            }
            if (x->i + 1 < x->n && x->p[x->i + 1] == ']') {
                x->i++;
                irp_putc(x, '-');
                x->i++;
                irp_putc(x, ']');
                return 1;
            }
            return 0;
        }
        uint32_t lo = 0;
        if (!irp_ccchar(x, &lo)) {
            return 0;
        }
        first = 0;
        if (lo != 0 && x->i < x->n && x->p[x->i] == '-' && x->i + 1 < x->n &&
            x->p[x->i + 1] != ']') {
            x->i++;
            irp_putc(x, '-');
            uint32_t hi = 0;
            if (!irp_ccchar(x, &hi) || hi == 0 || hi < lo) {
                return 0;
            }
        }
    }
}

static int irp_alt(irp* x);

static int irp_piece(irp* x);

static int irp_atom(irp* x) {
    if (x->i >= x->n) {
        return 0;
    }
    char c = x->p[x->i];
    if (c == '(') {
        if (x->depth >= IRP_MAX_DEPTH) {
            return 0;
        }
        x->depth++;
        x->i++;
        irp_putc(x, '(');
        if (!irp_alt(x)) {
            return 0;
        }
        if (x->i >= x->n || x->p[x->i] != ')') {
            return 0;
        }
        x->i++;
        irp_putc(x, ')');
        x->depth--;
        return 1;
    }
    if (c == '[') {
        return irp_class(x);
    }
    if (c == '.') {
        x->i++;
        irp_put(x, "[^\\n\\r]", 7);
        return 1;
    }
    if (c == '^') {
        x->i++;
        irp_put(x, "\\^", 2);
        return 1;
    }
    if (c == '$') {
        x->i++;
        irp_put(x, "\\$", 2);
        return 1;
    }
    if (c == '\\') {
        if (x->i + 2 < x->n && (x->p[x->i + 1] == 'p' || x->p[x->i + 1] == 'P') &&
            x->p[x->i + 2] == '{') {
            return irp_cat_esc(x);
        }
        return irp_single_esc(x);
    }
    uint32_t cp = 0;
    size_t adv = irp_decode(x->p, x->n, x->i, &cp);
    if (adv == 0 || !irp_normal_char_ok(cp)) {
        return 0;
    }
    irp_put(x, x->p + x->i, adv);
    x->i += adv;
    return 1;
}

static int irp_piece(irp* x) {
    if (!irp_atom(x)) {
        return 0;
    }
    if (x->i >= x->n) {
        return 1;
    }
    char c = x->p[x->i];
    if (c == '*' || c == '+' || c == '?') {
        irp_putc(x, c);
        x->i++;
        return 1;
    }
    if (c != '{') {
        return 1;
    }
    /* range-quantifier = "{" QuantExact [ "," [ QuantExact ] ] "}" */
    size_t st = x->i;
    size_t j = x->i + 1;
    uint32_t lo = 0;
    size_t dl = 0;
    while (j < x->n && x->p[j] >= '0' && x->p[j] <= '9') {
        if (lo > 255) {
            return 0; /* beyond the bounded kernel's repetition budget */
        }
        lo = lo * 10 + (uint32_t)(x->p[j] - '0');
        j++;
        dl++;
    }
    if (dl == 0 || lo > 255) {
        return 0;
    }
    if (j < x->n && x->p[j] == ',') {
        j++;
        uint32_t hi = 0;
        size_t dh = 0;
        while (j < x->n && x->p[j] >= '0' && x->p[j] <= '9') {
            if (hi > 255) {
                return 0;
            }
            hi = hi * 10 + (uint32_t)(x->p[j] - '0');
            j++;
            dh++;
        }
        if (dh != 0 && (hi > 255 || hi < lo)) {
            return 0;
        }
    }
    if (j >= x->n || x->p[j] != '}') {
        return 0;
    }
    irp_put(x, x->p + st, j + 1 - st);
    x->i = j + 1;
    return 1;
}

static int irp_branch(irp* x) {
    while (x->i < x->n && x->p[x->i] != '|' && x->p[x->i] != ')') {
        if (!irp_piece(x)) {
            return 0;
        }
    }
    return 1;
}

static int irp_alt(irp* x) {
    if (!irp_branch(x)) {
        return 0;
    }
    while (x->i < x->n && x->p[x->i] == '|') {
        irp_putc(x, '|');
        x->i++;
        if (!irp_branch(x)) {
            return 0;
        }
    }
    return 1;
}

int jp_iregexp(const char* pat, size_t pat_len, const char* subj, size_t subj_len, int anchored) {
    if (subj == NULL || pat == NULL || subj_len > UINT32_MAX || pat_len > UINT32_MAX) {
        return 0;
    }
    if (pat_len == 0) {
        /* an empty branch matches the empty string */
        return anchored ? (subj_len == 0 ? 1 : 0) : 1;
    }
    irp x;
    memset(&x, 0, sizeof(x));
    x.p = pat;
    x.n = pat_len;
    if (anchored) {
        irp_put(&x, "^(", 2);
    }
    if (!irp_alt(&x)) {
        return 0;
    }
    if (x.i != x.n) {
        return 0;
    }
    if (anchored) {
        irp_put(&x, ")$", 2);
    }
    if (x.overflow || x.on == 0) {
        return 0;
    }
    int rc = yep_re_search(x.out, (uint32_t)x.on, subj, (uint32_t)subj_len);
    if (rc < 0) {
        return 0; /* kernel budget / non-conforming: LogicalFalse */
    }
    return rc;
}
