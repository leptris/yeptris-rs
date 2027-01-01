/* parse.c — CDDL text -> retained AST (#2018).
 *
 * The grammar is RFC 8610 Appendix B as updated by RFC 9682 (string
 * literal escapes, empty-model tolerance is NOT taken: we require a
 * root rule). The pipeline: one tokenizing pass over the UTF-8 source
 * (literals decode into the schema arena), then a recursive-descent
 * parse into the AST shared with validate.c, then a reference post-pass
 * (every named reference must resolve to a rule, a prelude name, a
 * generic parameter, or an implicitly-empty $ / $$ socket).
 *
 * Everything is owned by the schema handle: the source copy, the AST
 * arena (chunked bump allocation), and the rule list. Compiled schemas
 * are immutable afterwards (the thread law: read-only sharing safe).
 *
 * Errors carry the 1-based line/column and offset of the offending
 * token on yeptris_last_error(): YEPTRIS_ERROR_PARSE for syntax, a
 * documented omission, or an unresolvable name; YEPTRIS_ERROR_MEMORY
 * on allocation failure. */
#include "cddl.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/cddl.h>

#include "../common/error.h"
#include "../encoding/encoding.h"

/* ---- prelude names (RFC 8610 Appendix D): the one name table --------- */

static const struct {
    const char* name;
    cddl_prelude code;
} cddl_prelude_names[] = {
    {"any", CP_ANY},
    {"uint", CP_UINT},
    {"nint", CP_NINT},
    {"int", CP_INT},
    {"bstr", CP_BSTR},
    {"bytes", CP_BSTR},
    {"tstr", CP_TSTR},
    {"text", CP_TSTR},
    {"number", CP_NUMBER},
    {"float16", CP_FLOAT16},
    {"float32", CP_FLOAT32},
    {"float64", CP_FLOAT64},
    {"float16-32", CP_FLOAT16_32},
    {"float32-64", CP_FLOAT32_64},
    {"float", CP_FLOAT},
    {"false", CP_FALSE},
    {"true", CP_TRUE},
    {"bool", CP_BOOL},
    {"nil", CP_NIL},
    {"null", CP_NULL},
    {"undefined", CP_UNDEFINED},
    {"integer", CP_INTEGER},
    {"unsigned", CP_UNSIGNED},
    {"negative", CP_NEGATIVE},
    {"biguint", CP_BIGUINT},
    {"bignint", CP_BIGNINT},
    {"bigint", CP_BIGINT},
    {"tdate", CP_TDATE},
    {"time", CP_TIME},
    {"decfrac", CP_DECFRAC},
    {"bigfloat", CP_BIGFLOAT},
    {"eb64url", CP_EB64URL},
    {"eb64legacy", CP_EB64LEGACY},
    {"eb16", CP_EB16},
    {"encoded-cbor", CP_ENCODED_CBOR},
    {"uri", CP_URI},
    {"b64url", CP_B64URL},
    {"b64legacy", CP_B64LEGACY},
    {"regexp", CP_REGEXP_TAG},
    {"mime-message", CP_MIME_MESSAGE},
    {"cbor-any", CP_CBOR_ANY},
    {"simple", CP_SIMPLE},
};

cddl_prelude cddl_prelude_lookup(const char* p, uint32_t n) {
    for (size_t k = 0; k < sizeof(cddl_prelude_names) / sizeof(cddl_prelude_names[0]); k++) {
        const char* nm = cddl_prelude_names[k].name;
        size_t nl = strlen(nm);
        if (nl == (size_t)n && memcmp(nm, p, n) == 0) {
            return cddl_prelude_names[k].code;
        }
    }
    return CP_NONE;
}

/* ---- the arena ------------------------------------------------------- */

typedef struct cddl_chunk {
    struct cddl_chunk* next;
    uint64_t pad;
} cddl_chunk;

#define CDDL_CHUNK_BYTES 16384u

void* cddl_alloc(yeptris_cddl* s, size_t n) {
    n = (n + 7u) & ~(size_t)7u;
    if (n == 0) {
        n = 8;
    }
    if (s->chunks == NULL || s->chunk_off + n > s->chunk_cap) {
        size_t cap = CDDL_CHUNK_BYTES;
        if (cap < n) {
            cap = n;
        }
        cddl_chunk* c = (cddl_chunk*)malloc(sizeof(cddl_chunk) + cap);
        if (c == NULL) {
            return NULL;
        }
        c->next = (cddl_chunk*)s->chunks;
        s->chunks = c;
        s->chunk_off = 0;
        s->chunk_cap = cap;
    }
    char* base = (char*)((cddl_chunk*)s->chunks + 1);
    void* p = base + s->chunk_off;
    s->chunk_off += n;
    memset(p, 0, n);
    return p;
}

const cddl_rule* cddl_rule_find(const yeptris_cddl* s, const char* p, uint32_t n) {
    for (const cddl_rule* r = s->rules; r != NULL; r = r->next) {
        if (r->name.n == n && memcmp(r->name.p, p, n) == 0) {
            return r;
        }
    }
    return NULL;
}

/* ---- tokens ---------------------------------------------------------- */

typedef enum {
    TK_EOF = 0,
    TK_IDENT,
    TK_UINT,
    TK_NINT,
    TK_FLOAT,
    TK_TEXT,
    TK_BYTES,
    TK_EQ,
    TK_SLASH_EQ,
    TK_SLASH_SLASH_EQ,
    TK_SLASH,
    TK_SLASH_SLASH,
    TK_COLON,
    TK_ARROW,
    TK_CARET,
    TK_COMMA,
    TK_LPAREN,
    TK_RPAREN,
    TK_LBRACKET,
    TK_RBRACKET,
    TK_LBRACE,
    TK_RBRACE,
    TK_LT,
    TK_GT,
    TK_TILDE,
    TK_AMP,
    TK_HASH,
    TK_QUESTION,
    TK_STAR,
    TK_PLUS,
    TK_DOTDOT,
    TK_DOTDOTDOT,
    TK_CTL
} tok_kind;

typedef struct {
    tok_kind kind;
    uint32_t off, len;
    uint64_t uval; /* UINT value; NINT argument (value = -1-uval); HASH major type */
    double fval;
    const char* str; /* TEXT/BYTES decoded bytes; IDENT/CTL name in src */
    uint32_t slen;
    uint8_t has_mt; /* HASH: major type digit present */
    uint8_t has_ai; /* HASH: head-number present */
    uint64_t ai;
} cddl_tok;

typedef struct {
    yeptris_cddl* s;
    cddl_tok* toks;
    size_t ntoks, tcap;
    size_t pos;
    int failed;
    int spec; /* >0: a speculative parse attempt; failures stay quiet */
    char msg[192];
    uint32_t err_off;
    cddl_rule* cur_rule;
    cddl_rule* rules_tail;
    int oom;
} cddl_parser;

/* cddl_ref records a named reference for the compile-time resolution pass. */
typedef struct cddl_ref {
    cddl_str name;
    cddl_rule* in_rule;
    uint32_t n_args;
    uint32_t off;
    struct cddl_ref* next;
} cddl_ref;

typedef struct {
    cddl_ref* head;
    cddl_ref* tail;
} cddl_refs;

static int lex_ealpha(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '@' || c == '_' || c == '$';
}

static int lex_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static int lex_hex(unsigned char c) {
    return lex_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static int lex_hexval(unsigned char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return c - 'A' + 10;
}

static void lex_fail(cddl_parser* p, uint32_t off, const char* fmt, ...) {
    if (!p->failed) {
        p->failed = 1;
        p->err_off = off;
        if (p->spec == 0) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(p->msg, sizeof(p->msg), fmt, ap);
            va_end(ap);
        }
    }
}

static cddl_tok* tok_push(cddl_parser* p) {
    if (p->ntoks >= p->tcap) {
        size_t cap = p->tcap ? p->tcap * 2 : 128;
        cddl_tok* nt = (cddl_tok*)realloc(p->toks, cap * sizeof(*nt));
        if (nt == NULL) {
            p->oom = 1;
            p->failed = 1;
            return NULL;
        }
        p->toks = nt;
        p->tcap = cap;
    }
    cddl_tok* t = &p->toks[p->ntoks++];
    memset(t, 0, sizeof(*t));
    return t;
}

