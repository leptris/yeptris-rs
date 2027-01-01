/* parse.c — JSON5 1.0 parse over the shared DOM (#2000).
 *
 * Bytes -> the same DOM yeptris_parse_json builds. A hand-written
 * recursive-descent parser over the JSON5 1.0.0 grammar (the lexical
 * productions it delegates to ECMAScript 5.1 live in the public
 * header's grammar ledger). The parser builds nodes in source order
 * through the DOM's own placement law (dom_open_node + dom_place on the
 * dom's open-container stack), so a strict-JSON input yields the
 * yeptris_parse_json tree node for node — same kinds, styles, tags,
 * value bytes and string facts.
 *
 * Representation ledger: see yeptris/json5.h. Diagnostics: 1-based
 * line:col on yeptris_last_error() (CR, CRLF, LF, LS and PS count as
 * line breaks; a scalar token's diagnostic points at its token's first
 * byte).
 */
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/json5.h>

#include "../common/error.h"
#include "../common/regexp.h"
#include "../common/simd_text.h"
#include "../doc.h"
#include "../dom/dom.h"
#include "../encoding/encoding.h"
#include "../memory/allocator.h"
#include "../resolve/resolver.h"
#include "../scan/scan.h"

typedef struct {
    const unsigned char* p;
    size_t len;
    size_t i;
    uint32_t line, col;         /* 1-based cursor */
    uint32_t tok_line, tok_col; /* token-start diagnostics override */
    size_t tok_i;
    int use_tok;
    YeptrisStatus status;
    int failed;
    yep_dom* d;
    int max_depth;
    char* sb; /* decode/normalization scratch buffer */
    size_t sb_len, sb_cap;
} j5p;

/* ---- position + error helpers --------------------------------------- */

static int j5_fail(j5p* p, yep_err_code code, YeptrisStatus st, const char* what) {
    if (!p->failed) {
        uint32_t line = p->use_tok ? p->tok_line : p->line;
        uint32_t col = p->use_tok ? p->tok_col : p->col;
        size_t off = p->use_tok ? p->tok_i : p->i;
        yep_error_set(yep_error_tls(), code, line, col, off, "%s at line %u, column %u", what, line,
                      col);
        p->status = st;
        p->failed = 1;
    }
    return 0;
}

/* A scalar token's internal failures report the token's first byte
 * (the start line:col), not wherever inside it the scan stopped. */
static void j5_tok_begin(j5p* p) {
    p->tok_line = p->line;
    p->tok_col = p->col;
    p->tok_i = p->i;
    p->use_tok = 1;
}

static void j5_tok_end(j5p* p) {
    p->use_tok = 0;
}

#define J5_ERR(p, what) j5_fail((p), YEP_ERR_UNEXPECTED, YEPTRIS_ERROR_PARSE, (what))

static int j5_oom(j5p* p) {
    return j5_fail(p, YEP_ERR_MEMORY, YEPTRIS_ERROR_MEMORY, "out of memory");
}

static int j5_depth_fail(j5p* p) {
    return j5_fail(p, YEP_ERR_DEPTH, YEPTRIS_ERROR_DEPTH, "nesting exceeds the depth guard");
}

/* ---- UTF-8 code point helpers --------------------------------------- */

/* Sequence length from the lead byte (input is validated UTF-8 at the
 * entry, so every non-ASCII lead is a real multi-byte sequence). */
static size_t j5_cp_len(unsigned char c) {
    return c < 0x80 ? 1u : (c < 0xE0 ? 2u : (c < 0xF0 ? 3u : 4u));
}

static uint32_t j5_cp_at(const j5p* p, size_t at, size_t* n) {
    unsigned char c = p->p[at];
    if (c < 0x80) {
        *n = 1;
        return (uint32_t)c;
    }
    if (c < 0xE0) {
        *n = 2;
        return ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(p->p[at + 1] & 0x3Fu);
    }
    if (c < 0xF0) {
        *n = 3;
        return ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(p->p[at + 1] & 0x3Fu) << 6) |
               (uint32_t)(p->p[at + 2] & 0x3Fu);
    }
    *n = 4;
    return ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(p->p[at + 1] & 0x3Fu) << 12) |
           ((uint32_t)(p->p[at + 2] & 0x3Fu) << 6) | (uint32_t)(p->p[at + 3] & 0x3Fu);
}

/* Advances over one code point, maintaining 1-based line:col: LF, CR
 * (a CRLF pair counts once), LS and PS are line breaks; every other
 * code point is one column. */
static void j5_adv(j5p* p) {
    if (p->i >= p->len) {
        return;
    }
    unsigned char c = p->p[p->i];
    if (c == '\n') {
        p->i++;
        p->line++;
        p->col = 1;
        return;
    }
    if (c == '\r') {
        p->i++;
        if (p->i < p->len && p->p[p->i] == '\n') {
            p->i++;
        }
        p->line++;
        p->col = 1;
        return;
    }
    if (c == 0xE2 && p->i + 2 < p->len && p->p[p->i + 1] == 0x80 &&
        (p->p[p->i + 2] == 0xA8 || p->p[p->i + 2] == 0xA9)) {
        p->i += 3;
        p->line++;
        p->col = 1;
        return;
    }
    p->i += j5_cp_len(c);
    p->col++;
}

/* 1 at LF, CR, LS (U+2028) or PS (U+2029) — the ES5.1 LineTerminator
 * set. */
static int j5_at_terminator(const j5p* p) {
    if (p->i >= p->len) {
        return 0;
    }
    unsigned char c = p->p[p->i];
    if (c == '\n' || c == '\r') {
        return 1;
    }
    return c == 0xE2 && p->i + 2 < p->len && p->p[p->i + 1] == 0x80 &&
           (p->p[p->i + 2] == 0xA8 || p->p[p->i + 2] == 0xA9);
}

