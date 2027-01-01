/* parse.c — TOML 1.0.0 parse over the shared DOM (#1950).
 *
 * Bytes -> the same DOM JSON and YAML build. A hand-written recursive-
 * descent parser (the grammar is small; nesting is depth-guarded) with
 * the TOML 1.0.0 table/dotted-key redefinition rules enforced through a
 * per-node flag side table:
 *   - a [table] header defines a mapping once; an implicit super-table
 *     created by a deeper header path may later be explicitly defined
 *   - dotted keys define the tables they create; a dotted key may
 *     traverse a dotted/implicit table but never an explicit table,
 *     an inline table, or a value (/array) — and traversing an
 *     implicit table turns it dotted (so a later [header] naming it
 *     is a redefinition)
 *   - inline tables are sealed: no newline (outside values), no
 *     comment, no trailing comma, and no later extension
 *   - [[arrays of tables]] append a fresh mapping element; a header
 *     path traverses an array of tables through its last element; a
 *     plain array and an AoT conflict with a table header in either
 *     direction
 *
 * Representation ledger: strings/basic escapes as in the public header;
 * integers normalize to canonical decimal INT text (overflow past the
 * 64-bit signed range is a parse error); floats validate the TOML
 * grammar, strip underscores/sign and convert through the JSON number
 * kernel (SSOT), then format shortest round-trip (Infinity/NaN words);
 * the four date/time kinds keep the source text verbatim with tag_id
 * YEPTRIS_TAG_TIMESTAMP and tag text "toml:<kind>".
 *
 * Rendering diagnostics: every failure carries 1-based line:col (and
 * the byte offset) on yeptris_last_error().
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/resolve.h>
#include <yeptris/toml.h>

#include "../common/error.h"
#include "../doc.h"
#include "../dom/dom.h"
#include "../emit/float/api.h"
#include "../encoding/encoding.h"
#include "../memory/allocator.h"
#include "../scan/json.h"

/* table-semantics flags (per created node, indexed by node id) */
#define TMF_EXPLICIT 1u /* mapping defined by a [table] header */
#define TMF_IMPLICIT 2u /* mapping created as a header super-table */
#define TMF_DOTTED 4u   /* mapping created/traversed by a dotted key */
#define TMF_INLINE 8u   /* inline table literal (sealed) */
#define TMF_AOT 16u     /* sequence created by [[array of tables]] */

#define TOML_TAG_ODT "toml:offset-datetime"
#define TOML_TAG_LDT "toml:local-datetime"
#define TOML_TAG_LD "toml:local-date"
#define TOML_TAG_LT "toml:local-time"

static const struct {
    const char* s;
    uint32_t n;
} k_date_tags[4] = {
    {TOML_TAG_ODT, (uint32_t)(sizeof(TOML_TAG_ODT) - 1)},
    {TOML_TAG_LDT, (uint32_t)(sizeof(TOML_TAG_LDT) - 1)},
    {TOML_TAG_LD, (uint32_t)(sizeof(TOML_TAG_LD) - 1)},
    {TOML_TAG_LT, (uint32_t)(sizeof(TOML_TAG_LT) - 1)},
};

enum { TD_ODT = 0, TD_LDT = 1, TD_LD = 2, TD_LT = 3 };

#define TOML_NEST_MAX 256 /* recursive array/inline-table depth guard */

typedef struct {
    char* p;
    size_t len, cap;
} yep_tbuf;

typedef struct {
    const unsigned char* p;
    size_t len;
    size_t i;
    uint32_t line, col;         /* 1-based */
    uint32_t tok_line, tok_col; /* token-start diagnostics override */
    size_t tok_i;
    int use_tok_pos;
    YeptrisStatus status;
    int failed;
    yep_dom* d;
    uint8_t* nflags;
    uint16_t* ndepth;
    uint32_t ncap;
    uint32_t root;
    uint32_t cur;
    int nest;
    yep_tbuf sb;
} yep_tparser;

/* ---- position + error helpers --------------------------------------- */

static int t_err(yep_tparser* t, yep_err_code code, YeptrisStatus st, const char* what) {
    if (!t->failed) {
        uint32_t line = t->use_tok_pos ? t->tok_line : t->line;
        uint32_t col = t->use_tok_pos ? t->tok_col : t->col;
        size_t off = t->use_tok_pos ? t->tok_i : t->i;
        yep_error_set(yep_error_tls(), code, line, col, off, "%s at line %u, column %u", what, line,
                      col);
        t->status = st;
        t->failed = 1;
    }
    return 0;
}

/* A scalar token's internal failures report the token's first byte
 * (the start line:col), not wherever inside it the scan stopped. */
static void t_tok_begin(yep_tparser* t) {
    t->tok_line = t->line;
    t->tok_col = t->col;
    t->tok_i = t->i;
    t->use_tok_pos = 1;
}

static void t_tok_end(yep_tparser* t) {
    t->use_tok_pos = 0;
}

#define T_ERR(t, what) t_err((t), YEP_ERR_UNEXPECTED, YEPTRIS_ERROR_PARSE, (what))

static int t_oom(yep_tparser* t) {
    return t_err(t, YEP_ERR_MEMORY, YEPTRIS_ERROR_MEMORY, "out of memory");
}

static int t_depth_fail(yep_tparser* t) {
    return t_err(t, YEP_ERR_DEPTH, YEPTRIS_ERROR_DEPTH, "nesting exceeds the depth guard");
}

static int t_eof(const yep_tparser* t) {
    return t->i >= t->len;
}

static uint8_t t_peek(const yep_tparser* t) {
    return t->i < t->len ? t->p[t->i] : 0;
}

static uint8_t t_peek_at(const yep_tparser* t, size_t k) {
    return t->i + k < t->len ? t->p[t->i + k] : 0;
}

static uint8_t t_byte_at(const yep_tparser* t, size_t at) {
    return at < t->len ? t->p[at] : 0;
}

static void t_adv(yep_tparser* t) {
    unsigned char c = t->p[t->i++];
    if (c == '\n') {
        t->line++;
        t->col = 1;
    } else {
        t->col++;
    }
}

static void t_ws(yep_tparser* t) {
    while (!t_eof(t) && (t_peek(t) == ' ' || t_peek(t) == '\t')) {
        t_adv(t);
    }
}

static int t_at_newline(const yep_tparser* t) {
    if (t_eof(t)) {
        return 0;
    }
    if (t_peek(t) == '\n') {
        return 1;
    }
    return t_peek(t) == '\r' && t_peek_at(t, 1) == '\n';
}

static void t_newline(yep_tparser* t) {
    if (t_peek(t) == '\r') {
        t_adv(t);
    }
    t_adv(t);
}

static int t_is_digit(uint8_t c) {
    return c >= '0' && c <= '9';
}

static int t_is_bare(uint8_t c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-';
}