/* UTF-8 encode one scalar into out (4 bytes max); returns the count. */
static uint32_t utf8_put(char* out, uint32_t cp) {
    if (cp < 0x80u) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800u) {
        out[0] = (char)(0xC0u | (cp >> 6));
        out[1] = (char)(0x80u | (cp & 0x3Fu));
        return 2;
    }
    if (cp < 0x10000u) {
        out[0] = (char)(0xE0u | (cp >> 12));
        out[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        out[2] = (char)(0x80u | (cp & 0x3Fu));
        return 3;
    }
    out[0] = (char)(0xF0u | (cp >> 18));
    out[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
    out[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
    out[3] = (char)(0x80u | (cp & 0x3Fu));
    return 4;
}

static int hex4(const char* s, uint32_t n, uint32_t* out) {
    if (n < 4) {
        return 0;
    }
    uint32_t v = 0;
    for (int k = 0; k < 4; k++) {
        if (!lex_hex((unsigned char)s[k])) {
            return 0;
        }
        v = (v << 4) | (uint32_t)lex_hexval((unsigned char)s[k]);
    }
    *out = v;
    return 1;
}

/* Decodes a quoted string literal body: quote is '"' or '\''. Escapes
 * follow JSON (RFC 8259 section 7) plus RFC 9682's \u{HEX}; an unknown
 * escape keeps its character (the RFC 8610 SESC leniency). The decoded
 * bytes land in the arena. */
static int lex_quoted(cddl_parser* p, size_t* ip, char quote, const char** outp, uint32_t* outn) {
    const char* src = p->s->src;
    size_t n = p->s->src_len;
    size_t i = *ip + 1;
    size_t raw_start = i;
    /* pass 1: find the closing quote */
    size_t j = i;
    while (j < n) {
        unsigned char c = (unsigned char)src[j];
        if (c == '\\') {
            j += (j + 1 < n) ? 2 : 1;
            continue;
        }
        if (c == (unsigned char)quote) {
            break;
        }
        if (c < 0x20u && !(quote == '\'' && (c == '\n' || c == '\r' || c == '\t'))) {
            lex_fail(p, (uint32_t)j, "raw control character inside string literal");
            return 0;
        }
        j++;
    }
    if (j >= n) {
        lex_fail(p, (uint32_t)raw_start, "unterminated string literal");
        return 0;
    }
    char* out = (char*)cddl_alloc(p->s, (j - raw_start) + 1);
    if (out == NULL) {
        p->oom = 1;
        p->failed = 1;
        return 0;
    }
    uint32_t on = 0;
    size_t k = raw_start;
    while (k < j) {
        unsigned char c = (unsigned char)src[k];
        if (c != '\\') {
            out[on++] = (char)c;
            k++;
            continue;
        }
        if (k + 1 >= j) {
            lex_fail(p, (uint32_t)k, "dangling backslash in string literal");
            return 0;
        }
        unsigned char e = (unsigned char)src[k + 1];
        k += 2;
        switch (e) {
        case '"':
        case '\'':
        case '\\':
        case '/':
            out[on++] = (char)e;
            break;
        case 'b':
            out[on++] = '\b';
            break;
        case 'f':
            out[on++] = '\f';
            break;
        case 'n':
            out[on++] = '\n';
            break;
        case 'r':
            out[on++] = '\r';
            break;
        case 't':
            out[on++] = '\t';
            break;
        case 'u': {
            uint32_t cp = 0;
            if (k < j && src[k] == '{') {
                size_t h = k + 1;
                uint32_t v = 0;
                int digits = 0;
                while (h < j && lex_hex((unsigned char)src[h])) {
                    v = (v << 4) | (uint32_t)lex_hexval((unsigned char)src[h]);
                    if (v > 0x10FFFFu) {
                        lex_fail(p, (uint32_t)k, "unicode escape out of range");
                        return 0;
                    }
                    h++;
                    digits++;
                }
                if (digits == 0 || h >= j || src[h] != '}') {
                    lex_fail(p, (uint32_t)k, "malformed \\u{...} escape");
                    return 0;
                }
                cp = v;
                k = h + 1;
            } else {
                if (k + 4 > j || !hex4(src + k, (uint32_t)(j - k), &cp)) {
                    lex_fail(p, (uint32_t)k, "malformed \\u escape");
                    return 0;
                }
                k += 4;
                if (cp >= 0xD800u && cp <= 0xDBFFu) { /* surrogate pair */
                    uint32_t lo = 0;
                    if (k + 6 <= j && src[k] == '\\' && src[k + 1] == 'u' &&
                        hex4(src + k + 2, (uint32_t)(j - k - 2), &lo) && lo >= 0xDC00u &&
                        lo <= 0xDFFFu) {
                        cp = 0x10000u + ((cp - 0xD800u) << 10) + (lo - 0xDC00u);
                        k += 6;
                    } else {
                        lex_fail(p, (uint32_t)k, "unpaired high surrogate in \\u escape");
                        return 0;
                    }
                } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
                    lex_fail(p, (uint32_t)k, "unpaired low surrogate in \\u escape");
                    return 0;
                }
            }
            if (cp >= 0xD800u && cp <= 0xDFFFu) {
                lex_fail(p, (uint32_t)k, "surrogate code point in \\u escape");
                return 0;
            }
            on += utf8_put(out + on, cp);
            break;
        }
        default:
            out[on++] = (char)e; /* lenient: the escaped character itself */
            break;
        }
    }
    if (!yep_utf8_validate((const unsigned char*)out, on, NULL)) {
        lex_fail(p, (uint32_t)raw_start, "ill-formed UTF-8 in string literal");
        return 0;
    }
    *outn = on;
    *outp = out;
    *ip = j + 1;
    return 1;
}

/* h'...' / b64'...' / '...' byte strings. `qual` is 0 (plain), 1 (h), 2 (b64). */
static int lex_bytes(cddl_parser* p, size_t* ip, int qual, const char** outp, uint32_t* outn) {
    const char* src = p->s->src;
    size_t n = p->s->src_len;
    size_t start = *ip;
    size_t j = start;
    while (j < n && src[j] != '\'') {
        if (qual == 0 && src[j] == '\\') {
            j += (j + 1 < n) ? 2 : 1;
            continue;
        }
        j++;
    }
    if (j >= n) {
        lex_fail(p, (uint32_t)start, "unterminated byte string literal");
        return 0;
    }
    if (qual == 0) {
        /* plain '...': text-style decoding with the single-quote delimiter */
        size_t text_start = start - 1; /* at the opening quote */
        const char* body = NULL;
        uint32_t body_n = 0;
        if (!lex_quoted(p, &text_start, '\'', &body, &body_n)) {
            return 0;
        }
        *ip = text_start;
        *outp = body;
        *outn = body_n;
        return 1;
    }
    size_t raw_len = j - start;
    char* out = (char*)cddl_alloc(p->s, raw_len + 1);
    if (out == NULL) {
        p->oom = 1;
        p->failed = 1;
        return 0;
    }
    if (qual == 1) { /* hex: whitespace and comments ignored */
        uint32_t on = 0;
        int hi = -1;
        for (size_t k = start; k < j; k++) {
            unsigned char c = (unsigned char)src[k];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                continue;
            }
            if (c == ';') {
                while (k < j && src[k] != '\n') {
                    k++;
                }
                continue;
            }
            if (!lex_hex(c)) {
                lex_fail(p, (uint32_t)k, "non-hex digit in h'...' byte string");
                return 0;
            }
            int v = lex_hexval(c);
            if (hi < 0) {
                hi = v;
            } else {
                out[on++] = (char)((hi << 4) | v);
                hi = -1;
            }
        }
        if (hi >= 0) {
            lex_fail(p, (uint32_t)start, "odd number of hex digits in h'...' byte string");
            return 0;
        }
        *outn = on;
        *outp = out;
        *ip = j + 1;
        return 1;
    }
    /* b64 / b64url: collect alphabet values, ignore whitespace/comments/padding */
    size_t vals_cap = raw_len + 1;
    unsigned char* vals = (unsigned char*)malloc(vals_cap);
    if (vals == NULL) {
        p->oom = 1;
        p->failed = 1;
        return 0;
    }
    size_t nv = 0;
    int pad = 0;
    for (size_t k = start; k < j; k++) {
        unsigned char c = (unsigned char)src[k];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        if (c == ';') {
            while (k < j && src[k] != '\n') {
                k++;
            }
            continue;
        }
        if (c == '=') {
            pad = 1;
            continue;
        }
        if (pad) {
            lex_fail(p, (uint32_t)k, "base64 data after padding");
            free(vals);
            return 0;
        }
        int v = -1;
        if (c >= 'A' && c <= 'Z') {
            v = c - 'A';
        } else if (c >= 'a' && c <= 'z') {
            v = c - 'a' + 26;
        } else if (c >= '0' && c <= '9') {
            v = c - '0' + 52;
        } else if (c == '+' || c == '-') {
            v = 62;
        } else if (c == '/' || c == '_') {
            v = 63;
        }
        if (v < 0) {
            lex_fail(p, (uint32_t)k, "invalid character in b64'...' byte string");
            free(vals);
            return 0;
        }
        vals[nv++] = (unsigned char)v;
    }
    if (nv % 4 == 1) {
        lex_fail(p, (uint32_t)start, "truncated base64 byte string");
        free(vals);
        return 0;
    }
    uint32_t on = 0;
    size_t k = 0;
    while (k + 4 <= nv) {
        uint32_t w = ((uint32_t)vals[k] << 18) | ((uint32_t)vals[k + 1] << 12) |
                     ((uint32_t)vals[k + 2] << 6) | vals[k + 3];
        out[on++] = (char)(w >> 16);
        out[on++] = (char)((w >> 8) & 0xFF);
        out[on++] = (char)(w & 0xFF);
        k += 4;
    }
    if (nv - k == 2) {
        uint32_t w = ((uint32_t)vals[k] << 18) | ((uint32_t)vals[k + 1] << 12);
        out[on++] = (char)(w >> 16);
    } else if (nv - k == 3) {
        uint32_t w = ((uint32_t)vals[k] << 18) | ((uint32_t)vals[k + 1] << 12) |
                     ((uint32_t)vals[k + 2] << 6);
        out[on++] = (char)(w >> 16);
        out[on++] = (char)((w >> 8) & 0xFF);
    }
    free(vals);
    *outn = on;
    *outp = out;
    *ip = j + 1;
    return 1;
}

/* Number lexer. Advances *ip past the literal and emits TK_UINT /
 * TK_NINT / TK_FLOAT. */
