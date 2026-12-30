/* jsonpath_compile.c — RFC 9535 JSONPath query text -> the flat query IR.
 *
 * The grammar is RFC 9535's ABNF (§2): the root identifier, child and
 * descendant segments, the five selector kinds, the filter expression
 * grammar with its precedence (|| below && below basic expressions,
 * comparison operands limited to literals / singular queries / ValueType
 * function calls) and the five function extensions with their
 * well-typedness rules (§2.4.3). Well-formedness and validity are
 * properties of the query alone, independent of any document: every
 * syntax, range, arity, unknown-function and typing error is reported
 * here as an appended YeptrisStatus with a 1-based byte column.
 *
 * Decoded names and literal strings are copied into the expression's
 * pool (32-bit offsets, never pointers); segments, selectors and filter
 * expressions live in flat arrays (queries/segments/children committed
 * post-order so every range is contiguous).
 */

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/jsonpath.h>

#include "common/error.h"
#include "common/port.h"
#include "scan/json.h"

#include "query/jsonpath.h"

#define JP_MAX_DEPTH 256

/* ---- the function table (ordered by jp_func id) ------------------------- */

const jp_func_spec jp_functions[] = {
    /* name     id          min max  param types           result */
    {"length", JPF_LENGTH, 1, 1, {JPT_VALUE}, JPT_VALUE},
    {"count", JPF_COUNT, 1, 1, {JPT_NODES}, JPT_VALUE},
    {"match", JPF_MATCH, 2, 2, {JPT_VALUE, JPT_VALUE}, JPT_LOGICAL},
    {"search", JPF_SEARCH, 2, 2, {JPT_VALUE, JPT_VALUE}, JPT_LOGICAL},
    {"value", JPF_VALUE, 1, 1, {JPT_NODES}, JPT_VALUE},
};

const size_t jp_function_count = sizeof(jp_functions) / sizeof(jp_functions[0]);

static const char* jp_type_name(uint8_t t) {
    switch (t) {
    case JPT_VALUE:
        return "ValueType";
    case JPT_LOGICAL:
        return "LogicalType";
    case JPT_NODES:
        return "NodesType";
    default:
        return "value";
    }
}

/* ---- parser state + diagnostics ----------------------------------------- */

typedef struct jp_parser {
    yeptris_jsonpath* e;
    const char* s;
    size_t len;
    size_t pos;
    int depth;
    int suppress; /* tentative parses drop their syntax errors */
    YeptrisStatus err;
    size_t epos;
    char emsg[192];
} jp_parser;

static void jp_err(jp_parser* p, YeptrisStatus st, size_t at, const char* fmt, ...) {
    if (p->err != YEPTRIS_OK) {
        return;
    }
    if (p->suppress && st != YEPTRIS_ERROR_MEMORY) {
        return;
    }
    p->err = st;
    p->epos = at;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->emsg, sizeof(p->emsg), fmt, ap);
    va_end(ap);
}

static void jp_oom(jp_parser* p) {
    if (p->err != YEPTRIS_OK) {
        return;
    }
    p->err = YEPTRIS_ERROR_MEMORY;
    p->epos = p->pos;
    snprintf(p->emsg, sizeof(p->emsg), "out of memory");
}

/* ---- the expression pool ------------------------------------------------- */

