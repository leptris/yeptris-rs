/* jmes_compile.c — JMESPath expression text -> the flat query IR.
 *
 * The grammar is the JMESPath specification's ABNF (jmespath.org/
 * specification.html); the top-down operator-precedence walk and its
 * binding powers match the reference implementations so projection
 * continuation, precedence and the syntax-error classes land on the
 * published compliance cases. Lexing copies every decoded payload
 * (field names, quoted identifiers, raw strings, literal JSON text)
 * into the expression's pool (32-bit offsets, never pointers), and a
 * JSON literal is validated at compile time by the strict JSON parser
 * (the one JSON grammar truth) and kept as its own small DOM.
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/dom.h>
#include <yeptris/jmespath.h>
#include <yeptris/json.h>

#include "common/error.h"
#include "common/port.h"
#include "dom/dom.h"
#include "query/jmes.h"

#define YQ_MAX_DEPTH 512

/* ---- tokens ------------------------------------------------------------ */

enum {
    T_EOF = 0,
    T_UNQUOTED_IDENT,
    T_QUOTED_IDENT,
    T_LITERAL, /* backtick JSON literal (pool span = the JSON text) */
    T_STRING,  /* raw string literal (pool span = the decoded bytes) */
    T_NUMBER,
    T_CURRENT,
    T_EXPREF,
    T_PIPE,
    T_OR,
    T_AND,
    T_EQ,
    T_NE,
    T_LT,
    T_LTE,
    T_GT,
    T_GTE,
    T_FLATTEN,
    T_STAR,
    T_FILTER,
    T_DOT,
    T_NOT,
    T_LBRACE,
    T_LBRACKET,
    T_LPAREN,
    T_RBRACE,
    T_RBRACKET,
    T_RPAREN,
    T_COMMA,
    T_COLON,
};

typedef struct yq_tok {
    uint8_t type;
    uint8_t reserved[3];
    uint32_t start;
    uint32_t str_off; /* pool offset (identifiers / literals) */
    uint32_t str_len;
    int64_t num;
} yq_tok;

/* ---- diagnostics ------------------------------------------------------- */

typedef struct yq_parser {
    yeptris_jmespath* e;
    yq_tok* toks;
    uint32_t ntoks, cap_toks;
    uint32_t pos;
    uint32_t len;
    int depth;
    YeptrisStatus err;
    uint32_t epos;
    char emsg[192];
} yq_parser;

static void yq_perr(yq_parser* p, YeptrisStatus st, uint32_t at, const char* fmt, ...) {
    if (p->err != YEPTRIS_OK) {
        return;
    }
    p->err = st;
    p->epos = at;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->emsg, sizeof(p->emsg), fmt, ap);
    va_end(ap);
}

static void yq_oom(yq_parser* p) {
    yq_perr(p, YEPTRIS_ERROR_MEMORY, 0, "out of memory");
}

/* ---- the expression pool (decoded payload bytes) ----------------------- */

static int yq_pool_put(yeptris_jmespath* e, const char* bytes, size_t n, uint32_t* off) {
    if (n == 0) {
        *off = 0;
        return 0;
    }
    if (e->pool_len > UINT32_MAX - n) {
        return -1;
    }
    if (e->pool_len + n > e->pool_cap) {
        size_t cap = e->pool_cap ? e->pool_cap : 64;
        while (cap < e->pool_len + n) {
            if (cap > SIZE_MAX / 2) {
                return -1;
            }
            cap *= 2;
        }
        char* grown = realloc(e->pool, cap);
        if (grown == NULL) {
            return -1;
        }
        e->pool = grown;
        e->pool_cap = cap;
    }
    memcpy(e->pool + e->pool_len, bytes, n);
    *off = (uint32_t)e->pool_len;
    e->pool_len += n;
    return 0;
}

static const char* yq_tok_name(uint8_t t) {
    switch (t) {
    case T_EOF:
        return "end of expression";
    case T_UNQUOTED_IDENT:
        return "identifier";
    case T_QUOTED_IDENT:
        return "quoted identifier";
    case T_LITERAL:
        return "literal";
    case T_STRING:
        return "raw string";
    case T_NUMBER:
        return "number";
    case T_CURRENT:
        return "'@'";
    case T_EXPREF:
        return "'&'";
    case T_PIPE:
        return "'|'";
    case T_OR:
        return "'||'";
    case T_AND:
        return "'&&'";
    case T_EQ:
        return "'=='";
    case T_NE:
        return "'!='";
    case T_LT:
        return "'<'";
    case T_LTE:
        return "'<='";
    case T_GT:
        return "'>'";
    case T_GTE:
        return "'>='";
    case T_FLATTEN:
        return "'[]'";
    case T_STAR:
        return "'*'";
    case T_FILTER:
        return "'[?'";
    case T_DOT:
        return "'.'";
    case T_NOT:
        return "'!'";
    case T_LBRACE:
        return "'{'";
    case T_LBRACKET:
        return "'['";
    case T_LPAREN:
        return "'('";
    case T_RBRACE:
        return "'}'";
    case T_RBRACKET:
        return "']'";
    case T_RPAREN:
        return "')'";
    case T_COMMA:
        return "','";
    case T_COLON:
        return "':'";
    default:
        return "token";
    }
}

