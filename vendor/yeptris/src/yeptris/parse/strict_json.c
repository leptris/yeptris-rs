/* strict_json.c — the strict-JSON options face's shared core (#2032).
 *
 * YeptrisJsonParseOptions gate, the thread-local structured detail
 * channel (yeptris_json_last_error), duplicate-key detection with JSON
 * Pointer paths, non-finite literals, raw-token spans, limits, and the
 * single-walk validator / eager-DOM builder. The grammar is
 * scan/json.c's shared walker (yep_json_walk_next) — never re-spelled
 * here; escape decoding is the DOM builders' finisher; key equality and
 * hashing are parse/keydup.c's.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "common/error.h"
#include "common/port.h"
#include "common/simd_text.h"
#include "encoding/encoding.h"
#include "memory/allocator.h"
#include "parse/keydup.h"
#include "parse/scalars.h"
#include "parse/strict_json.h"
#include "resolve/resolver.h"
#include "scan/json.h"
#include "scan/scan.h"
#include "tape_in.h" /* YEP_JSON_LEN_MAX: the one JSON-face length cap */

/* ---- the thread-local detail channel ---- */

static YEP_THREAD_LOCAL YeptrisJsonError g_json_err;
static YEP_THREAD_LOCAL int g_json_err_has;

void yep_sjson_err_clear(void) {
    g_json_err_has = 0;
}

void yep_sjson_err_set(const YeptrisJsonError* e) {
    g_json_err = *e;
    g_json_err_has = 1;
}

YEPTRIS_API YeptrisStatus yeptris_json_last_error(YeptrisJsonError* out) {
    if (out == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!g_json_err_has) {
        return YEPTRIS_ERROR_NOT_FOUND; /* out untouched */
    }
    *out = g_json_err;
    return YEPTRIS_OK;
}

/* 1-based line/col of byte off: \r\n is one break, a lone \r and \n each
 * break; columns count bytes (the JSON pull face's own position law). */
void yep_sjson_pos_of(const char* base, size_t off, uint32_t* line, uint32_t* col) {
    uint32_t l = 1;
    size_t ls = 0;
    size_t k = 0;
    while (base != NULL && k < off) {
        char c = base[k];
        if (c == '\r') {
            k++;
            if (k < off && base[k] == '\n') {
                k++;
            }
            l++;
            ls = k;
        } else if (c == '\n') {
            k++;
            l++;
            ls = k;
        } else {
            k++;
        }
    }
    if (line != NULL) {
        *line = l;
    }
    if (col != NULL) {
        *col = (uint32_t)(off - ls + 1);
    }
}

void yep_sjson_err_simple(YeptrisJsonErrorCode code, const char* base, size_t off) {
    YeptrisJsonError e;
    memset(&e, 0, sizeof(e));
    e.code = (uint32_t)code;
    e.offset = off;
    if (base != NULL) {
        yep_sjson_pos_of(base, off, &e.line, &e.col);
    }
    yep_sjson_err_set(&e);
}

/* ---- options gate (the size-versioned options law) ---- */