static int jp_pool_put(yeptris_jsonpath* e, const char* bytes, size_t n, uint32_t* off) {
    if (n > UINT32_MAX || e->pool_len > (size_t)UINT32_MAX - n) {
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
    if (off != NULL) {
        *off = n != 0 ? (uint32_t)e->pool_len : 0;
    }
    if (n != 0) {
        memcpy(e->pool + e->pool_len, bytes, n);
        e->pool_len += n;
    }
    return 0;
}

/* ---- local (uncommitted) vectors ---------------------------------------- */

typedef struct jp_selvec {
    jp_selector* v;
    uint32_t n, cap;
} jp_selvec;

typedef struct jp_segvec {
    jp_segment* v;
    uint32_t n, cap;
} jp_segvec;

typedef struct jp_qparts {
    jp_selvec sels; /* relative selector indices until jp_commit_q */
    jp_segvec segs;
    uint8_t abs;
} jp_qparts;

static void jp_free_q(jp_qparts* q) {
    free(q->sels.v);
    free(q->segs.v);
    q->sels.v = NULL;
    q->sels.n = q->sels.cap = 0;
    q->segs.v = NULL;
    q->segs.n = q->segs.cap = 0;
}

static int jp_selvec_push(jp_parser* p, jp_selvec* v, jp_selector s) {
    if (v->n == v->cap) {
        size_t cap = v->cap ? (size_t)v->cap * 2 : 8;
        if (cap > UINT32_MAX / sizeof(*v->v)) {
            jp_oom(p);
            return -1;
        }
        jp_selector* grown = realloc(v->v, cap * sizeof(*grown));
        if (grown == NULL) {
            jp_oom(p);
            return -1;
        }
        v->v = grown;
        v->cap = (uint32_t)cap;
    }
    v->v[v->n++] = s;
    return 0;
}

static int jp_segvec_push(jp_parser* p, jp_segvec* v, jp_segment s) {
    if (v->n == v->cap) {
        size_t cap = v->cap ? (size_t)v->cap * 2 : 8;
        if (cap > UINT32_MAX / sizeof(*v->v)) {
            jp_oom(p);
            return -1;
        }
        jp_segment* grown = realloc(v->v, cap * sizeof(*grown));
        if (grown == NULL) {
            jp_oom(p);
            return -1;
        }
        v->v = grown;
        v->cap = (uint32_t)cap;
    }
    v->v[v->n++] = s;
    return 0;
}

/* ---- commits + expression nodes ----------------------------------------- */

static int jp_commit_sels(jp_parser* p, const jp_selector* sels, uint32_t n, uint32_t* off) {
    yeptris_jsonpath* e = p->e;
    if (n == 0) {
        *off = e->nsels;
        return 0;
    }
    if (n > UINT32_MAX - e->nsels) {
        jp_oom(p);
        return -1;
    }
    if (e->nsels + n > e->cap_sels) {
        size_t cap = e->cap_sels ? (size_t)e->cap_sels * 2 : 16;
        while (cap < (size_t)e->nsels + n) {
            if (cap > UINT32_MAX) {
                cap = UINT32_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < (size_t)e->nsels + n) {
            jp_oom(p);
            return -1;
        }
        jp_selector* grown = realloc(e->sels, cap * sizeof(*grown));
        if (grown == NULL) {
            jp_oom(p);
            return -1;
        }
        e->sels = grown;
        e->cap_sels = (uint32_t)cap;
    }
    *off = e->nsels;
    memcpy(e->sels + e->nsels, sels, (size_t)n * sizeof(*sels));
    e->nsels += n;
    return 0;
}

static int jp_commit_segs(jp_parser* p, const jp_segment* segs, uint32_t n, uint32_t* off) {
    yeptris_jsonpath* e = p->e;
    if (n == 0) {
        *off = e->nsegs;
        return 0;
    }
    if (n > UINT32_MAX - e->nsegs) {
        jp_oom(p);
        return -1;
    }
    if (e->nsegs + n > e->cap_segs) {
        size_t cap = e->cap_segs ? (size_t)e->cap_segs * 2 : 16;
        while (cap < (size_t)e->nsegs + n) {
            if (cap > UINT32_MAX) {
                cap = UINT32_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < (size_t)e->nsegs + n) {
            jp_oom(p);
            return -1;
        }
        jp_segment* grown = realloc(e->segs, cap * sizeof(*grown));
        if (grown == NULL) {
            jp_oom(p);
            return -1;
        }
        e->segs = grown;
        e->cap_segs = (uint32_t)cap;
    }
    *off = e->nsegs;
    memcpy(e->segs + e->nsegs, segs, (size_t)n * sizeof(*segs));
    e->nsegs += n;
    return 0;
}

static int jp_commit_kids(jp_parser* p, const uint32_t* kids, uint32_t n, uint32_t* off) {
    yeptris_jsonpath* e = p->e;
    if (n == 0) {
        *off = e->nkids;
        return 0;
    }
    if (n > UINT32_MAX - e->nkids) {
        jp_oom(p);
        return -1;
    }
    if (e->nkids + n > e->cap_kids) {
        size_t cap = e->cap_kids ? (size_t)e->cap_kids * 2 : 16;
        while (cap < (size_t)e->nkids + n) {
            if (cap > UINT32_MAX) {
                cap = UINT32_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < (size_t)e->nkids + n) {
            jp_oom(p);
            return -1;
        }
        uint32_t* grown = realloc(e->kids, cap * sizeof(*grown));
        if (grown == NULL) {
            jp_oom(p);
            return -1;
        }
        e->kids = grown;
        e->cap_kids = (uint32_t)cap;
    }
    *off = e->nkids;
    memcpy(e->kids + e->nkids, kids, (size_t)n * sizeof(*kids));
    e->nkids += n;
    return 0;
}

static uint32_t jp_add_expr(jp_parser* p, jp_expr ex) {
    yeptris_jsonpath* e = p->e;
    if (e->nexprs == UINT32_MAX) {
        jp_oom(p);
        return UINT32_MAX;
    }
    if (e->nexprs == e->cap_exprs) {
        size_t cap = e->cap_exprs ? (size_t)e->cap_exprs * 2 : 16;
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        if (cap <= e->nexprs) {
            jp_oom(p);
            return UINT32_MAX;
        }
        jp_expr* grown = realloc(e->exprs, cap * sizeof(*grown));
        if (grown == NULL) {
            jp_oom(p);
            return UINT32_MAX;
        }
        e->exprs = grown;
        e->cap_exprs = (uint32_t)cap;
    }
    uint32_t id = e->nexprs++;
    e->exprs[id] = ex;
    return id;
}

static uint32_t jp_mk_expr(jp_parser* p, uint8_t kind, uint8_t op, const uint32_t* kids,
                           uint32_t nkids) {
    jp_expr ex;
    memset(&ex, 0, sizeof(ex));
    ex.kind = kind;
    ex.op = op;
    if (jp_commit_kids(p, kids, nkids, &ex.kids_off) != 0) {
        return UINT32_MAX;
    }
    ex.kids_count = nkids;
    return jp_add_expr(p, ex);
}

/* Commits a parsed query's selectors and segments into the expression
 * (patching the relative selector offsets) and fills the node range. */
static int jp_commit_q(jp_parser* p, jp_qparts* q, uint32_t* seg_off, uint32_t* seg_count) {
    uint32_t base_sel = p->e->nsels;
    if (q->sels.n != 0) {
        if (jp_commit_sels(p, q->sels.v, q->sels.n, &base_sel) != 0) {
            jp_free_q(q);
            return -1;
        }
        for (uint32_t i = 0; i < q->segs.n; i++) {
            q->segs.v[i].sel_off += base_sel;
        }
    }
    if (q->segs.n != 0) {
        if (jp_commit_segs(p, q->segs.v, q->segs.n, seg_off) != 0) {
            jp_free_q(q);
            return -1;
        }
    } else {
        *seg_off = p->e->nsegs;
    }
    *seg_count = q->segs.n;
    jp_free_q(q);
    return 0;
}

/* ---- UTF-8 ---------------------------------------------------------------- */

static int jp_utf8_valid(const char* s, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned char b = (unsigned char)s[i];
        if (b < 0x80) {
            i++;
            continue;
        }
        size_t need;
        uint32_t cp;
        if (b >= 0xC2 && b <= 0xDF) {
            need = 1;
            cp = b & 0x1Fu;
        } else if (b >= 0xE0 && b <= 0xEF) {
            need = 2;
            cp = b & 0x0Fu;
        } else if (b >= 0xF0 && b <= 0xF4) {
            need = 3;
            cp = b & 0x07u;
        } else {
            return 0;
        }
        if (i + need >= n) {
            return 0;
        }
        for (size_t k = 1; k <= need; k++) {
            unsigned char cb = (unsigned char)s[i + k];
            if ((cb & 0xC0) != 0x80) {
                return 0;
            }
            cp = (cp << 6) | (cb & 0x3Fu);
        }
        if (need == 2 && cp < 0x800) {
            return 0;
        }
        if (need == 3 && (cp < 0x10000 || cp > 0x10FFFF)) {
            return 0;
        }
        if (cp >= 0xD800 && cp <= 0xDFFF) {
            return 0;
        }
        i += need + 1;
    }
    return 1;
}

/* Decodes a scalar at `pos` of a validated UTF-8 string. */
static uint32_t jp_utf8_at(const char* s, size_t pos, size_t* adv) {
    unsigned char b = (unsigned char)s[pos];
    if (b < 0x80) {
        *adv = 1;
        return b;
    }
    if ((b & 0xE0) == 0xC0) {
        *adv = 2;
        return ((uint32_t)(b & 0x1Fu) << 6) | ((unsigned char)s[pos + 1] & 0x3Fu);
    }
    if ((b & 0xF0) == 0xE0) {
        *adv = 3;
        return ((uint32_t)(b & 0x0Fu) << 12) | (((unsigned char)s[pos + 1] & 0x3Fu) << 6) |
               ((unsigned char)s[pos + 2] & 0x3Fu);
    }
    *adv = 4;
    return ((uint32_t)(b & 0x07u) << 18) | (((unsigned char)s[pos + 1] & 0x3Fu) << 12) |
           (((unsigned char)s[pos + 2] & 0x3Fu) << 6) | ((unsigned char)s[pos + 3] & 0x3Fu);
}

/* RFC 9535 blank space: only SP, HT, LF, CR (never U+00A0 or friends). */
static int jp_is_b(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static void jp_skip_s(jp_parser* p) {
    while (p->pos < p->len && jp_is_b(p->s[p->pos])) {
        p->pos++;
    }
}

static int jp_is_digit(char c) {
    return c >= '0' && c <= '9';
}

static int jp_hex4(const char* s, size_t pos, size_t len, uint32_t* out) {
    if (pos > len || len - pos < 4) {
        return 0;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < 4; i++) {
        char c = s[pos + i];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A' + 10);
        } else {
            return 0;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 1;
}

/* ---- literals ------------------------------------------------------------ */

/* Parses a quoted string-literal (RFC 9535 §2.3.1.1) and appends the
 * decoded bytes to the pool. */
static int jp_parse_string(jp_parser* p, uint32_t* off_out, uint32_t* len_out) {
    char quote = p->s[p->pos];
    p->pos++;
    size_t start_pool = p->e->pool_len;
    for (;;) {
        if (p->pos >= p->len) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: unterminated string");
            return -1;
        }
        unsigned char c = (unsigned char)p->s[p->pos];
        if (c == (unsigned char)quote) {
            p->pos++;
            break;
        }
        if (c < 0x20) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
                   "syntax error: unescaped control character in string");
            return -1;
        }
        if (c == '\\') {
            size_t esc = p->pos;
            p->pos++;
            if (p->pos >= p->len) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc, "syntax error: incomplete escape");
                return -1;
            }
            char e = p->s[p->pos++];
            char out[4];
            size_t on = 0;
            switch (e) {
            case 'b':
                out[0] = '\b';
                on = 1;
                break;
            case 'f':
                out[0] = '\f';
                on = 1;
                break;
            case 'n':
                out[0] = '\n';
                on = 1;
                break;
            case 'r':
                out[0] = '\r';
                on = 1;
                break;
            case 't':
                out[0] = '\t';
                on = 1;
                break;
            case '/':
                out[0] = '/';
                on = 1;
                break;
            case '\\':
                out[0] = '\\';
                on = 1;
                break;
            case '"':
                if (quote != '"') {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc,
                           "syntax error: \\\" is not a valid escape in a single-quoted string");
                    return -1;
                }
                out[0] = '"';
                on = 1;
                break;
            case '\'':
                if (quote != '\'') {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc,
                           "syntax error: \\' is not a valid escape in a double-quoted string");
                    return -1;
                }
                out[0] = '\'';
                on = 1;
                break;
            case 'u': {
                uint32_t cp = 0;
                if (!jp_hex4(p->s, p->pos, p->len, &cp)) {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc,
                           "syntax error: malformed \\u escape");
                    return -1;
                }
                p->pos += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    uint32_t lo = 0;
                    if (p->pos + 6 <= p->len && p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u' &&
                        jp_hex4(p->s, p->pos + 2, p->len, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                        p->pos += 6;
                    } else {
                        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc,
                               "syntax error: unpaired high surrogate escape in string");
                        return -1;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc,
                           "syntax error: unpaired low surrogate escape in string");
                    return -1;
                }
                if (cp < 0x80) {
                    out[on++] = (char)cp;
                } else if (cp < 0x800) {
                    out[on++] = (char)(0xC0 | (cp >> 6));
                    out[on++] = (char)(0x80 | (cp & 0x3F));
                } else if (cp < 0x10000) {
                    out[on++] = (char)(0xE0 | (cp >> 12));
                    out[on++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[on++] = (char)(0x80 | (cp & 0x3F));
                } else {
                    out[on++] = (char)(0xF0 | (cp >> 18));
                    out[on++] = (char)(0x80 | ((cp >> 12) & 0x3F));
                    out[on++] = (char)(0x80 | ((cp >> 6) & 0x3F));
                    out[on++] = (char)(0x80 | (cp & 0x3F));
                }
                break;
            }
            default:
                jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, esc,
                       "syntax error: invalid escape sequence in string");
                return -1;
            }
            if (on != 0 && jp_pool_put(p->e, out, on, NULL) != 0) {
                jp_oom(p);
                return -1;
            }
            continue;
        }
        /* a run of unescaped bytes (a whole UTF-8 scalar for non-ASCII) */
        size_t adv = 1;
        if (c >= 0x80) {
            (void)jp_utf8_at(p->s, p->pos, &adv);
        }
        if (jp_pool_put(p->e, p->s + p->pos, adv, NULL) != 0) {
            jp_oom(p);
            return -1;
        }
        p->pos += adv;
    }
    size_t total = p->e->pool_len - start_pool;
    *off_out = total != 0 ? (uint32_t)start_pool : 0;
    *len_out = (uint32_t)total;
    return 0;
}