static int lex_number(cddl_parser* p, size_t* ip) {
    const char* src = p->s->src;
    size_t n = p->s->src_len;
    size_t start = *ip;
    size_t i = start;
    int neg = 0;
    if (src[i] == '-') {
        neg = 1;
        i++;
        if (i >= n || !lex_digit((unsigned char)src[i])) {
            lex_fail(p, (uint32_t)start, "stray '-' (not a number or identifier)");
            return 0;
        }
    }
    /* hex and binary integers (and hex floats) */
    if (src[i] == '0' && i + 1 < n && (src[i + 1] == 'x' || src[i + 1] == 'X')) {
        i += 2;
        size_t h0 = i;
        while (i < n && lex_hex((unsigned char)src[i])) {
            i++;
        }
        if (i == h0) {
            lex_fail(p, (uint32_t)start, "empty hex literal");
            return 0;
        }
        int is_float = 0;
        if (i < n && src[i] == '.' && i + 1 < n && lex_hex((unsigned char)src[i + 1])) {
            is_float = 1;
            i++;
            size_t f0 = i;
            while (i < n && lex_hex((unsigned char)src[i])) {
                i++;
            }
            if (i == f0) {
                lex_fail(p, (uint32_t)start, "empty hex fraction");
                return 0;
            }
        }
        if (i < n && (src[i] == 'p' || src[i] == 'P')) {
            is_float = 1;
            i++;
            if (i < n && (src[i] == '+' || src[i] == '-')) {
                i++;
            }
            size_t e0 = i;
            while (i < n && lex_digit((unsigned char)src[i])) {
                i++;
            }
            if (i == e0) {
                lex_fail(p, (uint32_t)start, "empty hex exponent");
                return 0;
            }
        } else if (is_float) {
            lex_fail(p, (uint32_t)start, "hex float requires a p exponent");
            return 0;
        }
        cddl_tok* t = tok_push(p);
        if (t == NULL) {
            return 0;
        }
        t->off = (uint32_t)start;
        t->len = (uint32_t)(i - start);
        if (is_float) {
            char buf[160];
            size_t m = i - start;
            if (m >= sizeof(buf)) {
                lex_fail(p, (uint32_t)start, "number literal too long");
                return 0;
            }
            memcpy(buf, src + start, m);
            buf[m] = '\0';
            char* end = NULL;
            double dv = strtod(buf, &end);
            if (end != buf + m) {
                lex_fail(p, (uint32_t)start, "malformed hex float");
                return 0;
            }
            t->kind = TK_FLOAT;
            t->fval = dv;
            *ip = i;
            return 1;
        }
        /* hex integer: accumulate digits only (the 0x prefix is skipped) */
        uint64_t v = 0;
        for (size_t k = start + (neg ? 3 : 2); k < i; k++) {
            unsigned d = (unsigned)lex_hexval((unsigned char)src[k]);
            if (v > (UINT64_MAX >> 4)) {
                lex_fail(p, (uint32_t)start, "integer literal out of range");
                return 0;
            }
            v = (v << 4) | d;
        }
        if (neg) {
            if (v == 0) {
                t->kind = TK_UINT;
                t->uval = 0;
            } else {
                t->kind = TK_NINT;
                t->uval = v - 1;
            }
        } else {
            t->kind = TK_UINT;
            t->uval = v;
        }
        *ip = i;
        return 1;
    }
    if (src[i] == '0' && i + 1 < n && (src[i + 1] == 'b' || src[i + 1] == 'B')) {
        i += 2;
        size_t b0 = i;
        uint64_t v = 0;
        while (i < n && (src[i] == '0' || src[i] == '1')) {
            if (v > (UINT64_MAX >> 1)) {
                lex_fail(p, (uint32_t)start, "integer literal out of range");
                return 0;
            }
            v = (v << 1) | (uint64_t)(src[i] - '0');
            i++;
        }
        if (i == b0) {
            lex_fail(p, (uint32_t)start, "empty binary literal");
            return 0;
        }
        cddl_tok* t = tok_push(p);
        if (t == NULL) {
            return 0;
        }
        t->off = (uint32_t)start;
        t->len = (uint32_t)(i - start);
        if (neg) {
            if (v == 0) {
                t->kind = TK_UINT;
                t->uval = 0;
            } else {
                t->kind = TK_NINT;
                t->uval = v - 1;
            }
        } else {
            t->kind = TK_UINT;
            t->uval = v;
        }
        *ip = i;
        return 1;
    }
    /* decimal */
    size_t d0 = i;
    while (i < n && lex_digit((unsigned char)src[i])) {
        i++;
    }
    if (i - d0 > 1 && src[d0] == '0') {
        lex_fail(p, (uint32_t)start, "leading zero in integer literal");
        return 0;
    }
    int is_float = 0;
    if (i < n && src[i] == '.' && i + 1 < n && lex_digit((unsigned char)src[i + 1])) {
        is_float = 1;
        i++;
        while (i < n && lex_digit((unsigned char)src[i])) {
            i++;
        }
    }
    if (i < n && (src[i] == 'e' || src[i] == 'E')) {
        size_t save = i;
        size_t j = i + 1;
        if (j < n && (src[j] == '+' || src[j] == '-')) {
            j++;
        }
        if (j < n && lex_digit((unsigned char)src[j])) {
            is_float = 1;
            i = j;
            while (i < n && lex_digit((unsigned char)src[i])) {
                i++;
            }
        } else {
            i = save;
        }
    }
    cddl_tok* t = tok_push(p);
    if (t == NULL) {
        return 0;
    }
    t->off = (uint32_t)start;
    t->len = (uint32_t)(i - start);
    if (is_float) {
        char buf[160];
        size_t m = i - start;
        if (m >= sizeof(buf)) {
            lex_fail(p, (uint32_t)start, "number literal too long");
            return 0;
        }
        memcpy(buf, src + start, m);
        buf[m] = '\0';
        char* end = NULL;
        double dv = strtod(buf, &end);
        if (end != buf + m) {
            lex_fail(p, (uint32_t)start, "malformed floating-point literal");
            return 0;
        }
        t->kind = TK_FLOAT;
        t->fval = dv;
        *ip = i;
        return 1;
    }
    /* integer: magnitude with the one 2^64 negative-literal case */
    size_t ds = d0;
    int overflow = 0;
    uint64_t v = 0;
    for (size_t k = ds; k < i; k++) {
        unsigned d = (unsigned)(src[k] - '0');
        if (v > (UINT64_MAX - d) / 10u) {
            overflow = 1;
            break;
        }
        v = v * 10u + d;
    }
    if (overflow) {
        /* only "-18446744073709551616" (2^64) is representable: arg UINT64_MAX */
        int two64 = 0;
        if (neg && i - ds == 20 && memcmp(src + ds, "18446744073709551616", 20) == 0) {
            two64 = 1;
        }
        if (!two64) {
            lex_fail(p, (uint32_t)start, "integer literal out of range");
            return 0;
        }
        t->kind = TK_NINT;
        t->uval = UINT64_MAX;
        *ip = i;
        return 1;
    }
    if (neg) {
        if (v == 0) {
            t->kind = TK_UINT;
            t->uval = 0;
        } else {
            t->kind = TK_NINT;
            t->uval = v - 1;
        }
    } else {
        t->kind = TK_UINT;
        t->uval = v;
    }
    *ip = i;
    return 1;
}