YeptrisStatus yep_sjson_opts_read(const YeptrisJsonParseOptions* src, yep_sjson_opts* out) {
    uint32_t flags = 0;
    int max_depth = 0;
    size_t max_bytes = 0;
    uint32_t bom_policy = (uint32_t)YEPTRIS_JSON_BOM_REJECT;
    uint32_t reserved = 0;
    if (src != NULL) {
        uint32_t sz = src->size; /* every field behind its own offsetof + sizeof gate */
        if (sz >= (uint32_t)(offsetof(YeptrisJsonParseOptions, flags) + sizeof(uint32_t))) {
            flags = src->flags;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonParseOptions, max_depth) + sizeof(int))) {
            max_depth = src->max_depth;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonParseOptions, max_bytes) + sizeof(size_t))) {
            max_bytes = src->max_bytes;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonParseOptions, bom_policy) + sizeof(uint32_t))) {
            bom_policy = src->bom_policy;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonParseOptions, reserved) + sizeof(uint32_t))) {
            reserved = src->reserved;
        }
    }
    if ((flags & ~(YEPTRIS_JSON_F_RAW_TOKENS | YEPTRIS_JSON_F_ALLOW_NONFINITE |
                   YEPTRIS_JSON_F_ALLOW_DUPLICATE_KEYS)) != 0) {
        return YEPTRIS_ERROR_ARG;
    }
    if (reserved != 0) {
        return YEPTRIS_ERROR_ARG;
    }
    if (bom_policy > (uint32_t)YEPTRIS_JSON_BOM_TRANSCODE) {
        return YEPTRIS_ERROR_ARG;
    }
    if (max_depth < 0) {
        return YEPTRIS_ERROR_ARG;
    }
    if (max_depth == 0 || max_depth > YEP_JSON_MAX_DEPTH) {
        max_depth = YEP_JSON_MAX_DEPTH;
    }
    if (max_bytes == 0) {
        max_bytes = YEP_JSON_LEN_MAX;
    }
    out->flags = flags;
    out->max_depth = max_depth;
    out->max_bytes = max_bytes;
    out->bom_policy = bom_policy;
    return YEPTRIS_OK;
}

/* ---- the strict walker/builder ---- */

typedef struct sj_frame {
    uint8_t kind;     /* 0 = sequence, 1 = mapping */
    uint8_t key_next; /* mapping: 1 when the next scalar token is a key */
    uint8_t save_trunc;
    uint32_t index;    /* sequence: next element index */
    uint32_t map_id;   /* mapping: unique id for the duplicate table (1..) */
    uint16_t save_len; /* parent path length before this frame's component */
} sj_frame;

/* Duplicate-table entry: decoded key identity under one map instance. */
typedef struct sj_dup_ent {
    uint64_t hash;
    uint32_t map_id; /* 0 = empty slot (map ids start at 1) */
    uint32_t off;    /* key content offset in base (opening quote + 1) */
    uint32_t len;    /* key content length (quotes excluded) */
    uint32_t esc;    /* key carries an escape */
} sj_dup_ent;

typedef struct sj_ctx {
    const char* base;
    size_t len;
    const yep_sjson_opts* o;
    yep_dom* dom; /* NULL = validate only */
    const yep_resolver* res;
    int depth;
    sj_frame fr[YEP_JSON_MAX_DEPTH];
    char path[256];
    size_t path_len;
    int path_trunc;
    uint32_t next_map_id;
    /* the pending mapping key (the immediately preceding token) */
    uint32_t pkey_off, pkey_len;
    uint8_t pkey_esc;
    /* duplicate set (open addressing, keyed by map id + decoded key) */
    sj_dup_ent* dup;
    uint32_t dup_cap, dup_n;
    yep_key_scratch scratch;
    size_t long_key_at; /* first over-budget simple key offset (SIZE_MAX none) */
} sj_ctx;

static void sj_release(sj_ctx* c) {
    if (c->dup != NULL) {
        yep_free(yep_system_allocator(), c->dup);
        c->dup = NULL;
        c->dup_cap = 0;
        c->dup_n = 0;
    }
    yep_key_scratch_free(&c->scratch);
}