static uint32_t jp_parse_number_literal(jp_parser* p) {
    size_t start = p->pos;
    size_t i = start;
    if (i < p->len && p->s[i] == '-') {
        i++;
    }
    if (i >= p->len || !jp_is_digit(p->s[i])) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start, "syntax error: malformed number literal");
        return UINT32_MAX;
    }
    if (p->s[i] == '0') {
        i++;
        if (i < p->len && jp_is_digit(p->s[i])) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start,
                   "syntax error: leading zero in number literal");
            return UINT32_MAX;
        }
    } else {
        while (i < p->len && jp_is_digit(p->s[i])) {
            i++;
        }
    }
    if (i < p->len && p->s[i] == '.') {
        i++;
        if (i >= p->len || !jp_is_digit(p->s[i])) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start,
                   "syntax error: fractional part requires a digit");
            return UINT32_MAX;
        }
        while (i < p->len && jp_is_digit(p->s[i])) {
            i++;
        }
    }
    if (i < p->len && (p->s[i] == 'e' || p->s[i] == 'E')) {
        i++;
        if (i < p->len && (p->s[i] == '+' || p->s[i] == '-')) {
            i++;
        }
        if (i >= p->len || !jp_is_digit(p->s[i])) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start,
                   "syntax error: exponent requires a digit");
            return UINT32_MAX;
        }
        while (i < p->len && jp_is_digit(p->s[i])) {
            i++;
        }
    }
    size_t span = i - start;
    size_t j = 0;
    int shape = 0;
    int64_t iv = 0;
    double dv = 0;
    if (!yep_json_number_scan(p->s + start, span, &j, &shape, &iv, &dv) || j != span) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start, "syntax error: malformed number literal");
        return UINT32_MAX;
    }
    p->pos = i;
    jp_expr ex;
    memset(&ex, 0, sizeof(ex));
    ex.kind = JPE_LITERAL;
    if (shape == 0) {
        ex.op = JPL_INT;
        ex.i1 = iv;
    } else {
        ex.op = JPL_FLOAT;
        ex.f = dv;
    }
    return jp_add_expr(p, ex);
}

/* Parses true/false/null; 1 ok, 0 not a keyword (no error set). */
static int jp_keyword_lit(const char* name, size_t n, int* val) {
    if (n == 4 && memcmp(name, "true", 4) == 0) {
        *val = 1;
        return 1;
    }
    if (n == 5 && memcmp(name, "false", 5) == 0) {
        *val = 0;
        return 1;
    }
    if (n == 4 && memcmp(name, "null", 4) == 0) {
        *val = 2;
        return 1;
    }
    return 0;
}

static uint32_t jp_mk_literal_bool(jp_parser* p, int b) {
    jp_expr ex;
    memset(&ex, 0, sizeof(ex));
    ex.kind = JPE_LITERAL;
    ex.op = JPL_BOOL;
    ex.i1 = b;
    return jp_add_expr(p, ex);
}

static uint32_t jp_mk_literal_null(jp_parser* p) {
    jp_expr ex;
    memset(&ex, 0, sizeof(ex));
    ex.kind = JPE_LITERAL;
    ex.op = JPL_NULL;
    return jp_add_expr(p, ex);
}