/* Lexical boundary of a bare scalar token (value context). */
static int t_is_token_delim(uint8_t c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || c == ']' || c == '}' ||
           c == '#';
}

static int t_value_end_ok(const yep_tparser* t) {
    return t_eof(t) || t_is_token_delim(t_peek(t));
}

/* ---- scratch buffer -------------------------------------------------- */

static int t_sb_reserve(yep_tparser* t, size_t need) {
    if (t->failed) {
        return 0;
    }
    if (t->sb.cap >= need) {
        return 1;
    }
    size_t cap = t->sb.cap ? t->sb.cap : 64;
    while (cap < need) {
        if (cap > (size_t)-1 / 2) {
            return t_oom(t);
        }
        cap *= 2;
    }
    char* np = realloc(t->sb.p, cap);
    if (np == NULL) {
        return t_oom(t);
    }
    t->sb.p = np;
    t->sb.cap = cap;
    return 1;
}

static int t_sb_put(yep_tparser* t, const void* p, size_t n) {
    if (n == 0) {
        return 1;
    }
    if (!t_sb_reserve(t, t->sb.len + n)) {
        return 0;
    }
    memcpy(t->sb.p + t->sb.len, p, n);
    t->sb.len += n;
    return 1;
}

static int t_sb_putc(yep_tparser* t, unsigned char c) {
    return t_sb_put(t, &c, 1);
}

