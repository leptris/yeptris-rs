/* jmes_value.c — the JMESPath value store, source adapters and writers.
 *
 * Every evaluated value is a yq_val in the result's table: scalars are
 * decoded inline (strings borrow the source bytes or live in the
 * result's string buffer), containers are either SYNTHETIC (items /
 * pairs blocks) or borrowed references to a tape record / DOM node
 * until the freeze pass converts the result's reachable containers
 * into immutable synthetic form. The tape adapter reads the records
 * in place (no columns, no tree); the DOM adapter resolves aliases and
 * types scalars through the JSON Pointer face's DOM view so both
 * routes answer the same kind and the same bytes.
 */

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/jmespath.h>
#include <yeptris/json.h>

#include "common/error.h"
#include "dom/dom.h"
#include "emit/float/api.h"
#include "parse/numbers.h"
#include "parse/scalars.h"
#include "query/query_in.h"
#include "scan/json.h"

#include "query/jmes.h"

/* ---- result allocation + diagnostics ----------------------------------- */

yeptris_jmes_result* yq_result_new(const yeptris_jmespath* q, const yeptris_json_tape* t,
                                   const yep_dom* d) {
    yeptris_jmes_result* r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return NULL;
    }
    r->q = q;
    r->tape = t;
    r->dom = d;
    r->err = YEPTRIS_OK;
    /* slot 0 is reserved as the result root */
    if (yq_alloc_val(r) == YEPTRIS_JMES_NONE) {
        yq_result_dispose(r);
        return NULL;
    }
    return r;
}

void yq_result_dispose(yeptris_jmes_result* r) {
    if (r == NULL) {
        return;
    }
    free(r->vals);
    free(r->items);
    free(r->pairs);
    free(r->sbuf);
    free(r);
}

void yq_fail(yeptris_jmes_result* r, YeptrisStatus st, const char* fmt, ...) {
    if (r == NULL || r->err != YEPTRIS_OK) {
        return;
    }
    r->err = st;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->msg, sizeof(r->msg), fmt, ap);
    va_end(ap);
}

uint32_t yq_alloc_val(yeptris_jmes_result* r) {
    if (r == NULL || r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    if (r->nvals == UINT32_MAX) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return YEPTRIS_JMES_NONE;
    }
    if (r->nvals == r->cap_vals) {
        size_t cap = r->cap_vals ? (size_t)r->cap_vals * 2 : 32;
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        if (cap <= r->nvals) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return YEPTRIS_JMES_NONE;
        }
        yq_val* grown = realloc(r->vals, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return YEPTRIS_JMES_NONE;
        }
        r->vals = grown;
        r->cap_vals = (uint32_t)cap;
    }
    uint32_t h = r->nvals++;
    memset(&r->vals[h], 0, sizeof(yq_val));
    return h;
}

/* ---- the owned string buffer (offsets, never pointers) ------------------ */

int yq_sbuf_put(yeptris_jmes_result* r, const char* p, size_t len, uint32_t* off) {
    if (r == NULL || r->err != YEPTRIS_OK) {
        return -1;
    }
    if (len == 0) {
        if (off != NULL) {
            *off = 0;
        }
        return 0;
    }
    if (len > UINT32_MAX - r->slen) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return -1;
    }
    /* a source span inside the buffer itself must survive the realloc */
    uintptr_t a = (uintptr_t)p;
    uintptr_t base = (uintptr_t)r->sbuf;
    int inside = (r->sbuf != NULL && a >= base && a < base + r->slen);
    size_t src_off = inside ? (size_t)(a - base) : 0;
    if (r->slen + len > r->scap) {
        size_t cap = r->scap ? r->scap : 64;
        while (cap < r->slen + len) {
            if (cap > SIZE_MAX / 2) {
                yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
                return -1;
            }
            cap *= 2;
        }
        char* grown = realloc(r->sbuf, cap);
        if (grown == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        r->sbuf = grown;
        r->scap = cap;
    }
    const char* sp = inside ? r->sbuf + src_off : p;
    memmove(r->sbuf + r->slen, sp, len);
    if (off != NULL) {
        *off = (uint32_t)r->slen;
    }
    r->slen += len;
    return 0;
}

const char* yq_str(const yeptris_jmes_result* r, uint32_t h, size_t* len) {
    if (len != NULL) {
        *len = 0;
    }
    if (r == NULL || h >= r->nvals) {
        return NULL;
    }
    const yq_val* v = &r->vals[h];
    if (v->kind != YQV_STR) {
        return NULL;
    }
    if (len != NULL) {
        *len = v->str_len;
    }
    if (v->str_len == 0) {
        return NULL;
    }
    return v->str_owned ? r->sbuf + v->str_off : v->str_p;
}

/* ---- scalar constructors ----------------------------------------------- */

uint32_t yq_mk_null(yeptris_jmes_result* r) {
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_NULL;
    }
    return h;
}

uint32_t yq_mk_bool(yeptris_jmes_result* r, int b) {
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_BOOL;
        r->vals[h].b = (uint8_t)(b != 0);
    }
    return h;
}

uint32_t yq_mk_int(yeptris_jmes_result* r, int64_t i) {
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_INT;
        r->vals[h].i = i;
    }
    return h;
}

uint32_t yq_mk_float(yeptris_jmes_result* r, double f) {
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_FLOAT;
        r->vals[h].f = f;
    }
    return h;
}

uint32_t yq_mk_str_borrow(yeptris_jmes_result* r, const char* p, size_t len) {
    if (len > UINT32_MAX) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return YEPTRIS_JMES_NONE;
    }
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_STR;
        r->vals[h].str_owned = 0;
        r->vals[h].str_p = len != 0 ? p : NULL;
        r->vals[h].str_len = (uint32_t)len;
    }
    return h;
}

uint32_t yq_mk_str_copy(yeptris_jmes_result* r, const char* p, size_t len) {
    if (len == 0) {
        return yq_mk_str_borrow(r, NULL, 0);
    }
    uint32_t off = 0;
    if (yq_sbuf_put(r, p, len, &off) != 0) {
        return YEPTRIS_JMES_NONE;
    }
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_STR;
        r->vals[h].str_owned = 1;
        r->vals[h].str_off = off;
        r->vals[h].str_len = (uint32_t)len;
    }
    return h;
}

uint32_t yq_mk_str_sbuf(yeptris_jmes_result* r, uint32_t off, uint32_t len) {
    uint32_t h = yq_alloc_val(r);
    if (h != YEPTRIS_JMES_NONE) {
        r->vals[h].kind = YQV_STR;
        r->vals[h].str_owned = 1;
        r->vals[h].str_off = off;
        r->vals[h].str_len = len;
    }
    return h;
}

/* ---- small vectors ------------------------------------------------------ */