/* ---- forward declarations ----------------------------------------------- */

static uint32_t jp_parse_logical_or(jp_parser* p);
static uint32_t jp_parse_comparable(jp_parser* p);
static int jp_parse_query_segments(jp_parser* p, jp_qparts* q);

/* ---- selector / segment parsing ----------------------------------------- */

/* RFC 9535 `int` for index and slice bounds: 1 parsed, 0 no integer at
 * the position, -1 error set. */
static int jp_parse_int(jp_parser* p, int64_t* out) {
    size_t i = p->pos;
    if (i >= p->len) {
        return 0;
    }
    char c = p->s[i];
    if (c != '-' && !jp_is_digit(c)) {
        return 0;
    }
    size_t start = i;
    int neg = 0;
    if (c == '-') {
        neg = 1;
        i++;
        if (i >= p->len || !jp_is_digit(p->s[i])) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start, "syntax error: malformed integer");
            return -1;
        }
    }
    if (p->s[i] == '0') {
        i++;
        if (i < p->len && jp_is_digit(p->s[i])) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start,
                   "syntax error: leading zero in integer");
            return -1;
        }
        if (neg) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start,
                   "syntax error: negative zero is not an integer");
            return -1;
        }
    } else {
        while (i < p->len && jp_is_digit(p->s[i])) {
            i++;
        }
    }
    const uint64_t limit = 9007199254740991ull; /* 2^53 - 1 (I-JSON exact) */
    uint64_t mag = 0;
    int over = 0;
    for (size_t k = start + (size_t)neg; k < i; k++) {
        uint64_t d = (uint64_t)(p->s[k] - '0');
        if (mag > (limit - d) / 10) {
            over = 1;
            break;
        }
        mag = mag * 10 + d;
    }
    if (over || mag > limit) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_VALUE, start,
               "invalid value: integer %.*s is outside the I-JSON exact range", (int)(i - start),
               p->s + start);
        return -1;
    }
    *out = neg ? -(int64_t)mag : (int64_t)mag;
    p->pos = i;
    return 1;
}

/* member-name-shorthand = name-first *name-char (name-first adds "_" and
 * non-ASCII scalars to ALPHA; name-char adds DIGIT). 1 parsed, 0 not a
 * member-name start, -1 OOM. */
static int jp_parse_name_shorthand(jp_parser* p, uint32_t* off, uint32_t* len) {
    size_t start = p->pos;
    if (start >= p->len) {
        return 0;
    }
    size_t adv = 0;
    uint32_t cp = jp_utf8_at(p->s, start, &adv);
    int first_ok = (cp >= 'a' && cp <= 'z') || (cp >= 'A' && cp <= 'Z') || cp == '_' || cp >= 0x80;
    if (!first_ok) {
        return 0;
    }
    size_t i = start + adv;
    while (i < p->len) {
        uint32_t c2 = jp_utf8_at(p->s, i, &adv);
        int ok = (c2 >= 'a' && c2 <= 'z') || (c2 >= 'A' && c2 <= 'Z') || (c2 >= '0' && c2 <= '9') ||
                 c2 == '_' || c2 >= 0x80;
        if (!ok) {
            break;
        }
        i += adv;
    }
    if (jp_pool_put(p->e, p->s + start, i - start, off) != 0) {
        jp_oom(p);
        return -1;
    }
    *len = (uint32_t)(i - start);
    p->pos = i;
    return 1;
}

/* Parses one selector into the local selector vector `sels` (relative). */
static int jp_parse_selector(jp_parser* p, jp_selvec* sels) {
    jp_selector sel;
    memset(&sel, 0, sizeof(sel));
    if (p->pos >= p->len) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected a selector");
        return -1;
    }
    char c = p->s[p->pos];
    if (c == '\'' || c == '"') {
        if (jp_parse_string(p, &sel.name_off, &sel.name_len) != 0) {
            return -1;
        }
        sel.kind = JPS_NAME;
        return jp_selvec_push(p, sels, sel);
    }
    if (c == '*') {
        p->pos++;
        sel.kind = JPS_WILDCARD;
        return jp_selvec_push(p, sels, sel);
    }
    if (c == '?') {
        p->pos++;
        jp_skip_s(p);
        uint32_t expr = jp_parse_logical_or(p);
        if (expr == UINT32_MAX) {
            return -1;
        }
        sel.kind = JPS_FILTER;
        sel.expr = expr;
        return jp_selvec_push(p, sels, sel);
    }
    int64_t v = 0;
    int have_start = 0;
    if (c == '-' || jp_is_digit(c)) {
        if (jp_parse_int(p, &v) != 1) {
            return -1;
        }
        have_start = 1;
    }
    jp_skip_s(p);
    if (p->pos < p->len && p->s[p->pos] == ':') {
        p->pos++;
        jp_skip_s(p);
        int64_t endv = 0, stepv = 0;
        int have_end = 0, have_step = 0;
        if (p->pos < p->len && (p->s[p->pos] == '-' || jp_is_digit(p->s[p->pos]))) {
            if (jp_parse_int(p, &endv) != 1) {
                return -1;
            }
            have_end = 1;
        }
        jp_skip_s(p);
        if (p->pos < p->len && p->s[p->pos] == ':') {
            p->pos++;
            size_t save = p->pos;
            jp_skip_s(p);
            if (p->pos < p->len && (p->s[p->pos] == '-' || jp_is_digit(p->s[p->pos]))) {
                if (jp_parse_int(p, &stepv) != 1) {
                    return -1;
                }
                have_step = 1;
            } else {
                p->pos = save;
            }
        }
        sel.kind = JPS_SLICE;
        sel.flags =
            (uint8_t)((have_start ? JP_SLICE_HAS_START : 0) | (have_end ? JP_SLICE_HAS_END : 0) |
                      (have_step ? JP_SLICE_HAS_STEP : 0));
        sel.i1 = v;
        sel.i2 = endv;
        sel.i3 = stepv;
        return jp_selvec_push(p, sels, sel);
    }
    if (!have_start) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected a selector");
        return -1;
    }
    sel.kind = JPS_INDEX;
    sel.i1 = v;
    return jp_selvec_push(p, sels, sel);
}

static int jp_parse_bracketed_local(jp_parser* p, jp_qparts* q, int descendant, jp_segment* seg) {
    p->pos++; /* '[' */
    jp_skip_s(p);
    if (p->pos < p->len && p->s[p->pos] == ']') {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: empty segment");
        return -1;
    }
    uint32_t base = q->sels.n;
    for (;;) {
        if (jp_parse_selector(p, &q->sels) != 0) {
            return -1;
        }
        jp_skip_s(p);
        if (p->pos < p->len && p->s[p->pos] == ',') {
            p->pos++;
            jp_skip_s(p);
            continue;
        }
        break;
    }
    if (p->pos >= p->len || p->s[p->pos] != ']') {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected ']'");
        return -1;
    }
    p->pos++;
    memset(seg, 0, sizeof(*seg));
    seg->descendant = (uint8_t)(descendant != 0);
    seg->sel_off = base;
    seg->sel_count = q->sels.n - base;
    return 0;
}