static int t_utf8_put(yep_tparser* t, uint32_t cp) {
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
        if (cp >= 0xD800u && cp <= 0xDFFFu) {
            return T_ERR(t, "Unicode escape names a surrogate");
        }
        b[0] = (char)(0xE0u | (cp >> 12));
        b[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[2] = (char)(0x80u | (cp & 0x3Fu));
        n = 3;
    } else if (cp <= 0x10FFFFu) {
        b[0] = (char)(0xF0u | (cp >> 18));
        b[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
        b[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
        b[3] = (char)(0x80u | (cp & 0x3Fu));
        n = 4;
    } else {
        return T_ERR(t, "Unicode escape out of range");
    }
    return t_sb_put(t, b, n);
}

/* ---- DOM helpers ----------------------------------------------------- */

static int t_track(yep_tparser* t, uint32_t id, uint8_t flags, uint16_t depth) {
    if (t->failed) {
        return 0;
    }
    if (id >= t->ncap) {
        uint32_t old_cap = t->ncap;
        uint32_t cap = old_cap ? old_cap : 64;
        while (cap <= id) {
            if (cap > UINT32_MAX / 2) {
                return t_oom(t);
            }
            cap *= 2;
        }
        uint8_t* nf = realloc(t->nflags, cap);
        if (nf == NULL) {
            return t_oom(t);
        }
        t->nflags = nf;
        uint16_t* nd = realloc(t->ndepth, (size_t)cap * sizeof(uint16_t));
        if (nd == NULL) {
            return t_oom(t);
        }
        t->ndepth = nd;
        memset(t->nflags + old_cap, 0, cap - old_cap);
        memset(t->ndepth + old_cap, 0, (size_t)(cap - old_cap) * sizeof(uint16_t));
        t->ncap = cap;
    }
    t->nflags[id] = flags;
    t->ndepth[id] = depth;
    return 1;
}

static int t_depth_ok(yep_tparser* t, uint16_t depth) {
    if (depth >= YEP_DOM_MAX_DEPTH) {
        return t_depth_fail(t);
    }
    return 1;
}

/* Creates a scalar node (value copied to the DOM arena; tag optional). */
static uint32_t t_mk_scalar(yep_tparser* t, const char* text, size_t n, uint8_t style,
                            uint8_t implicit, uint8_t tag_id, const char* tag, uint32_t tag_len,
                            uint16_t depth) {
    if (!t_depth_ok(t, depth)) {
        return UINT32_MAX;
    }
    if (t->d->oom) {
        t_oom(t);
        return UINT32_MAX;
    }
    yep_view tagv;
    const yep_view* tagp = NULL;
    if (tag != NULL) {
        tagv.p = tag;
        tagv.len = tag_len;
        tagp = &tagv;
    }
    uint32_t id = dom_open_node(t->d, YEP_DOM_SCALAR, tagp, NULL, 0, style, implicit, 0);
    if (id == UINT32_MAX) {
        t_oom(t);
        return UINT32_MAX;
    }
    if (n > 0xFFFFFFFEu) {
        t_oom(t);
        return UINT32_MAX;
    }
    yep_sview sv = yep_dom_str_put(t->d, text, (uint32_t)n);
    if (t->d->oom) {
        t_oom(t);
        return UINT32_MAX;
    }
    yep_dnode* node = &t->d->nodes[id];
    node->value = sv;
    node->tag_id = tag_id;
    if (!t_track(t, id, 0, depth)) {
        return UINT32_MAX;
    }
    return id;
}

static uint32_t t_mk_container(yep_tparser* t, int is_map, uint8_t flags, uint16_t depth) {
    if (!t_depth_ok(t, depth)) {
        return UINT32_MAX;
    }
    if (t->d->oom) {
        t_oom(t);
        return UINT32_MAX;
    }
    uint32_t id =
        dom_open_node(t->d, is_map ? YEP_DOM_MAPPING : YEP_DOM_SEQUENCE, NULL, NULL, 0, 0, 0, 0);
    if (id == UINT32_MAX) {
        t_oom(t);
        return UINT32_MAX;
    }
    /* parsed containers leave tag_id 0 (the JSON/YAML parse convention;
     * kind carries the type) */
    if (!t_track(t, id, flags, depth)) {
        return UINT32_MAX;
    }
    return id;
}

/* Value node id stored under `key` in a mapping; UINT32_MAX = absent.
 * Walks the balanced key/value chain. */
static uint32_t t_map_lookup(const yep_tparser* t, uint32_t map, const char* key, size_t klen) {
    if (map >= t->d->ncount || t->d->nodes[map].kind != YEP_DOM_MAPPING) {
        return UINT32_MAX;
    }
    uint32_t c = t->d->nodes[map].first_child;
    while (c != UINT32_MAX) {
        const yep_dnode* kn = &t->d->nodes[c];
        yep_view kv = yep_dom_view(t->d, kn->value);
        if ((size_t)kv.len == klen && (klen == 0 || memcmp(kv.p, key, klen) == 0)) {
            return kn->next_sibling;
        }
        uint32_t v = kn->next_sibling;
        if (v == UINT32_MAX) {
            break;
        }
        c = t->d->nodes[v].next_sibling;
    }
    return UINT32_MAX;
}

/* Appends a key scalar + already-built value node to a mapping. */
static int t_map_put(yep_tparser* t, uint32_t map, const char* key, size_t klen, uint32_t val_id) {
    uint16_t md = t->ndepth[map];
    uint32_t key_id = t_mk_scalar(t, key, klen, YEP_STYLE_DOUBLE_QUOTED, 0, YEPTRIS_TAG_STR, NULL,
                                  0, (uint16_t)(md + 1));
    if (key_id == UINT32_MAX) {
        return 0;
    }
    dom_link(t->d, map, key_id);
    dom_link(t->d, map, val_id);
    return 1;
}

static int t_map_attach_new_table(yep_tparser* t, uint32_t map, const char* key, size_t klen,
                                  uint8_t flags, uint32_t* out_id) {
    uint16_t md = t->ndepth[map];
    uint32_t id = t_mk_container(t, 1, flags, (uint16_t)(md + 1));
    if (id == UINT32_MAX) {
        return 0;
    }
    if (!t_map_put(t, map, key, klen, id)) {
        return 0;
    }
    *out_id = id;
    return 1;
}

/* ---- strings --------------------------------------------------------- */

static int t_hexn(yep_tparser* t, int n, uint32_t* out) {
    uint32_t v = 0;
    for (int k = 0; k < n; k++) {
        if (t_eof(t)) {
            return T_ERR(t, "truncated Unicode escape");
        }
        uint8_t c = t_peek(t);
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A' + 10);
        } else {
            return T_ERR(t, "invalid Unicode escape");
        }
        v = (v << 4) | d;
        t_adv(t);
    }
    *out = v;
    return 1;
}

/* One escape sequence (the backslash is consumed; `ml` enables the
 * line-ending backslash of multiline basic strings). */
static int t_escape(yep_tparser* t, int ml) {
    if (t_eof(t)) {
        return T_ERR(t, "unterminated escape sequence");
    }
    uint8_t e = t_peek(t);
    if (ml && (e == ' ' || e == '\t' || e == '\n' || (e == '\r' && t_peek_at(t, 1) == '\n'))) {
        /* line-ending backslash: trim ws up to the newline, then all
         * following ws/newlines */
        while (!t_eof(t) && (t_peek(t) == ' ' || t_peek(t) == '\t')) {
            t_adv(t);
        }
        if (!t_at_newline(t)) {
            return T_ERR(t, "invalid escape sequence");
        }
        t_newline(t);
        for (;;) {
            if (t_eof(t)) {
                break;
            }
            uint8_t z = t_peek(t);
            if (z == ' ' || z == '\t') {
                t_adv(t);
                continue;
            }
            if (t_at_newline(t)) {
                t_newline(t);
                continue;
            }
            break;
        }
        return 1;
    }
    t_adv(t);
    switch (e) {
    case 'b':
        return t_sb_putc(t, 0x08);
    case 't':
        return t_sb_putc(t, 0x09);
    case 'n':
        return t_sb_putc(t, 0x0A);
    case 'f':
        return t_sb_putc(t, 0x0C);
    case 'r':
        return t_sb_putc(t, 0x0D);
    case '"':
        return t_sb_putc(t, '"');
    case '\\':
        return t_sb_putc(t, '\\');
    case 'u': {
        uint32_t cp = 0;
        if (!t_hexn(t, 4, &cp)) {
            return 0;
        }
        return t_utf8_put(t, cp);
    }
    case 'U': {
        uint32_t cp = 0;
        if (!t_hexn(t, 8, &cp)) {
            return 0;
        }
        return t_utf8_put(t, cp);
    }
    default:
        return T_ERR(t, "invalid escape sequence");
    }
}

/* Single-line basic string; t->sb receives the decoded bytes. */
static int t_basic_string(yep_tparser* t) {
    t->sb.len = 0;
    t_adv(t); /* opening " */
    for (;;) {
        if (t_eof(t)) {
            return T_ERR(t, "unterminated basic string");
        }
        uint8_t c = t_peek(t);
        if (c == '"') {
            t_adv(t);
            return 1;
        }
        if (c == '\\') {
            t_adv(t);
            if (!t_escape(t, 0)) {
                return 0;
            }
            continue;
        }
        if (c == 0x7F || (c < 0x20 && c != '\t')) {
            return T_ERR(t, "control character in basic string");
        }
        t_adv(t);
        if (!t_sb_putc(t, c)) {
            return 0;
        }
    }
}

/* Counts a run of bytes equal to `q` starting at the cursor. */
static size_t t_quote_run(const yep_tparser* t, uint8_t q) {
    size_t n = 0;
    while (t_peek_at(t, n) == q && t->i + n < t->len) {
        n++;
    }
    return n;
}

/* Multiline basic string (caller verified the """ opener). */
static int t_ml_basic_string(yep_tparser* t) {
    t->sb.len = 0;
    t_adv(t);
    t_adv(t);
    t_adv(t);
    if (t_at_newline(t)) {
        t_newline(t); /* the first newline is trimmed */
    }
    for (;;) {
        if (t_eof(t)) {
            return T_ERR(t, "unterminated multiline basic string");
        }
        uint8_t c = t_peek(t);
        if (c == '"') {
            size_t r = t_quote_run(t, '"');
            if (r >= 3) {
                if (r > 5) {
                    return T_ERR(t, "too many quotation marks in multiline basic string");
                }
                for (size_t k = 0; k < r - 3; k++) {
                    if (!t_sb_putc(t, '"')) {
                        return 0;
                    }
                }
                for (size_t k = 0; k < r; k++) {
                    t_adv(t);
                }
                return 1;
            }
            for (size_t k = 0; k < r; k++) {
                if (!t_sb_putc(t, '"')) {
                    return 0;
                }
                t_adv(t);
            }
            continue;
        }
        if (c == '\\') {
            t_adv(t);
            if (!t_escape(t, 1)) {
                return 0;
            }
            continue;
        }
        if (t_at_newline(t)) {
            t_newline(t);
            if (!t_sb_putc(t, '\n')) {
                return 0;
            }
            continue;
        }
        if (c == '\r') {
            return T_ERR(t, "bare carriage return in multiline basic string");
        }
        if (c == 0x7F || (c < 0x20 && c != '\t')) {
            return T_ERR(t, "control character in multiline basic string");
        }
        t_adv(t);
        if (!t_sb_putc(t, c)) {
            return 0;
        }
    }
}

/* Single-line literal string; t->sb receives the raw bytes. */
static int t_literal_string(yep_tparser* t) {
    t->sb.len = 0;
    t_adv(t); /* opening ' */
    for (;;) {
        if (t_eof(t)) {
            return T_ERR(t, "unterminated literal string");
        }
        uint8_t c = t_peek(t);
        if (c == '\'') {
            t_adv(t);
            return 1;
        }
        if (c == 0x7F || (c < 0x20 && c != '\t')) {
            return T_ERR(t, "control character in literal string");
        }
        t_adv(t);
        if (!t_sb_putc(t, c)) {
            return 0;
        }
    }
}

/* Multiline literal string (caller verified the ''' opener). */
static int t_ml_literal_string(yep_tparser* t) {
    t->sb.len = 0;
    t_adv(t);
    t_adv(t);
    t_adv(t);
    if (t_at_newline(t)) {
        t_newline(t);
    }
    for (;;) {
        if (t_eof(t)) {
            return T_ERR(t, "unterminated multiline literal string");
        }
        uint8_t c = t_peek(t);
        if (c == '\'') {
            size_t r = t_quote_run(t, '\'');
            if (r >= 3) {
                if (r > 5) {
                    return T_ERR(t, "too many apostrophes in multiline literal string");
                }
                for (size_t k = 0; k < r - 3; k++) {
                    if (!t_sb_putc(t, '\'')) {
                        return 0;
                    }
                }
                for (size_t k = 0; k < r; k++) {
                    t_adv(t);
                }
                return 1;
            }
            for (size_t k = 0; k < r; k++) {
                if (!t_sb_putc(t, '\'')) {
                    return 0;
                }
                t_adv(t);
            }
            continue;
        }
        if (t_at_newline(t)) {
            t_newline(t);
            if (!t_sb_putc(t, '\n')) {
                return 0;
            }
            continue;
        }
        if (c == '\r') {
            return T_ERR(t, "bare carriage return in multiline literal string");
        }
        if (c == 0x7F || (c < 0x20 && c != '\t')) {
            return T_ERR(t, "control character in multiline literal string");
        }
        t_adv(t);
        if (!t_sb_putc(t, c)) {
            return 0;
        }
    }
}

/* ---- numbers --------------------------------------------------------- */

static size_t t_i64_dec(int64_t v, char* buf) {
    char tmp[24];
    size_t n = 0;
    int neg = v < 0;
    uint64_t u = neg ? (uint64_t)0 - (uint64_t)v : (uint64_t)v;
    do {
        tmp[n++] = (char)('0' + (int)(u % 10u));
        u /= 10u;
    } while (u != 0);
    size_t k = 0;
    if (neg) {
        buf[k++] = '-';
    }
    while (n > 0) {
        buf[k++] = tmp[--n];
    }
    return k;
}

/* DIGIT *(DIGIT / "_" DIGIT): underscores must sit between digits. */
static int t_digit_run(const char* s, size_t n, size_t* ip) {
    size_t i = *ip;
    if (i >= n || !t_is_digit((uint8_t)s[i])) {
        return 0;
    }
    while (i < n) {
        uint8_t c = (uint8_t)s[i];
        if (t_is_digit(c)) {
            i++;
        } else if (c == '_') {
            if (i + 1 >= n || !t_is_digit((uint8_t)s[i + 1])) {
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

/* Decimal unsigned-int part: no leading zeros (a lone 0 is fine). */
static int t_int_part(const char* s, size_t n, size_t* ip) {
    size_t i0 = *ip;
    size_t i = i0;
    if (!t_digit_run(s, n, &i)) {
        return 0;
    }
    if (s[i0] == '0' && i > i0 + 1) {
        return 0; /* leading zero */
    }
    *ip = i;
    return 1;
}

/* Parses a decimal integer token into its canonical decimal text. */
static int t_parse_dec_int(yep_tparser* t, const char* s, size_t n, char* out, size_t* out_n) {
    size_t i = 0;
    int neg = 0;
    if (n == 0) {
        return T_ERR(t, "invalid integer");
    }
    if (s[0] == '+' || s[0] == '-') {
        neg = s[0] == '-';
        i = 1;
    }
    if (i >= n) {
        return T_ERR(t, "invalid integer");
    }
    if (!t_int_part(s, n, &i) || i != n) {
        return T_ERR(t, "invalid integer");
    }
    /* accumulate with 64-bit signed range checks */
    uint64_t limit = neg ? 9223372036854775808ull : 9223372036854775807ull;
    uint64_t acc = 0;
    for (size_t k = (s[0] == '+' || s[0] == '-') ? 1 : 0; k < n; k++) {
        uint8_t c = (uint8_t)s[k];
        if (c == '_') {
            continue;
        }
        uint64_t d = (uint64_t)(c - '0');
        if (acc > (limit - d) / 10u) {
            return T_ERR(t, "integer out of range");
        }
        acc = acc * 10u + d;
    }
    int64_t v;
    if (neg) {
        v = (acc == 9223372036854775808ull) ? INT64_MIN : -(int64_t)acc;
    } else {
        v = (int64_t)acc;
    }
    *out_n = t_i64_dec(v, out);
    return 1;
}

static int t_base_val(uint8_t c, int base, uint32_t* d) {
    uint32_t v;
    if (c >= '0' && c <= '9') {
        v = (uint32_t)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
        v = (uint32_t)(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
        v = (uint32_t)(c - 'A' + 10);
    } else {
        return 0;
    }
    if (v >= (uint32_t)base) {
        return 0;
    }
    *d = v;
    return 1;
}

/* Parses 0x/0o/0b integer tokens into canonical decimal text. */
static int t_parse_base_int(yep_tparser* t, const char* s, size_t n, char* out, size_t* out_n) {
    int base = s[1] == 'x' ? 16 : s[1] == 'o' ? 8 : 2;
    size_t i = 2;
    if (i >= n) {
        return T_ERR(t, "invalid integer");
    }
    uint64_t acc = 0;
    int prev_digit = 0;
    for (; i < n; i++) {
        uint8_t c = (uint8_t)s[i];
        if (c == '_') {
            if (!prev_digit || i + 1 >= n) {
                return T_ERR(t, "invalid underscore in integer");
            }
            prev_digit = 0;
            continue;
        }
        uint32_t d;
        if (!t_base_val(c, base, &d)) {
            return T_ERR(t, "invalid integer digit");
        }
        if (acc > (9223372036854775807ull - d) / (uint64_t)base) {
            return T_ERR(t, "integer out of range");
        }
        acc = acc * (uint64_t)base + d;
        prev_digit = 1;
    }
    if (!prev_digit) {
        return T_ERR(t, "invalid integer");
    }
    *out_n = t_i64_dec((int64_t)acc, out);
    return 1;
}

/* Validates a TOML float token and converts through the JSON number
 * kernel, then formats shortest round-trip text. */
static int t_parse_float(yep_tparser* t, const char* s, size_t n, char* out, size_t* out_n) {
    size_t i = 0;
    t->sb.len = 0;
    int neg = 0;
    if (i < n && (s[i] == '+' || s[i] == '-')) {
        neg = s[i] == '-';
        i++;
    }
    if (!t_int_part(s, n, &i)) {
        return T_ERR(t, "invalid float");
    }
    int has_frac = 0, has_exp = 0;
    if (i < n && s[i] == '.') {
        has_frac = 1;
        i++;
        if (!t_digit_run(s, n, &i)) {
            return T_ERR(t, "invalid float fraction");
        }
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        has_exp = 1;
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) {
            i++;
        }
        if (!t_digit_run(s, n, &i)) {
            return T_ERR(t, "invalid float exponent");
        }
    }
    if (!has_frac && !has_exp) {
        return T_ERR(t, "invalid float");
    }
    if (i != n) {
        return T_ERR(t, "invalid float");
    }
    /* cleaned JSON number text: leading '+' and underscores stripped */
    if (neg && !t_sb_putc(t, '-')) {
        return 0;
    }
    for (size_t k = (s[0] == '+' || s[0] == '-') ? 1 : 0; k < n; k++) {
        if (s[k] == '_') {
            continue;
        }
        if (!t_sb_putc(t, (uint8_t)s[k])) {
            return 0;
        }
    }
    size_t idx = 0;
    int shape = 0;
    int64_t iv = 0;
    double dv = 0;
    if (!yep_json_number_scan(t->sb.p, t->sb.len, &idx, &shape, &iv, &dv) || idx != t->sb.len ||
        shape == 0) {
        return T_ERR(t, "invalid float");
    }
    int len;
    if (dv != dv) {
        memcpy(out, "NaN", 3);
        len = 3;
    } else if (dv > 1.7976931348623157e308) {
        memcpy(out, "Infinity", 8);
        len = 8;
    } else if (dv < -1.7976931348623157e308) {
        memcpy(out, "-Infinity", 9);
        len = 9;
    } else {
        len = yep_d2s_shortest(dv, out);
    }
    *out_n = (size_t)len;
    return 1;
}

/* ---- date/time ------------------------------------------------------- */

static int t_digits_n(yep_tparser* t, int n, uint32_t* out) {
    uint32_t v = 0;
    for (int k = 0; k < n; k++) {
        if (t_eof(t) || !t_is_digit(t_peek(t))) {
            return 0;
        }
        v = v * 10u + (uint32_t)(t_peek(t) - '0');
        t_adv(t);
    }
    *out = v;
    return 1;
}

static int t_looks_date(const yep_tparser* t) {
    if (t->i + 5 > t->len) {
        return 0;
    }
    return t_is_digit(t_peek(t)) && t_is_digit(t_peek_at(t, 1)) && t_is_digit(t_peek_at(t, 2)) &&
           t_is_digit(t_peek_at(t, 3)) && t_peek_at(t, 4) == '-';
}

static int t_looks_time_at(const yep_tparser* t, size_t at) {
    if (at + 3 > t->len) {
        return 0;
    }
    return t_is_digit(t_byte_at(t, at)) && t_is_digit(t_byte_at(t, at + 1)) &&
           t_byte_at(t, at + 2) == ':';
}

static int t_looks_time(const yep_tparser* t) {
    return t_looks_time_at(t, t->i);
}

static int t_days_in_month(uint32_t y, uint32_t m) {
    static const uint8_t days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (m < 1 || m > 12) {
        return 0;
    }
    if (m == 2 && ((y % 4u == 0 && y % 100u != 0) || y % 400u == 0)) {
        return 29;
    }
    return days[m - 1];
}

static int t_parse_partial_time(yep_tparser* t) {
    uint32_t hh, mm, ss;
    if (!t_digits_n(t, 2, &hh) || hh > 23) {
        return 0;
    }
    if (t_eof(t) || t_peek(t) != ':') {
        return 0;
    }
    t_adv(t);
    if (!t_digits_n(t, 2, &mm) || mm > 59) {
        return 0;
    }
    if (t_eof(t) || t_peek(t) != ':') {
        return 0;
    }
    t_adv(t);
    if (!t_digits_n(t, 2, &ss) || ss > 59) {
        return 0;
    }
    if (!t_eof(t) && t_peek(t) == '.') {
        t_adv(t);
        if (t_eof(t) || !t_is_digit(t_peek(t))) {
            return 0;
        }
        while (!t_eof(t) && t_is_digit(t_peek(t))) {
            t_adv(t);
        }
    }
    return 1;
}

static int t_parse_offset(yep_tparser* t, int* has_offset) {
    *has_offset = 0;
    if (t_eof(t)) {
        return 1;
    }
    uint8_t c = t_peek(t);
    if (c == 'Z' || c == 'z') {
        t_adv(t);
        *has_offset = 1;
        return 1;
    }
    if (c == '+' || c == '-') {
        t_adv(t);
        uint32_t hh, mm;
        if (!t_digits_n(t, 2, &hh) || hh > 23) {
            return 0;
        }
        if (t_eof(t) || t_peek(t) != ':') {
            return 0;
        }
        t_adv(t);
        if (!t_digits_n(t, 2, &mm) || mm > 59) {
            return 0;
        }
        *has_offset = 1;
        return 1;
    }
    return 1;
}

static int t_parse_datetime_node(yep_tparser* t, uint16_t parent_depth, uint32_t* out) {
    size_t start = t->i;
    int kind;
    t_tok_begin(t);
    if (t_looks_date(t)) {
        uint32_t y, mo, d;
        if (!t_digits_n(t, 4, &y)) {
            return T_ERR(t, "invalid date");
        }
        if (t_eof(t) || t_peek(t) != '-') {
            return T_ERR(t, "invalid date");
        }
        t_adv(t);
        if (!t_digits_n(t, 2, &mo) || mo < 1 || mo > 12) {
            return T_ERR(t, "invalid date month");
        }
        if (t_eof(t) || t_peek(t) != '-') {
            return T_ERR(t, "invalid date");
        }
        t_adv(t);
        if (!t_digits_n(t, 2, &d) || d < 1 || d > (uint32_t)t_days_in_month(y, mo)) {
            return T_ERR(t, "invalid date day");
        }
        kind = TD_LD;
        int has_time = 0;
        if (!t_eof(t) && (t_peek(t) == 'T' || t_peek(t) == 't')) {
            t_adv(t);
            has_time = 1;
        } else if (!t_eof(t) && t_peek(t) == ' ' && t_looks_time_at(t, t->i + 1)) {
            t_adv(t);
            has_time = 1;
        }
        if (has_time) {
            if (!t_parse_partial_time(t)) {
                return T_ERR(t, "invalid time");
            }
            int off = 0;
            if (!t_parse_offset(t, &off)) {
                return T_ERR(t, "invalid time offset");
            }
            kind = off ? TD_ODT : TD_LDT;
        }
    } else {
        if (!t_parse_partial_time(t)) {
            return T_ERR(t, "invalid time");
        }
        kind = TD_LT;
    }
    if (!t_value_end_ok(t)) {
        return T_ERR(t, "invalid date-time");
    }
    t_tok_end(t);
    uint32_t id = t_mk_scalar(t, (const char*)t->p + start, t->i - start, YEP_STYLE_PLAIN, 1,
                              YEPTRIS_TAG_TIMESTAMP, k_date_tags[kind].s, k_date_tags[kind].n,
                              (uint16_t)(parent_depth + 1));
    if (id == UINT32_MAX) {
        return 0;
    }
    *out = id;
    return 1;
}

/* ---- value parser ---------------------------------------------------- */

static int t_parse_value(yep_tparser* t, uint16_t parent_depth, uint32_t* out);
static int t_parse_keyval(yep_tparser* t, uint32_t map_id);

/* ws + comments + newlines (array element separators). */
static int t_skip_ws_comments_newlines(yep_tparser* t) {
    for (;;) {
        t_ws(t);
        if (t_eof(t)) {
            return 1;
        }
        uint8_t c = t_peek(t);
        if (c == '#') {
            t_adv(t);
            while (!t_eof(t) && !t_at_newline(t)) {
                uint8_t b = t_peek(t);
                if (b == 0x7F || (b < 0x20 && b != '\t')) {
                    return T_ERR(t, "control character in comment");
                }
                t_adv(t);
            }
            continue;
        }
        if (t_at_newline(t)) {
            t_newline(t);
            continue;
        }
        return 1;
    }
}

static int t_parse_array(yep_tparser* t, uint16_t parent_depth, uint32_t* out) {
    t_adv(t); /* '[' */
    if (t->nest >= TOML_NEST_MAX) {
        return t_depth_fail(t);
    }
    uint32_t arr = t_mk_container(t, 0, 0, (uint16_t)(parent_depth + 1));
    if (arr == UINT32_MAX) {
        return 0;
    }
    t->nest++;
    if (!t_skip_ws_comments_newlines(t)) {
        return 0;
    }
    if (!t_eof(t) && t_peek(t) == ']') {
        t_adv(t);
        t->nest--;
        *out = arr;
        return 1;
    }
    for (;;) {
        uint32_t v = UINT32_MAX;
        if (!t_parse_value(t, t->ndepth[arr], &v)) {
            return 0;
        }
        dom_link(t->d, arr, v);
        if (!t_skip_ws_comments_newlines(t)) {
            return 0;
        }
        if (t_eof(t)) {
            return T_ERR(t, "unterminated array");
        }
        uint8_t c = t_peek(t);
        if (c == ',') {
            t_adv(t);
            if (!t_skip_ws_comments_newlines(t)) {
                return 0;
            }
            if (!t_eof(t) && t_peek(t) == ']') { /* trailing comma allowed */
                t_adv(t);
                t->nest--;
                *out = arr;
                return 1;
            }
            continue;
        }
        if (c == ']') {
            t_adv(t);
            t->nest--;
            *out = arr;
            return 1;
        }
        return T_ERR(t, "expected ',' or ']' in array");
    }
}

static int t_parse_inline(yep_tparser* t, uint16_t parent_depth, uint32_t* out) {
    t_adv(t); /* '{' */
    if (t->nest >= TOML_NEST_MAX) {
        return t_depth_fail(t);
    }
    uint32_t map = t_mk_container(t, 1, TMF_INLINE, (uint16_t)(parent_depth + 1));
    if (map == UINT32_MAX) {
        return 0;
    }
    t->nest++;
    t_ws(t);
    if (!t_eof(t) && t_peek(t) == '}') {
        t_adv(t);
        t->nest--;
        *out = map;
        return 1;
    }
    for (;;) {
        if (t_eof(t)) {
            return T_ERR(t, "unterminated inline table");
        }
        if (!t_parse_keyval(t, map)) {
            return 0;
        }
        t_ws(t);
        if (t_eof(t)) {
            return T_ERR(t, "unterminated inline table");
        }
        uint8_t c = t_peek(t);
        if (c == ',') {
            t_adv(t);
            t_ws(t);
            if (!t_eof(t) && t_peek(t) == '}') {
                return T_ERR(t, "trailing comma in inline table");
            }
            continue;
        }
        if (c == '}') {
            t_adv(t);
            t->nest--;
            *out = map;
            return 1;
        }
        return T_ERR(t, "expected ',' or '}' in inline table");
    }
}

static int t_parse_token_scalar(yep_tparser* t, uint16_t parent_depth, uint32_t* out) {
    size_t start = t->i;
    t_tok_begin(t);
    while (!t_eof(t) && !t_is_token_delim(t_peek(t))) {
        t_adv(t);
    }
    size_t n = t->i - start;
    const char* s = (const char*)t->p + start;
    if (n == 0) {
        t_tok_end(t);
        return T_ERR(t, "expected value");
    }
    uint16_t depth = (uint16_t)(parent_depth + 1);
    if (n == 4 && memcmp(s, "true", 4) == 0) {
        uint32_t id =
            t_mk_scalar(t, "true", 4, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_BOOL, NULL, 0, depth);
        t_tok_end(t);
        if (id == UINT32_MAX) {
            return 0;
        }
        *out = id;
        return 1;
    }
    if (n == 5 && memcmp(s, "false", 5) == 0) {
        uint32_t id =
            t_mk_scalar(t, "false", 5, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_BOOL, NULL, 0, depth);
        t_tok_end(t);
        if (id == UINT32_MAX) {
            return 0;
        }
        *out = id;
        return 1;
    }
    /* special floats */
    {
        int special = 0;
        const char* word = NULL;
        size_t wlen = 0;
        if (n == 3 && memcmp(s, "inf", 3) == 0) {
            special = 1;
            word = "Infinity";
            wlen = 8;
        } else if (n == 4 && memcmp(s, "+inf", 4) == 0) {
            special = 1;
            word = "Infinity";
            wlen = 8;
        } else if (n == 4 && memcmp(s, "-inf", 4) == 0) {
            special = 1;
            word = "-Infinity";
            wlen = 9;
        } else if (n == 3 && memcmp(s, "nan", 3) == 0) {
            special = 1;
            word = "NaN";
            wlen = 3;
        } else if (n == 4 && (memcmp(s, "+nan", 4) == 0 || memcmp(s, "-nan", 4) == 0)) {
            special = 1;
            word = "NaN";
            wlen = 3;
        }
        if (special) {
            uint32_t id =
                t_mk_scalar(t, word, wlen, YEP_STYLE_PLAIN, 1, YEPTRIS_TAG_FLOAT, NULL, 0, depth);
            t_tok_end(t);
            if (id == UINT32_MAX) {
                return 0;
            }
            *out = id;
            return 1;
        }
    }
    char numbuf[64];
    size_t numlen = 0;
    int is_float = 0;
    int is_base = 0;
    if (s[0] == '0' && n >= 2 && (s[1] == 'x' || s[1] == 'o' || s[1] == 'b')) {
        is_base = 1;
    } else {
        for (size_t k = 0; k < n; k++) {
            if (s[k] == '.' || s[k] == 'e' || s[k] == 'E') {
                is_float = 1;
                break;
            }
        }
    }
    int ok;
    if (is_base) {
        ok = t_parse_base_int(t, s, n, numbuf, &numlen);
    } else if (is_float) {
        ok = t_parse_float(t, s, n, numbuf, &numlen);
    } else {
        ok = t_parse_dec_int(t, s, n, numbuf, &numlen);
    }
    t_tok_end(t);
    if (!ok) {
        return 0;
    }
    uint32_t id = t_mk_scalar(t, numbuf, numlen, YEP_STYLE_PLAIN, 1,
                              is_float ? YEPTRIS_TAG_FLOAT : YEPTRIS_TAG_INT, NULL, 0, depth);
    if (id == UINT32_MAX) {
        return 0;
    }
    *out = id;
    return 1;
}

static int t_parse_value(yep_tparser* t, uint16_t parent_depth, uint32_t* out) {
    t_ws(t);
    if (t_eof(t)) {
        return T_ERR(t, "expected value");
    }
    uint8_t c = t_peek(t);
    if (c == '"') {
        int ok;
        if (t_peek_at(t, 1) == '"' && t_peek_at(t, 2) == '"') {
            ok = t_ml_basic_string(t);
        } else {
            ok = t_basic_string(t);
        }
        if (!ok) {
            return 0;
        }
        uint32_t id = t_mk_scalar(t, t->sb.p ? t->sb.p : "", t->sb.len, YEP_STYLE_DOUBLE_QUOTED, 0,
                                  YEPTRIS_TAG_STR, NULL, 0, (uint16_t)(parent_depth + 1));
        if (id == UINT32_MAX) {
            return 0;
        }
        *out = id;
        return 1;
    }
    if (c == '\'') {
        int ok;
        if (t_peek_at(t, 1) == '\'' && t_peek_at(t, 2) == '\'') {
            ok = t_ml_literal_string(t);
        } else {
            ok = t_literal_string(t);
        }
        if (!ok) {
            return 0;
        }
        uint32_t id = t_mk_scalar(t, t->sb.p ? t->sb.p : "", t->sb.len, YEP_STYLE_SINGLE_QUOTED, 0,
                                  YEPTRIS_TAG_STR, NULL, 0, (uint16_t)(parent_depth + 1));
        if (id == UINT32_MAX) {
            return 0;
        }
        *out = id;
        return 1;
    }
    if (c == '[') {
        return t_parse_array(t, parent_depth, out);
    }
    if (c == '{') {
        return t_parse_inline(t, parent_depth, out);
    }
    if (t_looks_date(t) || t_looks_time(t)) {
        return t_parse_datetime_node(t, parent_depth, out);
    }
    return t_parse_token_scalar(t, parent_depth, out);
}

/* ---- keys ------------------------------------------------------------ */

static int t_simple_key(yep_tparser* t) {
    t->sb.len = 0;
    if (t_eof(t)) {
        return T_ERR(t, "expected key");
    }
    uint8_t c = t_peek(t);
    if (c == '"') {
        return t_basic_string(t);
    }
    if (c == '\'') {
        return t_literal_string(t);
    }
    if (!t_is_bare(c)) {
        return T_ERR(t, "expected key");
    }
    while (!t_eof(t) && t_is_bare(t_peek(t))) {
        if (!t_sb_putc(t, t_peek(t))) {
            return 0;
        }
        t_adv(t);
    }
    return 1;
}

/* Dotted key/value pair appended to `map_id` (document table or inline
 * table). Intermediate segments create/extend tables per the TOML
 * dotted-key rules. */
static int t_parse_keyval(yep_tparser* t, uint32_t map_id) {
    uint32_t cur = map_id;
    for (;;) {
        if (!t_simple_key(t)) {
            return 0;
        }
        t_ws(t);
        if (!t_eof(t) && t_peek(t) == '.') {
            /* intermediate segment: descend or create a dotted table */
            t_adv(t);
            t_ws(t);
            uint32_t v = t_map_lookup(t, cur, t->sb.p ? t->sb.p : "", t->sb.len);
            if (v == UINT32_MAX) {
                uint32_t nt = UINT32_MAX;
                if (!t_map_attach_new_table(t, cur, t->sb.p ? t->sb.p : "", t->sb.len, TMF_DOTTED,
                                            &nt)) {
                    return 0;
                }
                cur = nt;
            } else {
                if (t->d->nodes[v].kind != YEP_DOM_MAPPING) {
                    return T_ERR(t, "cannot use a dotted key through a non-table value");
                }
                uint8_t fl = t->nflags[v];
                if (fl & TMF_INLINE) {
                    return T_ERR(t, "cannot extend an inline table");
                }
                if (fl & TMF_EXPLICIT) {
                    return T_ERR(t, "cannot use a dotted key to redefine a table");
                }
                if (fl & TMF_IMPLICIT) {
                    t->nflags[v] = (uint8_t)((fl & ~TMF_IMPLICIT) | TMF_DOTTED);
                }
                cur = v;
            }
            continue;
        }
        break;
    }
    if (t_eof(t) || t_peek(t) != '=') {
        return T_ERR(t, "expected '=' after key");
    }
    t_adv(t);
    t_ws(t);
    /* the key bytes live in the scratch buffer: copy them into the DOM
     * before parse_value reuses the scratch for strings/numbers */
    const char* key = t->sb.p ? t->sb.p : "";
    size_t klen = t->sb.len;
    uint16_t md = t->ndepth[cur];
    if (t_map_lookup(t, cur, key, klen) != UINT32_MAX) {
        return T_ERR(t, "duplicate key");
    }
    uint32_t key_id = t_mk_scalar(t, key, klen, YEP_STYLE_DOUBLE_QUOTED, 0, YEPTRIS_TAG_STR, NULL,
                                  0, (uint16_t)(md + 1));
    if (key_id == UINT32_MAX) {
        return 0;
    }
    uint32_t val = UINT32_MAX;
    if (!t_parse_value(t, md, &val)) {
        return 0;
    }
    dom_link(t->d, cur, key_id);
    dom_link(t->d, cur, val);
    return 1;
}

/* ---- table headers --------------------------------------------------- */

static int t_end_line(yep_tparser* t, const char* what) {
    t_ws(t);
    if (!t_eof(t) && t_peek(t) == '#') {
        t_adv(t);
        while (!t_eof(t) && !t_at_newline(t)) {
            uint8_t b = t_peek(t);
            if (b == 0x7F || (b < 0x20 && b != '\t')) {
                return T_ERR(t, "control character in comment");
            }
            t_adv(t);
        }
    }
    if (t_eof(t)) {
        return 1;
    }
    if (t_at_newline(t)) {
        t_newline(t);
        return 1;
    }
    return T_ERR(t, what);
}

static int t_parse_header(yep_tparser* t) {
    int aot = 0;
    t_adv(t); /* '[' */
    if (!t_eof(t) && t_peek(t) == '[') {
        aot = 1;
        t_adv(t);
    }
    t_ws(t);
    uint32_t cur = t->root;
    for (;;) {
        if (!t_simple_key(t)) {
            return 0;
        }
        t_ws(t);
        if (!t_eof(t) && t_peek(t) == '.') {
            t_adv(t);
            t_ws(t);
            uint32_t v = t_map_lookup(t, cur, t->sb.p ? t->sb.p : "", t->sb.len);
            if (v == UINT32_MAX) {
                uint32_t nt = UINT32_MAX;
                if (!t_map_attach_new_table(t, cur, t->sb.p ? t->sb.p : "", t->sb.len, TMF_IMPLICIT,
                                            &nt)) {
                    return 0;
                }
                cur = nt;
            } else {
                const yep_dnode* vn = &t->d->nodes[v];
                if (vn->kind == YEP_DOM_MAPPING) {
                    if (t->nflags[v] & TMF_INLINE) {
                        return T_ERR(t, "cannot extend an inline table");
                    }
                    cur = v;
                } else if (vn->kind == YEP_DOM_SEQUENCE) {
                    if (!(t->nflags[v] & TMF_AOT)) {
                        return T_ERR(t, "cannot extend an array");
                    }
                    uint32_t elem = vn->last_child;
                    if (elem == UINT32_MAX || t->d->nodes[elem].kind != YEP_DOM_MAPPING) {
                        return T_ERR(t, "array of tables has no table element");
                    }
                    cur = elem;
                } else {
                    return T_ERR(t, "cannot extend a non-table value");
                }
            }
            continue;
        }
        break;
    }
    if (t_eof(t)) {
        return T_ERR(t, "unterminated table header");
    }
    if (aot) {
        if (t_peek(t) != ']' || t_peek_at(t, 1) != ']') {
            return T_ERR(t, "expected ']]' after array-of-tables header");
        }
        t_adv(t);
        t_adv(t);
    } else {
        if (t_peek(t) != ']') {
            return T_ERR(t, "expected ']' after table header");
        }
        t_adv(t);
    }
    const char* key = t->sb.p ? t->sb.p : "";
    size_t klen = t->sb.len;
    uint32_t v = t_map_lookup(t, cur, key, klen);
    uint16_t pdepth = t->ndepth[cur];
    if (aot) {
        if (v == UINT32_MAX) {
            uint32_t seq = t_mk_container(t, 0, TMF_AOT, (uint16_t)(pdepth + 1));
            if (seq == UINT32_MAX) {
                return 0;
            }
            if (!t_map_put(t, cur, key, klen, seq)) {
                return 0;
            }
            uint32_t elem = t_mk_container(t, 1, 0, (uint16_t)(pdepth + 2));
            if (elem == UINT32_MAX) {
                return 0;
            }
            dom_link(t->d, seq, elem);
            t->cur = elem;
        } else {
            if (t->d->nodes[v].kind != YEP_DOM_SEQUENCE || !(t->nflags[v] & TMF_AOT)) {
                return T_ERR(t, "cannot append to a non-array-of-tables value");
            }
            uint32_t elem = t_mk_container(t, 1, 0, (uint16_t)(t->ndepth[v] + 1));
            if (elem == UINT32_MAX) {
                return 0;
            }
            dom_link(t->d, v, elem);
            t->cur = elem;
        }
    } else {
        if (v == UINT32_MAX) {
            uint32_t nt = UINT32_MAX;
            if (!t_map_attach_new_table(t, cur, key, klen, TMF_EXPLICIT, &nt)) {
                return 0;
            }
            t->cur = nt;
        } else {
            if (t->d->nodes[v].kind != YEP_DOM_MAPPING) {
                return T_ERR(t, "cannot define a table with the same name as an existing value");
            }
            if (t->nflags[v] != TMF_IMPLICIT) {
                return T_ERR(t, "table already defined");
            }
            t->nflags[v] = TMF_EXPLICIT; /* an implicit super-table, now defined */
            t->cur = v;
        }
    }
    return t_end_line(t, "unexpected character after table header");
}

/* ---- document -------------------------------------------------------- */

static YeptrisDocument t_wrap(yep_dom* dom, const void* buf, const yep_allocator* sys) {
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
    d->lazy_input_ascii = 0;
    return (YeptrisDocument)d;
}

static void t_free_state(yep_tparser* t) {
    free(t->sb.p);
    free(t->nflags);
    free(t->ndepth);
}

YEPTRIS_API YeptrisDocument yeptris_toml_parse(const void* buf, size_t len, uint32_t opts,
                                               YeptrisStatus* status) {
    if ((buf == NULL && len != 0) || opts != 0) {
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
    dom->input_base = (const char*)buf;
    dom->input_len = len;

    yep_tparser t;
    memset(&t, 0, sizeof(t));
    t.p = (const unsigned char*)buf;
    t.len = len;
    t.i = 0;
    t.line = 1;
    t.col = 1;
    t.status = YEPTRIS_OK;
    t.d = dom;

    t.root = t_mk_container(&t, 1, 0, 0);
    if (t.root == UINT32_MAX) {
        goto fail;
    }
    if (!dom_grow_docs(dom, 1)) {
        t_oom(&t);
        goto fail;
    }
    dom->docs[0] = t.root;
    dom->dcount = 1;
    t.cur = t.root;

    for (;;) {
        t_ws(&t);
        if (t_eof(&t)) {
            break;
        }
        if (t_at_newline(&t)) {
            t_newline(&t);
            continue;
        }
        if (t_peek(&t) == '#') {
            t_adv(&t);
            while (!t_eof(&t) && !t_at_newline(&t)) {
                uint8_t b = t_peek(&t);
                if (b == 0x7F || (b < 0x20 && b != '\t')) {
                    t_err(&t, YEP_ERR_UNEXPECTED, YEPTRIS_ERROR_PARSE,
                          "control character in comment");
                    goto fail;
                }
                t_adv(&t);
            }
            if (t_at_newline(&t)) {
                t_newline(&t);
            }
            continue;
        }
        if (t_peek(&t) == '[') {
            if (!t_parse_header(&t)) {
                goto fail;
            }
            continue;
        }
        if (!t_parse_keyval(&t, t.cur)) {
            goto fail;
        }
        if (!t_end_line(&t, "expected newline or end of document after a statement")) {
            goto fail;
        }
    }

    t_free_state(&t);
    {
        YeptrisDocument doc = t_wrap(dom, buf, sys);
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
    t_free_state(&t);
    yep_dom_destroy(dom);
    if (status != NULL) {
        *status = t.status != YEPTRIS_OK ? t.status : YEPTRIS_ERROR_PARSE;
    }
    return NULL;
}