static int tokenize(cddl_parser* p) {
    const char* src = p->s->src;
    size_t n = p->s->src_len;
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            i++;
            continue;
        }
        if (c == ';') {
            while (i < n && src[i] != '\n') {
                i++;
            }
            continue;
        }
        if (c == '"' || c == '\'') {
            const char* body = NULL;
            uint32_t bn = 0;
            size_t before = i;
            if (c == '"') {
                if (!lex_quoted(p, &i, '"', &body, &bn)) {
                    return 0;
                }
            } else {
                size_t qi = i + 1; /* the byte-string scanner starts after the quote */
                if (!lex_bytes(p, &qi, 0, &body, &bn)) {
                    return 0;
                }
                i = qi;
            }
            cddl_tok* t = tok_push(p);
            if (t == NULL) {
                return 0;
            }
            t->kind = c == '"' ? TK_TEXT : TK_BYTES;
            t->off = (uint32_t)before;
            t->len = (uint32_t)(i - before);
            t->str = body;
            t->slen = bn;
            continue;
        }
        if (lex_ealpha(c)) {
            size_t start = i;
            i++;
            for (;;) {
                if (i < n &&
                    (lex_ealpha((unsigned char)src[i]) || lex_digit((unsigned char)src[i]))) {
                    i++;
                } else if (i + 1 < n && (src[i] == '-' || src[i] == '.') &&
                           (lex_ealpha((unsigned char)src[i + 1]) ||
                            lex_digit((unsigned char)src[i + 1]))) {
                    i += 2;
                } else {
                    break;
                }
            }
            size_t idlen = i - start;
            /* h'...' and b64'...' byte-string qualifiers */
            if (i < n && src[i] == '\'' &&
                ((idlen == 1 && src[start] == 'h') ||
                 (idlen == 3 && memcmp(src + start, "b64", 3) == 0))) {
                int qual = idlen == 1 ? 1 : 2;
                size_t qi = i + 1;
                const char* body = NULL;
                uint32_t bn = 0;
                if (!lex_bytes(p, &qi, qual, &body, &bn)) {
                    return 0;
                }
                cddl_tok* t = tok_push(p);
                if (t == NULL) {
                    return 0;
                }
                t->kind = TK_BYTES;
                t->off = (uint32_t)start;
                t->len = (uint32_t)(qi - start);
                t->str = body;
                t->slen = bn;
                i = qi;
                continue;
            }
            cddl_tok* t = tok_push(p);
            if (t == NULL) {
                return 0;
            }
            t->kind = TK_IDENT;
            t->off = (uint32_t)start;
            t->len = (uint32_t)idlen;
            t->str = src + start;
            t->slen = (uint32_t)idlen;
            continue;
        }
        if (lex_digit(c) || c == '-') {
            size_t before = i;
            if (!lex_number(p, &i)) {
                return 0;
            }
            if (p->ntoks > 0) {
                p->toks[p->ntoks - 1].off = (uint32_t)before;
                p->toks[p->ntoks - 1].len = (uint32_t)(i - before);
            }
            continue;
        }
        if (c == '#') {
            size_t start = i;
            size_t j = i + 1;
            uint8_t has_mt = 0, has_ai = 0;
            uint64_t mt = 0, ai = 0;
            if (j < n && lex_digit((unsigned char)src[j])) {
                has_mt = 1;
                while (j < n && lex_digit((unsigned char)src[j])) {
                    mt = mt * 10u + (uint64_t)(src[j] - '0');
                    if (mt > 9) {
                        lex_fail(p, (uint32_t)start, "major type out of range");
                        return 0;
                    }
                    j++;
                }
                if (j + 1 < n && src[j] == '.' && lex_digit((unsigned char)src[j + 1])) {
                    has_ai = 1;
                    j++;
                    while (j < n && lex_digit((unsigned char)src[j])) {
                        ai = ai * 10u + (uint64_t)(src[j] - '0');
                        if (ai > 0x7FFFFFFFull) {
                            lex_fail(p, (uint32_t)start, "head number out of range");
                            return 0;
                        }
                        j++;
                    }
                }
            }
            cddl_tok* t = tok_push(p);
            if (t == NULL) {
                return 0;
            }
            t->kind = TK_HASH;
            t->off = (uint32_t)start;
            t->len = (uint32_t)(j - start);
            t->has_mt = has_mt;
            t->has_ai = has_ai;
            t->uval = mt;
            t->ai = ai;
            i = j;
            continue;
        }
        if (c == '.') {
            if (i + 2 < n && src[i + 1] == '.' && src[i + 2] == '.') {
                cddl_tok* t = tok_push(p);
                if (t == NULL) {
                    return 0;
                }
                t->kind = TK_DOTDOTDOT;
                t->off = (uint32_t)i;
                t->len = 3;
                i += 3;
                continue;
            }
            if (i + 1 < n && src[i + 1] == '.') {
                cddl_tok* t = tok_push(p);
                if (t == NULL) {
                    return 0;
                }
                t->kind = TK_DOTDOT;
                t->off = (uint32_t)i;
                t->len = 2;
                i += 2;
                continue;
            }
            if (i + 1 < n && lex_ealpha((unsigned char)src[i + 1])) {
                size_t start = i + 1;
                size_t j = start + 1;
                for (;;) {
                    if (j < n &&
                        (lex_ealpha((unsigned char)src[j]) || lex_digit((unsigned char)src[j]))) {
                        j++;
                    } else if (j + 1 < n && (src[j] == '-' || src[j] == '.') &&
                               (lex_ealpha((unsigned char)src[j + 1]) ||
                                lex_digit((unsigned char)src[j + 1]))) {
                        j += 2;
                    } else {
                        break;
                    }
                }
                cddl_tok* t = tok_push(p);
                if (t == NULL) {
                    return 0;
                }
                t->kind = TK_CTL;
                t->off = (uint32_t)i;
                t->len = (uint32_t)(j - i);
                t->str = src + start;
                t->slen = (uint32_t)(j - start);
                i = j;
                continue;
            }
            lex_fail(p, (uint32_t)i, "stray '.'");
            return 0;
        }
        tok_kind k;
        size_t adv = 1;
        switch (c) {
        case '=':
            if (i + 1 < n && src[i + 1] == '>') {
                k = TK_ARROW;
                adv = 2;
            } else {
                k = TK_EQ;
            }
            break;
        case '/':
            if (i + 2 < n && src[i + 1] == '/' && src[i + 2] == '=') {
                k = TK_SLASH_SLASH_EQ;
                adv = 3;
            } else if (i + 1 < n && src[i + 1] == '/') {
                k = TK_SLASH_SLASH;
                adv = 2;
            } else if (i + 1 < n && src[i + 1] == '=') {
                k = TK_SLASH_EQ;
                adv = 2;
            } else {
                k = TK_SLASH;
            }
            break;
        case ':':
            k = TK_COLON;
            break;
        case '^':
            k = TK_CARET;
            break;
        case ',':
            k = TK_COMMA;
            break;
        case '(':
            k = TK_LPAREN;
            break;
        case ')':
            k = TK_RPAREN;
            break;
        case '[':
            k = TK_LBRACKET;
            break;
        case ']':
            k = TK_RBRACKET;
            break;
        case '{':
            k = TK_LBRACE;
            break;
        case '}':
            k = TK_RBRACE;
            break;
        case '<':
            k = TK_LT;
            break;
        case '>':
            k = TK_GT;
            break;
        case '~':
            k = TK_TILDE;
            break;
        case '&':
            k = TK_AMP;
            break;
        case '?':
            k = TK_QUESTION;
            break;
        case '*':
            k = TK_STAR;
            break;
        case '+':
            k = TK_PLUS;
            break;
        default:
            lex_fail(p, (uint32_t)i, "unexpected character '%c'", c);
            return 0;
        }
        cddl_tok* t = tok_push(p);
        if (t == NULL) {
            return 0;
        }
        t->kind = k;
        t->off = (uint32_t)i;
        t->len = (uint32_t)adv;
        i += adv;
    }
    cddl_tok* eof = tok_push(p);
    if (eof == NULL) {
        return 0;
    }
    eof->kind = TK_EOF;
    eof->off = (uint32_t)n;
    return 1;
}

/* ---- the parser ------------------------------------------------------ */

typedef struct {
    size_t pos;
    int failed;
    char msg[192];
    uint32_t off;
    cddl_ref* rhead;
    cddl_ref* rtail;
} pmark;

static cddl_tok* cur(cddl_parser* p) {
    return &p->toks[p->pos];
}

static cddl_tok* peek(cddl_parser* p, size_t k) {
    size_t i = p->pos + k;
    if (i >= p->ntoks) {
        i = p->ntoks - 1;
    }
    return &p->toks[i];
}

static void adv(cddl_parser* p) {
    if (p->pos + 1 < p->ntoks) {
        p->pos++;
    }
}

static pmark p_save(cddl_parser* p, cddl_refs* refs) {
    pmark m;
    m.pos = p->pos;
    m.failed = p->failed;
    memcpy(m.msg, p->msg, sizeof(m.msg));
    m.off = p->err_off;
    m.rhead = refs->head;
    m.rtail = refs->tail;
    return m;
}

/* Drops the references a speculative attempt appended. */
static void p_restore(cddl_parser* p, cddl_refs* refs, pmark m) {
    p->pos = m.pos;
    p->failed = m.failed;
    memcpy(p->msg, m.msg, sizeof(p->msg));
    p->err_off = m.off;
    cddl_ref* r;
    if (m.rtail != NULL) {
        r = m.rtail->next;
        m.rtail->next = NULL; /* sever before freeing: a later restore with
                               * the same mark must not follow a stale link */
    } else {
        r = refs->head;
    }
    while (r != NULL) {
        cddl_ref* nx = r->next;
        free(r);
        r = nx;
    }
    refs->head = m.rhead;
    refs->tail = m.rtail;
}

static int p_fail(cddl_parser* p, uint32_t off, const char* fmt, ...) {
    if (!p->failed) {
        p->failed = 1;
        p->err_off = off;
        if (p->spec == 0) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(p->msg, sizeof(p->msg), fmt, ap);
            va_end(ap);
        }
    }
    return 0;
}

static int p_expect(cddl_parser* p, tok_kind k, const char* what) {
    if (cur(p)->kind != k) {
        return p_fail(p, cur(p)->off, "expected %s", what);
    }
    adv(p);
    return 1;
}

static cddl_type* t_new(cddl_parser* p, cddl_type_kind k, uint32_t off, uint32_t len) {
    cddl_type* t = (cddl_type*)cddl_alloc(p->s, sizeof(cddl_type));
    if (t == NULL) {
        p->oom = 1;
        p->failed = 1;
        return NULL;
    }
    t->kind = k;
    t->off = off;
    t->len = len;
    return t;
}

static cddl_group* g_new(cddl_parser* p, uint32_t off, uint32_t len) {
    cddl_group* g = (cddl_group*)cddl_alloc(p->s, sizeof(cddl_group));
    if (g == NULL) {
        p->oom = 1;
        p->failed = 1;
        return NULL;
    }
    g->off = off;
    g->len = len;
    return g;
}

static cddl_choice* c_new(cddl_parser* p) {
    cddl_choice* c = (cddl_choice*)cddl_alloc(p->s, sizeof(cddl_choice));
    if (c == NULL) {
        p->oom = 1;
        p->failed = 1;
    }
    return c;
}

static cddl_entry* e_new(cddl_parser* p, uint32_t off, uint32_t len) {
    cddl_entry* e = (cddl_entry*)cddl_alloc(p->s, sizeof(cddl_entry));
    if (e == NULL) {
        p->oom = 1;
        p->failed = 1;
        return NULL;
    }
    e->lo = 1;
    e->hi = 1;
    e->off = off;
    e->len = len;
    return e;
}

static void ref_add(cddl_parser* p, cddl_refs* refs, cddl_str name, uint32_t n_args, uint32_t off) {
    cddl_ref* r = (cddl_ref*)malloc(sizeof(cddl_ref));
    if (r == NULL) {
        p->oom = 1;
        p->failed = 1;
        return;
    }
    r->name = name;
    r->in_rule = p->cur_rule;
    r->n_args = n_args;
    r->off = off;
    r->next = NULL;
    if (refs->tail != NULL) {
        refs->tail->next = r;
    } else {
        refs->head = r;
    }
    refs->tail = r;
}

static cddl_type* parse_type(cddl_parser* p, cddl_refs* refs);
static cddl_type* parse_type1(cddl_parser* p, cddl_refs* refs);
static cddl_type* parse_type2(cddl_parser* p, cddl_refs* refs);
static cddl_group* parse_group(cddl_parser* p, cddl_refs* refs, tok_kind closing);
static cddl_entry* parse_grpent(cddl_parser* p, cddl_refs* refs);