int yq_vec_push(yeptris_jmes_result* r, yq_u32vec* vec, uint32_t x) {
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    if (vec->n == vec->cap) {
        size_t cap = vec->cap ? (size_t)vec->cap * 2 : 8;
        if (cap > UINT32_MAX) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        uint32_t* grown = realloc(vec->v, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        vec->v = grown;
        vec->cap = (uint32_t)cap;
    }
    vec->v[vec->n++] = x;
    return 0;
}

void yq_vec_free(yq_u32vec* vec) {
    free(vec->v);
    vec->v = NULL;
    vec->n = 0;
    vec->cap = 0;
}

int yq_pair_push(yeptris_jmes_result* r, yq_pairvec* vec, yq_pair p) {
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    if (vec->n == vec->cap) {
        size_t cap = vec->cap ? (size_t)vec->cap * 2 : 8;
        if (cap > UINT32_MAX) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        yq_pair* grown = realloc(vec->v, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        vec->v = grown;
        vec->cap = (uint32_t)cap;
    }
    vec->v[vec->n++] = p;
    return 0;
}

int yq_pair_set(yeptris_jmes_result* r, yq_pairvec* vec, uint32_t key_off, uint32_t key_len,
                uint32_t val) {
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    for (uint32_t i = 0; i < vec->n; i++) {
        yq_pair* p = &vec->v[i];
        if (p->key_len == key_len &&
            (key_len == 0 || memcmp(r->sbuf + p->key_off, r->sbuf + key_off, key_len) == 0)) {
            p->val = val;
            return 0;
        }
    }
    yq_pair p = {key_off, key_len, val};
    return yq_pair_push(r, vec, p);
}

void yq_pairvec_free(yq_pairvec* vec) {
    free(vec->v);
    vec->v = NULL;
    vec->n = 0;
    vec->cap = 0;
}

/* ---- synthetic container constructors ----------------------------------- */

static int yq_items_reserve(yeptris_jmes_result* r, uint32_t n, uint32_t* off) {
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    if (n > UINT32_MAX - r->nitems) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return -1;
    }
    if (r->nitems + n > r->cap_items) {
        size_t cap = r->cap_items ? (size_t)r->cap_items * 2 : 16;
        while (cap < (size_t)r->nitems + n) {
            if (cap > UINT32_MAX) {
                cap = UINT32_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < (size_t)r->nitems + n) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        uint32_t* grown = realloc(r->items, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        r->items = grown;
        r->cap_items = (uint32_t)cap;
    }
    *off = r->nitems;
    r->nitems += n;
    return 0;
}

static int yq_pairs_reserve(yeptris_jmes_result* r, uint32_t n, uint32_t* off) {
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    if (n > UINT32_MAX - r->npairs) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return -1;
    }
    if (r->npairs + n > r->cap_pairs) {
        size_t cap = r->cap_pairs ? (size_t)r->cap_pairs * 2 : 16;
        while (cap < (size_t)r->npairs + n) {
            if (cap > UINT32_MAX) {
                cap = UINT32_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < (size_t)r->npairs + n) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        yq_pair* grown = realloc(r->pairs, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        r->pairs = grown;
        r->cap_pairs = (uint32_t)cap;
    }
    *off = r->npairs;
    r->npairs += n;
    return 0;
}

uint32_t yq_array_from(yeptris_jmes_result* r, const uint32_t* hs, uint32_t n) {
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    uint32_t off = 0;
    if (yq_items_reserve(r, n, &off) != 0) {
        return YEPTRIS_JMES_NONE;
    }
    if (n != 0) {
        memcpy(r->items + off, hs, n * sizeof(uint32_t));
    }
    uint32_t h = yq_alloc_val(r);
    if (h == YEPTRIS_JMES_NONE) {
        return YEPTRIS_JMES_NONE;
    }
    r->vals[h].kind = YQV_ARRAY;
    r->vals[h].src = YQV_SYNTH;
    r->vals[h].child_off = off;
    r->vals[h].count = n;
    r->vals[h].count_known = 1;
    return h;
}

uint32_t yq_object_from(yeptris_jmes_result* r, const yq_pair* pairs, uint32_t n) {
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    uint32_t off = 0;
    if (yq_pairs_reserve(r, n, &off) != 0) {
        return YEPTRIS_JMES_NONE;
    }
    if (n != 0) {
        memcpy(r->pairs + off, pairs, n * sizeof(yq_pair));
    }
    uint32_t h = yq_alloc_val(r);
    if (h == YEPTRIS_JMES_NONE) {
        return YEPTRIS_JMES_NONE;
    }
    r->vals[h].kind = YQV_OBJECT;
    r->vals[h].src = YQV_SYNTH;
    r->vals[h].child_off = off;
    r->vals[h].count = n;
    r->vals[h].count_known = 1;
    return h;
}

/* ---- tape records ------------------------------------------------------- */

typedef struct yq_rec {
    uint8_t k;
    uint32_t off;
    uint32_t len;
} yq_rec;

static void yq_tape_rec(const yeptris_json_tape* t, size_t i, yq_rec* r) {
    if (t->recs != NULL && t->_rec_primary) {
        yeptris_tape_rec v = t->recs[i];
        r->k = (uint8_t)(v & 0xFFu);
        r->len = (uint32_t)((v >> 8) & 0xFFFFFFu);
        r->off = (uint32_t)(v >> 32);
    } else {
        r->k = t->kinds[i];
        r->off = t->offs[i];
        r->len = t->lens[i];
    }
}

static size_t yq_rec_next(size_t i, yq_rec r) {
    if (r.k == YEP_T_SEQ_OPEN || r.k == YEP_T_MAP_OPEN) {
        return (size_t)r.off + 1;
    }
    return i + 1;
}

uint32_t yq_from_tape(yeptris_jmes_result* r, size_t rec) {
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    const yeptris_json_tape* t = r->tape;
    if (!yq_tape_ok(t) || rec > UINT32_MAX || rec >= t->count) {
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: tape record out of range");
        return YEPTRIS_JMES_NONE;
    }
    yq_rec x;
    yq_tape_rec(t, rec, &x);
    const char* src = (const char*)t->_src;
    switch (x.k) {
    case YEP_T_NULL:
        return yq_mk_null(r);
    case YEP_T_TRUE:
        return yq_mk_bool(r, 1);
    case YEP_T_FALSE:
        return yq_mk_bool(r, 0);
    case YEP_T_SEQ_OPEN:
    case YEP_T_MAP_OPEN: {
        uint32_t h = yq_alloc_val(r);
        if (h == YEPTRIS_JMES_NONE) {
            return YEPTRIS_JMES_NONE;
        }
        r->vals[h].kind = x.k == YEP_T_SEQ_OPEN ? YQV_ARRAY : YQV_OBJECT;
        r->vals[h].src = YQV_TAPE;
        r->vals[h].rec = (uint32_t)rec;
        return h;
    }
    case YEP_T_STR: {
        if (src == NULL) {
            yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: tape has no source");
            return YEPTRIS_JMES_NONE;
        }
        const char* p = src + x.off;
        if (memchr(p, '\\', x.len) == NULL) {
            return yq_mk_str_borrow(r, p, x.len);
        }
        char inl[256];
        char* tmp = x.len <= sizeof(inl) ? inl : malloc(x.len ? x.len : 1);
        if (tmp == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return YEPTRIS_JMES_NONE;
        }
        uint32_t n = yep_finish_double_into(src, x.off, x.off + x.len, tmp, x.len);
        uint32_t h = yq_mk_str_copy(r, tmp, n);
        if (tmp != inl) {
            free(tmp);
        }
        return h;
    }
    case YEP_T_INT:
    case YEP_T_FLOAT:
    case YEP_T_NUM: {
        size_t j = 0;
        int shape = 0;
        int64_t iv = 0;
        double dv = 0;
        if (src == NULL || !yep_json_number_scan(src + x.off, x.len, &j, &shape, &iv, &dv) ||
            j != x.len) {
            yq_fail(r, YEPTRIS_ERROR_PARSE,
                    "parse error: the tape's number span at byte %u does not re-scan",
                    (unsigned)x.off);
            return YEPTRIS_JMES_NONE;
        }
        return shape == 0 ? yq_mk_int(r, iv) : yq_mk_float(r, dv);
    }
    default:
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: unexpected tape record");
        return YEPTRIS_JMES_NONE;
    }
}

/* ---- DOM nodes ---------------------------------------------------------- */

uint32_t yq_from_dom(yeptris_jmes_result* r, uint32_t node) {
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    const yep_dom* d = r->dom;
    if (d == NULL) {
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: no document tree");
        return YEPTRIS_JMES_NONE;
    }
    uint32_t id = yep_ptr_dom_final(d, node);
    const yep_dnode* n = id == UINT32_MAX ? NULL : yep_dom_node(d, id);
    if (n == NULL) {
        return yq_mk_null(r);
    }
    switch (n->kind) {
    case YEP_DOM_SEQUENCE:
    case YEP_DOM_MAPPING: {
        uint32_t h = yq_alloc_val(r);
        if (h == YEPTRIS_JMES_NONE) {
            return YEPTRIS_JMES_NONE;
        }
        r->vals[h].kind = n->kind == YEP_DOM_SEQUENCE ? YQV_ARRAY : YQV_OBJECT;
        r->vals[h].src = YQV_DOM;
        r->vals[h].rec = id;
        return h;
    }
    case YEP_DOM_SCALAR: {
        YeptrisPointerView pv;
        yep_ptr_dom_view(d, id, &pv);
        switch (pv.kind) {
        case YEPTRIS_POINTER_NULL:
            return yq_mk_null(r);
        case YEPTRIS_POINTER_BOOL:
            return yq_mk_bool(r, pv.b);
        case YEPTRIS_POINTER_INT:
            return pv.exact ? yq_mk_int(r, pv.i64) : yq_mk_float(r, pv.f64);
        case YEPTRIS_POINTER_FLOAT:
            return yq_mk_float(r, pv.f64);
        case YEPTRIS_POINTER_STRING:
            return yq_mk_str_borrow(r, pv.str, pv.str_len);
        default:
            return yq_mk_null(r);
        }
    }
    default:
        return yq_mk_null(r);
    }
}

/* ---- compile-time JSON literals ----------------------------------------- */

static uint32_t yq_lit_node(yeptris_jmes_result* r, const yep_dom* d, uint32_t node) {
    uint32_t id = yep_ptr_dom_final(d, node);
    const yep_dnode* n = id == UINT32_MAX ? NULL : yep_dom_node(d, id);
    if (n == NULL) {
        return yq_mk_null(r);
    }
    if (n->kind == YEP_DOM_SEQUENCE) {
        yq_u32vec vec = {0};
        for (uint32_t c = n->first_child; c != UINT32_MAX;) {
            const yep_dnode* cn = yep_dom_node(d, c);
            if (cn == NULL) {
                break;
            }
            uint32_t next = cn->next_sibling;
            uint32_t h = yq_lit_node(r, d, c);
            if (h == YEPTRIS_JMES_NONE || yq_vec_push(r, &vec, h) != 0) {
                yq_vec_free(&vec);
                return YEPTRIS_JMES_NONE;
            }
            c = next;
        }
        uint32_t h = yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        return h;
    }
    if (n->kind == YEP_DOM_MAPPING) {
        yq_pairvec vec = {0};
        for (uint32_t c = n->first_child; c != UINT32_MAX;) {
            const yep_dnode* kn = yep_dom_node(d, c);
            if (kn == NULL) {
                break;
            }
            uint32_t vp = kn->next_sibling;
            const yep_dnode* vn = vp == UINT32_MAX ? NULL : yep_dom_node(d, vp);
            if (vn == NULL) {
                break;
            }
            uint32_t next = vn->next_sibling;
            uint32_t kf = yep_ptr_dom_final(d, c);
            const yep_dnode* kfn = kf == UINT32_MAX ? NULL : yep_dom_node(d, kf);
            const char* kp = "";
            size_t kl = 0;
            if (kfn != NULL && kfn->kind == YEP_DOM_SCALAR) {
                yep_view kv = yep_dom_view(d, kfn->value);
                kp = kv.len ? kv.p : "";
                kl = kv.len;
            }
            uint32_t koff = 0;
            if (yq_sbuf_put(r, kp, kl, &koff) != 0) {
                yq_pairvec_free(&vec);
                return YEPTRIS_JMES_NONE;
            }
            uint32_t vh = yq_lit_node(r, d, vp);
            if (vh == YEPTRIS_JMES_NONE || yq_pair_set(r, &vec, koff, (uint32_t)kl, vh) != 0) {
                yq_pairvec_free(&vec);
                return YEPTRIS_JMES_NONE;
            }
            c = next;
        }
        uint32_t h = yq_object_from(r, vec.v, vec.n);
        yq_pairvec_free(&vec);
        return h;
    }
    YeptrisPointerView pv;
    yep_ptr_dom_view(d, id, &pv);
    switch (pv.kind) {
    case YEPTRIS_POINTER_NULL:
        return yq_mk_null(r);
    case YEPTRIS_POINTER_BOOL:
        return yq_mk_bool(r, pv.b);
    case YEPTRIS_POINTER_INT:
        return pv.exact ? yq_mk_int(r, pv.i64) : yq_mk_float(r, pv.f64);
    case YEPTRIS_POINTER_FLOAT:
        return yq_mk_float(r, pv.f64);
    case YEPTRIS_POINTER_STRING:
        return yq_mk_str_copy(r, pv.str, pv.str_len);
    default:
        return yq_mk_null(r);
    }
}

uint32_t yq_from_lit(yeptris_jmes_result* r, uint32_t lit_id) {
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    if (r->q == NULL || lit_id >= r->q->nlits) {
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: literal index out of range");
        return YEPTRIS_JMES_NONE;
    }
    const yq_lit* lit = &r->q->lits[lit_id];
    return yq_lit_node(r, lit->dom, lit->root);
}

/* ---- container iteration ------------------------------------------------ */

int yq_iter_init(yeptris_jmes_result* r, uint32_t h, int is_map, yq_iter* it) {
    memset(it, 0, sizeof(*it));
    if (r == NULL || r->err != YEPTRIS_OK || h >= r->nvals) {
        return 0;
    }
    yq_val v = r->vals[h];
    if (v.kind != (is_map ? YQV_OBJECT : YQV_ARRAY)) {
        return 0;
    }
    it->r = r;
    it->h = h;
    it->is_map = (uint8_t)(is_map != 0);
    it->src = v.src;
    if (v.src == YQV_SYNTH) {
        it->pos = 0;
        it->end = v.count;
    } else if (v.src == YQV_TAPE) {
        if (!yq_tape_ok(r->tape)) {
            return 0;
        }
        yq_rec open;
        yq_tape_rec(r->tape, v.rec, &open);
        it->pos = v.rec + 1;
        it->end = open.off;
        if (it->end > r->tape->count || it->end <= v.rec) {
            return 0;
        }
    } else {
        const yep_dnode* n = r->dom != NULL ? yep_dom_node(r->dom, v.rec) : NULL;
        if (n == NULL) {
            return 0;
        }
        it->pos = n->first_child;
        it->end = UINT32_MAX;
    }
    return 1;
}

int yq_iter_next(yeptris_jmes_result* r, yq_iter* it, uint32_t* key_h, uint32_t* val_h) {
    if (key_h != NULL) {
        *key_h = YEPTRIS_JMES_NONE;
    }
    if (val_h != NULL) {
        *val_h = YEPTRIS_JMES_NONE;
    }
    if (r == NULL || r->err != YEPTRIS_OK) {
        return 0;
    }
    if (it->src == YQV_SYNTH) {
        if (it->pos >= it->end) {
            return 0;
        }
        yq_val v = r->vals[it->h];
        if (!it->is_map) {
            uint32_t h = r->items[v.child_off + it->pos];
            it->pos++;
            if (val_h != NULL) {
                *val_h = h;
            }
            return 1;
        }
        yq_pair pr = r->pairs[v.child_off + it->pos];
        it->pos++;
        if (val_h != NULL) {
            *val_h = pr.val;
        }
        if (key_h != NULL) {
            uint32_t kh = yq_mk_str_sbuf(r, pr.key_off, pr.key_len);
            if (kh == YEPTRIS_JMES_NONE) {
                return 0;
            }
            *key_h = kh;
        }
        return 1;
    }
    if (it->src == YQV_TAPE) {
        const yeptris_json_tape* t = r->tape;
        if (it->pos >= it->end) {
            return 0;
        }
        size_t p = it->pos;
        if (!it->is_map) {
            yq_rec vr;
            yq_tape_rec(t, p, &vr);
            size_t next = yq_rec_next(p, vr);
            if (next <= p) {
                it->pos = it->end;
                return 0;
            }
            it->pos = (uint32_t)next;
            if (val_h != NULL) {
                *val_h = yq_from_tape(r, p);
            }
            return r->err == YEPTRIS_OK;
        }
        if (p + 1 >= it->end) {
            it->pos = it->end;
            return 0;
        }
        yq_rec kr, vr;
        yq_tape_rec(t, p, &kr);
        yq_tape_rec(t, p + 1, &vr);
        size_t next = yq_rec_next(p + 1, vr);
        if (next <= p) {
            it->pos = it->end;
            return 0;
        }
        it->pos = (uint32_t)next;
        if (key_h != NULL) {
            *key_h = kr.k == YEP_T_STR ? yq_from_tape(r, p) : yq_mk_str_borrow(r, NULL, 0);
        }
        if (val_h != NULL) {
            *val_h = yq_from_tape(r, p + 1);
        }
        return r->err == YEPTRIS_OK;
    }
    /* DOM */
    const yep_dom* d = r->dom;
    if (it->pos == UINT32_MAX || d == NULL) {
        return 0;
    }
    uint32_t p = it->pos;
    const yep_dnode* n = yep_dom_node(d, p);
    if (n == NULL) {
        it->pos = UINT32_MAX;
        return 0;
    }
    if (!it->is_map) {
        it->pos = n->next_sibling;
        if (val_h != NULL) {
            *val_h = yq_from_dom(r, p);
        }
        return r->err == YEPTRIS_OK;
    }
    uint32_t vp = n->next_sibling;
    const yep_dnode* vn = vp == UINT32_MAX ? NULL : yep_dom_node(d, vp);
    if (vp == UINT32_MAX || vn == NULL) {
        it->pos = UINT32_MAX;
        return 0;
    }
    it->pos = vn->next_sibling;
    if (key_h != NULL) {
        uint32_t kf = yep_ptr_dom_final(d, p);
        const yep_dnode* kn = kf == UINT32_MAX ? NULL : yep_dom_node(d, kf);
        if (kn != NULL && kn->kind == YEP_DOM_SCALAR) {
            yep_view kv = yep_dom_view(d, kn->value);
            *key_h = yq_mk_str_borrow(r, kv.len ? kv.p : NULL, kv.len);
        } else {
            *key_h = yq_mk_str_borrow(r, NULL, 0);
        }
        if (*key_h == YEPTRIS_JMES_NONE) {
            return 0;
        }
    }
    if (val_h != NULL) {
        *val_h = yq_from_dom(r, vp);
    }
    return r->err == YEPTRIS_OK;
}

/* ---- container sizes ---------------------------------------------------- */

static uint32_t yq_count_uncached(yeptris_jmes_result* r, uint32_t h) {
    yq_val v = r->vals[h];
    if (v.src == YQV_SYNTH) {
        return v.count;
    }
    if (v.src == YQV_TAPE) {
        const yeptris_json_tape* t = r->tape;
        if (!yq_tape_ok(t)) {
            return 0;
        }
        yq_rec open;
        yq_tape_rec(t, v.rec, &open);
        size_t end = open.off;
        if (end > t->count) {
            end = t->count;
        }
        size_t pos = (size_t)v.rec + 1;
        size_t n = 0;
        if (v.kind == YQV_ARRAY) {
            while (pos < end) {
                yq_rec e;
                yq_tape_rec(t, pos, &e);
                size_t next = yq_rec_next(pos, e);
                if (next <= pos) {
                    break;
                }
                pos = next;
                n++;
            }
        } else {
            while (pos + 1 < end) {
                yq_rec kr, vr;
                yq_tape_rec(t, pos, &kr);
                yq_tape_rec(t, pos + 1, &vr);
                size_t next = yq_rec_next(pos + 1, vr);
                if (next <= pos) {
                    break;
                }
                pos = next;
                n++;
            }
        }
        if (n > UINT32_MAX) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return 0;
        }
        return (uint32_t)n;
    }
    const yep_dnode* n = r->dom != NULL ? yep_dom_node(r->dom, v.rec) : NULL;
    if (n == NULL) {
        return 0;
    }
    if (v.kind == YQV_ARRAY) {
        return n->count;
    }
    return n->count / 2;
}

uint32_t yq_count(yeptris_jmes_result* r, uint32_t h) {
    if (r == NULL || r->err != YEPTRIS_OK || h >= r->nvals) {
        return 0;
    }
    yq_val v = r->vals[h];
    if (v.kind != YQV_ARRAY && v.kind != YQV_OBJECT) {
        return 0;
    }
    if (v.src == YQV_SYNTH) {
        return v.count;
    }
    if (v.count_known) {
        return v.count;
    }
    uint32_t n = yq_count_uncached(r, h);
    if (r->err != YEPTRIS_OK) {
        return 0;
    }
    r->vals[h].count = n;
    r->vals[h].count_known = 1;
    return n;
}

/* ---- member lookup / indexing / slicing --------------------------------- */

int yq_lookup(yeptris_jmes_result* r, uint32_t obj, const char* name, size_t name_len,
              uint32_t* out) {
    if (r == NULL || r->err != YEPTRIS_OK || obj >= r->nvals) {
        return 0;
    }
    yq_val v = r->vals[obj];
    if (v.kind != YQV_OBJECT) {
        return 0;
    }
    if (v.src == YQV_SYNTH) {
        for (uint32_t i = 0; i < v.count; i++) {
            const yq_pair* pr = &r->pairs[v.child_off + i];
            if (pr->key_len == name_len &&
                (name_len == 0 || memcmp(r->sbuf + pr->key_off, name, name_len) == 0)) {
                if (out != NULL) {
                    *out = pr->val;
                }
                return 1;
            }
        }
        return 0;
    }
    if (v.src == YQV_TAPE) {
        const yeptris_json_tape* t = r->tape;
        if (!yq_tape_ok(t)) {
            return 0;
        }
        const char* src = (const char*)t->_src;
        if (src == NULL) {
            return 0;
        }
        yq_rec open;
        yq_tape_rec(t, v.rec, &open);
        size_t end = open.off;
        if (end > t->count) {
            end = t->count;
        }
        size_t pos = (size_t)v.rec + 1;
        while (pos + 1 < end) {
            yq_rec kr, vr;
            yq_tape_rec(t, pos, &kr);
            yq_tape_rec(t, pos + 1, &vr);
            size_t next = yq_rec_next(pos + 1, vr);
            if (kr.k == YEP_T_STR) {
                int eq =
                    yep_ptr_tape_key_eq(src, kr.off, kr.len, name != NULL ? name : "", name_len);
                if (eq < 0) {
                    yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
                    return 0;
                }
                if (eq) {
                    if (out != NULL) {
                        *out = yq_from_tape(r, pos + 1);
                    }
                    return r->err == YEPTRIS_OK;
                }
            }
            if (next <= pos) {
                break;
            }
            pos = next;
        }
        return 0;
    }
    const yep_dom* d = r->dom;
    const yep_dnode* n = d != NULL ? yep_dom_node(d, v.rec) : NULL;
    if (n == NULL) {
        return 0;
    }
    for (uint32_t c = n->first_child; c != UINT32_MAX;) {
        const yep_dnode* kn = yep_dom_node(d, c);
        if (kn == NULL) {
            break;
        }
        uint32_t vp = kn->next_sibling;
        const yep_dnode* vn = vp == UINT32_MAX ? NULL : yep_dom_node(d, vp);
        if (vn == NULL) {
            break;
        }
        uint32_t next = vn->next_sibling;
        uint32_t kf = yep_ptr_dom_final(d, c);
        const yep_dnode* kfn = kf == UINT32_MAX ? NULL : yep_dom_node(d, kf);
        if (kfn != NULL && kfn->kind == YEP_DOM_SCALAR) {
            yep_view kv = yep_dom_view(d, kfn->value);
            if (kv.len == name_len && (name_len == 0 || memcmp(kv.p, name, name_len) == 0)) {
                if (out != NULL) {
                    *out = yq_from_dom(r, vp);
                }
                return r->err == YEPTRIS_OK;
            }
        }
        c = next;
    }
    return 0;
}

uint32_t yq_index(yeptris_jmes_result* r, uint32_t h, int64_t idx) {
    if (r == NULL || r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    if (h >= r->nvals || r->vals[h].kind != YQV_ARRAY) {
        return yq_mk_null(r);
    }
    yq_val v = r->vals[h];
    int64_t n = (int64_t)yq_count(r, h);
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    if (idx < 0) {
        uint64_t d = (uint64_t)(-(idx + 1)) + 1;
        if (d > (uint64_t)n) {
            return yq_mk_null(r);
        }
        idx = (int64_t)((uint64_t)n - d);
    }
    if (idx >= n) {
        return yq_mk_null(r);
    }
    if (v.src == YQV_SYNTH) {
        return r->items[v.child_off + (uint32_t)idx];
    }
    if (v.src == YQV_TAPE) {
        const yeptris_json_tape* t = r->tape;
        if (t == NULL) {
            return yq_mk_null(r);
        }
        size_t pos = (size_t)v.rec + 1;
        for (int64_t k = 0; k < idx; k++) {
            yq_rec e;
            yq_tape_rec(t, pos, &e);
            size_t next = yq_rec_next(pos, e);
            if (next <= pos) {
                return yq_mk_null(r);
            }
            pos = next;
        }
        return yq_from_tape(r, pos);
    }
    const yep_dnode* n0 = r->dom != NULL ? yep_dom_node(r->dom, v.rec) : NULL;
    if (n0 == NULL) {
        return yq_mk_null(r);
    }
    uint32_t node = n0->first_child;
    for (int64_t k = 0; k < idx; k++) {
        const yep_dnode* nn = node == UINT32_MAX ? NULL : yep_dom_node(r->dom, node);
        if (nn == NULL) {
            return yq_mk_null(r);
        }
        node = nn->next_sibling;
    }
    if (node == UINT32_MAX) {
        return yq_mk_null(r);
    }
    return yq_from_dom(r, node);
}

static int yq_slice_pos(uint32_t i, int64_t start, int64_t stop, int64_t step, int64_t* p) {
    int64_t ii = (int64_t)i;
    if (step > 0) {
        if (ii < start || ii >= stop) {
            return 0;
        }
        uint64_t d = (uint64_t)(ii - start);
        uint64_t stp = (uint64_t)step;
        if (d % stp != 0) {
            return 0;
        }
        *p = (int64_t)(d / stp);
        return 1;
    }
    if (ii > start || ii <= stop) {
        return 0;
    }
    uint64_t d = (uint64_t)(start - ii);
    uint64_t stp = (uint64_t)(-(step + 1)) + 1;
    if (d % stp != 0) {
        return 0;
    }
    *p = (int64_t)(d / stp);
    return 1;
}

uint32_t yq_slice(yeptris_jmes_result* r, uint32_t h, unsigned flags, int64_t s, int64_t st,
                  int64_t sp) {
    if (r == NULL || r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    if (h >= r->nvals || r->vals[h].kind != YQV_ARRAY) {
        return yq_mk_null(r);
    }
    yq_val v = r->vals[h];
    int64_t n = (int64_t)yq_count(r, h);
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    int64_t step = (flags & YQ_SLICE_HAS_STEP) ? sp : 1;
    if (step == 0) {
        yq_fail(r, YEPTRIS_ERROR_JMESPATH_VALUE, "invalid-value: slice step cannot be zero");
        return YEPTRIS_JMES_NONE;
    }
    int64_t start, stop;
    if (!(flags & YQ_SLICE_HAS_START)) {
        start = step < 0 ? n - 1 : 0;
    } else {
        start = s;
        if (start < 0) {
            if (start < INT64_MIN + n) {
                start = INT64_MIN;
            } else {
                start += n;
            }
            if (start < 0) {
                start = step < 0 ? -1 : 0;
            }
        } else if (start >= n) {
            start = step < 0 ? n - 1 : n;
        }
    }
    if (!(flags & YQ_SLICE_HAS_STOP)) {
        stop = step < 0 ? -1 : n;
    } else {
        stop = st;
        if (stop < 0) {
            if (stop < INT64_MIN + n) {
                stop = INT64_MIN;
            } else {
                stop += n;
            }
            if (stop < 0) {
                stop = step < 0 ? -1 : 0;
            }
        } else if (stop >= n) {
            stop = step < 0 ? n - 1 : n;
        }
    }
    uint64_t cnt = 0;
    if (step > 0) {
        uint64_t stp = (uint64_t)step;
        if (stop > start) {
            cnt = (uint64_t)(stop - start - 1) / stp + 1;
        }
    } else {
        uint64_t stp = (uint64_t)(-(step + 1)) + 1;
        if (start > stop) {
            cnt = (uint64_t)(start - stop - 1) / stp + 1;
        }
    }
    if (cnt > UINT32_MAX) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return YEPTRIS_JMES_NONE;
    }
    uint32_t count = (uint32_t)cnt;
    uint32_t off = 0;
    if (yq_items_reserve(r, count, &off) != 0) {
        return YEPTRIS_JMES_NONE;
    }
    uint32_t h2 = yq_alloc_val(r);
    if (h2 == YEPTRIS_JMES_NONE) {
        return YEPTRIS_JMES_NONE;
    }
    r->vals[h2].kind = YQV_ARRAY;
    r->vals[h2].src = YQV_SYNTH;
    r->vals[h2].child_off = off;
    r->vals[h2].count = count;
    r->vals[h2].count_known = 1;
    if (count == 0) {
        return h2;
    }
    if (v.src == YQV_SYNTH) {
        for (uint32_t i = 0; i < (uint32_t)n; i++) {
            int64_t p;
            if (yq_slice_pos(i, start, stop, step, &p)) {
                r->items[off + (uint32_t)p] = r->items[v.child_off + i];
            }
        }
        return h2;
    }
    if (v.src == YQV_TAPE) {
        const yeptris_json_tape* t = r->tape;
        if (t == NULL) {
            return h2;
        }
        size_t pos = (size_t)v.rec + 1;
        for (uint32_t i = 0; i < (uint32_t)n; i++) {
            yq_rec e;
            yq_tape_rec(t, pos, &e);
            size_t next = yq_rec_next(pos, e);
            int64_t p;
            if (yq_slice_pos(i, start, stop, step, &p)) {
                uint32_t eh = yq_from_tape(r, pos);
                if (eh == YEPTRIS_JMES_NONE) {
                    return YEPTRIS_JMES_NONE;
                }
                r->items[off + (uint32_t)p] = eh;
            }
            if (next <= pos) {
                break;
            }
            pos = next;
        }
        return h2;
    }
    const yep_dnode* n0 = r->dom != NULL ? yep_dom_node(r->dom, v.rec) : NULL;
    uint32_t node = n0 != NULL ? n0->first_child : UINT32_MAX;
    for (uint32_t i = 0; i < (uint32_t)n && node != UINT32_MAX; i++) {
        const yep_dnode* nn = yep_dom_node(r->dom, node);
        if (nn == NULL) {
            break;
        }
        uint32_t next = nn->next_sibling;
        int64_t p;
        if (yq_slice_pos(i, start, stop, step, &p)) {
            uint32_t eh = yq_from_dom(r, node);
            if (eh == YEPTRIS_JMES_NONE) {
                return YEPTRIS_JMES_NONE;
            }
            r->items[off + (uint32_t)p] = eh;
        }
        node = next;
    }
    return h2;
}

/* ---- truthiness / equality / ordering ----------------------------------- */

int yq_is_false_like(yeptris_jmes_result* r, uint32_t h) {
    if (r == NULL || h >= r->nvals) {
        return 1;
    }
    const yq_val* v = &r->vals[h];
    switch (v->kind) {
    case YQV_NULL:
        return 1;
    case YQV_BOOL:
        return v->b == 0;
    case YQV_STR:
        return v->str_len == 0;
    case YQV_ARRAY:
    case YQV_OBJECT:
        return yq_count(r, h) == 0;
    default:
        return 0;
    }
}

static int yq_equal_depth(yeptris_jmes_result* r, uint32_t a, uint32_t b, uint32_t depth) {
    if (r->err != YEPTRIS_OK) {
        return 0;
    }
    if (a == b) {
        return 1;
    }
    if (a >= r->nvals || b >= r->nvals) {
        return 0;
    }
    if (depth > 2048) {
        yq_fail(r, YEPTRIS_ERROR_DEPTH, "nesting depth exceeds the limit");
        return 0;
    }
    yq_val va = r->vals[a];
    yq_val vb = r->vals[b];
    int na = va.kind == YQV_INT || va.kind == YQV_FLOAT;
    int nb = vb.kind == YQV_INT || vb.kind == YQV_FLOAT;
    if (na && nb) {
        if (va.kind == YQV_INT && vb.kind == YQV_INT) {
            return va.i == vb.i;
        }
        double da = va.kind == YQV_INT ? (double)va.i : va.f;
        double db = vb.kind == YQV_INT ? (double)vb.i : vb.f;
        return da == db;
    }
    if (va.kind != vb.kind) {
        return 0;
    }
    switch (va.kind) {
    case YQV_NULL:
        return 1;
    case YQV_BOOL:
        return (va.b != 0) == (vb.b != 0);
    case YQV_STR: {
        if (va.str_len != vb.str_len) {
            return 0;
        }
        if (va.str_len == 0) {
            return 1;
        }
        return memcmp(yq_str(r, a, NULL), yq_str(r, b, NULL), va.str_len) == 0;
    }
    case YQV_ARRAY: {
        uint32_t na_cnt = yq_count(r, a);
        uint32_t nb_cnt = yq_count(r, b);
        if (r->err != YEPTRIS_OK) {
            return 0;
        }
        if (na_cnt != nb_cnt) {
            return 0;
        }
        yq_iter ia, ib;
        if (!yq_iter_init(r, a, 0, &ia) || !yq_iter_init(r, b, 0, &ib)) {
            return 0;
        }
        for (;;) {
            uint32_t ha = YEPTRIS_JMES_NONE, hb = YEPTRIS_JMES_NONE;
            int oa = yq_iter_next(r, &ia, NULL, &ha);
            int ob = yq_iter_next(r, &ib, NULL, &hb);
            if (r->err != YEPTRIS_OK) {
                return 0;
            }
            if (oa != ob) {
                return 0;
            }
            if (!oa) {
                return 1;
            }
            if (!yq_equal_depth(r, ha, hb, depth + 1)) {
                return 0;
            }
        }
    }
    case YQV_OBJECT: {
        uint32_t na_cnt = yq_count(r, a);
        uint32_t nb_cnt = yq_count(r, b);
        if (r->err != YEPTRIS_OK) {
            return 0;
        }
        if (na_cnt != nb_cnt) {
            return 0;
        }
        yq_iter ia;
        if (!yq_iter_init(r, a, 1, &ia)) {
            return 0;
        }
        for (;;) {
            uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &ia, &kh, &vh)) {
                return r->err == YEPTRIS_OK;
            }
            size_t klen = 0;
            const char* kp = yq_str(r, kh, &klen);
            uint32_t bv = YEPTRIS_JMES_NONE;
            int found = yq_lookup(r, b, kp, klen, &bv);
            if (r->err != YEPTRIS_OK) {
                return 0;
            }
            if (!found) {
                return 0;
            }
            if (!yq_equal_depth(r, vh, bv, depth + 1)) {
                return 0;
            }
        }
    }
    default:
        return 0;
    }
}

int yq_equal(yeptris_jmes_result* r, uint32_t a, uint32_t b) {
    return yq_equal_depth(r, a, b, 0);
}

int yq_cmp_order(yeptris_jmes_result* r, uint32_t a, uint32_t b, int* comparable) {
    if (comparable != NULL) {
        *comparable = 0;
    }
    if (r == NULL || a >= r->nvals || b >= r->nvals) {
        return 0;
    }
    yq_val va = r->vals[a];
    yq_val vb = r->vals[b];
    int na = va.kind == YQV_INT || va.kind == YQV_FLOAT;
    int nb = vb.kind == YQV_INT || vb.kind == YQV_FLOAT;
    if (na && nb) {
        if (comparable != NULL) {
            *comparable = 1;
        }
        if (va.kind == YQV_INT && vb.kind == YQV_INT) {
            return va.i < vb.i ? -1 : va.i > vb.i ? 1 : 0;
        }
        double da = va.kind == YQV_INT ? (double)va.i : va.f;
        double db = vb.kind == YQV_INT ? (double)vb.i : vb.f;
        return da < db ? -1 : da > db ? 1 : 0;
    }
    if (va.kind == YQV_STR && vb.kind == YQV_STR) {
        if (comparable != NULL) {
            *comparable = 1;
        }
        size_t la = 0, lb = 0;
        const char* pa = yq_str(r, a, &la);
        const char* pb = yq_str(r, b, &lb);
        size_t m = la < lb ? la : lb;
        int c = m != 0 ? memcmp(pa, pb, m) : 0;
        if (c != 0) {
            return c < 0 ? -1 : 1;
        }
        return la < lb ? -1 : la > lb ? 1 : 0;
    }
    return 0;
}

/* ---- freeze: borrowed containers -> synthetic --------------------------- */

static int yq_freeze_val(yeptris_jmes_result* r, uint32_t h, uint32_t depth) {
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    if (h >= r->nvals) {
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: value handle out of range");
        return -1;
    }
    if (depth > 2048) {
        yq_fail(r, YEPTRIS_ERROR_DEPTH, "nesting depth exceeds the limit");
        return -1;
    }
    yq_val v = r->vals[h];
    if (v.kind != YQV_ARRAY && v.kind != YQV_OBJECT) {
        return 0;
    }
    if (v.src == YQV_SYNTH) {
        if (v.kind == YQV_ARRAY) {
            for (uint32_t i = 0; i < v.count; i++) {
                if (yq_freeze_val(r, r->items[v.child_off + i], depth + 1) != 0) {
                    return -1;
                }
            }
        } else {
            for (uint32_t i = 0; i < v.count; i++) {
                if (yq_freeze_val(r, r->pairs[v.child_off + i].val, depth + 1) != 0) {
                    return -1;
                }
            }
        }
        return 0;
    }
    if (v.kind == YQV_ARRAY) {
        uint32_t cnt = yq_count(r, h);
        if (r->err != YEPTRIS_OK) {
            return -1;
        }
        uint32_t off = 0;
        if (yq_items_reserve(r, cnt, &off) != 0) {
            return -1;
        }
        yq_iter it;
        if (!yq_iter_init(r, h, 0, &it)) {
            yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: borrowed array lost its source");
            return -1;
        }
        uint32_t k = 0;
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            int more = yq_iter_next(r, &it, NULL, &eh);
            if (r->err != YEPTRIS_OK) {
                return -1;
            }
            if (!more) {
                break;
            }
            if (k < cnt) {
                r->items[off + k++] = eh;
            }
        }
        yq_val nv;
        memset(&nv, 0, sizeof(nv));
        nv.kind = YQV_ARRAY;
        nv.src = YQV_SYNTH;
        nv.child_off = off;
        nv.count = k;
        nv.count_known = 1;
        r->vals[h] = nv;
        for (uint32_t i = 0; i < k; i++) {
            if (yq_freeze_val(r, r->items[off + i], depth + 1) != 0) {
                return -1;
            }
        }
        return 0;
    }
    uint32_t cnt = yq_count(r, h);
    if (r->err != YEPTRIS_OK) {
        return -1;
    }
    uint32_t off = 0;
    if (yq_pairs_reserve(r, cnt, &off) != 0) {
        return -1;
    }
    yq_iter it;
    if (!yq_iter_init(r, h, 1, &it)) {
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: borrowed object lost its source");
        return -1;
    }
    uint32_t k = 0;
    for (;;) {
        uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
        int more = yq_iter_next(r, &it, &kh, &vh);
        if (r->err != YEPTRIS_OK) {
            return -1;
        }
        if (!more) {
            break;
        }
        size_t klen = 0;
        const char* kp = yq_str(r, kh, &klen);
        uint32_t koff = 0;
        if (yq_sbuf_put(r, kp, klen, &koff) != 0) {
            return -1;
        }
        if (k < cnt) {
            r->pairs[off + k].key_off = koff;
            r->pairs[off + k].key_len = (uint32_t)klen;
            r->pairs[off + k].val = vh;
            k++;
        }
    }
    yq_val nv;
    memset(&nv, 0, sizeof(nv));
    nv.kind = YQV_OBJECT;
    nv.src = YQV_SYNTH;
    nv.child_off = off;
    nv.count = k;
    nv.count_known = 1;
    r->vals[h] = nv;
    for (uint32_t i = 0; i < k; i++) {
        if (yq_freeze_val(r, r->pairs[off + i].val, depth + 1) != 0) {
            return -1;
        }
    }
    return 0;
}

int yq_freeze(yeptris_jmes_result* r, uint32_t h) {
    return yq_freeze_val(r, h, 0);
}

/* ---- the compact JSON writer -------------------------------------------- */

static void yq_buf_grow(yq_buf* b, size_t add) {
    if (b->oom || add > SIZE_MAX - b->n) {
        b->oom = 1;
        return;
    }
    if (b->n + add <= b->cap) {
        return;
    }
    size_t cap = b->cap ? b->cap : 64;
    while (cap < b->n + add) {
        if (cap > SIZE_MAX / 2) {
            b->oom = 1;
            return;
        }
        cap *= 2;
    }
    char* grown = realloc(b->p, cap);
    if (grown == NULL) {
        b->oom = 1;
        return;
    }
    b->p = grown;
    b->cap = cap;
}

static void yq_buf_put(yq_buf* b, const char* p, size_t n) {
    if (n == 0 || b->oom) {
        return;
    }
    yq_buf_grow(b, n);
    if (b->oom) {
        return;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
}

static void yq_buf_putc(yq_buf* b, char c) {
    yq_buf_put(b, &c, 1);
}

static void yq_buf_puts(yq_buf* b, const char* s) {
    yq_buf_put(b, s, strlen(s));
}

void yq_buf_free(yq_buf* b) {
    free(b->p);
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
}

static void yq_json_str(yq_buf* b, const char* p, size_t n) {
    yq_buf_putc(b, '"');
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        switch (c) {
        case '"':
            yq_buf_puts(b, "\\\"");
            break;
        case '\\':
            yq_buf_puts(b, "\\\\");
            break;
        case '\b':
            yq_buf_puts(b, "\\b");
            break;
        case '\f':
            yq_buf_puts(b, "\\f");
            break;
        case '\n':
            yq_buf_puts(b, "\\n");
            break;
        case '\r':
            yq_buf_puts(b, "\\r");
            break;
        case '\t':
            yq_buf_puts(b, "\\t");
            break;
        default:
            if (c < 0x20) {
                /* a full \u00XX word is six characters + NUL */
                char tmp[8];
                int wl = snprintf(tmp, sizeof(tmp), "\\u%04x", (unsigned)c);
                if (wl > 0) {
                    yq_buf_put(b, tmp, (size_t)wl);
                }
            } else {
                yq_buf_putc(b, (char)c);
            }
            break;
        }
    }
    yq_buf_putc(b, '"');
}

void yq_json_write(yeptris_jmes_result* r, uint32_t h, yq_buf* b) {
    if (r == NULL || r->err != YEPTRIS_OK || b->oom || h >= r->nvals) {
        return;
    }
    yq_val v = r->vals[h];
    switch (v.kind) {
    case YQV_NULL:
        yq_buf_puts(b, "null");
        return;
    case YQV_BOOL:
        yq_buf_puts(b, v.b ? "true" : "false");
        return;
    case YQV_INT: {
        char tmp[32];
        int n = snprintf(tmp, sizeof(tmp), "%lld", (long long)v.i);
        if (n > 0) {
            yq_buf_put(b, tmp, (size_t)n);
        }
        return;
    }
    case YQV_FLOAT: {
        char tmp[YEPTRIS_D2S_JSON_MAX];
        int nf = yep_d2s_nonfinite(v.f, tmp);
        if (nf > 0) {
            /* JSON has no infinity: the non-finite word rides quoted,
             * the spelling the JSON emitter gives such a float (#937,
             * #2006), so the result image stays strict JSON */
            yq_buf_putc(b, '"');
            yq_buf_put(b, tmp, (size_t)nf);
            yq_buf_putc(b, '"');
            return;
        }
        int n = yeptris_d2s_json(v.f, tmp);
        if (n > 0) {
            yq_buf_put(b, tmp, (size_t)n);
        }
        return;
    }
    case YQV_STR: {
        size_t len = 0;
        const char* p = yq_str(r, h, &len);
        yq_json_str(b, p, len);
        return;
    }
    case YQV_ARRAY: {
        yq_buf_putc(b, '[');
        if (v.src == YQV_SYNTH) {
            for (uint32_t i = 0; i < v.count; i++) {
                if (i != 0) {
                    yq_buf_putc(b, ',');
                }
                yq_json_write(r, r->items[v.child_off + i], b);
                if (b->oom) {
                    return;
                }
            }
        } else {
            yq_iter it;
            if (yq_iter_init(r, h, 0, &it)) {
                uint32_t eh = YEPTRIS_JMES_NONE;
                int first = 1;
                while (yq_iter_next(r, &it, NULL, &eh)) {
                    if (!first) {
                        yq_buf_putc(b, ',');
                    }
                    first = 0;
                    yq_json_write(r, eh, b);
                    if (b->oom) {
                        return;
                    }
                }
            }
        }
        yq_buf_putc(b, ']');
        return;
    }
    case YQV_OBJECT: {
        yq_buf_putc(b, '{');
        if (v.src == YQV_SYNTH) {
            for (uint32_t i = 0; i < v.count; i++) {
                const yq_pair* p = &r->pairs[v.child_off + i];
                if (i != 0) {
                    yq_buf_putc(b, ',');
                }
                yq_json_str(b, p->key_len != 0 ? r->sbuf + p->key_off : NULL, p->key_len);
                yq_buf_putc(b, ':');
                yq_json_write(r, p->val, b);
                if (b->oom) {
                    return;
                }
            }
        } else {
            yq_iter it;
            if (yq_iter_init(r, h, 1, &it)) {
                uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
                int first = 1;
                while (yq_iter_next(r, &it, &kh, &vh)) {
                    if (!first) {
                        yq_buf_putc(b, ',');
                    }
                    first = 0;
                    size_t klen = 0;
                    const char* kp = yq_str(r, kh, &klen);
                    yq_json_str(b, kp, klen);
                    yq_buf_putc(b, ':');
                    yq_json_write(r, vh, b);
                    if (b->oom) {
                        return;
                    }
                }
            }
        }
        yq_buf_putc(b, '}');
        return;
    }
    default:
        yq_buf_puts(b, "null");
        return;
    }
}