/* Parses one segment into q (a general query's local parts). */
static int jp_parse_segment_local(jp_parser* p, jp_qparts* q, jp_segment* seg) {
    char c = p->s[p->pos];
    if (c == '[') {
        return jp_parse_bracketed_local(p, q, 0, seg);
    }
    if (c != '.') {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected a segment");
        return -1;
    }
    p->pos++;
    int descendant = 0;
    if (p->pos < p->len && p->s[p->pos] == '.') {
        p->pos++;
        descendant = 1;
        if (p->pos < p->len && p->s[p->pos] == '[') {
            return jp_parse_bracketed_local(p, q, 1, seg);
        }
    }
    if (p->pos < p->len && p->s[p->pos] == '*') {
        p->pos++;
        jp_selector sel;
        memset(&sel, 0, sizeof(sel));
        sel.kind = JPS_WILDCARD;
        uint32_t base = q->sels.n;
        if (jp_selvec_push(p, &q->sels, sel) != 0) {
            return -1;
        }
        memset(seg, 0, sizeof(*seg));
        seg->descendant = (uint8_t)descendant;
        seg->sel_off = base;
        seg->sel_count = 1;
        return 0;
    }
    uint32_t off = 0, len = 0;
    int rc = jp_parse_name_shorthand(p, &off, &len);
    if (rc < 0) {
        return -1;
    }
    if (rc == 0) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
               "syntax error: expected a member-name shorthand or wildcard");
        return -1;
    }
    jp_selector sel;
    memset(&sel, 0, sizeof(sel));
    sel.kind = JPS_NAME;
    sel.name_off = off;
    sel.name_len = len;
    uint32_t base = q->sels.n;
    if (jp_selvec_push(p, &q->sels, sel) != 0) {
        return -1;
    }
    memset(seg, 0, sizeof(*seg));
    seg->descendant = (uint8_t)descendant;
    seg->sel_off = base;
    seg->sel_count = 1;
    return 0;
}

/* segments = *(S segment); stops before a non-segment (restoring S). */
static int jp_parse_query_segments(jp_parser* p, jp_qparts* q) {
    for (;;) {
        size_t save = p->pos;
        jp_skip_s(p);
        if (p->pos >= p->len) {
            p->pos = save;
            break;
        }
        char c = p->s[p->pos];
        if (c != '[' && c != '.') {
            p->pos = save;
            break;
        }
        jp_segment seg;
        if (jp_parse_segment_local(p, q, &seg) != 0) {
            return -1;
        }
        if (jp_segvec_push(p, &q->segs, seg) != 0) {
            return -1;
        }
    }
    return 0;
}

/* Tries a singular-query (RFC 9535 §2.3.5.1: name-segment / index-segment
 * only, no spaces inside the brackets). 1 parsed (q filled, relative
 * selector offsets), 0 not singular (position restored), -1 error. */
static int jp_try_singular_query(jp_parser* p, jp_qparts* q) {
    memset(q, 0, sizeof(*q));
    size_t start = p->pos;
    if (start >= p->len) {
        return 0;
    }
    char r = p->s[start];
    if (r != '@' && r != '$') {
        return 0;
    }
    q->abs = (uint8_t)(r == '$');
    p->suppress++;
    p->pos = start + 1;
    for (;;) {
        size_t save = p->pos;
        jp_skip_s(p);
        if (p->pos >= p->len) {
            p->pos = save;
            break;
        }
        char c = p->s[p->pos];
        if (c == '[') {
            p->pos++;
            jp_selector sel;
            memset(&sel, 0, sizeof(sel));
            if (p->pos < p->len && (p->s[p->pos] == '\'' || p->s[p->pos] == '"')) {
                if (jp_parse_string(p, &sel.name_off, &sel.name_len) != 0) {
                    goto fail;
                }
                sel.kind = JPS_NAME;
            } else if (p->pos < p->len && (p->s[p->pos] == '-' || jp_is_digit(p->s[p->pos]))) {
                int64_t v = 0;
                if (jp_parse_int(p, &v) != 1) {
                    goto fail;
                }
                sel.kind = JPS_INDEX;
                sel.i1 = v;
            } else {
                goto fail;
            }
            if (p->pos >= p->len || p->s[p->pos] != ']') {
                goto fail;
            }
            p->pos++;
            jp_segment seg;
            memset(&seg, 0, sizeof(seg));
            seg.sel_off = q->sels.n;
            seg.sel_count = 1;
            if (jp_selvec_push(p, &q->sels, sel) != 0) {
                goto oom;
            }
            if (jp_segvec_push(p, &q->segs, seg) != 0) {
                goto oom;
            }
            continue;
        }
        if (c == '.') {
            p->pos++;
            uint32_t off = 0, len = 0;
            int rc = jp_parse_name_shorthand(p, &off, &len);
            if (rc < 0) {
                goto oom;
            }
            if (rc == 0) {
                goto fail;
            }
            jp_selector sel;
            memset(&sel, 0, sizeof(sel));
            sel.kind = JPS_NAME;
            sel.name_off = off;
            sel.name_len = len;
            jp_segment seg;
            memset(&seg, 0, sizeof(seg));
            seg.sel_off = q->sels.n;
            seg.sel_count = 1;
            if (jp_selvec_push(p, &q->sels, sel) != 0) {
                goto oom;
            }
            if (jp_segvec_push(p, &q->segs, seg) != 0) {
                goto oom;
            }
            continue;
        }
        p->pos = save;
        break;
    }
    p->suppress--;
    return 1;
fail:
    p->suppress--;
    if (p->err != YEPTRIS_OK) {
        jp_free_q(q);
        return -1;
    }
    p->pos = start;
    jp_free_q(q);
    return 0;
oom:
    p->suppress--;
    jp_free_q(q);
    return -1;
}

/* ---- function expressions ------------------------------------------------ */