/* genericarg = "<" S type1 *( "," S type1 ) S ">" */
static int parse_gargs(cddl_parser* p, cddl_refs* refs, cddl_type** list, uint32_t* count) {
    if (cur(p)->kind != TK_LT) {
        return 1;
    }
    uint32_t off = cur(p)->off;
    adv(p);
    cddl_type* head = NULL;
    cddl_type* tail = NULL;
    uint32_t n = 0;
    for (;;) {
        cddl_type* a = parse_type1(p, refs);
        if (a == NULL) {
            return 0;
        }
        if (tail != NULL) {
            tail->gnext = a;
        } else {
            head = a;
        }
        tail = a;
        n++;
        if (cur(p)->kind == TK_COMMA) {
            adv(p);
            continue;
        }
        break;
    }
    if (!p_expect(p, TK_GT, "'>' closing generic arguments")) {
        return 0;
    }
    if (n == 0) {
        return p_fail(p, off, "empty generic argument list");
    }
    *list = head;
    *count = n;
    return 1;
}

static cddl_type* parse_type2(cddl_parser* p, cddl_refs* refs) {
    cddl_tok* t = cur(p);
    uint32_t off = t->off;
    switch (t->kind) {
    case TK_HASH: {
        uint8_t has_mt = t->has_mt;
        uint8_t has_ai = t->has_ai;
        uint64_t mt = t->uval;
        uint64_t ai = t->ai;
        uint32_t len = t->len;
        adv(p);
        if (!has_mt) {
            return t_new(p, CT_ANY, off, len);
        }
        if (mt > 7) {
            return p_fail(p, off, "major type out of range (#0..#7)"), NULL;
        }
        if (cur(p)->kind == TK_LPAREN) {
            if (mt != 6) {
                return p_fail(p, off, "only major type 6 takes a tagged content type"), NULL;
            }
            adv(p);
            cddl_type* inner = parse_type(p, refs);
            if (inner == NULL) {
                return NULL;
            }
            if (!p_expect(p, TK_RPAREN, "')' closing the tagged content type")) {
                return NULL;
            }
            cddl_type* tag = t_new(p, CT_TAG, off, cur(p)->off - off);
            if (tag == NULL) {
                return NULL;
            }
            tag->has_ai = has_ai;
            tag->arg = ai;
            tag->inner = inner;
            return tag;
        }
        cddl_type* prim = t_new(p, CT_PRIM, off, len);
        if (prim == NULL) {
            return NULL;
        }
        prim->mt = (uint8_t)mt;
        prim->has_ai = has_ai;
        prim->arg = ai;
        return prim;
    }
    case TK_UINT: {
        uint64_t v = t->uval;
        uint32_t len = t->len;
        adv(p);
        cddl_type* n = t_new(p, CT_UINT, off, len);
        if (n != NULL) {
            n->arg = v;
        }
        return n;
    }
    case TK_NINT: {
        uint64_t v = t->uval;
        uint32_t len = t->len;
        adv(p);
        cddl_type* n = t_new(p, CT_NINT, off, len);
        if (n != NULL) {
            n->arg = v;
        }
        return n;
    }
    case TK_FLOAT: {
        double dv = t->fval;
        uint32_t len = t->len;
        adv(p);
        cddl_type* n = t_new(p, CT_FLOAT, off, len);
        if (n != NULL) {
            n->fval = dv;
        }
        return n;
    }
    case TK_TEXT:
    case TK_BYTES: {
        cddl_str sv;
        sv.p = t->str;
        sv.n = t->slen;
        uint32_t len = t->len;
        tok_kind k = t->kind;
        adv(p);
        cddl_type* n = t_new(p, k == TK_TEXT ? CT_TEXT : CT_BYTES, off, len);
        if (n != NULL) {
            n->str = sv;
        }
        return n;
    }
    case TK_IDENT: {
        cddl_str name;
        name.p = t->str;
        name.n = t->slen;
        uint32_t len = t->len;
        adv(p);
        cddl_type* n = t_new(p, CT_IDENT, off, len);
        if (n == NULL) {
            return NULL;
        }
        n->str = name;
        if (!parse_gargs(p, refs, &n->gargs, &n->n_gargs)) {
            return NULL;
        }
        ref_add(p, refs, name, n->n_gargs, off);
        return n;
    }
    case TK_LPAREN: {
        adv(p);
        cddl_type* inner = parse_type(p, refs);
        if (inner == NULL) {
            return NULL;
        }
        if (!p_expect(p, TK_RPAREN, "')' closing the parenthesized type")) {
            return NULL;
        }
        return inner;
    }
    case TK_LBRACKET:
    case TK_LBRACE: {
        tok_kind close = t->kind == TK_LBRACKET ? TK_RBRACKET : TK_RBRACE;
        adv(p);
        cddl_group* g = parse_group(p, refs, close);
        if (g == NULL) {
            return NULL;
        }
        if (!p_expect(p, close, close == TK_RBRACKET ? "']'" : "'}'")) {
            return NULL;
        }
        cddl_type* n = t_new(p, close == TK_RBRACKET ? CT_ARRAY : CT_MAP, off, cur(p)->off - off);
        if (n != NULL) {
            n->group = g;
        }
        return n;
    }
    case TK_TILDE: {
        adv(p);
        cddl_tok* id = cur(p);
        if (id->kind != TK_IDENT) {
            return p_fail(p, id->off, "expected a type name after '~'"), NULL;
        }
        cddl_str name;
        name.p = id->str;
        name.n = id->slen;
        uint32_t len = id->len;
        adv(p);
        cddl_type* n = t_new(p, CT_UNWRAP, off, len);
        if (n == NULL) {
            return NULL;
        }
        n->str = name;
        if (!parse_gargs(p, refs, &n->gargs, &n->n_gargs)) {
            return NULL;
        }
        if (n->n_gargs != 0) {
            return p_fail(p, off, "generic arguments on an unwrapped name are not supported"), NULL;
        }
        ref_add(p, refs, name, 0, off);
        return n;
    }
    case TK_AMP: {
        adv(p);
        if (cur(p)->kind == TK_LPAREN) {
            adv(p);
            cddl_group* g = parse_group(p, refs, TK_RPAREN);
            if (g == NULL) {
                return NULL;
            }
            if (!p_expect(p, TK_RPAREN, "')' closing the enumeration group")) {
                return NULL;
            }
            cddl_type* n = t_new(p, CT_ENUM, off, cur(p)->off - off);
            if (n != NULL) {
                n->group = g;
            }
            return n;
        }
        if (cur(p)->kind != TK_IDENT) {
            return p_fail(p, cur(p)->off, "expected a group name or '(' after '&'"), NULL;
        }
        cddl_tok* id = cur(p);
        cddl_str name;
        name.p = id->str;
        name.n = id->slen;
        uint32_t len = id->len;
        adv(p);
        cddl_type* n = t_new(p, CT_ENUM, off, len);
        if (n == NULL) {
            return NULL;
        }
        n->str = name;
        if (!parse_gargs(p, refs, &n->gargs, &n->n_gargs)) {
            return NULL;
        }
        ref_add(p, refs, name, n->n_gargs, off);
        return n;
    }
    default:
        return p_fail(p, off, "expected a type"), NULL;
    }
}

static cddl_type* parse_type1(cddl_parser* p, cddl_refs* refs) {
    cddl_type* t = parse_type2(p, refs);
    if (t == NULL) {
        return NULL;
    }
    for (;;) {
        tok_kind k = cur(p)->kind;
        if (k == TK_DOTDOT || k == TK_DOTDOTDOT) {
            uint8_t excl = k == TK_DOTDOTDOT;
            uint32_t off = t->off;
            adv(p);
            cddl_type* hi = parse_type2(p, refs);
            if (hi == NULL) {
                return NULL;
            }
            cddl_type* r = t_new(p, CT_RANGE, off, 0);
            if (r == NULL) {
                return NULL;
            }
            r->inner = t;
            r->arg2 = hi;
            r->excl = excl;
            r->len = cur(p)->off - off;
            t = r;
            continue;
        }
        if (k == TK_CTL) {
            cddl_tok* op = cur(p);
            cddl_str name;
            name.p = op->str;
            name.n = op->slen;
            uint32_t off = t->off;
            adv(p);
            cddl_type* ctl = parse_type2(p, refs);
            if (ctl == NULL) {
                return NULL;
            }
            cddl_type* c = t_new(p, CT_CTL, off, 0);
            if (c == NULL) {
                return NULL;
            }
            c->inner = t;
            c->arg2 = ctl;
            c->str = name;
            c->len = cur(p)->off - off;
            t = c;
            continue;
        }
        break;
    }
    return t;
}

static cddl_type* parse_type(cddl_parser* p, cddl_refs* refs) {
    cddl_type* first = parse_type1(p, refs);
    if (first == NULL) {
        return NULL;
    }
    if (cur(p)->kind != TK_SLASH) {
        return first;
    }
    cddl_type* choice = t_new(p, CT_CHOICE, first->off, 0);
    if (choice == NULL) {
        return NULL;
    }
    choice->alt = first;
    cddl_type* tail = first;
    while (cur(p)->kind == TK_SLASH) {
        adv(p);
        cddl_type* alt = parse_type1(p, refs);
        if (alt == NULL) {
            return NULL;
        }
        tail->alt = alt;
        tail = alt;
    }
    choice->len = cur(p)->off - choice->off;
    return choice;
}