static int sj_ws_byte(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/* Sets the thread-local error message (message + line/col + offset) from a
 * detail and returns the matching YeptrisStatus; the detail channel itself
 * is NOT touched (the JSON Lines reader restates its translated detail). */
YeptrisStatus yep_sjson_tls_error(const YeptrisJsonError* e) {
    switch ((YeptrisJsonErrorCode)e->code) {
    case YEPTRIS_JSON_ERR_SYNTAX:
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, e->line, e->col, e->offset,
                      "not strict JSON at byte %zu", e->offset);
        return YEPTRIS_ERROR_PARSE;
    case YEPTRIS_JSON_ERR_DUPLICATE_KEY:
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, e->line, e->col, e->offset,
                      "duplicate object key at byte %zu", e->offset);
        return YEPTRIS_ERROR_PARSE;
    case YEPTRIS_JSON_ERR_NONFINITE:
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, e->line, e->col, e->offset,
                      "non-finite number token at byte %zu", e->offset);
        return YEPTRIS_ERROR_PARSE;
    case YEPTRIS_JSON_ERR_BOM:
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, e->line, e->col, e->offset,
                      "byte-order mark is not JSON whitespace");
        return YEPTRIS_ERROR_PARSE;
    case YEPTRIS_JSON_ERR_ENCODING:
        yep_error_set(yep_error_tls(), YEP_ERR_ENCODING, e->line, e->col, e->offset,
                      "ill-formed UTF-8 at byte %zu", e->offset);
        return YEPTRIS_ERROR_ENCODING;
    case YEPTRIS_JSON_ERR_DEPTH:
        yep_error_set(yep_error_tls(), YEP_ERR_DEPTH, e->line, e->col, e->offset,
                      "nesting depth exceeds the limit");
        return YEPTRIS_ERROR_DEPTH;
    case YEPTRIS_JSON_ERR_LIMIT:
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, e->line, e->col, e->offset,
                      "document exceeds the byte limit");
        return YEPTRIS_ERROR_LIMIT;
    default:
        return YEPTRIS_ERROR_INTERNAL;
    }
}

/* Builds the full error detail (code + offset + line/col + current path
 * for in-walk errors), records it, sets the tls message and returns the
 * matching YeptrisStatus. */
static YeptrisStatus sj_finish_error(const YeptrisJsonError* e) {
    yep_sjson_err_set(e);
    return yep_sjson_tls_error(e);
}

static YeptrisStatus sj_fail(sj_ctx* c, YeptrisJsonErrorCode code, size_t off) {
    YeptrisJsonError e;
    memset(&e, 0, sizeof(e));
    e.code = (uint32_t)code;
    e.offset = off;
    yep_sjson_pos_of(c->base, off, &e.line, &e.col);
    size_t pl = c->path_len < sizeof(e.path) - 1 ? c->path_len : sizeof(e.path) - 1;
    if (pl > 0) {
        memcpy(e.path, c->path, pl);
    }
    e.path[pl] = '\0';
    return sj_finish_error(&e);
}

/* a duplicate key at key token [at, end): first_off/first_len are the
 * FIRST occurrence's content span (opening quote + 1, quotes excluded). */
static YeptrisStatus sj_dup_fail(sj_ctx* c, uint32_t first_off, uint32_t first_len, size_t at,
                                 size_t end) {
    YeptrisJsonError e;
    memset(&e, 0, sizeof(e));
    e.code = (uint32_t)YEPTRIS_JSON_ERR_DUPLICATE_KEY;
    e.offset = at;
    e.first_off = (size_t)first_off - 1; /* back to the opening quote */
    e.first_len = (size_t)first_len + 2; /* quotes included, as in the source */
    e.dup_off = at;
    e.dup_len = end - at;
    yep_sjson_pos_of(c->base, at, &e.line, &e.col);
    size_t pl = c->path_len < sizeof(e.path) - 1 ? c->path_len : sizeof(e.path) - 1;
    if (pl > 0) {
        memcpy(e.path, c->path, pl);
    }
    e.path[pl] = '\0';
    return sj_finish_error(&e);
}

static YeptrisStatus sj_oom(sj_ctx* c) {
    (void)c;
    return YEPTRIS_ERROR_MEMORY;
}

/* ---- JSON Pointer path maintenance ---- */