/* Parses a function call; p->pos is at the '(' right after the name. */
static uint32_t jp_parse_function(jp_parser* p, const char* name, size_t nlen, size_t at,
                                  uint8_t* rtype_out) {
    const jp_func_spec* spec = NULL;
    for (size_t i = 0; i < jp_function_count; i++) {
        if (strlen(jp_functions[i].name) == nlen && memcmp(jp_functions[i].name, name, nlen) == 0) {
            spec = &jp_functions[i];
            break;
        }
    }
    if (spec == NULL) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_UNKNOWN_FUNCTION, at, "unknown function: '%.*s'",
               (int)nlen, name);
        return UINT32_MAX;
    }
    p->pos++; /* '(' */
    jp_skip_s(p);
    uint32_t kids[8];
    uint32_t nargs = 0;
    if (p->pos < p->len && p->s[p->pos] == ')') {
        p->pos++;
    } else {
        for (;;) {
            if (nargs >= spec->max_args) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_ARITY, at,
                       "invalid arity: function '%s' takes at most %u argument%s", spec->name,
                       (unsigned)spec->max_args, spec->max_args == 1 ? "" : "s");
                return UINT32_MAX;
            }
            if (nargs >= 8) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_ARITY, at,
                       "invalid arity: too many arguments for function '%s'", spec->name);
                return UINT32_MAX;
            }
            uint8_t pt = spec->param_types[nargs < 4 ? nargs : 3];
            uint32_t arg = UINT32_MAX;
            if (pt == JPT_VALUE) {
                arg = jp_parse_comparable(p);
            } else if (pt == JPT_NODES) {
                if (p->pos < p->len && (p->s[p->pos] == '@' || p->s[p->pos] == '$')) {
                    uint8_t abs = (uint8_t)(p->s[p->pos] == '$');
                    p->pos++;
                    jp_qparts q;
                    memset(&q, 0, sizeof(q));
                    if (jp_parse_query_segments(p, &q) != 0) {
                        jp_free_q(&q);
                        return UINT32_MAX;
                    }
                    uint32_t so = 0, sc = 0;
                    if (jp_commit_q(p, &q, &so, &sc) != 0) {
                        return UINT32_MAX;
                    }
                    jp_expr ex;
                    memset(&ex, 0, sizeof(ex));
                    ex.kind = JPE_NODES;
                    ex.flags = abs ? JP_Q_ABS : 0;
                    ex.seg_off = so;
                    ex.seg_count = sc;
                    arg = jp_add_expr(p, ex);
                } else {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, p->pos,
                           "invalid type: function '%s' argument %u expects a query (NodesType)",
                           spec->name, (unsigned)(nargs + 1));
                }
            } else {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, p->pos,
                       "invalid type: unsupported parameter type for function '%s'", spec->name);
            }
            if (arg == UINT32_MAX) {
                return UINT32_MAX;
            }
            kids[nargs++] = arg;
            jp_skip_s(p);
            if (p->pos < p->len && p->s[p->pos] == ')') {
                p->pos++;
                break;
            }
            if (p->pos < p->len && p->s[p->pos] == ',') {
                p->pos++;
                jp_skip_s(p);
                continue;
            }
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
                   "syntax error: expected ',' or ')' in function call");
            return UINT32_MAX;
        }
    }
    if (nargs < spec->min_args) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_ARITY, at,
               "invalid arity: function '%s' takes at least %u argument%s", spec->name,
               (unsigned)spec->min_args, spec->min_args == 1 ? "" : "s");
        return UINT32_MAX;
    }
    *rtype_out = spec->result_type;
    return jp_mk_expr(p, JPE_FUNC, spec->id, kids, nargs);
}

/* ---- comparable / basic logical expressions ------------------------------ */

static int jp_read_ident(jp_parser* p, const char** name, size_t* nlen, size_t* at) {
    if (p->pos >= p->len || !(p->s[p->pos] >= 'a' && p->s[p->pos] <= 'z')) {
        return 0;
    }
    size_t start = p->pos;
    p->pos++;
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
            p->pos++;
        } else {
            break;
        }
    }
    *name = p->s + start;
    *nlen = p->pos - start;
    *at = start;
    return 1;
}

static int jp_cmp_op_at(const jp_parser* p, uint8_t* op, size_t* oplen) {
    if (p->pos >= p->len) {
        return 0;
    }
    char a = p->s[p->pos];
    char b = p->pos + 1 < p->len ? p->s[p->pos + 1] : '\0';
    if (a == '=' && b == '=') {
        *op = JP_CMP_EQ;
        *oplen = 2;
        return 1;
    }
    if (a == '!' && b == '=') {
        *op = JP_CMP_NE;
        *oplen = 2;
        return 1;
    }
    if (a == '<' && b == '=') {
        *op = JP_CMP_LTE;
        *oplen = 2;
        return 1;
    }
    if (a == '>' && b == '=') {
        *op = JP_CMP_GTE;
        *oplen = 2;
        return 1;
    }
    if (a == '<') {
        *op = JP_CMP_LT;
        *oplen = 1;
        return 1;
    }
    if (a == '>') {
        *op = JP_CMP_GT;
        *oplen = 1;
        return 1;
    }
    return 0;
}

/* comparable = literal / singular-query / ValueType function-expr. */
static uint32_t jp_parse_comparable(jp_parser* p) {
    if (p->pos >= p->len) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
               "syntax error: expected a comparable value");
        return UINT32_MAX;
    }
    char c = p->s[p->pos];
    if (c == '\'' || c == '"') {
        uint32_t off = 0, len = 0;
        if (jp_parse_string(p, &off, &len) != 0) {
            return UINT32_MAX;
        }
        jp_expr ex;
        memset(&ex, 0, sizeof(ex));
        ex.kind = JPE_LITERAL;
        ex.op = JPL_STRING;
        ex.str_off = off;
        ex.str_len = len;
        return jp_add_expr(p, ex);
    }
    if (c == '-' || jp_is_digit(c)) {
        return jp_parse_number_literal(p);
    }
    if (c >= 'a' && c <= 'z') {
        const char* name = NULL;
        size_t nlen = 0, at = 0;
        (void)jp_read_ident(p, &name, &nlen, &at);
        if (p->pos < p->len && p->s[p->pos] == '(') {
            uint8_t rtype = 0;
            uint32_t fid = jp_parse_function(p, name, nlen, at, &rtype);
            if (fid == UINT32_MAX) {
                return UINT32_MAX;
            }
            if (rtype != JPT_VALUE) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, at,
                       "invalid type: function '%.*s' returns %s and cannot be a comparison "
                       "operand",
                       (int)nlen, name, jp_type_name(rtype));
                return UINT32_MAX;
            }
            return fid;
        }
        int kw = 0;
        if (jp_keyword_lit(name, nlen, &kw)) {
            if (kw == 0) {
                return jp_mk_literal_bool(p, 0);
            }
            if (kw == 1) {
                return jp_mk_literal_bool(p, 1);
            }
            return jp_mk_literal_null(p);
        }
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, at, "syntax error: unexpected identifier '%.*s'",
               (int)nlen, name);
        return UINT32_MAX;
    }
    if (c == '@' || c == '$') {
        size_t start = p->pos;
        jp_qparts q;
        int rc = jp_try_singular_query(p, &q);
        if (rc < 0) {
            return UINT32_MAX;
        }
        if (rc == 0) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, start,
                   "invalid type: a comparison operand must be a singular query");
            return UINT32_MAX;
        }
        uint8_t abs = q.abs;
        uint32_t so = 0, sc = 0;
        if (jp_commit_q(p, &q, &so, &sc) != 0) {
            return UINT32_MAX;
        }
        jp_expr ex;
        memset(&ex, 0, sizeof(ex));
        ex.kind = JPE_SINGULAR;
        ex.flags = abs ? JP_Q_ABS : 0;
        ex.seg_off = so;
        ex.seg_count = sc;
        return jp_add_expr(p, ex);
    }
    jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected a comparable value");
    return UINT32_MAX;
}

/* A general query (root + segments) as a JPE_NODES expression. */
static uint32_t jp_parse_nodes_query(jp_parser* p) {
    if (p->pos >= p->len || (p->s[p->pos] != '@' && p->s[p->pos] != '$')) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected a query");
        return UINT32_MAX;
    }
    uint8_t abs = (uint8_t)(p->s[p->pos] == '$');
    p->pos++;
    jp_qparts q;
    memset(&q, 0, sizeof(q));
    if (jp_parse_query_segments(p, &q) != 0) {
        jp_free_q(&q);
        return UINT32_MAX;
    }
    uint32_t so = 0, sc = 0;
    if (jp_commit_q(p, &q, &so, &sc) != 0) {
        return UINT32_MAX;
    }
    jp_expr ex;
    memset(&ex, 0, sizeof(ex));
    ex.kind = JPE_NODES;
    ex.flags = abs ? JP_Q_ABS : 0;
    ex.seg_off = so;
    ex.seg_count = sc;
    return jp_add_expr(p, ex);
}