/* ---- whitespace + comments ------------------------------------------ */

/* 1 when the code point is JSON5 white space: the JSON5 Table 3 set
 * (TAB LF VT FF CR SP, NBSP, LS, PS, BOM) plus any Unicode Zs (the
 * regex kernel's generated category table is the category SSOT). */
static int j5_cp_is_ws(uint32_t cp) {
    if (cp == 0x20u || cp == 0x09u || cp == 0x0Au || cp == 0x0Bu || cp == 0x0Cu || cp == 0x0Du) {
        return 1;
    }
    if (cp == 0xFEFFu || cp == 0x2028u || cp == 0x2029u) {
        return 1;
    }
    if (cp < 0x80u) {
        return 0;
    }
    return yep_unicode_prop_has("Zs", 2, cp) == 1;
}

/* Skips white space and comments. Comments may appear before and after
 * any token (JSON5 §7). */
static void j5_ws(j5p* p) {
    while (!p->failed && p->i < p->len) {
        unsigned char c = p->p[p->i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\v' || c == '\f' || c == '\r') {
            j5_adv(p);
            continue;
        }
        if (c == '/') {
            if (p->i + 1 < p->len && p->p[p->i + 1] == '/') {
                j5_adv(p);
                j5_adv(p);
                while (p->i < p->len && !j5_at_terminator(p)) {
                    j5_adv(p);
                }
                continue;
            }
            if (p->i + 1 < p->len && p->p[p->i + 1] == '*') {
                j5_adv(p);
                j5_adv(p);
                for (;;) {
                    if (p->i >= p->len) {
                        J5_ERR(p, "unterminated block comment");
                        return;
                    }
                    if (p->p[p->i] == '*' && p->i + 1 < p->len && p->p[p->i + 1] == '/') {
                        j5_adv(p);
                        j5_adv(p);
                        break;
                    }
                    j5_adv(p);
                }
                continue;
            }
            return; /* a lone slash is not white space */
        }
        if (c >= 0x80) {
            size_t n = 0;
            uint32_t cp = j5_cp_at(p, p->i, &n);
            if (j5_cp_is_ws(cp)) {
                j5_adv(p);
                continue;
            }
        }
        return;
    }
}

/* ---- scratch buffer -------------------------------------------------- */

static int j5_sb_reserve(j5p* p, size_t need) {
    if (p->failed) {
        return 0;
    }
    if (p->sb_cap >= need) {
        return 1;
    }
    size_t cap = p->sb_cap ? p->sb_cap : 64;
    while (cap < need) {
        if (cap > (size_t)-1 / 2) {
            return j5_oom(p);
        }
        cap *= 2;
    }
    char* np = realloc(p->sb, cap);
    if (np == NULL) {
        return j5_oom(p);
    }
    p->sb = np;
    p->sb_cap = cap;
    return 1;
}

static int j5_sb_put(j5p* p, const void* s, size_t n) {
    if (n == 0) {
        return 1;
    }
    if (!j5_sb_reserve(p, p->sb_len + n)) {
        return 0;
    }
    memcpy(p->sb + p->sb_len, s, n);
    p->sb_len += n;
    return 1;
}

static int j5_sb_putc(j5p* p, unsigned char c) {
    return j5_sb_put(p, &c, 1);
}

/* Appends the UTF-8 encoding of a Unicode scalar value (0..0x10FFFF,
 * not a surrogate — callers check). */