static YeptrisStatus sj_path_push_index(sj_ctx* c, uint32_t idx) {
    if (c->path_trunc) {
        return YEPTRIS_OK;
    }
    char tmp[16];
    int n = 0;
    uint32_t v = idx;
    do {
        tmp[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v != 0);
    if (c->path_len + 1 + (size_t)n > sizeof(c->path) - 1) {
        c->path_trunc = 1; /* truncate at the component boundary */
        return YEPTRIS_OK;
    }
    c->path[c->path_len] = '/';
    for (int k = 0; k < n; k++) {
        c->path[c->path_len + 1 + (size_t)k] = tmp[n - 1 - k];
    }
    c->path_len += 1 + (size_t)n;
    c->path[c->path_len] = '\0';
    return YEPTRIS_OK;
}

static YeptrisStatus sj_path_push_key(sj_ctx* c, uint32_t koff, uint32_t klen, int kesc) {
    if (c->path_trunc) {
        return YEPTRIS_OK;
    }
    const char* kp = c->base + koff;
    size_t kl = klen;
    if (kesc) {
        if (!yep_key_scratch_reserve(&c->scratch, (size_t)klen + 1)) {
            return sj_oom(c);
        }
        kl = yep_json_key_decode(c->base, koff, klen, c->scratch.buf);
        kp = c->scratch.buf;
    }
    /* RFC 6901 escaping: '~' -> '~0', '/' -> '~1' */
    size_t need = 1;
    for (size_t i = 0; i < kl; i++) {
        need += (kp[i] == '/' || kp[i] == '~') ? 2 : 1;
        if (c->path_len + need > sizeof(c->path) - 1) {
            c->path_trunc = 1; /* drop the whole component */
            return YEPTRIS_OK;
        }
    }
    char* w = c->path + c->path_len;
    *w++ = '/';
    for (size_t i = 0; i < kl; i++) {
        if (kp[i] == '~') {
            *w++ = '~';
            *w++ = '0';
        } else if (kp[i] == '/') {
            *w++ = '~';
            *w++ = '1';
        } else {
            *w++ = kp[i];
        }
    }
    c->path_len += need;
    c->path[c->path_len] = '\0';
    return YEPTRIS_OK;
}

/* ---- duplicate-key set ---- */

static int sj_dup_grow(sj_ctx* c) {
    uint32_t ncap = c->dup_cap ? c->dup_cap * 2 : 32;
    sj_dup_ent* nd = (sj_dup_ent*)yep_alloc(yep_system_allocator(), (size_t)ncap * sizeof(*nd));
    if (nd == NULL) {
        return 0;
    }
    memset(nd, 0, (size_t)ncap * sizeof(*nd));
    if (c->dup != NULL) {
        for (uint32_t i = 0; i < c->dup_cap; i++) {
            sj_dup_ent* e = &c->dup[i];
            if (e->map_id == 0) {
                continue;
            }
            uint32_t j = (uint32_t)e->hash & (ncap - 1);
            while (nd[j].map_id != 0) {
                j = (j + 1) & (ncap - 1);
            }
            nd[j] = *e;
        }
        yep_free(yep_system_allocator(), c->dup);
    }
    c->dup = nd;
    c->dup_cap = ncap;
    return 1;
}

/* Adds key (map_id, content span) to the set. Returns 1 = duplicate
 * (first_off/first_len = the first occurrence's content span),
 * 0 = new, -1 = OOM. */
static int sj_dup_add(sj_ctx* c, uint32_t map_id, uint32_t off, uint32_t len, int esc,
                      uint32_t* first_off, uint32_t* first_len) {
    uint64_t h = 0;
    if (!yep_json_key_hash(c->base, off, len, esc, &c->scratch, &h)) {
        return -1;
    }
    if (c->dup_cap == 0 || (uint64_t)(c->dup_n + 1) * 10 > (uint64_t)c->dup_cap * 7) {
        if (!sj_dup_grow(c)) {
            return -1;
        }
    }
    uint32_t mask = c->dup_cap - 1;
    uint32_t j = (uint32_t)h & mask;
    for (;;) {
        sj_dup_ent* e = &c->dup[j];
        if (e->map_id == 0) {
            e->hash = h;
            e->map_id = map_id;
            e->off = off;
            e->len = len;
            e->esc = (uint32_t)esc;
            c->dup_n++;
            return 0;
        }
        if (e->map_id == map_id && e->hash == h) {
            int eq = yep_json_key_equal(c->base, off, len, esc, e->off, e->len, (int)e->esc,
                                        &c->scratch);
            if (eq < 0) {
                return -1;
            }
            if (eq == 1) {
                *first_off = e->off;
                *first_len = e->len;
                return 1;
            }
        }
        j = (j + 1) & mask;
    }
}

/* ---- scalar node builders (the legacy strict-JSON DOM shapes) ---- */

static YeptrisStatus sj_raw_set(sj_ctx* c, uint32_t id, size_t at, size_t end) {
    if (c->dom == NULL || (c->o->flags & YEPTRIS_JSON_F_RAW_TOKENS) == 0) {
        return YEPTRIS_OK;
    }
    if (!yep_dom_raw_set(c->dom, id, (uint32_t)at, (uint32_t)(end - at))) {
        return sj_oom(c);
    }
    return YEPTRIS_OK;
}

static YeptrisStatus sj_build_string(sj_ctx* c, const yep_json_tok* t) {
    if (c->dom == NULL) {
        return YEPTRIS_OK;
    }
    yep_dom* d = c->dom;
    uint32_t at = (uint32_t)t->at;
    uint32_t end = (uint32_t)t->end;
    uint32_t koff = at + 1;
    uint32_t klen = end - at - 2;
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, NULL, NULL, 0, YEP_STYLE_DOUBLE_QUOTED, 0, 0);
    if (id == UINT32_MAX) {
        return sj_oom(c);
    }
    yep_dnode* n = &d->nodes[id];
    if (t->has_escape) {
        char* dst = yep_dom_str_tail(d, klen);
        if (dst == NULL) {
            return sj_oom(c);
        }
        n->value = yep_dom_str_commit(d, yep_finish_double_into(c->base, koff, end - 1, dst, klen));
        {
            yep_view dec = yep_dom_view(d, n->value);
            n->json_clean = (uint8_t)yep_scan_json_clean(dec.p, dec.len);
        }
        n->no_exotic = 1; /* JSON-class string: the walker rejected every
                           * control byte; escapes only */
    } else {
        yep_view v = {c->base + koff, klen};
        yep_dom_assign_value(d, id, &v, 1);
        n->json_clean = 1;
    }
    n->style = YEP_STYLE_DOUBLE_QUOTED;
    n->tag_id = YEPTRIS_TAG_STR;
    {
        YeptrisStatus st = sj_raw_set(c, id, t->at, t->end);
        if (st != YEPTRIS_OK) {
            return st;
        }
    }
    if (dom_place(d, id) != 0) {
        return sj_oom(c);
    }
    return YEPTRIS_OK;
}