/* Parses one group entry (grpent). */
static cddl_entry* parse_grpent(cddl_parser* p, cddl_refs* refs) {
    uint32_t off = cur(p)->off;
    uint64_t lo = 1, hi = 1;
    /* occurrence indicator */
    if (cur(p)->kind == TK_QUESTION) {
        lo = 0;
        hi = 1;
        adv(p);
    } else if (cur(p)->kind == TK_PLUS) {
        lo = 1;
        hi = YEP_CDDL_INF;
        adv(p);
    } else if (cur(p)->kind == TK_STAR) {
        lo = 0;
        hi = YEP_CDDL_INF;
        adv(p);
    } else if (cur(p)->kind == TK_UINT && peek(p, 1)->kind == TK_STAR) {
        lo = cur(p)->uval;
        adv(p);
        adv(p);
        if (cur(p)->kind == TK_UINT) {
            hi = cur(p)->uval;
            adv(p);
            if (lo > hi) {
                return p_fail(p, off, "occurrence range lower bound exceeds upper bound"), NULL;
            }
        } else {
            hi = YEP_CDDL_INF;
        }
    }
    cddl_type* key = NULL;
    uint8_t cut = 0;
    /* memberkey: bareword ":", value ":", type1 ["^"] "=>" */
    if (cur(p)->kind == TK_IDENT && peek(p, 1)->kind == TK_COLON) {
        cddl_tok* id = cur(p);
        key = t_new(p, CT_TEXT, id->off, id->len);
        if (key == NULL) {
            return NULL;
        }
        key->str.p = id->str;
        key->str.n = id->slen;
        cut = 1;
        adv(p);
        adv(p);
    } else if ((cur(p)->kind == TK_TEXT || cur(p)->kind == TK_BYTES || cur(p)->kind == TK_UINT ||
                cur(p)->kind == TK_NINT || cur(p)->kind == TK_FLOAT) &&
               peek(p, 1)->kind == TK_COLON) {
        cddl_tok* v = cur(p);
        cddl_type_kind kk = CT_TEXT;
        if (v->kind == TK_BYTES) {
            kk = CT_BYTES;
        } else if (v->kind == TK_UINT) {
            kk = CT_UINT;
        } else if (v->kind == TK_NINT) {
            kk = CT_NINT;
        } else if (v->kind == TK_FLOAT) {
            kk = CT_FLOAT;
        }
        key = t_new(p, kk, v->off, v->len);
        if (key == NULL) {
            return NULL;
        }
        if (kk == CT_TEXT || kk == CT_BYTES) {
            key->str.p = v->str;
            key->str.n = v->slen;
        } else if (kk == CT_FLOAT) {
            key->fval = v->fval;
        } else {
            key->arg = v->uval;
        }
        cut = 1;
        adv(p);
        adv(p);
    } else {
        /* speculative type1 => / ^ => */
        pmark m = p_save(p, refs);
        p->spec++;
        cddl_type* ktype = parse_type1(p, refs);
        int ok_key = 0;
        uint8_t kcut = 0;
        if (ktype != NULL && !p->failed) {
            if (cur(p)->kind == TK_ARROW) {
                ok_key = 1;
                adv(p);
            } else if (cur(p)->kind == TK_CARET && peek(p, 1)->kind == TK_ARROW) {
                ok_key = 1;
                kcut = 1;
                adv(p);
                adv(p);
            }
        }
        p->spec--;
        if (ok_key) {
            key = ktype;
            cut = kcut;
        } else {
            p_restore(p, refs, m);
        }
    }
    cddl_entry* e = e_new(p, off, 0);
    if (e == NULL) {
        return NULL;
    }
    e->lo = lo;
    e->hi = hi;
    e->key = key;
    e->cut = cut;
    /* entry content: a type (covers value literals, refs, containers,
     * tags, controls); a parenthesized *group* fails the type parse
     * and is parsed as a group. */
    pmark m2 = p_save(p, refs);
    p->spec++;
    cddl_type* val = parse_type(p, refs);
    int type_ok = (val != NULL && !p->failed);
    p->spec--;
    if (type_ok) {
        e->value = val;
    } else {
        p_restore(p, refs, m2);
        if (cur(p)->kind == TK_LPAREN) {
            adv(p);
            cddl_group* g = parse_group(p, refs, TK_RPAREN);
            if (g == NULL) {
                return NULL;
            }
            if (!p_expect(p, TK_RPAREN, "')' closing the group entry")) {
                return NULL;
            }
            e->group = g;
        } else {
            p_fail(p, cur(p)->off, "expected a type or group");
            return NULL;
        }
    }
    e->len = cur(p)->off - off;
    return e;
}

static cddl_choice* parse_choice(cddl_parser* p, cddl_refs* refs, tok_kind closing) {
    cddl_choice* c = c_new(p);
    if (c == NULL) {
        return NULL;
    }
    for (;;) {
        while (cur(p)->kind == TK_COMMA) {
            adv(p);
        }
        tok_kind k = cur(p)->kind;
        if (k == closing || k == TK_SLASH_SLASH || k == TK_EOF) {
            break;
        }
        size_t before = p->pos;
        cddl_entry* e = parse_grpent(p, refs);
        if (e == NULL) {
            return NULL;
        }
        if (c->tail != NULL) {
            c->tail->next = e;
        } else {
            c->entries = e;
        }
        c->tail = e;
        c->n++;
        if (cur(p)->kind == TK_COMMA) {
            adv(p);
        }
        if (p->pos == before) {
            p_fail(p, cur(p)->off, "no progress parsing a group entry");
            return NULL;
        }
    }
    return c;
}

static cddl_group* parse_group(cddl_parser* p, cddl_refs* refs, tok_kind closing) {
    uint32_t off = cur(p)->off;
    cddl_group* g = g_new(p, off, 0);
    if (g == NULL) {
        return NULL;
    }
    for (;;) {
        cddl_choice* c = parse_choice(p, refs, closing);
        if (c == NULL) {
            return NULL;
        }
        if (g->tail != NULL) {
            g->tail->next = c;
        } else {
            g->choices = c;
        }
        g->tail = c;
        g->n++;
        if (cur(p)->kind == TK_SLASH_SLASH) {
            adv(p);
            continue;
        }
        break;
    }
    g->len = cur(p)->off - off;
    return g;
}

/* A rule RHS parsed as a single grpent -> group choices. A bare
 * parenthesized group (no occurrence, no key) unwraps to its choices. */
static int grpent_to_group(cddl_parser* p, cddl_entry* e, cddl_group** out) {
    if (e->group != NULL && e->key == NULL && e->lo == 1 && e->hi == 1) {
        *out = e->group;
        return 1;
    }
    cddl_group* g = g_new(p, e->off, e->len);
    if (g == NULL) {
        return 0;
    }
    cddl_choice* c = c_new(p);
    if (c == NULL) {
        return 0;
    }
    c->entries = e;
    c->tail = e;
    c->n = 1;
    g->choices = c;
    g->tail = c;
    g->n = 1;
    *out = g;
    return 1;
}

static cddl_rule* rule_new(cddl_parser* p, cddl_str name, uint32_t off, uint32_t len) {
    cddl_rule* r = (cddl_rule*)cddl_alloc(p->s, sizeof(cddl_rule));
    if (r == NULL) {
        p->oom = 1;
        p->failed = 1;
        return NULL;
    }
    r->name = name;
    r->off = off;
    r->len = len;
    if (p->s->rules == NULL) {
        p->s->rules = r;
        p->s->root = r;
    } else {
        p->rules_tail->next = r;
    }
    p->rules_tail = r;
    return r;
}

static cddl_rule* rule_find(cddl_parser* p, cddl_str name) {
    for (cddl_rule* r = p->s->rules; r != NULL; r = r->next) {
        if (r->name.n == name.n && memcmp(r->name.p, name.p, name.n) == 0) {
            return r;
        }
    }
    return NULL;
}

static void type_choice_append(cddl_type* rule_type, cddl_type* alt) {
    if (rule_type->kind != CT_CHOICE) {
        return; /* caller links */
    }
    cddl_type* tail = rule_type->alt;
    while (tail->alt != NULL) {
        tail = tail->alt;
    }
    tail->alt = alt;
}

static int looks_like_rule_start(cddl_parser* p, size_t pos) {
    if (pos >= p->ntoks) {
        pos = p->ntoks - 1;
    }
    if (p->toks[pos].kind == TK_EOF) {
        return 1;
    }
    if (p->toks[pos].kind != TK_IDENT) {
        return 0;
    }
    size_t j = pos + 1;
    if (j < p->ntoks && p->toks[j].kind == TK_LT) {
        int depth = 0;
        while (j < p->ntoks) {
            if (p->toks[j].kind == TK_LT) {
                depth++;
            } else if (p->toks[j].kind == TK_GT) {
                depth--;
                if (depth == 0) {
                    j++;
                    break;
                }
            } else if (p->toks[j].kind == TK_EOF) {
                return 0;
            }
            j++;
        }
    }
    if (j >= p->ntoks) {
        return 0;
    }
    tok_kind k = p->toks[j].kind;
    return k == TK_EQ || k == TK_SLASH_EQ || k == TK_SLASH_SLASH_EQ;
}