static int yq_is_ident_start(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int yq_is_ident_cont(unsigned char c) {
    return yq_is_ident_start(c) || (c >= '0' && c <= '9');
}

static int yq_is_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static int yq_tok_push(yq_parser* p, uint8_t type, uint32_t start, uint32_t str_off,
                       uint32_t str_len, int64_t num) {
    if (p->ntoks == UINT32_MAX) {
        yq_oom(p);
        return -1;
    }
    if (p->ntoks == p->cap_toks) {
        size_t cap = p->cap_toks ? (size_t)p->cap_toks * 2 : 32;
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        yq_tok* grown = realloc(p->toks, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_oom(p);
            return -1;
        }
        p->toks = grown;
        p->cap_toks = (uint32_t)cap;
    }
    yq_tok* t = &p->toks[p->ntoks++];
    memset(t, 0, sizeof(*t));
    t->type = type;
    t->start = start;
    t->str_off = str_off;
    t->str_len = str_len;
    t->num = num;
    return 0;
}

/* Saturating non-negative decimal digits (the reference's Python ints
 * are arbitrary precision; indices/slices only ever compare against a
 * container length, so a saturated INT64_MAX answers identically). */
static int64_t yq_parse_num(const char* s, size_t len, size_t* i) {
    size_t j = *i;
    int neg = 0;
    if (j < len && s[j] == '-') {
        neg = 1;
        j++;
    }
    uint64_t v = 0;
    int sat = 0;
    while (j < len && yq_is_digit((unsigned char)s[j])) {
        uint64_t d = (uint64_t)(s[j] - '0');
        if (v > (UINT64_MAX - d) / 10) {
            sat = 1;
        } else {
            v = v * 10 + d;
        }
        j++;
    }
    *i = j;
    if (neg) {
        if (sat || v > (uint64_t)INT64_MAX) {
            return INT64_MIN;
        }
        return -(int64_t)v;
    }
    if (sat || v > (uint64_t)INT64_MAX) {
        return INT64_MAX;
    }
    return (int64_t)v;
}

/* Decodes a JSON string's inner bytes (between the quotes) into dst
 * (cap >= inner length). Returns the decoded byte count, or -1 on a
 * malformed escape or an unescaped control byte. */
static long yq_json_unescape(const char* s, size_t n, char* dst) {
    size_t w = 0;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i++];
        if (c < 0x20) {
            return -1;
        }
        if (c != '\\') {
            dst[w++] = (char)c;
            continue;
        }
        if (i >= n) {
            return -1;
        }
        unsigned char e = (unsigned char)s[i++];
        switch (e) {
        case '"':
            dst[w++] = '"';
            break;
        case '\\':
            dst[w++] = '\\';
            break;
        case '/':
            dst[w++] = '/';
            break;
        case 'b':
            dst[w++] = '\b';
            break;
        case 'f':
            dst[w++] = '\f';
            break;
        case 'n':
            dst[w++] = '\n';
            break;
        case 'r':
            dst[w++] = '\r';
            break;
        case 't':
            dst[w++] = '\t';
            break;
        case 'u': {
            if (i + 4 > n) {
                return -1;
            }
            unsigned cp = 0;
            for (int k = 0; k < 4; k++) {
                unsigned char h = (unsigned char)s[i + (size_t)k];
                int hv;
                if (h >= '0' && h <= '9') {
                    hv = h - '0';
                } else if (h >= 'a' && h <= 'f') {
                    hv = h - 'a' + 10;
                } else if (h >= 'A' && h <= 'F') {
                    hv = h - 'A' + 10;
                } else {
                    return -1;
                }
                cp = (cp << 4) | (unsigned)hv;
            }
            i += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                /* a high surrogate pairs with an immediately following
                 * \uDC00-\uDFFF escape; a lone one is carried as the
                 * three-byte form (the reference's code-point value) */
                unsigned lo = 0;
                if (i + 6 <= n && s[i] == '\\' && s[i + 1] == 'u') {
                    int ok = 1;
                    for (int k = 0; k < 4 && ok; k++) {
                        unsigned char h = (unsigned char)s[i + 2 + (size_t)k];
                        int hv;
                        if (h >= '0' && h <= '9') {
                            hv = h - '0';
                        } else if (h >= 'a' && h <= 'f') {
                            hv = h - 'a' + 10;
                        } else if (h >= 'A' && h <= 'F') {
                            hv = h - 'A' + 10;
                        } else {
                            ok = 0;
                            hv = 0;
                        }
                        lo = (lo << 4) | (unsigned)hv;
                    }
                    if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        i += 6;
                    }
                }
                /* a lone high surrogate keeps its code point and is
                 * encoded as the three-byte form below */
            }
            if (cp < 0x80) {
                dst[w++] = (char)cp;
            } else if (cp < 0x800) {
                dst[w++] = (char)(0xC0 | (cp >> 6));
                dst[w++] = (char)(0x80 | (cp & 0x3F));
            } else if (cp < 0x10000) {
                dst[w++] = (char)(0xE0 | (cp >> 12));
                dst[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                dst[w++] = (char)(0x80 | (cp & 0x3F));
            } else {
                dst[w++] = (char)(0xF0 | (cp >> 18));
                dst[w++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                dst[w++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                dst[w++] = (char)(0x80 | (cp & 0x3F));
            }
            break;
        }
        default:
            return -1;
        }
    }
    return (long)w;
}

/* The reference _consume_until(delim): scans from just past the opening
 * delimiter to the next unescaped one, keeping '\' plus the following
 * byte verbatim; returns the inner length (0 on error, *end set past
 * the closing delimiter). */
static int yq_consume_until(const char* s, size_t len, size_t start, char delim, char* buf,
                            size_t* out_n, size_t* out_end) {
    size_t j = start + 1;
    size_t n = 0;
    while (j < len && s[j] != delim) {
        if (s[j] == '\\') {
            buf[n++] = '\\';
            j++;
            if (j >= len) {
                return -1;
            }
            buf[n++] = s[j];
            j++;
        } else {
            buf[n++] = s[j];
            j++;
        }
    }
    if (j >= len) {
        return -1;
    }
    *out_n = n;
    *out_end = j + 1;
    return 0;
}

/* Replaces every non-overlapping `from` byte pair with `to` in place. */
static size_t yq_replace_pair(char* buf, size_t n, char a, char b, char to) {
    size_t r = 0;
    size_t w = 0;
    while (r < n) {
        if (buf[r] == a && r + 1 < n && buf[r + 1] == b) {
            buf[w++] = to;
            r += 2;
        } else {
            buf[w++] = buf[r];
            r++;
        }
    }
    return w;
}