static YeptrisStatus sj_build_number(sj_ctx* c, const yep_json_tok* t) {
    if (c->dom == NULL) {
        return YEPTRIS_OK;
    }
    yep_dom* d = c->dom;
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, NULL, NULL, 0, YEP_STYLE_PLAIN, 1, 0);
    if (id == UINT32_MAX) {
        return sj_oom(c);
    }
    yep_view v = {c->base + t->at, (uint32_t)(t->end - t->at)};
    yep_dom_assign_value(d, id, &v, 1);
    d->nodes[id].tag_id = yep_resolve_number(c->res, t->is_float);
    {
        YeptrisStatus st = sj_raw_set(c, id, t->at, t->end);
        if (st != YEPTRIS_OK) {
            return st;
        }
    }
    if (dom_place(d, id) != 0) {
        return sj_oom(c);
    }
    return YEPTRIS_OK;
}

static YeptrisStatus sj_build_literal(sj_ctx* c, const yep_json_tok* t) {
    if (c->dom == NULL) {
        return YEPTRIS_OK;
    }
    yep_dom* d = c->dom;
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, NULL, NULL, 0, YEP_STYLE_PLAIN, 1, 0);
    if (id == UINT32_MAX) {
        return sj_oom(c);
    }
    yep_view v = {c->base + t->at, (uint32_t)(t->end - t->at)};
    yep_dom_assign_value(d, id, &v, 1);
    d->nodes[id].tag_id = c->base[t->at] == 'n' ? YEPTRIS_TAG_NULL : YEPTRIS_TAG_BOOL;
    {
        YeptrisStatus st = sj_raw_set(c, id, t->at, t->end);
        if (st != YEPTRIS_OK) {
            return st;
        }
    }
    if (dom_place(d, id) != 0) {
        return sj_oom(c);
    }
    return YEPTRIS_OK;
}