static int parse_rule(cddl_parser* p, cddl_refs* refs) {
    cddl_tok* name_tok = cur(p);
    if (name_tok->kind != TK_IDENT) {
        return p_fail(p, name_tok->off, "expected a rule name");
    }
    cddl_str name;
    name.p = name_tok->str;
    name.n = name_tok->slen;
    uint32_t name_off = name_tok->off;
    uint32_t name_len = name_tok->len;
    adv(p);
    /* generic parameters */
    cddl_str* params = NULL;
    uint32_t n_params = 0;
    if (cur(p)->kind == TK_LT) {
        uint32_t poff = cur(p)->off;
        adv(p);
        cddl_tok* ids[64];
        uint32_t n = 0;
        for (;;) {
            if (cur(p)->kind != TK_IDENT) {
                return p_fail(p, cur(p)->off, "expected a generic parameter name");
            }
            if (n >= 64) {
                return p_fail(p, poff, "too many generic parameters (max 64)");
            }
            ids[n++] = cur(p);
            adv(p);
            if (cur(p)->kind == TK_COMMA) {
                adv(p);
                continue;
            }
            break;
        }
        if (!p_expect(p, TK_GT, "'>' closing generic parameters")) {
            return 0;
        }
        params = (cddl_str*)cddl_alloc(p->s, n * sizeof(cddl_str));
        if (params == NULL) {
            p->oom = 1;
            p->failed = 1;
            return 0;
        }
        for (uint32_t k = 0; k < n; k++) {
            params[k].p = ids[k]->str;
            params[k].n = ids[k]->slen;
            for (uint32_t q = 0; q < k; q++) {
                if (params[q].n == params[k].n &&
                    memcmp(params[q].p, params[k].p, params[k].n) == 0) {
                    return p_fail(p, name_off, "duplicate generic parameter name");
                }
            }
        }
        n_params = n;
    }
    tok_kind op = cur(p)->kind;
    if (op != TK_EQ && op != TK_SLASH_EQ && op != TK_SLASH_SLASH_EQ) {
        return p_fail(p, cur(p)->off, "expected '=', '/=' or '//=' after the rule name");
    }
    adv(p);
    cddl_rule* existing = rule_find(p, name);
    if (op == TK_SLASH_EQ) {
        cddl_rule* r = existing;
        if (r != NULL) {
            if (r->is_group) {
                return p_fail(p, name_off, "cannot extend group rule with '/='");
            }
            if (r->n_params != n_params) {
                return p_fail(p, name_off,
                              "generic parameter count differs from the first definition");
            }
        } else {
            r = rule_new(p, name, name_off, name_len);
            if (r == NULL) {
                return 0;
            }
            r->params = params;
            r->n_params = n_params;
        }
        p->cur_rule = r;
        cddl_type* rhs = parse_type(p, refs);
        p->cur_rule = NULL;
        if (rhs == NULL) {
            return 0;
        }
        if (existing == NULL) {
            r->type = rhs;
            return 1;
        }
        if (existing->type->kind == CT_CHOICE) {
            type_choice_append(existing->type, rhs);
        } else {
            cddl_type* ch = t_new(p, CT_CHOICE, existing->type->off, 0);
            if (ch == NULL) {
                return 0;
            }
            ch->alt = existing->type;
            cddl_type* tail = ch->alt;
            while (tail->alt != NULL) {
                tail = tail->alt;
            }
            tail->alt = rhs;
            ch->len = rhs->off + rhs->len - ch->off;
            existing->type = ch;
        }
        return 1;
    }
    if (op == TK_SLASH_SLASH_EQ) {
        cddl_rule* r = existing;
        if (r != NULL) {
            if (!r->is_group) {
                return p_fail(p, name_off, "cannot extend type rule with '//='");
            }
            if (r->n_params != n_params) {
                return p_fail(p, name_off,
                              "generic parameter count differs from the first definition");
            }
        } else {
            r = rule_new(p, name, name_off, name_len);
            if (r == NULL) {
                return 0;
            }
            r->params = params;
            r->n_params = n_params;
            r->is_group = 1;
        }
        p->cur_rule = r;
        cddl_entry* e = parse_grpent(p, refs);
        if (e == NULL) {
            p->cur_rule = NULL;
            return 0;
        }
        cddl_group* g = NULL;
        if (!grpent_to_group(p, e, &g)) {
            p->cur_rule = NULL;
            return 0;
        }
        p->cur_rule = NULL;
        if (existing == NULL) {
            r->group = g;
            return 1;
        }
        if (existing->group == NULL) {
            existing->group = g;
        } else {
            if (existing->group->tail != NULL) {
                existing->group->tail->next = g->choices;
            } else {
                existing->group->choices = g->choices;
            }
            if (g->tail != NULL) {
                existing->group->tail = g->tail;
            }
            existing->group->n += g->n;
        }
        return 1;
    }
    /* '=' */
    if (existing != NULL) {
        return p_fail(p, name_off, "rule '%.*s' is already defined", (int)name.n, name.p);
    }
    cddl_rule* r = rule_new(p, name, name_off, name_len);
    if (r == NULL) {
        return 0;
    }
    r->params = params;
    r->n_params = n_params;
    p->cur_rule = r;
    /* try a type RHS first; a rule start must follow */
    pmark m = p_save(p, refs);
    p->spec++;
    cddl_type* t = parse_type(p, refs);
    int type_ok = (t != NULL && !p->failed && looks_like_rule_start(p, p->pos));
    p->spec--;
    if (type_ok) {
        r->type = t;
        p->cur_rule = NULL;
        return 1;
    }
    p_restore(p, refs, m);
    p->spec++;
    cddl_entry* e = parse_grpent(p, refs);
    p->spec--;
    cddl_group* g = NULL;
    if (e != NULL && !p->failed && grpent_to_group(p, e, &g) && !looks_like_rule_start(p, p->pos)) {
        g = NULL; /* trailing tokens: a rule takes one grpent (RFC 8610 App. B) */
    }
    if (g == NULL || p->failed || !looks_like_rule_start(p, p->pos)) {
        p_restore(p, refs, m);
        p->cur_rule = NULL;
        return p_fail(p, cur(p)->off, "malformed rule body");
    }
    r->is_group = 1;
    r->group = g;
    p->cur_rule = NULL;
    return 1;
}

/* ---- control operator support check --------------------------------- */

static int ctl_supported(cddl_str op) {
    static const char* const ops[] = {
        "size", "bits", "regexp", "cbor",   "cborseq", "lt",   "le",  "gt",  "ge",
        "eq",   "ne",   "and",    "within", "default", "plus", "cat", "det", "feature",
    };
    for (size_t k = 0; k < sizeof(ops) / sizeof(ops[0]); k++) {
        size_t n = strlen(ops[k]);
        if (n == (size_t)op.n && memcmp(ops[k], op.p, op.n) == 0) {
            return 1;
        }
    }
    return 0;
}

static int check_type_controls(cddl_parser* p, const cddl_type* t);
static int check_group_controls(cddl_parser* p, const cddl_group* g);

static int check_type_controls(cddl_parser* p, const cddl_type* t) {
    if (t == NULL) {
        return 1;
    }
    switch (t->kind) {
    case CT_CHOICE:
        for (const cddl_type* a = t->alt; a != NULL; a = a->alt) {
            if (!check_type_controls(p, a)) {
                return 0;
            }
        }
        return 1;
    case CT_RANGE:
        return check_type_controls(p, t->inner) && check_type_controls(p, t->arg2);
    case CT_TAG:
        return check_type_controls(p, t->inner);
    case CT_CTL:
        if (!ctl_supported(t->str)) {
            return p_fail(p, t->off, "unsupported control operator '.%.*s'", (int)t->str.n,
                          t->str.p);
        }
        return check_type_controls(p, t->inner) && check_type_controls(p, t->arg2);
    case CT_ARRAY:
    case CT_MAP:
    case CT_ENUM:
        if (!check_group_controls(p, t->group)) {
            return 0;
        }
        break;
    default:
        break;
    }
    for (const cddl_type* a = t->gargs; a != NULL; a = a->gnext) {
        if (!check_type_controls(p, a)) {
            return 0;
        }
    }
    return 1;
}

static int check_group_controls(cddl_parser* p, const cddl_group* g) {
    if (g == NULL) {
        return 1;
    }
    for (const cddl_choice* c = g->choices; c != NULL; c = c->next) {
        for (const cddl_entry* e = c->entries; e != NULL; e = e->next) {
            if (e->key != NULL && !check_type_controls(p, e->key)) {
                return 0;
            }
            if (e->value != NULL && !check_type_controls(p, e->value)) {
                return 0;
            }
            if (!check_group_controls(p, e->group)) {
                return 0;
            }
        }
    }
    return 1;
}

/* ---- map entry keys: every map entry must be a member-keyed pair or a
 * group (RFC 8610 section 3.5.1/Appendix C: unkeyed entries match arrays
 * only) ---------------------------------------------------------------- */

static int rule_has_param(const cddl_rule* r, cddl_str name);

static const cddl_rule* compile_group_rule(const yeptris_cddl* s, const cddl_rule* r, int depth) {
    if (r == NULL || depth > 8) {
        return NULL;
    }
    if (r->is_group) {
        return r;
    }
    if (r->type != NULL && r->type->kind == CT_IDENT) {
        return compile_group_rule(s, cddl_rule_find(s, r->type->str.p, r->type->str.n), depth + 1);
    }
    return NULL;
}

static const cddl_group* compile_unwrap_group(const yeptris_cddl* s, const cddl_rule* r,
                                              int depth) {
    if (r == NULL || depth > 8 || r->is_group || r->type == NULL) {
        return NULL;
    }
    if (r->type->kind == CT_MAP || r->type->kind == CT_ARRAY) {
        return r->type->group;
    }
    if (r->type->kind == CT_IDENT) {
        return compile_unwrap_group(s, cddl_rule_find(s, r->type->str.p, r->type->str.n),
                                    depth + 1);
    }
    return NULL;
}

static int check_map_type_walk(cddl_parser* p, const cddl_type* t, const cddl_rule* owner);
static int check_map_group_walk(cddl_parser* p, const cddl_group* g, int is_map,
                                const cddl_rule* owner, int depth);