static int yq_lex(yq_parser* p, const char* s) {
    size_t n = p->len;
    size_t i = 0;
    char* tmp = NULL;
    size_t tmp_cap = 0;
    int rc = -1;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        uint32_t start = (uint32_t)i;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            i++;
            continue;
        }
        if (yq_is_ident_start(c)) {
            size_t j = i + 1;
            while (j < n && yq_is_ident_cont((unsigned char)s[j])) {
                j++;
            }
            uint32_t off;
            if (yq_pool_put(p->e, s + i, j - i, &off) != 0) {
                yq_oom(p);
                goto out;
            }
            if (yq_tok_push(p, T_UNQUOTED_IDENT, start, off, (uint32_t)(j - i), 0) != 0) {
                goto out;
            }
            i = j;
            continue;
        }
        if (yq_is_digit(c) || (c == '-' && i + 1 < n && yq_is_digit((unsigned char)s[i + 1]))) {
            size_t j = i;
            int64_t v = yq_parse_num(s, n, &j);
            if (yq_tok_push(p, T_NUMBER, start, 0, 0, v) != 0) {
                goto out;
            }
            i = j;
            continue;
        }
        switch (c) {
        case '.':
            if (yq_tok_push(p, T_DOT, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case '*':
            if (yq_tok_push(p, T_STAR, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case ']':
            if (yq_tok_push(p, T_RBRACKET, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case ',':
            if (yq_tok_push(p, T_COMMA, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case ':':
            if (yq_tok_push(p, T_COLON, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case '@':
            if (yq_tok_push(p, T_CURRENT, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case '(':
            if (yq_tok_push(p, T_LPAREN, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case ')':
            if (yq_tok_push(p, T_RPAREN, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case '{':
            if (yq_tok_push(p, T_LBRACE, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case '}':
            if (yq_tok_push(p, T_RBRACE, start, 0, 0, 0) != 0) {
                goto out;
            }
            i++;
            continue;
        case '[':
            if (i + 1 < n && s[i + 1] == ']') {
                if (yq_tok_push(p, T_FLATTEN, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else if (i + 1 < n && s[i + 1] == '?') {
                if (yq_tok_push(p, T_FILTER, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                if (yq_tok_push(p, T_LBRACKET, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i++;
            }
            continue;
        case '|':
            if (i + 1 < n && s[i + 1] == '|') {
                if (yq_tok_push(p, T_OR, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                if (yq_tok_push(p, T_PIPE, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i++;
            }
            continue;
        case '&':
            if (i + 1 < n && s[i + 1] == '&') {
                if (yq_tok_push(p, T_AND, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                if (yq_tok_push(p, T_EXPREF, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i++;
            }
            continue;
        case '!':
            if (i + 1 < n && s[i + 1] == '=') {
                if (yq_tok_push(p, T_NE, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                if (yq_tok_push(p, T_NOT, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i++;
            }
            continue;
        case '<':
            if (i + 1 < n && s[i + 1] == '=') {
                if (yq_tok_push(p, T_LTE, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                if (yq_tok_push(p, T_LT, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i++;
            }
            continue;
        case '>':
            if (i + 1 < n && s[i + 1] == '=') {
                if (yq_tok_push(p, T_GTE, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                if (yq_tok_push(p, T_GT, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i++;
            }
            continue;
        case '=':
            if (i + 1 < n && s[i + 1] == '=') {
                if (yq_tok_push(p, T_EQ, start, 0, 0, 0) != 0) {
                    goto out;
                }
                i += 2;
            } else {
                yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, start, "syntax error: unknown token '='");
                goto out;
            }
            continue;
        case '"': {
            /* quoted identifier: the JSON string grammar */
            size_t j = i + 1;
            while (j < n && s[j] != '"') {
                if (s[j] == '\\') {
                    j += 2;
                    if (j > n) {
                        break;
                    }
                } else {
                    j++;
                }
            }
            if (j > n || j >= n || s[j] != '"') {
                yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, start,
                        "syntax error: unclosed '\"' delimiter");
                goto out;
            }
            size_t inner = j - (i + 1);
            if (inner > tmp_cap) {
                char* grown = realloc(tmp, inner ? inner : 1);
                if (grown == NULL) {
                    yq_oom(p);
                    goto out;
                }
                tmp = grown;
                tmp_cap = inner ? inner : 1;
            }
            long dn = inner != 0 ? yq_json_unescape(s + i + 1, inner, tmp) : 0;
            if (dn < 0) {
                yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, start,
                        "syntax error: invalid escape in quoted identifier");
                goto out;
            }
            uint32_t off;
            if (yq_pool_put(p->e, tmp, (size_t)dn, &off) != 0) {
                yq_oom(p);
                goto out;
            }
            if (yq_tok_push(p, T_QUOTED_IDENT, start, off, (uint32_t)dn, 0) != 0) {
                goto out;
            }
            i = j + 1;
            continue;
        }
        case '\'':
        case '`': {
            /* raw string literal / JSON literal: _consume_until + the one
             * escape rewrite (backtick literals additionally validate
             * as JSON when the parser builds the literal node) */
            size_t cap = n - i;
            if (cap > tmp_cap) {
                char* grown = realloc(tmp, cap);
                if (grown == NULL) {
                    yq_oom(p);
                    goto out;
                }
                tmp = grown;
                tmp_cap = cap;
            }
            size_t tn = 0, end = 0;
            if (yq_consume_until(s, n, i, c, tmp, &tn, &end) != 0) {
                yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, start,
                        "syntax error: unclosed '%c' delimiter", c);
                goto out;
            }
            if (c == '\'') {
                tn = yq_replace_pair(tmp, tn, '\\', '\'', '\'');
            } else {
                tn = yq_replace_pair(tmp, tn, '\\', '`', '`');
            }
            uint32_t off;
            if (yq_pool_put(p->e, tmp, tn, &off) != 0) {
                yq_oom(p);
                goto out;
            }
            if (yq_tok_push(p, c == '\'' ? T_STRING : T_LITERAL, start, off, (uint32_t)tn, 0) !=
                0) {
                goto out;
            }
            i = end;
            continue;
        }
        default:
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, start, "syntax error: unknown token '%c'",
                    (c >= 0x20 && c < 0x7f) ? (char)c : '?');
            goto out;
        }
    }
    if (yq_tok_push(p, T_EOF, p->len, 0, 0, 0) != 0) {
        goto out;
    }
    rc = 0;
out:
    free(tmp);
    return rc;
}

/* ---- the parser -------------------------------------------------------- */

static const yq_tok* yq_cur(yq_parser* p) {
    return &p->toks[p->pos];
}

static uint8_t yq_ctype(yq_parser* p) {
    return p->toks[p->pos].type;
}

static uint8_t yq_ltype(yq_parser* p, uint32_t k) {
    uint32_t i = p->pos + k;
    return i < p->ntoks ? p->toks[i].type : T_EOF;
}

static void yq_advance(yq_parser* p) {
    if (p->pos + 1 < p->ntoks) {
        p->pos++;
    }
}

static int yq_bp(uint8_t t) {
    switch (t) {
    case T_PIPE:
        return 1;
    case T_OR:
        return 2;
    case T_AND:
        return 3;
    case T_EQ:
    case T_NE:
    case T_LT:
    case T_LTE:
    case T_GT:
    case T_GTE:
        return 5;
    case T_FLATTEN:
        return 9;
    case T_STAR:
        return 20;
    case T_FILTER:
        return 21;
    case T_DOT:
        return 40;
    case T_NOT:
        return 45;
    case T_LBRACE:
        return 50;
    case T_LBRACKET:
        return 55;
    case T_LPAREN:
        return 60;
    default:
        return 0;
    }
}

static int yq_has_led(uint8_t t) {
    switch (t) {
    case T_DOT:
    case T_PIPE:
    case T_OR:
    case T_AND:
    case T_LPAREN:
    case T_FILTER:
    case T_EQ:
    case T_NE:
    case T_LT:
    case T_LTE:
    case T_GT:
    case T_GTE:
    case T_FLATTEN:
    case T_LBRACKET:
        return 1;
    default:
        return 0;
    }
}

static uint32_t yq_node_new(yq_parser* p, uint8_t kind, uint32_t pos) {
    yeptris_jmespath* e = p->e;
    if (e->nnodes == UINT32_MAX) {
        yq_oom(p);
        return UINT32_MAX;
    }
    if (e->nnodes == e->cap_nodes) {
        size_t cap = e->cap_nodes ? (size_t)e->cap_nodes * 2 : 32;
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        yq_node* grown = realloc(e->nodes, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_oom(p);
            return UINT32_MAX;
        }
        e->nodes = grown;
        e->cap_nodes = (uint32_t)cap;
    }
    uint32_t id = e->nnodes++;
    yq_node* nd = &e->nodes[id];
    memset(nd, 0, sizeof(*nd));
    nd->kind = kind;
    nd->pos = pos;
    nd->lit_id = UINT32_MAX;
    return id;
}

static int yq_kids_set(yq_parser* p, uint32_t node, const uint32_t* ks, uint32_t n) {
    if (n == 0) {
        return 0;
    }
    yeptris_jmespath* e = p->e;
    if (e->nkids > UINT32_MAX - n) {
        yq_oom(p);
        return -1;
    }
    if (e->nkids + n > e->cap_kids) {
        size_t cap = e->cap_kids ? (size_t)e->cap_kids * 2 : 32;
        while (cap < (size_t)e->nkids + n) {
            if (cap > UINT32_MAX) {
                yq_oom(p);
                return -1;
            }
            cap *= 2;
        }
        uint32_t* grown = realloc(e->kids, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_oom(p);
            return -1;
        }
        e->kids = grown;
        e->cap_kids = (uint32_t)cap;
    }
    memcpy(e->kids + e->nkids, ks, n * sizeof(uint32_t));
    e->nodes[node].kids_off = e->nkids;
    e->nodes[node].kids_count = n;
    e->nkids += n;
    return 0;
}

static uint32_t yq_mk0(yq_parser* p, uint8_t kind, uint32_t pos) {
    return yq_node_new(p, kind, pos);
}

static uint32_t yq_mk1(yq_parser* p, uint8_t kind, uint32_t pos, uint32_t a) {
    uint32_t id = yq_node_new(p, kind, pos);
    if (id == UINT32_MAX) {
        return UINT32_MAX;
    }
    if (yq_kids_set(p, id, &a, 1) != 0) {
        return UINT32_MAX;
    }
    return id;
}

static uint32_t yq_mk2(yq_parser* p, uint8_t kind, uint32_t pos, uint32_t a, uint32_t b) {
    uint32_t ks[2] = {a, b};
    uint32_t id = yq_node_new(p, kind, pos);
    if (id == UINT32_MAX) {
        return UINT32_MAX;
    }
    if (yq_kids_set(p, id, ks, 2) != 0) {
        return UINT32_MAX;
    }
    return id;
}

static uint32_t yq_mk3(yq_parser* p, uint8_t kind, uint32_t pos, uint32_t a, uint32_t b,
                       uint32_t c) {
    uint32_t ks[3] = {a, b, c};
    uint32_t id = yq_node_new(p, kind, pos);
    if (id == UINT32_MAX) {
        return UINT32_MAX;
    }
    if (yq_kids_set(p, id, ks, 3) != 0) {
        return UINT32_MAX;
    }
    return id;
}

static uint32_t yq_mk_identity(yq_parser* p, uint32_t pos) {
    return yq_mk0(p, YQN_IDENTITY, pos);
}

/* A small local growable uint32/keyref buffer for the parser's
 * multi-select lists and hashes (freed before returning). */
typedef struct yq_cvec {
    uint32_t* v;
    size_t n, cap;
} yq_cvec;

static int yq_cvec_push(yq_parser* p, yq_cvec* v, uint32_t x) {
    if (v->n == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 8;
        if (cap > UINT32_MAX) {
            yq_oom(p);
            return -1;
        }
        uint32_t* grown = realloc(v->v, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_oom(p);
            return -1;
        }
        v->v = grown;
        v->cap = cap;
    }
    v->v[v->n++] = x;
    return 0;
}

typedef struct yq_kvec {
    yq_keyref* v;
    size_t n, cap;
} yq_kvec;

static int yq_kvec_push(yq_parser* p, yq_kvec* v, yq_keyref k) {
    if (v->n == v->cap) {
        size_t cap = v->cap ? v->cap * 2 : 8;
        if (cap > UINT32_MAX) {
            yq_oom(p);
            return -1;
        }
        yq_keyref* grown = realloc(v->v, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_oom(p);
            return -1;
        }
        v->v = grown;
        v->cap = cap;
    }
    v->v[v->n++] = k;
    return 0;
}

/* Returns the function-table index for a name, or NULL. */
static const yq_func_spec* yq_find_function(const char* name, size_t len) {
    for (size_t i = 0; i < yq_function_count; i++) {
        const char* fn = yq_functions[i].name;
        if (strlen(fn) == len && memcmp(fn, name, len) == 0) {
            return &yq_functions[i];
        }
    }
    return NULL;
}

static uint32_t yq_parse_expression(yq_parser* p, int bp);

static void yq_match(yq_parser* p, uint8_t want) {
    if (yq_ctype(p) == want) {
        yq_advance(p);
        return;
    }
    const yq_tok* t = yq_cur(p);
    yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, t->start, "syntax error: expecting %s, got %s",
            yq_tok_name(want), yq_tok_name(t->type));
}

static uint32_t yq_mk_slice(yq_parser* p, uint32_t pos, unsigned flags, const int64_t parts[3]) {
    uint32_t id = yq_node_new(p, YQN_SLICE, pos);
    if (id == UINT32_MAX) {
        return UINT32_MAX;
    }
    yq_node* nd = &p->e->nodes[id];
    nd->flags = (uint8_t)flags;
    nd->i1 = parts[0];
    nd->i2 = parts[1];
    nd->i3 = parts[2];
    return id;
}

static uint32_t yq_parse_slice(yq_parser* p, uint32_t start) {
    int64_t parts[3] = {0, 0, 0};
    unsigned flags = 0;
    int index = 0;
    while (yq_ctype(p) != T_RBRACKET && index < 3) {
        uint8_t ct = yq_ctype(p);
        if (ct == T_COLON) {
            index++;
            if (index == 3) {
                yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                        "syntax error: too many ':' in slice expression");
                return UINT32_MAX;
            }
            yq_advance(p);
        } else if (ct == T_NUMBER) {
            parts[index] = yq_cur(p)->num;
            flags |= 1u << (unsigned)index;
            yq_advance(p);
        } else {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: unexpected %s in slice expression", yq_tok_name(ct));
            return UINT32_MAX;
        }
    }
    yq_match(p, T_RBRACKET);
    if (p->err != YEPTRIS_OK) {
        return UINT32_MAX;
    }
    return yq_mk_slice(p, start, flags, parts);
}

static uint32_t yq_parse_index_expr(yq_parser* p) {
    uint32_t start = yq_cur(p)->start;
    if (yq_ctype(p) == T_COLON || yq_ltype(p, 1) == T_COLON) {
        return yq_parse_slice(p, start);
    }
    if (yq_ctype(p) != T_NUMBER) {
        yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, start, "syntax error: expecting a number, got %s",
                yq_tok_name(yq_ctype(p)));
        return UINT32_MAX;
    }
    int64_t v = yq_cur(p)->num;
    yq_advance(p);
    yq_match(p, T_RBRACKET);
    if (p->err != YEPTRIS_OK) {
        return UINT32_MAX;
    }
    uint32_t id = yq_node_new(p, YQN_INDEX, start);
    if (id != UINT32_MAX) {
        p->e->nodes[id].i1 = v;
    }
    return id;
}

static uint32_t yq_parse_multi_select_list(yq_parser* p, uint32_t start) {
    yq_cvec kids = {0};
    uint32_t result = UINT32_MAX;
    for (;;) {
        uint32_t ex = yq_parse_expression(p, 0);
        if (ex == UINT32_MAX || p->err != YEPTRIS_OK) {
            goto out;
        }
        if (yq_cvec_push(p, &kids, ex) != 0) {
            goto out;
        }
        if (yq_ctype(p) == T_RBRACKET) {
            break;
        }
        if (yq_ctype(p) != T_COMMA) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: expecting ',' or ']', got %s", yq_tok_name(yq_ctype(p)));
            goto out;
        }
        yq_advance(p);
    }
    yq_match(p, T_RBRACKET);
    if (p->err != YEPTRIS_OK) {
        goto out;
    }
    uint32_t id = yq_node_new(p, YQN_MULTI_SELECT_LIST, start);
    if (id == UINT32_MAX) {
        goto out;
    }
    if (yq_kids_set(p, id, kids.v, (uint32_t)kids.n) != 0) {
        goto out;
    }
    result = id;
out:
    free(kids.v);
    return result;
}

static uint32_t yq_parse_multi_select_hash(yq_parser* p, uint32_t start) {
    yq_cvec kids = {0};
    yq_kvec keys = {0};
    uint32_t result = UINT32_MAX;
    for (;;) {
        const yq_tok* kt = yq_cur(p);
        if (kt->type != T_QUOTED_IDENT && kt->type != T_UNQUOTED_IDENT) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, kt->start,
                    "syntax error: expecting an identifier key, got %s", yq_tok_name(kt->type));
            goto out;
        }
        yq_keyref kr = {kt->str_off, kt->str_len};
        yq_advance(p);
        if (yq_ctype(p) != T_COLON) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: expecting ':' after key, got %s", yq_tok_name(yq_ctype(p)));
            goto out;
        }
        yq_advance(p);
        uint32_t ex = yq_parse_expression(p, 0);
        if (ex == UINT32_MAX || p->err != YEPTRIS_OK) {
            goto out;
        }
        if (yq_kvec_push(p, &keys, kr) != 0 || yq_cvec_push(p, &kids, ex) != 0) {
            goto out;
        }
        if (yq_ctype(p) == T_COMMA) {
            yq_advance(p);
        } else if (yq_ctype(p) == T_RBRACE) {
            yq_advance(p);
            break;
        } else if (yq_ctype(p) == T_EOF) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: unclosed multi-select hash");
            goto out;
        }
        /* any other token loops: the next iteration demands an
         * identifier key (the reference parser's loop) */
    }
    yeptris_jmespath* e = p->e;
    if (e->nkeys > UINT32_MAX - (uint32_t)keys.n) {
        yq_oom(p);
        goto out;
    }
    if (e->nkeys + keys.n > e->cap_keys) {
        size_t cap = e->cap_keys ? (size_t)e->cap_keys * 2 : 16;
        while (cap < (size_t)e->nkeys + keys.n) {
            if (cap > UINT32_MAX) {
                yq_oom(p);
                goto out;
            }
            cap *= 2;
        }
        yq_keyref* grown = realloc(e->keys, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_oom(p);
            goto out;
        }
        e->keys = grown;
        e->cap_keys = (uint32_t)cap;
    }
    uint32_t keys_off = e->nkeys;
    memcpy(e->keys + e->nkeys, keys.v, keys.n * sizeof(yq_keyref));
    e->nkeys += (uint32_t)keys.n;
    uint32_t id = yq_node_new(p, YQN_MULTI_SELECT_HASH, start);
    if (id == UINT32_MAX) {
        goto out;
    }
    if (yq_kids_set(p, id, kids.v, (uint32_t)kids.n) != 0) {
        goto out;
    }
    p->e->nodes[id].keys_off = keys_off;
    result = id;
out:
    free(kids.v);
    free(keys.v);
    return result;
}

/* The literal node: validate the JSON text with the strict parser and
 * keep the parsed DOM (owned by the expression). */
static uint32_t yq_parse_literal(yq_parser* p, const yq_tok* t) {
    yeptris_jmespath* e = p->e;
    size_t n = t->str_len;
    char* text = malloc(n + 1);
    if (text == NULL) {
        yq_oom(p);
        return UINT32_MAX;
    }
    if (n != 0) {
        memcpy(text, e->pool + t->str_off, n);
    }
    text[n] = '\0';
    YeptrisStatus pst = YEPTRIS_OK;
    YeptrisDocument doc = yeptris_parse_json(text, n, &pst);
    if (doc == NULL) {
        free(text);
        yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, t->start, "syntax error: invalid JSON literal");
        return UINT32_MAX;
    }
    yep_dom* dd = yep_doc_dom((yeptris_document*)doc);
    if (dd == NULL || dd->dcount == 0) {
        yeptris_document_free(doc);
        free(text);
        if (dd == NULL) {
            yq_oom(p);
        } else {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, t->start,
                    "syntax error: invalid JSON literal");
        }
        return UINT32_MAX;
    }
    if (e->nlits == UINT32_MAX) {
        yeptris_document_free(doc);
        free(text);
        yq_oom(p);
        return UINT32_MAX;
    }
    if (e->nlits == e->cap_lits) {
        size_t cap = e->cap_lits ? (size_t)e->cap_lits * 2 : 4;
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        yq_lit* grown = realloc(e->lits, cap * sizeof(*grown));
        if (grown == NULL) {
            yeptris_document_free(doc);
            free(text);
            yq_oom(p);
            return UINT32_MAX;
        }
        e->lits = grown;
        e->cap_lits = (uint32_t)cap;
    }
    uint32_t id = yq_node_new(p, YQN_LITERAL, t->start);
    if (id == UINT32_MAX) {
        yeptris_document_free(doc);
        free(text);
        return UINT32_MAX;
    }
    uint32_t lit_id = e->nlits++;
    e->lits[lit_id].doc = doc;
    e->lits[lit_id].text = text;
    e->lits[lit_id].dom = dd;
    e->lits[lit_id].root = dd->docs[0];
    e->nodes[id].lit_id = lit_id;
    return id;
}

static uint32_t yq_parse_dot_rhs(yq_parser* p, int bp);
static uint32_t yq_parse_projection_rhs(yq_parser* p, int bp);
static uint32_t yq_led_filter(yq_parser* p, uint32_t left, uint32_t pos);

static uint32_t yq_nud(yq_parser* p, const yq_tok* t) {
    switch (t->type) {
    case T_UNQUOTED_IDENT: {
        uint32_t id = yq_node_new(p, YQN_FIELD, t->start);
        if (id != UINT32_MAX) {
            p->e->nodes[id].str_off = t->str_off;
            p->e->nodes[id].str_len = t->str_len;
        }
        return id;
    }
    case T_QUOTED_IDENT: {
        if (yq_ctype(p) == T_LPAREN) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: quoted identifier not allowed for function names");
            return UINT32_MAX;
        }
        uint32_t id = yq_node_new(p, YQN_FIELD, t->start);
        if (id != UINT32_MAX) {
            p->e->nodes[id].str_off = t->str_off;
            p->e->nodes[id].str_len = t->str_len;
        }
        return id;
    }
    case T_STRING: {
        uint32_t id = yq_node_new(p, YQN_STRING, t->start);
        if (id != UINT32_MAX) {
            p->e->nodes[id].str_off = t->str_off;
            p->e->nodes[id].str_len = t->str_len;
        }
        return id;
    }
    case T_LITERAL:
        return yq_parse_literal(p, t);
    case T_CURRENT:
        return yq_mk_identity(p, t->start);
    case T_STAR: {
        uint32_t left = yq_mk_identity(p, t->start);
        if (left == UINT32_MAX) {
            return UINT32_MAX;
        }
        uint32_t right;
        if (yq_ctype(p) == T_RBRACKET) {
            right = yq_mk_identity(p, t->start);
        } else {
            right = yq_parse_projection_rhs(p, 20);
        }
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_VALUE_PROJECTION, t->start, left, right);
    }
    case T_FILTER: {
        uint32_t left = yq_mk_identity(p, t->start);
        if (left == UINT32_MAX) {
            return UINT32_MAX;
        }
        return yq_led_filter(p, left, t->start);
    }
    case T_LBRACE:
        return yq_parse_multi_select_hash(p, t->start);
    case T_LPAREN: {
        uint32_t ex = yq_parse_expression(p, 0);
        if (ex == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        yq_match(p, T_RPAREN);
        if (p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return ex;
    }
    case T_FLATTEN: {
        uint32_t inner = yq_mk_identity(p, t->start);
        if (inner == UINT32_MAX) {
            return UINT32_MAX;
        }
        uint32_t fl = yq_mk1(p, YQN_FLATTEN, t->start, inner);
        if (fl == UINT32_MAX) {
            return UINT32_MAX;
        }
        uint32_t right = yq_parse_projection_rhs(p, 9);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_PROJECTION, t->start, fl, right);
    }
    case T_NOT: {
        uint32_t ex = yq_parse_expression(p, 45);
        if (ex == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk1(p, YQN_NOT, t->start, ex);
    }
    case T_LBRACKET: {
        uint8_t ct = yq_ctype(p);
        if (ct == T_NUMBER || ct == T_COLON) {
            uint32_t right = yq_parse_index_expr(p);
            if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
                return UINT32_MAX;
            }
            uint32_t ident = yq_mk_identity(p, t->start);
            if (ident == UINT32_MAX) {
                return UINT32_MAX;
            }
            uint32_t iex = yq_mk2(p, YQN_INDEX_EXPR, t->start, ident, right);
            if (iex == UINT32_MAX) {
                return UINT32_MAX;
            }
            if (p->e->nodes[right].kind == YQN_SLICE) {
                uint32_t rhs = yq_parse_projection_rhs(p, 20);
                if (rhs == UINT32_MAX || p->err != YEPTRIS_OK) {
                    return UINT32_MAX;
                }
                return yq_mk2(p, YQN_PROJECTION, t->start, iex, rhs);
            }
            return iex;
        }
        if (ct == T_STAR && yq_ltype(p, 1) == T_RBRACKET) {
            yq_advance(p);
            yq_advance(p);
            uint32_t ident = yq_mk_identity(p, t->start);
            if (ident == UINT32_MAX) {
                return UINT32_MAX;
            }
            uint32_t rhs = yq_parse_projection_rhs(p, 20);
            if (rhs == UINT32_MAX || p->err != YEPTRIS_OK) {
                return UINT32_MAX;
            }
            return yq_mk2(p, YQN_PROJECTION, t->start, ident, rhs);
        }
        return yq_parse_multi_select_list(p, t->start);
    }
    case T_EXPREF: {
        uint32_t ex = yq_parse_expression(p, 0);
        if (ex == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk1(p, YQN_EXPREF, t->start, ex);
    }
    case T_EOF:
        yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, t->start,
                "syntax error: unexpected end of expression");
        return UINT32_MAX;
    default:
        yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, t->start, "syntax error: unexpected %s",
                yq_tok_name(t->type));
        return UINT32_MAX;
    }
}

static uint32_t yq_led_filter(yq_parser* p, uint32_t left, uint32_t pos) {
    uint32_t cond = yq_parse_expression(p, 0);
    if (cond == UINT32_MAX || p->err != YEPTRIS_OK) {
        return UINT32_MAX;
    }
    yq_match(p, T_RBRACKET);
    if (p->err != YEPTRIS_OK) {
        return UINT32_MAX;
    }
    uint32_t right;
    if (yq_ctype(p) == T_FLATTEN) {
        right = yq_mk_identity(p, pos);
    } else {
        right = yq_parse_projection_rhs(p, 21);
    }
    if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
        return UINT32_MAX;
    }
    return yq_mk3(p, YQN_FILTER_PROJECTION, pos, left, right, cond);
}

static uint32_t yq_led(yq_parser* p, uint8_t type, const yq_tok* t, uint32_t left) {
    uint32_t pos = t->start;
    switch (type) {
    case T_DOT: {
        if (yq_ctype(p) != T_STAR) {
            uint32_t right = yq_parse_dot_rhs(p, 40);
            if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
                return UINT32_MAX;
            }
            return yq_mk2(p, YQN_SUBEXPR, pos, left, right);
        }
        yq_advance(p);
        uint32_t right = yq_parse_projection_rhs(p, 40);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_VALUE_PROJECTION, pos, left, right);
    }
    case T_PIPE: {
        uint32_t right = yq_parse_expression(p, 1);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_PIPE, pos, left, right);
    }
    case T_OR: {
        uint32_t right = yq_parse_expression(p, 2);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_OR, pos, left, right);
    }
    case T_AND: {
        uint32_t right = yq_parse_expression(p, 3);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_AND, pos, left, right);
    }
    case T_EQ:
    case T_NE:
    case T_LT:
    case T_LTE:
    case T_GT:
    case T_GTE: {
        uint32_t right = yq_parse_expression(p, 5);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        uint8_t op = YQ_CMP_EQ;
        if (type == T_NE) {
            op = YQ_CMP_NE;
        } else if (type == T_LT) {
            op = YQ_CMP_LT;
        } else if (type == T_LTE) {
            op = YQ_CMP_LTE;
        } else if (type == T_GT) {
            op = YQ_CMP_GT;
        } else if (type == T_GTE) {
            op = YQ_CMP_GTE;
        }
        uint32_t id = yq_mk2(p, YQN_COMPARATOR, pos, left, right);
        if (id != UINT32_MAX) {
            p->e->nodes[id].op = op;
        }
        return id;
    }
    case T_FLATTEN: {
        uint32_t fl = yq_mk1(p, YQN_FLATTEN, pos, left);
        if (fl == UINT32_MAX) {
            return UINT32_MAX;
        }
        uint32_t right = yq_parse_projection_rhs(p, 9);
        if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_PROJECTION, pos, fl, right);
    }
    case T_LBRACKET: {
        uint8_t ct = yq_ctype(p);
        if (ct == T_NUMBER || ct == T_COLON) {
            uint32_t right = yq_parse_index_expr(p);
            if (right == UINT32_MAX || p->err != YEPTRIS_OK) {
                return UINT32_MAX;
            }
            uint32_t iex = yq_mk2(p, YQN_INDEX_EXPR, pos, left, right);
            if (iex == UINT32_MAX) {
                return UINT32_MAX;
            }
            if (p->e->nodes[right].kind == YQN_SLICE) {
                uint32_t rhs = yq_parse_projection_rhs(p, 20);
                if (rhs == UINT32_MAX || p->err != YEPTRIS_OK) {
                    return UINT32_MAX;
                }
                return yq_mk2(p, YQN_PROJECTION, pos, iex, rhs);
            }
            return iex;
        }
        if (ct != T_STAR) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: expecting '*', got %s", yq_tok_name(ct));
            return UINT32_MAX;
        }
        yq_advance(p);
        yq_match(p, T_RBRACKET);
        if (p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        uint32_t rhs = yq_parse_projection_rhs(p, 20);
        if (rhs == UINT32_MAX || p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        return yq_mk2(p, YQN_PROJECTION, pos, left, rhs);
    }
    case T_FILTER:
        return yq_led_filter(p, left, pos);
    case T_LPAREN: {
        if (p->e->nodes[left].kind != YQN_FIELD) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, pos, "syntax error: invalid function name");
            return UINT32_MAX;
        }
        const yq_node* fn = &p->e->nodes[left];
        const char* name = p->e->pool + fn->str_off;
        size_t name_len = fn->str_len;
        uint32_t fn_pos = fn->pos;
        const yq_func_spec* spec = yq_find_function(name, name_len);
        if (spec == NULL) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_UNKNOWN_FUNCTION, fn_pos,
                    "unknown-function: unknown function '%.*s()'", (int)name_len, name);
            return UINT32_MAX;
        }
        yq_cvec args = {0};
        uint32_t result = UINT32_MAX;
        for (;;) {
            if (yq_ctype(p) == T_RPAREN) {
                break;
            }
            uint32_t ex = yq_parse_expression(p, 0);
            if (ex == UINT32_MAX || p->err != YEPTRIS_OK) {
                goto fout;
            }
            if (yq_ctype(p) == T_COMMA) {
                yq_advance(p);
            }
            if (yq_cvec_push(p, &args, ex) != 0) {
                goto fout;
            }
            if (yq_ctype(p) == T_EOF) {
                break;
            }
        }
        if (p->err != YEPTRIS_OK) {
            goto fout;
        }
        yq_match(p, T_RPAREN);
        if (p->err != YEPTRIS_OK) {
            goto fout;
        }
        {
            uint32_t nargs = (uint32_t)args.n;
            if (nargs < spec->min_args || (spec->max_args != 0xFF && nargs > spec->max_args)) {
                if (spec->max_args == 0xFF) {
                    yq_perr(p, YEPTRIS_ERROR_JMESPATH_ARITY, fn_pos,
                            "invalid-arity: function '%.*s' expects at least %u argument(s), got "
                            "%u",
                            (int)name_len, name, (unsigned)spec->min_args, (unsigned)nargs);
                } else if (spec->min_args == spec->max_args) {
                    yq_perr(p, YEPTRIS_ERROR_JMESPATH_ARITY, fn_pos,
                            "invalid-arity: function '%.*s' expects %u argument(s), got %u",
                            (int)name_len, name, (unsigned)spec->min_args, (unsigned)nargs);
                } else {
                    yq_perr(p, YEPTRIS_ERROR_JMESPATH_ARITY, fn_pos,
                            "invalid-arity: function '%.*s' expects %u to %u arguments, got %u",
                            (int)name_len, name, (unsigned)spec->min_args, (unsigned)spec->max_args,
                            (unsigned)nargs);
                }
                goto fout;
            }
        }
        {
            uint32_t id = yq_node_new(p, YQN_FUNCTION, fn_pos);
            if (id == UINT32_MAX) {
                goto fout;
            }
            if (yq_kids_set(p, id, args.v, (uint32_t)args.n) != 0) {
                goto fout;
            }
            p->e->nodes[id].op = spec->id;
            result = id;
        }
    fout:
        free(args.v);
        return result;
    }
    default:
        yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, pos, "syntax error: unexpected %s",
                yq_tok_name(type));
        return UINT32_MAX;
    }
}

static uint32_t yq_parse_dot_rhs(yq_parser* p, int bp) {
    uint8_t ct = yq_ctype(p);
    if (ct == T_QUOTED_IDENT || ct == T_UNQUOTED_IDENT || ct == T_STAR) {
        return yq_parse_expression(p, bp);
    }
    if (ct == T_LBRACKET) {
        uint32_t pos = yq_cur(p)->start;
        yq_advance(p);
        return yq_parse_multi_select_list(p, pos);
    }
    if (ct == T_LBRACE) {
        uint32_t pos = yq_cur(p)->start;
        yq_advance(p);
        return yq_parse_multi_select_hash(p, pos);
    }
    yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
            "syntax error: expecting an identifier, multi-select list/hash, or '*', got %s",
            yq_tok_name(ct));
    return UINT32_MAX;
}

static uint32_t yq_parse_projection_rhs(yq_parser* p, int bp) {
    uint8_t ct = yq_ctype(p);
    if (yq_bp(ct) < 10) {
        return yq_mk_identity(p, yq_cur(p)->start);
    }
    if (ct == T_LBRACKET || ct == T_FILTER) {
        return yq_parse_expression(p, bp);
    }
    if (ct == T_DOT) {
        yq_advance(p);
        return yq_parse_dot_rhs(p, bp);
    }
    yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
            "syntax error: unexpected %s in projection", yq_tok_name(ct));
    return UINT32_MAX;
}

static uint32_t yq_parse_expression(yq_parser* p, int bp) {
    if (p->err != YEPTRIS_OK) {
        return UINT32_MAX;
    }
    if (p->depth >= YQ_MAX_DEPTH) {
        yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                "syntax error: expression nesting exceeds the limit");
        return UINT32_MAX;
    }
    p->depth++;
    yq_tok t = *yq_cur(p);
    yq_advance(p);
    uint32_t left = yq_nud(p, &t);
    while (left != UINT32_MAX && p->err == YEPTRIS_OK) {
        uint8_t ct = yq_ctype(p);
        if (bp >= yq_bp(ct)) {
            break;
        }
        if (!yq_has_led(ct)) {
            yq_perr(p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(p)->start,
                    "syntax error: unexpected %s", yq_tok_name(ct));
            left = UINT32_MAX;
            break;
        }
        yq_tok lt = *yq_cur(p);
        yq_advance(p);
        left = yq_led(p, ct, &lt, left);
    }
    p->depth--;
    return left;
}

/* ---- entry points ------------------------------------------------------ */

yeptris_jmespath* yq_compile(const char* expr, size_t len, YeptrisStatus* st) {
    yeptris_jmespath* e = calloc(1, sizeof(*e));
    if (e == NULL) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    if (len == 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 1, 1, 0, "syntax error: empty expression");
        if (st != NULL) {
            *st = YEPTRIS_ERROR_JMESPATH_SYNTAX;
        }
        yq_expr_destroy(e);
        return NULL;
    }
    yq_parser p;
    memset(&p, 0, sizeof(p));
    p.e = e;
    p.len = (uint32_t)len;
    p.err = YEPTRIS_OK;
    uint32_t ok = 0;
    if (yq_lex(&p, expr) != 0) {
        goto failed;
    }
    uint32_t root = yq_parse_expression(&p, 0);
    if (root != UINT32_MAX && p.err == YEPTRIS_OK && yq_ctype(&p) != T_EOF) {
        yq_perr(&p, YEPTRIS_ERROR_JMESPATH_SYNTAX, yq_cur(&p)->start, "syntax error: unexpected %s",
                yq_tok_name(yq_ctype(&p)));
    }
    if (root == UINT32_MAX || p.err != YEPTRIS_OK) {
        goto failed;
    }
    e->root = root;
    ok = 1;
failed:
    free(p.toks);
    if (!ok) {
        YeptrisStatus est = p.err == YEPTRIS_OK ? YEPTRIS_ERROR_INTERNAL : p.err;
        uint32_t col = p.epos + 1;
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 1, col, p.epos, "%s",
                      p.emsg[0] ? p.emsg : "syntax error");
        if (st != NULL) {
            *st = est;
        }
        yq_expr_destroy(e);
        return NULL;
    }
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    return e;
}

YEPTRIS_API yeptris_jmespath* yeptris_jmespath_compile(const char* expr, size_t len,
                                                       YeptrisStatus* st) {
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    if (expr == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 1, 1, 0,
                      "invalid argument: NULL expression");
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    if (len > (size_t)UINT32_MAX) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 1, 1, 0,
                      "invalid argument: expression is too long");
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    return yq_compile(expr, len, st);
}

void yq_expr_destroy(yeptris_jmespath* e) {
    if (e == NULL) {
        return;
    }
    for (uint32_t i = 0; i < e->nlits; i++) {
        if (e->lits[i].doc != NULL) {
            yeptris_document_free(e->lits[i].doc);
        }
        free(e->lits[i].text);
    }
    free(e->lits);
    free(e->pool);
    free(e->nodes);
    free(e->kids);
    free(e->keys);
    free(e);
}

YEPTRIS_API void yeptris_jmespath_free(yeptris_jmespath* expr) {
    yq_expr_destroy(expr);
}