/* Non-finite literal accepted under YEPTRIS_JSON_F_ALLOW_NONFINITE: a plain
 * scalar holding the engine's YAML non-finite spelling (so the YAML
 * resolver types it float and typed accessors/emitters agree), raw span =
 * the original JSON word. */
static YeptrisStatus sj_build_nonfinite(sj_ctx* c, const yep_json_tok* t) {
    if (c->dom == NULL) {
        return YEPTRIS_OK;
    }
    const char* word = t->nonfinite == 1 ? ".nan" : t->nonfinite == 3 ? "-.inf" : ".inf";
    uint32_t wl = (uint32_t)strlen(word);
    yep_dom* d = c->dom;
    uint32_t id = dom_open_node(d, YEP_DOM_SCALAR, NULL, NULL, 0, YEP_STYLE_PLAIN, 1, 0);
    if (id == UINT32_MAX) {
        return sj_oom(c);
    }
    yep_view v = {word, wl};
    yep_dom_assign_value(d, id, &v, 0);                    /* not input-borrowed: arena copy */
    d->nodes[id].tag_id = c->res->resolve(NULL, word, wl); /* core12: float */
    {
        YeptrisStatus st = sj_raw_set(c, id, t->at, t->end);
        if (st != YEPTRIS_OK) {
            return st;
        }
    }
    if (dom_place(d, id) != 0) {
        return sj_oom(c);
    }
    return YEPTRIS_OK;
}

/* One scalar token (a mapping key, a mapping/sequence value, or the
 * scalar root): key bookkeeping + duplicate check + node build. */
static YeptrisStatus sj_scalar(sj_ctx* c, const yep_json_tok* t) {
    int is_key = 0;
    if (c->depth > 0) {
        sj_frame* f = &c->fr[c->depth - 1];
        if (f->kind == 1 && f->key_next) {
            is_key = 1;
            uint32_t koff = (uint32_t)(t->at + 1);
            uint32_t klen = (uint32_t)(t->end - t->at - 2);
            int kesc = t->has_escape;
            /* the simple-key budget: the raw token (opening quote through the
             * colon, whitespace included) may not exceed 1024 characters —
             * deferred until the grammar walk succeeds (legacy order) */
            size_t j = t->end;
            while (j < c->len && sj_ws_byte(c->base[j])) {
                j++;
            }
            if (j < c->len && c->base[j] == ':' && j - t->at > 1024 &&
                yep_simple_key_chars(c->base + t->at, j - t->at) > 1024 &&
                c->long_key_at == SIZE_MAX) {
                c->long_key_at = t->at;
            }
            if ((c->o->flags & YEPTRIS_JSON_F_ALLOW_DUPLICATE_KEYS) == 0) {
                uint32_t foff = 0, flen = 0;
                int r = sj_dup_add(c, f->map_id, koff, klen, kesc, &foff, &flen);
                if (r < 0) {
                    return sj_oom(c);
                }
                if (r == 1) {
                    return sj_dup_fail(c, foff, flen, t->at, t->end);
                }
            }
            c->pkey_off = koff;
            c->pkey_len = klen;
            c->pkey_esc = (uint8_t)kesc;
            f->key_next = 0;
        } else if (f->kind == 1) {
            f->key_next = 1;
        } else {
            f->index++;
        }
    }
    if (is_key || t->cls == '"') {
        return sj_build_string(c, t);
    }
    if (t->cls == 'a') {
        if (t->nonfinite != 0) {
            return sj_build_nonfinite(c, t);
        }
        return sj_build_literal(c, t);
    }
    return sj_build_number(c, t);
}