static uint32_t jp_mk_cmp(jp_parser* p, uint8_t op, uint32_t left, uint32_t right) {
    uint32_t kids[2] = {left, right};
    return jp_mk_expr(p, JPE_CMP, op, kids, 2);
}

static uint32_t jp_parse_basic(jp_parser* p) {
    if (p->depth >= JP_MAX_DEPTH) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
               "syntax error: expression nesting exceeds the limit");
        return UINT32_MAX;
    }
    p->depth++;
    uint32_t result = UINT32_MAX;
    if (p->pos >= p->len) {
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
               "syntax error: unexpected end of filter expression");
        goto done;
    }
    char c = p->s[p->pos];
    if (c == '(') {
        p->pos++;
        jp_skip_s(p);
        result = jp_parse_logical_or(p);
        if (result == UINT32_MAX) {
            goto done;
        }
        jp_skip_s(p);
        if (p->pos >= p->len || p->s[p->pos] != ')') {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected ')'");
            result = UINT32_MAX;
            goto done;
        }
        p->pos++;
        goto done;
    }
    if (c == '!') {
        size_t bang = p->pos;
        p->pos++;
        jp_skip_s(p);
        if (p->pos >= p->len) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, bang,
                   "syntax error: expected an expression after '!'");
            goto done;
        }
        char d = p->s[p->pos];
        if (d == '(') {
            p->pos++;
            jp_skip_s(p);
            uint32_t inner = jp_parse_logical_or(p);
            if (inner == UINT32_MAX) {
                goto done;
            }
            jp_skip_s(p);
            if (p->pos >= p->len || p->s[p->pos] != ')') {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos, "syntax error: expected ')'");
                goto done;
            }
            p->pos++;
            uint32_t kids[1] = {inner};
            result = jp_mk_expr(p, JPE_NOT, 0, kids, 1);
            goto done;
        }
        if (d == '@' || d == '$') {
            uint32_t qnode = jp_parse_nodes_query(p);
            if (qnode == UINT32_MAX) {
                goto done;
            }
            uint32_t kids[1] = {qnode};
            result = jp_mk_expr(p, JPE_NOT, 0, kids, 1);
            goto done;
        }
        if (d >= 'a' && d <= 'z') {
            const char* name = NULL;
            size_t nlen = 0, at = 0;
            (void)jp_read_ident(p, &name, &nlen, &at);
            if (p->pos >= p->len || p->s[p->pos] != '(') {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, at,
                       "syntax error: unexpected identifier '%.*s'", (int)nlen, name);
                goto done;
            }
            uint8_t rtype = 0;
            uint32_t fid = jp_parse_function(p, name, nlen, at, &rtype);
            if (fid == UINT32_MAX) {
                goto done;
            }
            if (rtype != JPT_LOGICAL && rtype != JPT_NODES) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, at,
                       "invalid type: function '%.*s' returns %s and cannot be a test expression",
                       (int)nlen, name, jp_type_name(rtype));
                goto done;
            }
            size_t save = p->pos;
            jp_skip_s(p);
            uint8_t op = 0;
            size_t ol = 0;
            if (jp_cmp_op_at(p, &op, &ol)) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, p->pos,
                       "invalid type: function '%.*s' result (%s) cannot be compared", (int)nlen,
                       name, jp_type_name(rtype));
                goto done;
            }
            p->pos = save;
            uint32_t kids[1] = {fid};
            result = jp_mk_expr(p, JPE_NOT, 0, kids, 1);
            goto done;
        }
        jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, bang,
               "syntax error: unexpected character after '!'");
        goto done;
    }
    if (c == '@' || c == '$') {
        size_t start = p->pos;
        jp_qparts q;
        int rc = jp_try_singular_query(p, &q);
        if (rc < 0) {
            goto done;
        }
        if (rc == 1) {
            size_t after = p->pos;
            jp_skip_s(p);
            uint8_t op = 0;
            size_t ol = 0;
            if (jp_cmp_op_at(p, &op, &ol)) {
                p->pos += ol;
                jp_skip_s(p);
                uint32_t right = jp_parse_comparable(p);
                if (right == UINT32_MAX) {
                    jp_free_q(&q);
                    goto done;
                }
                uint8_t abs = q.abs;
                uint32_t so = 0, sc = 0;
                if (jp_commit_q(p, &q, &so, &sc) != 0) {
                    goto done;
                }
                jp_expr ex;
                memset(&ex, 0, sizeof(ex));
                ex.kind = JPE_SINGULAR;
                ex.flags = abs ? JP_Q_ABS : 0;
                ex.seg_off = so;
                ex.seg_count = sc;
                uint32_t left = jp_add_expr(p, ex);
                if (left == UINT32_MAX) {
                    goto done;
                }
                result = jp_mk_cmp(p, op, left, right);
                goto done;
            }
            p->pos = after;
            jp_free_q(&q);
            p->pos = start;
        }
        uint32_t qnode = jp_parse_nodes_query(p);
        if (qnode == UINT32_MAX) {
            goto done;
        }
        size_t save = p->pos;
        jp_skip_s(p);
        uint8_t op = 0;
        size_t ol = 0;
        if (jp_cmp_op_at(p, &op, &ol)) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, start,
                   "invalid type: a non-singular query cannot be a comparison operand");
            goto done;
        }
        p->pos = save;
        result = qnode;
        goto done;
    }
    if (c == '\'' || c == '"' || c == '-' || jp_is_digit(c) || (c >= 'a' && c <= 'z')) {
        size_t start = p->pos;
        if (c >= 'a' && c <= 'z') {
            const char* name = NULL;
            size_t nlen = 0, at = 0;
            (void)jp_read_ident(p, &name, &nlen, &at);
            if (p->pos < p->len && p->s[p->pos] == '(') {
                uint8_t rtype = 0;
                uint32_t fid = jp_parse_function(p, name, nlen, at, &rtype);
                if (fid == UINT32_MAX) {
                    goto done;
                }
                if (rtype == JPT_VALUE) {
                    size_t save = p->pos;
                    jp_skip_s(p);
                    uint8_t op = 0;
                    size_t ol = 0;
                    if (!jp_cmp_op_at(p, &op, &ol)) {
                        p->pos = save;
                        jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, at,
                               "invalid type: function '%.*s' returns a ValueType and must be "
                               "compared",
                               (int)nlen, name);
                        goto done;
                    }
                    p->pos += ol;
                    jp_skip_s(p);
                    uint32_t right = jp_parse_comparable(p);
                    if (right == UINT32_MAX) {
                        goto done;
                    }
                    result = jp_mk_cmp(p, op, fid, right);
                    goto done;
                }
                if (rtype != JPT_LOGICAL && rtype != JPT_NODES) {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, at,
                           "invalid type: function '%.*s' returns %s and cannot be a test "
                           "expression",
                           (int)nlen, name, jp_type_name(rtype));
                    goto done;
                }
                size_t save = p->pos;
                jp_skip_s(p);
                uint8_t op = 0;
                size_t ol = 0;
                if (jp_cmp_op_at(p, &op, &ol)) {
                    jp_err(p, YEPTRIS_ERROR_JSONPATH_TYPE, p->pos,
                           "invalid type: function '%.*s' result (%s) cannot be compared",
                           (int)nlen, name, jp_type_name(rtype));
                    goto done;
                }
                p->pos = save;
                result = fid;
                goto done;
            }
            int kw = 0;
            if (!jp_keyword_lit(name, nlen, &kw)) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, at,
                       "syntax error: unexpected identifier '%.*s'", (int)nlen, name);
                goto done;
            }
            uint32_t lit = kw == 2 ? jp_mk_literal_null(p) : jp_mk_literal_bool(p, kw);
            if (lit == UINT32_MAX) {
                goto done;
            }
            jp_skip_s(p);
            uint8_t op = 0;
            size_t ol = 0;
            if (!jp_cmp_op_at(p, &op, &ol)) {
                jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, at,
                       "syntax error: literal '%.*s' must be compared", (int)nlen, name);
                goto done;
            }
            p->pos += ol;
            jp_skip_s(p);
            uint32_t right = jp_parse_comparable(p);
            if (right == UINT32_MAX) {
                goto done;
            }
            result = jp_mk_cmp(p, op, lit, right);
            goto done;
        }
        uint32_t left = jp_parse_comparable(p);
        if (left == UINT32_MAX) {
            goto done;
        }
        jp_skip_s(p);
        uint8_t op = 0;
        size_t ol = 0;
        if (!jp_cmp_op_at(p, &op, &ol)) {
            jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, start,
                   "syntax error: literal must be compared");
            goto done;
        }
        p->pos += ol;
        jp_skip_s(p);
        uint32_t right = jp_parse_comparable(p);
        if (right == UINT32_MAX) {
            goto done;
        }
        result = jp_mk_cmp(p, op, left, right);
        goto done;
    }
    jp_err(p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p->pos,
           "syntax error: unexpected character in filter expression");