static int check_map_entry_walk(cddl_parser* p, const cddl_entry* e, int is_map,
                                const cddl_rule* owner, int depth) {
    if (is_map) {
        if (e->key != NULL) {
            if (e->group != NULL) {
                return p_fail(p, e->off, "member key on a group entry");
            }
            if (!check_map_type_walk(p, e->key, owner)) {
                return 0;
            }
        } else if (e->group != NULL) {
            return check_map_group_walk(p, e->group, 1, owner, depth + 1);
        } else if (e->value != NULL) {
            const cddl_type* v = e->value;
            const cddl_rule* grp_rule = NULL;
            int groupish = 0;
            if (v->kind == CT_IDENT) {
                if (owner != NULL && rule_has_param(owner, v->str)) {
                    groupish = 1; /* a generic parameter: resolved at validation */
                } else {
                    const cddl_rule* r = cddl_rule_find(p->s, v->str.p, v->str.n);
                    grp_rule = compile_group_rule(p->s, r, 0);
                    if (grp_rule != NULL) {
                        groupish = 1;
                    } else if (r == NULL && v->str.n > 1 && v->str.p[0] == '$' &&
                               v->str.p[1] == '$') {
                        groupish = 1; /* an undefined group socket: empty group */
                    }
                }
            } else if (v->kind == CT_UNWRAP) {
                const cddl_rule* r = cddl_rule_find(p->s, v->str.p, v->str.n);
                if (compile_unwrap_group(p->s, r, 0) != NULL) {
                    groupish = 1;
                }
            }
            if (!groupish) {
                return p_fail(p, e->off, "map entry needs a member key");
            }
            if (!check_map_type_walk(p, v, owner)) {
                return 0;
            }
            if (grp_rule != NULL && depth < 16) {
                if (!check_map_group_walk(p, grp_rule->group, 1, grp_rule, depth + 1)) {
                    return 0;
                }
            }
            return 1;
        }
    }
    if (e->key != NULL && !check_map_type_walk(p, e->key, owner)) {
        return 0;
    }
    if (e->value != NULL && !check_map_type_walk(p, e->value, owner)) {
        return 0;
    }
    if (e->group != NULL && !check_map_group_walk(p, e->group, is_map, owner, depth + 1)) {
        return 0;
    }
    return 1;
}

static int check_map_group_walk(cddl_parser* p, const cddl_group* g, int is_map,
                                const cddl_rule* owner, int depth) {
    if (g == NULL || depth > 16) {
        return 1;
    }
    for (const cddl_choice* c = g->choices; c != NULL; c = c->next) {
        for (const cddl_entry* e = c->entries; e != NULL; e = e->next) {
            if (!check_map_entry_walk(p, e, is_map, owner, depth)) {
                return 0;
            }
        }
    }
    return 1;
}

static int check_map_type_walk(cddl_parser* p, const cddl_type* t, const cddl_rule* owner) {
    if (t == NULL) {
        return 1;
    }
    switch (t->kind) {
    case CT_CHOICE:
        for (const cddl_type* a = t->alt; a != NULL; a = a->alt) {
            if (!check_map_type_walk(p, a, owner)) {
                return 0;
            }
        }
        return 1;
    case CT_RANGE:
        return check_map_type_walk(p, t->inner, owner) && check_map_type_walk(p, t->arg2, owner);
    case CT_TAG:
        return check_map_type_walk(p, t->inner, owner);
    case CT_CTL:
        return check_map_type_walk(p, t->inner, owner) && check_map_type_walk(p, t->arg2, owner);
    case CT_MAP:
        return check_map_group_walk(p, t->group, 1, owner, 0);
    case CT_ARRAY:
        return check_map_group_walk(p, t->group, 0, owner, 0);
    case CT_ENUM:
        if (!check_map_group_walk(p, t->group, 0, owner, 0)) {
            return 0;
        }
        break;
    default:
        break;
    }
    for (const cddl_type* a = t->gargs; a != NULL; a = a->gnext) {
        if (!check_map_type_walk(p, a, owner)) {
            return 0;
        }
    }
    return 1;
}

static int check_rule_maps(cddl_parser* p, const cddl_rule* r) {
    if (r->is_group) {
        return check_map_group_walk(p, r->group, 0, r, 0);
    }
    return check_map_type_walk(p, r->type, r);
}

/* ---- reference resolution ------------------------------------------- */

static int rule_has_param(const cddl_rule* r, cddl_str name) {
    if (r == NULL) {
        return 0;
    }
    for (uint32_t k = 0; k < r->n_params; k++) {
        if (r->params[k].n == name.n && memcmp(r->params[k].p, name.p, name.n) == 0) {
            return 1;
        }
    }
    return 0;
}

static int resolve_refs(cddl_parser* p, cddl_refs* refs) {
    for (cddl_ref* r = refs->head; r != NULL; r = r->next) {
        if (rule_has_param(r->in_rule, r->name)) {
            continue;
        }
        const cddl_rule* rule = cddl_rule_find(p->s, r->name.p, r->name.n);
        if (rule != NULL) {
            if (rule->n_params != r->n_args) {
                return p_fail(p, r->off, "rule '%.*s' expects %u generic argument(s), got %u",
                              (int)r->name.n, r->name.p, rule->n_params, r->n_args);
            }
            continue;
        }
        if (cddl_prelude_lookup(r->name.p, r->name.n) != CP_NONE) {
            if (r->n_args != 0) {
                return p_fail(p, r->off, "prelude name '%.*s' takes no generic arguments",
                              (int)r->name.n, r->name.p);
            }
            continue;
        }
        if (r->name.n > 0 && r->name.p[0] == '$') {
            continue; /* socket: implicitly defined and empty */
        }
        return p_fail(p, r->off, "unknown type or group name '%.*s'", (int)r->name.n, r->name.p);
    }
    return 1;
}

/* A root type rule that aliases a group rule is still a group root. */
static int root_is_group_rule(const yeptris_cddl* s, const cddl_rule* r, int depth) {
    if (r == NULL || depth > 8) {
        return 0;
    }
    if (r->is_group) {
        return 1;
    }
    if (r->type != NULL && r->type->kind == CT_IDENT) {
        const cddl_rule* tgt = cddl_rule_find(s, r->type->str.p, r->type->str.n);
        if (tgt != NULL) {
            return root_is_group_rule(s, tgt, depth + 1);
        }
    }
    return 0;
}

/* ---- source position -> line/col ------------------------------------ */

static void off_to_linecol(const char* src, size_t len, uint32_t off, uint32_t* line,
                           uint32_t* col) {
    uint32_t ln = 1, cl = 1;
    size_t n = off < len ? off : len;
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '\n') {
            ln++;
            cl = 1;
        } else {
            cl++;
        }
    }
    *line = ln;
    *col = cl;
}

/* ---- public API: compile / free ------------------------------------- */

YEPTRIS_API yeptris_cddl* yeptris_cddl_compile(const char* cddl, size_t len, uint32_t opts,
                                               YeptrisStatus* status) {
    if (status != NULL) {
        *status = YEPTRIS_OK;
    }
    if ((cddl == NULL && len != 0) || opts != 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0, "cddl compile: bad arguments");
        if (status != NULL) {
            *status = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    yeptris_cddl* s = (yeptris_cddl*)calloc(1, sizeof(yeptris_cddl));
    if (s == NULL) {
        if (status != NULL) {
            *status = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    s->src = (char*)malloc(len + 1);
    if (s->src == NULL) {
        free(s);
        if (status != NULL) {
            *status = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    if (len > 0) {
        memcpy(s->src, cddl, len);
    }
    s->src[len] = '\0';
    s->src_len = len;
    cddl_parser p;
    memset(&p, 0, sizeof(p));
    p.s = s;
    cddl_refs refs;
    refs.head = NULL;
    refs.tail = NULL;
    int ok = 0;
    if (tokenize(&p)) {
        while (!p.failed && cur(&p)->kind != TK_EOF) {
            if (!parse_rule(&p, &refs)) {
                break;
            }
        }
        if (!p.failed) {
            if (s->root == NULL) {
                p_fail(&p, 0, "empty CDDL specification (no rules)");
            } else {
                /* the root must be a type-like rule */
                const cddl_rule* root = s->root;
                if (root_is_group_rule(s, root, 0)) {
                    p_fail(&p, root->off,
                           "root rule '%.*s' is a group; wrap it in '[' ']' or '{' '}'",
                           (int)root->name.n, root->name.p);
                } else if (!resolve_refs(&p, &refs)) {
                    /* p_failed is set by resolve_refs */
                } else {
                    ok = 1;
                    for (const cddl_rule* r = s->rules; ok && r != NULL; r = r->next) {
                        ok = r->is_group ? check_group_controls(&p, r->group)
                                         : check_type_controls(&p, r->type);
                        if (ok) {
                            ok = check_rule_maps(&p, r);
                        }
                    }
                }
            }
        }
    }
    /* release the reference list */
    cddl_ref* r = refs.head;
    while (r != NULL) {
        cddl_ref* nx = r->next;
        free(r);
        r = nx;
    }
    free(p.toks);
    if (!ok) {
        YeptrisStatus st = YEPTRIS_ERROR_PARSE;
        if (p.oom) {
            yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0, "cddl compile: out of memory");
            st = YEPTRIS_ERROR_MEMORY;
        } else {
            uint32_t line = 0, col = 0;
            off_to_linecol(s->src, s->src_len, p.err_off, &line, &col);
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, line, col, p.err_off,
                          "CDDL compile error at line %u column %u: %s", line, col,
                          p.msg[0] != '\0' ? p.msg : "syntax error");
            st = YEPTRIS_ERROR_PARSE;
        }
        if (status != NULL) {
            *status = st;
        }
        yeptris_cddl_free(s);
        return NULL;
    }
    if (status != NULL) {
        *status = YEPTRIS_OK;
    }
    return s;
}

YEPTRIS_API void yeptris_cddl_free(yeptris_cddl* schema) {
    if (schema == NULL) {
        return;
    }
    cddl_chunk* c = (cddl_chunk*)schema->chunks;
    while (c != NULL) {
        cddl_chunk* nx = c->next;
        free(c);
        c = nx;
    }
    free(schema->src);
    free(schema);
}