static YeptrisStatus sj_open_container(sj_ctx* c, size_t at, int is_map) {
    if (c->depth >= c->o->max_depth) {
        return sj_fail(c, YEPTRIS_JSON_ERR_DEPTH, at);
    }
    if (c->dom != NULL) {
        yep_dom* d = c->dom;
        uint32_t id =
            dom_open_node(d, is_map ? YEP_DOM_MAPPING : YEP_DOM_SEQUENCE, NULL, NULL, 0, 0, 0, 1);
        if (id == UINT32_MAX) {
            return sj_oom(c);
        }
        if (dom_place(d, id) != 0) {
            return sj_oom(c);
        }
        d->map_pending_key[d->depth] = 0;
        d->stack[d->depth++] = id;
    }
    sj_frame* nf = &c->fr[c->depth];
    nf->kind = (uint8_t)(is_map ? 1 : 0);
    nf->key_next = (uint8_t)(is_map ? 1 : 0);
    nf->index = 0;
    nf->map_id = is_map ? c->next_map_id++ : 0;
    nf->save_len = (uint16_t)c->path_len;
    nf->save_trunc = (uint8_t)c->path_trunc;
    if (c->depth > 0) {
        sj_frame* pf = &c->fr[c->depth - 1];
        YeptrisStatus st;
        if (pf->kind == 1) {
            st = sj_path_push_key(c, c->pkey_off, c->pkey_len, c->pkey_esc);
            if (st != YEPTRIS_OK) {
                return st;
            }
            pf->key_next = 1; /* the container consumed the value slot */
        } else {
            st = sj_path_push_index(c, pf->index);
            if (st != YEPTRIS_OK) {
                return st;
            }
            pf->index++;
        }
    }
    c->depth++;
    return YEPTRIS_OK;
}

static void sj_close_container(sj_ctx* c) {
    if (c->depth == 0) {
        return; /* the walker never delivers an unmatched close */
    }
    sj_frame* f = &c->fr[c->depth - 1];
    c->depth--;
    c->path_len = f->save_len;
    c->path_trunc = f->save_trunc;
    c->path[c->path_len] = '\0';
    if (c->dom != NULL) {
        c->dom->depth--;
    }
}