done:
    p->depth--;
    return result;
}

static uint32_t jp_parse_logical_and(jp_parser* p) {
    uint32_t left = jp_parse_basic(p);
    if (left == UINT32_MAX) {
        return UINT32_MAX;
    }
    for (;;) {
        if (p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        size_t save = p->pos;
        jp_skip_s(p);
        if (p->pos + 1 < p->len && p->s[p->pos] == '&' && p->s[p->pos + 1] == '&') {
            p->pos += 2;
            jp_skip_s(p);
            uint32_t right = jp_parse_basic(p);
            if (right == UINT32_MAX) {
                return UINT32_MAX;
            }
            uint32_t kids[2] = {left, right};
            left = jp_mk_expr(p, JPE_AND, 0, kids, 2);
            if (left == UINT32_MAX) {
                return UINT32_MAX;
            }
        } else {
            p->pos = save;
            break;
        }
    }
    return left;
}

static uint32_t jp_parse_logical_or(jp_parser* p) {
    uint32_t left = jp_parse_logical_and(p);
    if (left == UINT32_MAX) {
        return UINT32_MAX;
    }
    for (;;) {
        if (p->err != YEPTRIS_OK) {
            return UINT32_MAX;
        }
        size_t save = p->pos;
        jp_skip_s(p);
        if (p->pos + 1 < p->len && p->s[p->pos] == '|' && p->s[p->pos + 1] == '|') {
            p->pos += 2;
            jp_skip_s(p);
            uint32_t right = jp_parse_logical_and(p);
            if (right == UINT32_MAX) {
                return UINT32_MAX;
            }
            uint32_t kids[2] = {left, right};
            left = jp_mk_expr(p, JPE_OR, 0, kids, 2);
            if (left == UINT32_MAX) {
                return UINT32_MAX;
            }
        } else {
            p->pos = save;
            break;
        }
    }
    return left;
}

/* ---- entry points -------------------------------------------------------- */

static yeptris_jsonpath* jp_do_compile(const char* s, size_t len, YeptrisStatus* st) {
    yeptris_jsonpath* e = calloc(1, sizeof(*e));
    if (e == NULL) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    if (!jp_utf8_valid(s, len)) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 1, 1, 0,
                      "syntax error: query is not valid UTF-8");
        if (st != NULL) {
            *st = YEPTRIS_ERROR_JSONPATH_SYNTAX;
        }
        jp_expr_destroy(e);
        return NULL;
    }
    jp_parser p;
    memset(&p, 0, sizeof(p));
    p.e = e;
    p.s = s;
    p.len = len;
    p.err = YEPTRIS_OK;
    jp_qparts q;
    memset(&q, 0, sizeof(q));
    if (len == 0) {
        jp_err(&p, YEPTRIS_ERROR_JSONPATH_SYNTAX, 0, "syntax error: empty query");
        goto failed;
    }
    if (s[0] != '$') {
        jp_err(&p, YEPTRIS_ERROR_JSONPATH_SYNTAX, 0, "syntax error: a query must begin with '$'");
        goto failed;
    }
    p.pos = 1;
    if (jp_parse_query_segments(&p, &q) != 0) {
        jp_free_q(&q);
        goto failed;
    }
    uint32_t so = 0, sc = 0;
    if (jp_commit_q(&p, &q, &so, &sc) != 0) {
        goto failed;
    }
    if (p.pos != len) {
        jp_err(&p, YEPTRIS_ERROR_JSONPATH_SYNTAX, p.pos, "syntax error: unexpected trailing input");
        goto failed;
    }
    e->top_off = so;
    e->top_count = sc;
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    return e;
failed: {
    YeptrisStatus est = p.err != YEPTRIS_OK ? p.err : YEPTRIS_ERROR_INTERNAL;
    yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 1, (uint32_t)(p.epos + 1), p.epos, "%s",
                  p.emsg[0] ? p.emsg : "syntax error");
    if (st != NULL) {
        *st = est;
    }
    jp_expr_destroy(e);
    return NULL;
}
}

yeptris_jsonpath* jp_compile(const char* expr, size_t len, YeptrisStatus* st) {
    return jp_do_compile(expr, len, st);
}

YEPTRIS_API yeptris_jsonpath* yeptris_jsonpath_compile(const char* expr, size_t len,
                                                       YeptrisStatus* st) {
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    if (expr == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 1, 1, 0, "invalid argument: NULL query");
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    if (len > (size_t)UINT32_MAX) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 1, 1, 0,
                      "invalid argument: query is too long");
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    return jp_do_compile(expr, len, st);
}

void jp_expr_destroy(yeptris_jsonpath* e) {
    if (e == NULL) {
        return;
    }
    free(e->pool);
    free(e->segs);
    free(e->sels);
    free(e->exprs);
    free(e->kids);
    free(e);
}

YEPTRIS_API void yeptris_jsonpath_free(yeptris_jsonpath* expr) {
    jp_expr_destroy(expr);
}