static int j5_sb_utf8(j5p* p, uint32_t cp) {
    char b[4];
    size_t n;
    if (cp <= 0x7Fu) {
        b[0] = (char)cp;
        n = 1;
    } else if (cp <= 0x7FFu) {
        b[0] = (char)(0xC0u | (cp >> 6));
        b[1] = (char)(0x80u | (cp & 0x3Fu));
        n = 2;
    } else if (cp <= 0xFFFFu) {
        b[0] = (char)(0xE0u | (cp >> 12));
        b[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else {
        b[0] = (char)(0xF0u | (cp >> 18));
        b[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        b[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    }
    return j5_sb_put(p, b, n);
}

static int j5_hexval(unsigned char c) {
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

static int j5_hexn(j5p* p, int n, uint32_t* out) {
    uint32_t v = 0;
    for (int k = 0; k < n; k++) {
        if (p->i >= p->len) {
            return J5_ERR(p, "truncated hexadecimal escape");
        }
        int d = j5_hexval(p->p[p->i]);
        if (d < 0) {
            return J5_ERR(p, "invalid hexadecimal escape");
        }
        v = (v << 4) | (uint32_t)d;
        j5_adv(p);
    }
    *out = v;
    return 1;
}

/* Parses the remainder of a UnicodeEscapeSequence after the "\u"
 * (cursor at the '{' or the first hex digit): the ES5.1 four-hex form
 * or the documented ECMAScript 2015 braced code-point extension. A
 * 16-bit surrogate code unit is returned as-is (the string path pairs
 * it; the identifier path rejects it); *braced reports the extension. */
static int j5_uescape(j5p* p, uint32_t* cp, int* braced) {
    *braced = 0;
    if (p->i < p->len && p->p[p->i] == '{') {
        j5_adv(p);
        uint32_t v = 0;
        int nd = 0;
        while (p->i < p->len && p->p[p->i] != '}') {
            int d = j5_hexval(p->p[p->i]);
            if (d < 0) {
                return J5_ERR(p, "invalid Unicode escape");
            }
            if (v > (0x10FFFFu >> 4)) {
                return J5_ERR(p, "Unicode escape out of range");
            }
            v = (v << 4) | (uint32_t)d;
            if (v > 0x10FFFFu) {
                return J5_ERR(p, "Unicode escape out of range");
            }
            nd++;
            j5_adv(p);
        }
        if (nd == 0 || p->i >= p->len || p->p[p->i] != '}') {
            return J5_ERR(p, "invalid Unicode escape");
        }
        j5_adv(p); /* '}' */
        *cp = v;
        *braced = 1;
        return 1;
    }
    uint32_t cu = 0;
    if (!j5_hexn(p, 4, &cu)) {
        return 0;
    }
    *cp = cu;
    return 1;
}

/* ---- Unicode identifier classes (ES5.1 §7.6) ------------------------- */

static int j5_cp_is_ident_start(uint32_t cp) {
    if (cp == '$' || cp == '_') {
        return 1;
    }
    if (cp < 0x80u) {
        return (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z');
    }
    return yep_unicode_prop_has("Lu", 2, cp) == 1 || yep_unicode_prop_has("Ll", 2, cp) == 1 ||
           yep_unicode_prop_has("Lt", 2, cp) == 1 || yep_unicode_prop_has("Lm", 2, cp) == 1 ||
           yep_unicode_prop_has("Lo", 2, cp) == 1 || yep_unicode_prop_has("Nl", 2, cp) == 1;
}

static int j5_cp_is_ident_part(uint32_t cp) {
    if (j5_cp_is_ident_start(cp)) {
        return 1;
    }
    if (cp >= '0' && cp <= '9') {
        return 1;
    }
    if (cp == 0x200Cu || cp == 0x200Du) {
        return 1; /* ZWNJ, ZWJ */
    }
    if (cp < 0x80u) {
        return 0;
    }
    return yep_unicode_prop_has("Nd", 2, cp) == 1 || yep_unicode_prop_has("Mn", 2, cp) == 1 ||
           yep_unicode_prop_has("Mc", 2, cp) == 1 || yep_unicode_prop_has("Pc", 2, cp) == 1;
}

/* 1 when an IdentifierName may start at the cursor. */
static int j5_ident_start_at(const j5p* p) {
    if (p->i >= p->len) {
        return 0;
    }
    unsigned char c = p->p[p->i];
    if (c == '\\') {
        return 1; /* \uXXXX; the lexer validates the escape */
    }
    if (c < 0x80) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '$' || c == '_';
    }
    size_t n = 0;
    return j5_cp_is_ident_start(j5_cp_at(p, p->i, &n));
}

static int j5_is_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

/* Lexes an IdentifierName at the cursor (ES5.1 §7.6): the decoded bytes
 * land in p->sb at *base, the decoded length in *out_len, *escaped
 * reports any \u escape. 1 ok, 0 failed (p->failed set). The cursor
 * ends at the first code point that cannot continue the name. */
static int j5_ident(j5p* p, size_t* base, size_t* out_len, int* escaped) {
    *base = p->sb_len;
    *escaped = 0;
    int first = 1;
    for (;;) {
        if (p->i >= p->len) {
            break;
        }
        unsigned char c = p->p[p->i];
        if (c == '\\') {
            if (p->i + 1 >= p->len || p->p[p->i + 1] != 'u') {
                if (first) {
                    return J5_ERR(p, "invalid identifier escape");
                }
                break;
            }
            j5_adv(p);
            j5_adv(p);
            uint32_t cp = 0;
            int braced = 0;
            if (!j5_uescape(p, &cp, &braced)) {
                return 0;
            }
            if (cp >= 0xD800u && cp <= 0xDFFFu) {
                return J5_ERR(p, "invalid character in an identifier escape");
            }
            int okc = first ? j5_cp_is_ident_start(cp) : j5_cp_is_ident_part(cp);
            if (!okc) {
                return J5_ERR(p, "invalid character in an identifier escape");
            }
            if (!j5_sb_utf8(p, cp)) {
                return 0;
            }
            *escaped = 1;
            first = 0;
            continue;
        }
        size_t n = 0;
        uint32_t cp = j5_cp_at(p, p->i, &n);
        int okc = first ? j5_cp_is_ident_start(cp) : j5_cp_is_ident_part(cp);
        if (!okc) {
            if (first) {
                return J5_ERR(p, "expected an identifier");
            }
            break;
        }
        if (!j5_sb_put(p, p->p + p->i, n)) {
            return 0;
        }
        j5_adv(p);
        first = 0;
    }
    *out_len = p->sb_len - *base;
    return 1;
}

/* ---- DOM helpers ----------------------------------------------------- */

/* Creates one scalar node and places it on the open-container stack.
 * value is `borrowed` (an input span, zero copy) or copied into the DOM
 * arena; an empty value encodes as the absent view ({0,0}), exactly like
 * dom_str_in. UINT32_MAX = failed (p->failed set). */
static uint32_t j5_scalar(j5p* p, const char* val, uint32_t vlen, int borrowed, uint8_t style,
                          uint8_t implicit, uint8_t tag_id, uint8_t json_clean) {
    if (p->d->oom) {
        j5_oom(p);
        return UINT32_MAX;
    }
    uint32_t id = dom_open_node(p->d, YEP_DOM_SCALAR, NULL, NULL, 0, style, implicit, 0);
    if (id == UINT32_MAX) {
        j5_oom(p);
        return UINT32_MAX;
    }
    yep_dnode* n = &p->d->nodes[id];
    if (vlen == 0) {
        n->value.off = 0;
        n->value.len = 0;
    } else if (borrowed) {
        yep_view v;
        v.p = val;
        v.len = vlen;
        n->value = yep_sv_input(p->d, v);
    } else {
        n->value = yep_dom_str_put(p->d, val, vlen);
        if (p->d->oom) {
            j5_oom(p);
            return UINT32_MAX;
        }
    }
    n->style = style;
    n->implicit = implicit;
    n->tag_id = tag_id;
    n->json_clean = json_clean;
    if (dom_place(p->d, id) != 0) {
        j5_oom(p);
        return UINT32_MAX;
    }
    return id;
}

static uint32_t j5_open_container(j5p* p, int is_map) {
    if (p->d->depth >= p->max_depth) {
        j5_depth_fail(p);
        return UINT32_MAX;
    }
    uint32_t id =
        dom_open_node(p->d, is_map ? YEP_DOM_MAPPING : YEP_DOM_SEQUENCE, NULL, NULL, 0, 0, 0, 1);
    if (id == UINT32_MAX || dom_place(p->d, id) != 0) {
        j5_oom(p);
        return UINT32_MAX;
    }
    p->d->map_pending_key[p->d->depth] = 0;
    p->d->stack[p->d->depth++] = id;
    return id;
}

/* ---- strings --------------------------------------------------------- */

/* Parses a string literal at the cursor and builds its scalar node.
 * is_key: the node is a member name (always a double-quoted tag-STR
 * scalar, the parse faces' key convention); a value keeps the source
 * quote style. */
static int j5_string(j5p* p, int is_key) {
    unsigned char q = p->p[p->i];
    j5_tok_begin(p);
    j5_adv(p); /* opening quote */
    size_t content_start = p->i;
    /* Scan to the first quote or escape. */
    for (;;) {
        if (p->i >= p->len) {
            return J5_ERR(p, "unterminated string");
        }
        unsigned char c = p->p[p->i];
        if (c == q || c == '\\') {
            break;
        }
        if (c == '\n' || c == '\r') {
            return J5_ERR(p, "unescaped line terminator in string");
        }
        j5_adv(p);
    }
    uint8_t style = is_key ? YEP_STYLE_DOUBLE_QUOTED
                           : (q == '"' ? YEP_STYLE_DOUBLE_QUOTED : YEP_STYLE_SINGLE_QUOTED);
    if (p->p[p->i] == q) {
        /* no escapes: the content is the borrowed source span */
        size_t clen = p->i - content_start;
        j5_adv(p); /* closing quote */
        j5_tok_end(p);
        uint8_t clean =
            (uint8_t)yep_scan_json_clean((const char*)p->p + content_start, (uint32_t)clen);
        return j5_scalar(p, (const char*)p->p + content_start, (uint32_t)clen, 1, style, 0,
                         YEPTRIS_TAG_STR, clean) != UINT32_MAX;
    }
    /* Escape path: copy the clean prefix, then decode to the closer. */
    size_t sb_base = p->sb_len;
    if (!j5_sb_put(p, p->p + content_start, p->i - content_start)) {
        return 0;
    }
    while (p->i < p->len) {
        unsigned char c = p->p[p->i];
        if (c == q) {
            j5_adv(p);
            j5_tok_end(p);
            size_t clen = p->sb_len - sb_base;
            uint32_t clen32 = (uint32_t)clen;
            int ok;
            if (clen32 == 0) {
                /* a continuation-only string decodes to empty: the scratch
                 * buffer may never have been allocated (no null-plus-zero) */
                ok = j5_scalar(p, "", 0, 0, style, 0, YEPTRIS_TAG_STR, 1) != UINT32_MAX;
            } else {
                uint8_t clean = (uint8_t)yep_scan_json_clean(p->sb + sb_base, clen32);
                ok = j5_scalar(p, p->sb + sb_base, clen32, 0, style, 0, YEPTRIS_TAG_STR, clean) !=
                     UINT32_MAX;
            }
            p->sb_len = sb_base;
            return ok;
        }
        if (c == '\n' || c == '\r') {
            return J5_ERR(p, "unescaped line terminator in string");
        }
        if (c != '\\') {
            size_t n = 0;
            j5_cp_at(p, p->i, &n);
            if (!j5_sb_put(p, p->p + p->i, n)) {
                return 0;
            }
            j5_adv(p);
            continue;
        }
        j5_adv(p); /* the backslash */
        if (p->i >= p->len) {
            return J5_ERR(p, "unterminated escape sequence");
        }
        unsigned char e = p->p[p->i];
        if (e == '\n' || e == '\r' ||
            (e == 0xE2 && p->i + 2 < p->len && p->p[p->i + 1] == 0x80 &&
             (p->p[p->i + 2] == 0xA8 || p->p[p->i + 2] == 0xA9))) {
            j5_adv(p); /* line continuation: the backslash and break vanish */
            continue;
        }
        int rc = 1;
        switch (e) {
        case '\'':
            rc = j5_sb_putc(p, '\'');
            j5_adv(p);
            break;
        case '"':
            rc = j5_sb_putc(p, '"');
            j5_adv(p);
            break;
        case '\\':
            rc = j5_sb_putc(p, '\\');
            j5_adv(p);
            break;
        case 'b':
            rc = j5_sb_putc(p, 0x08);
            j5_adv(p);
            break;
        case 'f':
            rc = j5_sb_putc(p, 0x0C);
            j5_adv(p);
            break;
        case 'n':
            rc = j5_sb_putc(p, 0x0A);
            j5_adv(p);
            break;
        case 'r':
            rc = j5_sb_putc(p, 0x0D);
            j5_adv(p);
            break;
        case 't':
            rc = j5_sb_putc(p, 0x09);
            j5_adv(p);
            break;
        case 'v':
            rc = j5_sb_putc(p, 0x0B);
            j5_adv(p);
            break;
        case '0':
            j5_adv(p);
            if (p->i < p->len && j5_is_digit(p->p[p->i])) {
                return J5_ERR(p, "octal escape sequences are not allowed");
            }
            rc = j5_sb_putc(p, 0x00);
            break;
        case 'x': {
            j5_adv(p);
            uint32_t cu = 0;
            if (!j5_hexn(p, 2, &cu)) {
                return 0;
            }
            rc = j5_sb_utf8(p, cu);
            break;
        }
        case 'u': {
            j5_adv(p);
            uint32_t cp = 0;
            int braced = 0;
            if (!j5_uescape(p, &cp, &braced)) {
                return 0;
            }
            if (braced) {
                if (cp >= 0xD800u && cp <= 0xDFFFu) {
                    return J5_ERR(p, "Unicode escape names a surrogate");
                }
                rc = j5_sb_utf8(p, cp);
            } else if (cp >= 0xD800u && cp <= 0xDBFFu) {
                /* high surrogate: must pair with an immediately following
                 * \uXXXX low surrogate */
                if (p->i + 1 >= p->len || p->p[p->i] != '\\' || p->p[p->i + 1] != 'u') {
                    return J5_ERR(p, "unpaired UTF-16 surrogate in string");
                }
                j5_adv(p);
                j5_adv(p);
                uint32_t lo = 0;
                if (!j5_hexn(p, 4, &lo)) {
                    return 0;
                }
                if (lo < 0xDC00u || lo > 0xDFFFu) {
                    return J5_ERR(p, "unpaired UTF-16 surrogate in string");
                }
                rc = j5_sb_utf8(p, 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u));
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                return J5_ERR(p, "unpaired UTF-16 surrogate in string");
            } else {
                rc = j5_sb_utf8(p, cp);
            }
            break;
        }
        default:
            if (e >= '1' && e <= '9') {
                return J5_ERR(p, "octal escape sequences are not allowed");
            }
            {
                /* NonEscapeCharacter: the escaped character itself */
                size_t n = 0;
                j5_cp_at(p, p->i, &n);
                rc = j5_sb_put(p, p->p + p->i, n);
                j5_adv(p);
            }
            break;
        }
        if (!rc) {
            return 0;
        }
    }
    return J5_ERR(p, "unterminated string");
}

/* ---- identifiers in key and literal positions ------------------------ */

/* A member name written as an IdentifierName: the decoded name becomes
 * a double-quoted tag-STR scalar (the parse faces' key convention). */
static int j5_ident_key(j5p* p) {
    j5_tok_begin(p);
    size_t base = 0;
    size_t n = 0;
    int esc = 0;
    if (!j5_ident(p, &base, &n, &esc)) {
        return 0;
    }
    j5_tok_end(p);
    int ok;
    if (n == 0) {
        return J5_ERR(p, "expected a member name");
    }
    ok = j5_scalar(p, p->sb + base, (uint32_t)n, 0, YEP_STYLE_DOUBLE_QUOTED, 0, YEPTRIS_TAG_STR,
                   1) != UINT32_MAX;
    p->sb_len = base;
    return ok;
}

/* An unsigned literal word at a value position: true/false/null (BOOL /
 * NULL scalars, borrowed source text) or Infinity/NaN (FLOAT scalars in
 * the JSON face's non-finite spelling). Any other IdentifierName is a
 * parse error; a value literal carrying an escape is rejected (the
 * literal productions are spelled by their characters). */
static int j5_ident_value(j5p* p) {
    j5_tok_begin(p);
    size_t base = 0;
    size_t n = 0;
    int esc = 0;
    if (!j5_ident(p, &base, &n, &esc)) {
        return 0;
    }
    if (esc) {
        return J5_ERR(p, "escaped characters are not allowed in a literal");
    }
    const char* s = p->sb + base;
    size_t tok_i = p->tok_i;
    int ok;
    if (n == 4 && memcmp(s, "true", 4) == 0) {
        j5_tok_end(p);
        ok = j5_scalar(p, (const char*)p->p + tok_i, 4, 1, YEP_STYLE_PLAIN, 1,
                       (uint8_t)yep_core12_plain(s, 4), 1) != UINT32_MAX;
    } else if (n == 5 && memcmp(s, "false", 5) == 0) {
        j5_tok_end(p);
        ok = j5_scalar(p, (const char*)p->p + tok_i, 5, 1, YEP_STYLE_PLAIN, 1,
                       (uint8_t)yep_core12_plain(s, 5), 1) != UINT32_MAX;
    } else if (n == 4 && memcmp(s, "null", 4) == 0) {
        j5_tok_end(p);
        ok = j5_scalar(p, (const char*)p->p + tok_i, 4, 1, YEP_STYLE_PLAIN, 1,
                       (uint8_t)yep_core12_plain(s, 4), 1) != UINT32_MAX;
    } else if (n == 8 && memcmp(s, "Infinity", 8) == 0) {
        j5_tok_end(p);
        ok = j5_scalar(p, ".inf", 4, 0, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_FLOAT, 1) != UINT32_MAX;
    } else if (n == 3 && memcmp(s, "NaN", 3) == 0) {
        j5_tok_end(p);
        ok = j5_scalar(p, ".nan", 4, 0, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_FLOAT, 1) != UINT32_MAX;
    } else {
        ok = J5_ERR(p, "unexpected identifier");
    }
    p->sb_len = base;
    return ok;
}

/* ---- numbers --------------------------------------------------------- */

/* Exact decimal expansion of a hex digit run (arbitrary length: the
 * decimal text stays exact past int64, like a JSON big integer). Writes
 * the optional '-' and the decimal digits into p->sb. */
static int j5_hex_to_dec(j5p* p, size_t hstart, size_t hlen, int neg) {
    size_t cap = hlen * 2 / 9 + 3;
    uint32_t* limbs = (uint32_t*)malloc(cap * sizeof(uint32_t));
    if (limbs == NULL) {
        return j5_oom(p);
    }
    size_t used = 1;
    limbs[0] = 0;
    for (size_t k = 0; k < hlen; k++) {
        uint32_t carry = (uint32_t)j5_hexval(p->p[hstart + k]);
        for (size_t j = 0; j < used; j++) {
            uint64_t v = (uint64_t)limbs[j] * 16u + carry;
            limbs[j] = (uint32_t)(v % 1000000000u);
            carry = (uint32_t)(v / 1000000000u);
        }
        while (carry != 0) {
            limbs[used++] = carry % 1000000000u;
            carry /= 1000000000u;
        }
    }
    /* at most ~1.21 decimal digits per hex digit, plus the sign */
    size_t need = hlen * 2 + 4;
    if (!j5_sb_reserve(p, p->sb_len + need)) {
        free(limbs);
        return 0;
    }
    char* out = p->sb + p->sb_len;
    size_t o = 0;
    if (neg) {
        out[o++] = '-';
    }
    {
        uint32_t v = limbs[used - 1];
        char tmp[10];
        int tl = 0;
        do {
            tmp[tl++] = (char)('0' + (int)(v % 10u));
            v /= 10u;
        } while (v != 0);
        while (tl > 0) {
            out[o++] = tmp[--tl];
        }
    }
    for (size_t j = used - 1; j > 0; j--) {
        uint32_t v = limbs[j - 1];
        for (int d = 8; d >= 0; d--) {
            out[o + (size_t)d] = (char)('0' + (int)(v % 10u));
            v /= 10u;
        }
        o += 9;
    }
    p->sb_len += o;
    free(limbs);
    return 1;
}

/* Parses a JSON5Number ([+-]? NumericLiteral | [+-]? Infinity | [+-]? NaN)
 * and builds its scalar node. Decimal text is normalized to a
 * JSON-compatible spelling, hex to exact decimal integer text, and the
 * non-finite words to the JSON face's non-finite float words (.inf,
 * -.inf, .nan). */
static int j5_number(j5p* p) {
    size_t start = p->i;
    j5_tok_begin(p);
    int neg = 0;
    unsigned char c = p->p[p->i];
    if (c == '+' || c == '-') {
        neg = (c == '-');
        j5_adv(p);
        if (p->i >= p->len) {
            return J5_ERR(p, "invalid number");
        }
        c = p->p[p->i];
    }
    if (!j5_is_digit(c) && c != '.') {
        /* the signed literal words: Infinity / NaN */
        size_t base = 0;
        size_t n = 0;
        int esc = 0;
        if (!j5_ident_start_at(p)) {
            return J5_ERR(p, "invalid number");
        }
        if (!j5_ident(p, &base, &n, &esc)) {
            return 0;
        }
        if (esc) {
            return J5_ERR(p, "escaped characters are not allowed in a literal");
        }
        int ok;
        if (n == 8 && memcmp(p->sb + base, "Infinity", 8) == 0) {
            j5_tok_end(p);
            ok = neg ? j5_scalar(p, "-.inf", 5, 0, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_FLOAT, 1) !=
                           UINT32_MAX
                     : j5_scalar(p, ".inf", 4, 0, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_FLOAT, 1) !=
                           UINT32_MAX;
        } else if (n == 3 && memcmp(p->sb + base, "NaN", 3) == 0) {
            j5_tok_end(p);
            ok = j5_scalar(p, ".nan", 4, 0, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_FLOAT, 1) != UINT32_MAX;
        } else {
            ok = J5_ERR(p, "invalid number");
        }
        p->sb_len = base;
        return ok;
    }
    /* hex: 0x / 0X + at least one hex digit */
    if (c == '0' && p->i + 1 < p->len && (p->p[p->i + 1] == 'x' || p->p[p->i + 1] == 'X')) {
        j5_adv(p);
        j5_adv(p);
        size_t hstart = p->i;
        size_t hlen = 0;
        while (p->i < p->len && j5_hexval(p->p[p->i]) >= 0) {
            j5_adv(p);
            hlen++;
        }
        if (hlen == 0) {
            return J5_ERR(p, "invalid hexadecimal number");
        }
        /* ES5.1 §7.8.3: the source character immediately following a
         * NumericLiteral must not be an IdentifierStart or DecimalDigit */
        if (p->i < p->len && (j5_is_digit(p->p[p->i]) || j5_ident_start_at(p))) {
            return J5_ERR(p, "invalid hexadecimal number");
        }
        j5_tok_end(p);
        size_t base = p->sb_len;
        if (!j5_hex_to_dec(p, hstart, hlen, neg)) {
            return 0;
        }
        uint32_t tlen = (uint32_t)(p->sb_len - base);
        uint8_t tag = (uint8_t)yep_core12_plain(p->sb + base, tlen);
        int ok;
        if (tag != YEPTRIS_TAG_INT) {
            p->sb_len = base;
            return J5_ERR(p, "invalid hexadecimal number");
        }
        ok = j5_scalar(p, p->sb + base, tlen, 0, YEP_STYLE_PLAIN, 1, tag, 1) != UINT32_MAX;
        p->sb_len = base;
        return ok;
    }
    /* decimal literal: int part, optional fraction, optional exponent */
    size_t int_start = 0, int_len = 0, frac_start = 0, frac_len = 0, exp_start = 0, exp_len = 0;
    int has_dot = 0, has_exp = 0;
    if (c == '.') {
        j5_adv(p);
        has_dot = 1;
        frac_start = p->i;
        while (p->i < p->len && j5_is_digit(p->p[p->i])) {
            j5_adv(p);
            frac_len++;
        }
        if (frac_len == 0) {
            return J5_ERR(p, "invalid number");
        }
    } else {
        int_start = p->i;
        if (c == '0') {
            int_len = 1;
            j5_adv(p);
        } else {
            while (p->i < p->len && j5_is_digit(p->p[p->i])) {
                j5_adv(p);
                int_len++;
            }
        }
        if (p->i < p->len && p->p[p->i] == '.') {
            j5_adv(p);
            has_dot = 1;
            frac_start = p->i;
            while (p->i < p->len && j5_is_digit(p->p[p->i])) {
                j5_adv(p);
                frac_len++;
            }
        }
    }
    if (p->i < p->len && (p->p[p->i] == 'e' || p->p[p->i] == 'E')) {
        has_exp = 1;
        exp_start = p->i;
        j5_adv(p);
        if (p->i < p->len && (p->p[p->i] == '+' || p->p[p->i] == '-')) {
            j5_adv(p);
        }
        size_t ed = 0;
        while (p->i < p->len && j5_is_digit(p->p[p->i])) {
            j5_adv(p);
            ed++;
        }
        if (ed == 0) {
            return J5_ERR(p, "invalid number");
        }
        exp_len = p->i - exp_start;
    }
    if (p->i < p->len && (j5_is_digit(p->p[p->i]) || j5_ident_start_at(p))) {
        return J5_ERR(p, "invalid number");
    }
    j5_tok_end(p);
    /* normalized JSON-compatible spelling */
    size_t tok_len = p->i - start;
    size_t base = p->sb_len;
    if (!j5_sb_reserve(p, base + tok_len + 4)) {
        return 0;
    }
    char* out = p->sb + base;
    size_t o = 0;
    if (neg) {
        out[o++] = '-';
    }
    if (int_len > 0) {
        memcpy(out + o, (const char*)p->p + int_start, int_len);
        o += int_len;
    } else {
        out[o++] = '0';
    }
    if (has_dot) {
        out[o++] = '.';
        if (frac_len > 0) {
            memcpy(out + o, (const char*)p->p + frac_start, frac_len);
            o += frac_len;
        } else {
            out[o++] = '0';
        }
    }
    if (has_exp) {
        memcpy(out + o, (const char*)p->p + exp_start, exp_len);
        o += exp_len;
    }
    if (o > 0xFFFFFFFEu) {
        p->sb_len = base;
        return j5_oom(p);
    }
    p->sb_len = base + o;
    uint8_t tag = (uint8_t)yep_core12_plain(out, (uint32_t)o);
    if (tag != YEPTRIS_TAG_INT && tag != YEPTRIS_TAG_FLOAT) {
        p->sb_len = base;
        return J5_ERR(p, "invalid number");
    }
    /* a spelling identical to the source borrows the input span
     * (the yeptris_parse_json zero-cost value) */
    int same = o == tok_len && memcmp(out, p->p + start, tok_len) == 0;
    int ok;
    if (same) {
        p->sb_len = base;
        ok = j5_scalar(p, (const char*)p->p + start, (uint32_t)o, 1, YEP_STYLE_PLAIN, 1, tag, 1) !=
             UINT32_MAX;
    } else {
        ok = j5_scalar(p, out, (uint32_t)o, 0, YEP_STYLE_PLAIN, 1, tag, 1) != UINT32_MAX;
        p->sb_len = base;
    }
    return ok;
}

/* ---- values, objects, arrays ----------------------------------------- */

static int j5_value(j5p* p);

static int j5_object(j5p* p) {
    if (j5_open_container(p, 1) == UINT32_MAX) {
        return 0;
    }
    j5_adv(p); /* '{' */
    j5_ws(p);
    if (p->failed) {
        p->d->depth--;
        return 0;
    }
    if (p->i >= p->len) {
        p->d->depth--;
        return J5_ERR(p, "unterminated object");
    }
    if (p->p[p->i] == '}') {
        j5_adv(p);
        p->d->depth--;
        return 1;
    }
    for (;;) {
        if (p->i >= p->len) {
            p->d->depth--;
            return J5_ERR(p, "unterminated object");
        }
        unsigned char c = p->p[p->i];
        if (c == '"' || c == '\'') {
            if (!j5_string(p, 1)) {
                p->d->depth--;
                return 0;
            }
        } else if (j5_ident_start_at(p)) {
            if (!j5_ident_key(p)) {
                p->d->depth--;
                return 0;
            }
        } else {
            p->d->depth--;
            return J5_ERR(p, "expected a member name");
        }
        j5_ws(p);
        if (p->failed) {
            p->d->depth--;
            return 0;
        }
        if (p->i >= p->len || p->p[p->i] != ':') {
            p->d->depth--;
            return J5_ERR(p, "expected ':' after a member name");
        }
        j5_adv(p); /* ':' */
        if (!j5_value(p)) {
            p->d->depth--;
            return 0;
        }
        j5_ws(p);
        if (p->failed) {
            p->d->depth--;
            return 0;
        }
        if (p->i >= p->len) {
            p->d->depth--;
            return J5_ERR(p, "unterminated object");
        }
        if (p->p[p->i] == ',') {
            j5_adv(p);
            j5_ws(p);
            if (p->failed) {
                p->d->depth--;
                return 0;
            }
            if (p->i < p->len && p->p[p->i] == '}') {
                j5_adv(p);
                p->d->depth--;
                return 1; /* the single trailing comma */
            }
            continue;
        }
        if (p->p[p->i] == '}') {
            j5_adv(p);
            p->d->depth--;
            return 1;
        }
        p->d->depth--;
        return J5_ERR(p, "expected ',' or '}' in an object");
    }
}

static int j5_array(j5p* p) {
    if (j5_open_container(p, 0) == UINT32_MAX) {
        return 0;
    }
    j5_adv(p); /* '[' */
    j5_ws(p);
    if (p->failed) {
        p->d->depth--;
        return 0;
    }
    if (p->i >= p->len) {
        p->d->depth--;
        return J5_ERR(p, "unterminated array");
    }
    if (p->p[p->i] == ']') {
        j5_adv(p);
        p->d->depth--;
        return 1;
    }
    for (;;) {
        if (!j5_value(p)) {
            p->d->depth--;
            return 0;
        }
        j5_ws(p);
        if (p->failed) {
            p->d->depth--;
            return 0;
        }
        if (p->i >= p->len) {
            p->d->depth--;
            return J5_ERR(p, "unterminated array");
        }
        if (p->p[p->i] == ',') {
            j5_adv(p);
            j5_ws(p);
            if (p->failed) {
                p->d->depth--;
                return 0;
            }
            if (p->i < p->len && p->p[p->i] == ']') {
                j5_adv(p);
                p->d->depth--;
                return 1; /* the single trailing comma */
            }
            continue;
        }
        if (p->p[p->i] == ']') {
            j5_adv(p);
            p->d->depth--;
            return 1;
        }
        p->d->depth--;
        return J5_ERR(p, "expected ',' or ']' in an array");
    }
}

static int j5_value(j5p* p) {
    j5_ws(p);
    if (p->failed) {
        return 0;
    }
    if (p->i >= p->len) {
        return J5_ERR(p, "unexpected end of input");
    }
    unsigned char c = p->p[p->i];
    if (c == '{') {
        return j5_object(p);
    }
    if (c == '[') {
        return j5_array(p);
    }
    if (c == '"' || c == '\'') {
        return j5_string(p, 0);
    }
    if (c == '+' || c == '-' || c == '.' || j5_is_digit(c)) {
        return j5_number(p);
    }
    if (j5_ident_start_at(p)) {
        return j5_ident_value(p);
    }
    return J5_ERR(p, "unexpected character");
}

/* ---- document -------------------------------------------------------- */

/* The size-versioned options gate: max_depth only when the caller's
 * struct covers it; clamped to the DOM's open-container stack. */
static int j5_opts_max_depth(const yeptris_json5_options* opts) {
    int md = YEP_DOM_MAX_DEPTH;
    if (opts != NULL &&
        opts->size >= (uint32_t)(offsetof(yeptris_json5_options, max_depth) + sizeof(int)) &&
        opts->max_depth > 0) {
        md = opts->max_depth;
    }
    if (md > YEP_DOM_MAX_DEPTH) {
        md = YEP_DOM_MAX_DEPTH;
    }
    return md;
}

static YeptrisDocument j5_wrap(yep_dom* dom, const char* buf, const yep_allocator* sys) {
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
    d->input = buf;
    d->finish_pool = NULL;
    d->lazy_tape = NULL; /* field-by-field ctor: no garbage for free */
    d->lazy_kind = 0;
    d->lazy_input_ascii = 0;
    return (YeptrisDocument)d;
}

YEPTRIS_API YeptrisDocument yeptris_json5_parse_ex(const char* buf, size_t len,
                                                   const yeptris_json5_options* opts,
                                                   YeptrisStatus* status) {
    if (buf == NULL && len != 0) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    /* DOM value views are 31-bit input offsets: refuse past the window
     * before any byte is read (the strict-JSON face's length cap). */
    if (len > (size_t)YEP_SV_OFF) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "document exceeds the DOM input window");
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    size_t err_pos = 0;
    if (len > 0 && !yep_utf8_validate((const unsigned char*)buf, len, &err_pos)) {
        uint32_t line = 1, col = 1;
        for (size_t k = 0; k < err_pos && k < len; k++) {
            if (((const unsigned char*)buf)[k] == '\n') {
                line++;
                col = 1;
            } else {
                col++;
            }
        }
        yep_error_set(yep_error_tls(), YEP_ERR_ENCODING, line, col, err_pos,
                      "invalid UTF-8 at line %u, column %u", line, col);
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ENCODING;
        }
        return NULL;
    }
    const yep_allocator* sys = yep_system_allocator();
    yep_dom* dom = yep_dom_create(sys);
    if (dom == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 1, 1, 0,
                      "out of memory at line 1, column 1");
        if (status != NULL) {
            *status = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    dom->input_base = buf;
    dom->input_len = len;
    dom->input_ascii =
        len == 0 || yep_text_active()->gate_scan(buf, len) == 0; /* the strict-JSON entry's fact */
    yep_dom_prepare_len(dom, len);

    j5p p;
    memset(&p, 0, sizeof(p));
    p.p = (const unsigned char*)(buf != NULL ? buf : "");
    p.len = len;
    p.line = 1;
    p.col = 1;
    p.status = YEPTRIS_OK;
    p.d = dom;
    p.max_depth = j5_opts_max_depth(opts);

    if (!j5_value(&p)) {
        goto fail;
    }
    j5_ws(&p);
    if (!p.failed && p.i != p.len) {
        J5_ERR(&p, "unexpected trailing content");
    }
    if (p.failed) {
        goto fail;
    }
    if (dom->dcount != 1) {
        J5_ERR(&p, "expected one document");
        goto fail;
    }
    free(p.sb);
    {
        YeptrisDocument doc = j5_wrap(dom, buf, sys);
        if (doc == NULL) {
            yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 1, 1, 0,
                          "out of memory at line 1, column 1");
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
fail:
    free(p.sb);
    yep_dom_destroy(dom);
    if (status != NULL) {
        *status = p.status != YEPTRIS_OK ? p.status : YEPTRIS_ERROR_PARSE;
    }
    return NULL;
}

YEPTRIS_API YeptrisDocument yeptris_json5_parse(const char* buf, size_t len,
                                                YeptrisStatus* status) {
    return yeptris_json5_parse_ex(buf, len, NULL, status);
}