YeptrisStatus yep_sjson_run(const char* base, size_t len, size_t start, int gated,
                            const yep_sjson_opts* o, yep_dom* dom) {
    sj_ctx c;
    /* initialize every field the walk reads (the big arrays are written
     * before read: path[0] here, frames at push, dup table on alloc) */
    c.base = base;
    c.len = len;
    c.o = o;
    c.dom = dom;
    c.res = dom != NULL ? yep_dom_resolver(dom) : yep_resolver_core12();
    c.depth = 0;
    c.path[0] = '\0';
    c.path_len = 0;
    c.path_trunc = 0;
    c.next_map_id = 1;
    c.pkey_off = 0;
    c.pkey_len = 0;
    c.pkey_esc = 0;
    c.dup = NULL;
    c.dup_cap = 0;
    c.dup_n = 0;
    c.scratch.buf = NULL;
    c.scratch.cap = 0;
    c.long_key_at = SIZE_MAX;

    yep_sjson_err_clear();

    size_t i = start;
    while (i < len && sj_ws_byte(base[i])) {
        i++;
    }
    if (i >= len) {
        YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, i);
        sj_release(&c);
        return st;
    }
    if (base[i] == '[' || base[i] == '{') {
        int is_map = base[i] == '{';
        YeptrisStatus st = sj_open_container(&c, i, is_map);
        if (st != YEPTRIS_OK) {
            sj_release(&c);
            return st;
        }
        yep_json_walk w;
        yep_json_walk_init(&w, base, len, i, o->max_depth);
        w.strict = 1;
        w.allow_tabs = 1;
        w.nonfinite = (o->flags & YEPTRIS_JSON_F_ALLOW_NONFINITE) ? YEP_JSON_NONFINITE_ACCEPT
                                                                  : YEP_JSON_NONFINITE_REPORT;
        yep_json_tok t;
        for (;;) {
            yep_jw_status ws = yep_json_walk_next(&w, &t);
            if (ws == YEP_JW_REJECT) {
                st = YEPTRIS_OK;
                if (w.nonfinite_at != SIZE_MAX) {
                    st = sj_fail(&c, YEPTRIS_JSON_ERR_NONFINITE, w.nonfinite_at);
                } else if (w.depth >= w.max_depth && w.err_at < len &&
                           (base[w.err_at] == '[' || base[w.err_at] == '{')) {
                    st = sj_fail(&c, YEPTRIS_JSON_ERR_DEPTH, w.err_at);
                } else {
                    st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, w.err_at);
                }
                sj_release(&c);
                return st;
            }
            if (ws == YEP_JW_DONE) {
                sj_close_container(&c); /* the root's closer */
                break;
            }
            switch (t.cls) {
            case '{':
            case '[':
                st = sj_open_container(&c, t.at, t.cls == '{');
                if (st != YEPTRIS_OK) {
                    sj_release(&c);
                    return st;
                }
                break;
            case '}':
            case ']':
                sj_close_container(&c);
                break;
            default:
                st = sj_scalar(&c, &t);
                if (st != YEPTRIS_OK) {
                    sj_release(&c);
                    return st;
                }
                break;
            }
        }
        /* trailing whitespace only, then EOF */
        size_t tr = w.i;
        while (tr < len && sj_ws_byte(base[tr])) {
            tr++;
        }
        if (tr != len) {
            st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, tr);
            sj_release(&c);
            return st;
        }
    } else {
        /* scalar root (depth 0) through the same scan kernels */
        size_t at = i;
        yep_json_tok t;
        memset(&t, 0, sizeof(t));
        char ch = base[i];
        int allow_nf = (o->flags & YEPTRIS_JSON_F_ALLOW_NONFINITE) != 0;
        if (ch == '"') {
            size_t close = 0;
            int esc = 0;
            if (!yep_json_string(base, len, &i, &close, &esc)) {
                YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, at);
                sj_release(&c);
                return st;
            }
            t.at = at;
            t.end = i;
            t.cls = '"';
            t.has_escape = esc;
        } else if (ch == 't' || ch == 'f' || ch == 'n') {
            const char* word = ch == 't' ? "true" : ch == 'f' ? "false" : "null";
            if (!yep_json_literal(base, len, &i, word)) {
                /* the literal kernel advances i past a matched word before
                 * the delimiter check rejects (yep_json_document's mark) */
                YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, i);
                sj_release(&c);
                return st;
            }
            t.at = at;
            t.end = i;
            t.cls = 'a';
        } else {
            int nf = 0;
            size_t k = at;
            if (ch == 'N' || ch == 'I' || ch == '+' || ch == '-') {
                nf = yep_json_nonfinite(base, len, &k);
            }
            if (nf != 0 && !allow_nf) {
                YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_NONFINITE, at);
                sj_release(&c);
                return st;
            }
            if (nf != 0) {
                i = k;
                t.at = at;
                t.end = k;
                t.cls = 'a';
                t.nonfinite = nf;
            } else if (ch == '-' || (ch >= '0' && ch <= '9')) {
                int is_float = 0;
                if (!yep_json_number_scan(base, len, &i, &is_float, NULL, NULL)) {
                    YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, at);
                    sj_release(&c);
                    return st;
                }
                t.at = at;
                t.end = i;
                t.cls = '#';
                t.nshape = is_float;
                t.is_float = (is_float == 1); /* shape 2 = big int: int-typed */
            } else {
                YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, at);
                sj_release(&c);
                return st;
            }
        }
        while (i < len && sj_ws_byte(base[i])) {
            i++;
        }
        if (i != len) {
            YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, i);
            sj_release(&c);
            return st;
        }
        {
            YeptrisStatus st = sj_scalar(&c, &t);
            if (st != YEPTRIS_OK) {
                sj_release(&c);
                return st;
            }
        }
    }

    /* UTF-8 well-formedness: legacy JSON order (grammar first, then the
     * encoding gate's validation over the whole parsed buffer) */
    if (gated) {
        size_t uerr = 0;
        if (!yep_utf8_validate((const unsigned char*)base, len, &uerr)) {
            YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_ENCODING, uerr);
            sj_release(&c);
            return st;
        }
    }
    /* the >1024-char simple-key budget (the legacy JSON faces' law) */
    if (c.long_key_at != SIZE_MAX) {
        YeptrisStatus st = sj_fail(&c, YEPTRIS_JSON_ERR_SYNTAX, c.long_key_at);
        sj_release(&c);
        return st;
    }
    sj_release(&c);
    return YEPTRIS_OK;
}
