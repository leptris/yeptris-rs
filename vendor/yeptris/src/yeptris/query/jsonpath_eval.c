/* jsonpath_eval.c — the RFC 9535 evaluator over the tape or the DOM.
 *
 * One dispatch over the compiled flat IR (segments -> selectors ->
 * filter expressions) driving the shared value store (jmes_value.c):
 * nodelists are vectors of (value handle, Normalized Path node) pairs,
 * segments concatenate selector results in input order, descendant
 * segments visit each node before its descendants (pre-order, array
 * order, object member order), and filter expressions evaluate the
 * RFC's logical/comparison semantics (Nothing distinct from null,
 * ordering only for numbers and strings, == by value equality). The two
 * source routes differ only in the root value adapter (tape record 1
 * or the DOM's first document root); every step walks the tape records
 * or DOM nodes in place — no tree is built on the tape route.
 */

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/jsonpath.h>

#include "common/error.h"
#include "query/jsonpath.h"
#include "query/query_in.h"

/* ---- result allocation + paths ------------------------------------------ */

static void jp_result_dispose(yeptris_jsonpath_result* r) {
    if (r == NULL) {
        return;
    }
    if (r->store != NULL) {
        yq_result_dispose(r->store);
    }
    free(r->path_nodes);
    free(r->list_paths);
    free(r);
}

static yeptris_jsonpath_result* jp_result_new(const yeptris_json_tape* t, const yep_dom* d) {
    yeptris_jsonpath_result* r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return NULL;
    }
    r->store = yq_result_new(NULL, t, d);
    if (r->store == NULL) {
        jp_result_dispose(r);
        return NULL;
    }
    r->cap_path_nodes = 16;
    r->path_nodes = malloc((size_t)r->cap_path_nodes * sizeof(*r->path_nodes));
    if (r->path_nodes == NULL) {
        yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
        jp_result_dispose(r);
        return NULL;
    }
    memset(&r->path_nodes[0], 0, sizeof(r->path_nodes[0]));
    r->path_nodes[0].parent = UINT32_MAX; /* the root "$" */
    r->npath_nodes = 1;
    return r;
}

static uint32_t jp_path_add(yeptris_jsonpath_result* r, uint32_t parent, int is_index,
                            const char* key, size_t key_len, uint32_t index) {
    if (parent == JP_PATH_NONE) {
        return JP_PATH_NONE;
    }
    if (r->npath_nodes == UINT32_MAX) {
        yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
        return JP_PATH_NONE;
    }
    if (r->npath_nodes == r->cap_path_nodes) {
        size_t cap = (size_t)r->cap_path_nodes * 2;
        if (cap > UINT32_MAX) {
            cap = UINT32_MAX;
        }
        if (cap <= r->npath_nodes) {
            yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
            return JP_PATH_NONE;
        }
        jp_path_node* grown = realloc(r->path_nodes, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
            return JP_PATH_NONE;
        }
        r->path_nodes = grown;
        r->cap_path_nodes = (uint32_t)cap;
    }
    jp_path_node* n = &r->path_nodes[r->npath_nodes];
    memset(n, 0, sizeof(*n));
    n->parent = parent;
    if (is_index) {
        n->is_index = 1;
        n->index = index;
    } else {
        uint32_t off = 0;
        if (key_len != 0 && yq_sbuf_put(r->store, key, key_len, &off) != 0) {
            return JP_PATH_NONE;
        }
        n->key_off = off;
        n->key_len = (uint32_t)key_len;
    }
    return r->npath_nodes++;
}

static uint32_t jp_path_name(yeptris_jsonpath_result* r, uint32_t parent, const char* key,
                             size_t key_len) {
    return jp_path_add(r, parent, 0, key, key_len, 0);
}

static uint32_t jp_path_index(yeptris_jsonpath_result* r, uint32_t parent, uint32_t index) {
    return jp_path_add(r, parent, 1, NULL, 0, index);
}

/* ---- nodelist vectors ---------------------------------------------------- */

typedef struct jp_entry {
    uint32_t val;
    uint32_t path;
} jp_entry;

typedef struct jp_entries {
    jp_entry* v;
    uint32_t n, cap;
} jp_entries;

static void jp_entries_free(jp_entries* v) {
    free(v->v);
    v->v = NULL;
    v->n = 0;
    v->cap = 0;
}

static int jp_entries_reserve(yeptris_jsonpath_result* r, jp_entries* v, uint32_t add,
                              uint32_t* base_out) {
    if (add > UINT32_MAX - v->n) {
        yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
        return -1;
    }
    uint32_t need = v->n + add;
    if (need > v->cap) {
        size_t cap = v->cap ? (size_t)v->cap * 2 : 8;
        while (cap < need) {
            if (cap > UINT32_MAX) {
                cap = UINT32_MAX;
                break;
            }
            cap *= 2;
        }
        if (cap < need) {
            yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        jp_entry* grown = realloc(v->v, cap * sizeof(*grown));
        if (grown == NULL) {
            yq_fail(r->store, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        v->v = grown;
        v->cap = (uint32_t)cap;
    }
    *base_out = v->n;
    for (uint32_t i = v->n; i < need; i++) {
        v->v[i].val = YEPTRIS_JMES_NONE;
        v->v[i].path = JP_PATH_NONE;
    }
    v->n = need;
    return 0;
}

static int jp_entries_push(yeptris_jsonpath_result* r, jp_entries* v, uint32_t val, uint32_t path) {
    uint32_t base = 0;
    if (jp_entries_reserve(r, v, 1, &base) != 0) {
        return -1;
    }
    v->v[base].val = val;
    v->v[base].path = path;
    return 0;
}

/* ---- evaluation context -------------------------------------------------- */

typedef struct jp_ctx {
    yeptris_jsonpath_result* r;
    const yeptris_jsonpath* q;
    uint32_t root; /* the query argument's root node handle */
} jp_ctx;

static int jp_node_kind(const yeptris_jmes_result* store, uint32_t h) {
    if (h >= store->nvals) {
        return -1;
    }
    return store->vals[h].kind;
}

/* ---- forward declarations ----------------------------------------------- */

static int jp_eval_logical(jp_ctx* c, uint32_t expr_id, uint32_t cur);
static uint32_t jp_eval_value(jp_ctx* c, uint32_t expr_id, uint32_t cur);
static int jp_apply_selector(jp_ctx* c, const jp_selector* sel, uint32_t node, uint32_t path,
                             jp_entries* out);
static int jp_apply_segments(jp_ctx* c, uint32_t seg_off, uint32_t seg_count, uint32_t start_node,
                             uint32_t start_path, jp_entries* out);

/* ---- selectors ----------------------------------------------------------- */

static int jp_sel_name(jp_ctx* c, const jp_selector* sel, uint32_t node, uint32_t path,
                       jp_entries* out) {
    yeptris_jsonpath_result* r = c->r;
    yeptris_jmes_result* store = r->store;
    if (jp_node_kind(store, node) != YQV_OBJECT) {
        return 0;
    }
    const char* nm = sel->name_len != 0 ? c->q->pool + sel->name_off : "";
    uint32_t found = YEPTRIS_JMES_NONE;
    int ok = yq_lookup(store, node, nm, sel->name_len, &found);
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    if (!ok) {
        return 0;
    }
    uint32_t p = jp_path_name(r, path, nm, sel->name_len);
    if (path != JP_PATH_NONE && p == JP_PATH_NONE) {
        return -1;
    }
    return jp_entries_push(r, out, found, p);
}

static int jp_sel_wildcard(jp_ctx* c, uint32_t node, uint32_t path, jp_entries* out) {
    yeptris_jsonpath_result* r = c->r;
    yeptris_jmes_result* store = r->store;
    int kind = jp_node_kind(store, node);
    if (kind != YQV_ARRAY && kind != YQV_OBJECT) {
        return 0;
    }
    int is_map = kind == YQV_OBJECT;
    yq_iter it;
    if (!yq_iter_init(store, node, is_map, &it)) {
        return 0;
    }
    uint32_t idx = 0;
    for (;;) {
        uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
        int more = yq_iter_next(store, &it, is_map ? &kh : NULL, &vh);
        if (store->err != YEPTRIS_OK) {
            return -1;
        }
        if (!more) {
            break;
        }
        uint32_t p;
        if (is_map) {
            size_t klen = 0;
            const char* kp = yq_str(store, kh, &klen);
            p = jp_path_name(r, path, kp, klen);
        } else {
            p = jp_path_index(r, path, idx);
        }
        if (path != JP_PATH_NONE && p == JP_PATH_NONE) {
            return -1;
        }
        if (jp_entries_push(r, out, vh, p) != 0) {
            return -1;
        }
        idx++;
    }
    return 0;
}

static int jp_sel_index(jp_ctx* c, const jp_selector* sel, uint32_t node, uint32_t path,
                        jp_entries* out) {
    yeptris_jsonpath_result* r = c->r;
    yeptris_jmes_result* store = r->store;
    if (jp_node_kind(store, node) != YQV_ARRAY) {
        return 0;
    }
    int64_t n = (int64_t)yq_count(store, node);
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    int64_t idx = sel->i1;
    if (idx < 0) {
        if (idx < -n) {
            return 0;
        }
        idx += n;
    }
    if (idx < 0 || idx >= n) {
        return 0;
    }
    uint32_t child = yq_index(store, node, idx);
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    uint32_t p = jp_path_index(r, path, (uint32_t)idx);
    if (path != JP_PATH_NONE && p == JP_PATH_NONE) {
        return -1;
    }
    return jp_entries_push(r, out, child, p);
}

static int jp_sel_slice(jp_ctx* c, const jp_selector* sel, uint32_t node, uint32_t path,
                        jp_entries* out) {
    yeptris_jsonpath_result* r = c->r;
    yeptris_jmes_result* store = r->store;
    if (jp_node_kind(store, node) != YQV_ARRAY) {
        return 0;
    }
    int64_t n = (int64_t)yq_count(store, node);
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    int64_t step = (sel->flags & JP_SLICE_HAS_STEP) ? sel->i3 : 1;
    if (step == 0) {
        return 0; /* RFC 9535 §2.3.4.2.2: step 0 selects nothing */
    }
    int64_t start = (sel->flags & JP_SLICE_HAS_START) ? sel->i1 : (step < 0 ? n - 1 : 0);
    int64_t end = (sel->flags & JP_SLICE_HAS_END) ? sel->i2 : (step < 0 ? -n - 1 : n);
    int64_t n_start = start >= 0 ? start : n + start;
    int64_t n_end = end >= 0 ? end : n + end;
    int64_t lower, upper;
    if (step >= 0) {
        lower = n_start < 0 ? 0 : (n_start > n ? n : n_start);
        upper = n_end < 0 ? 0 : (n_end > n ? n : n_end);
    } else {
        upper = n_start < -1 ? -1 : (n_start > n - 1 ? n - 1 : n_start);
        lower = n_end < -1 ? -1 : (n_end > n - 1 ? n - 1 : n_end);
    }
    int64_t cnt = 0;
    if (step > 0) {
        if (upper > lower) {
            cnt = (upper - lower - 1) / step + 1;
        }
    } else if (lower < upper) {
        cnt = (upper - lower - 1) / (-step) + 1;
    }
    if (cnt <= 0) {
        return 0;
    }
    if ((uint64_t)cnt > UINT32_MAX) {
        yq_fail(store, YEPTRIS_ERROR_MEMORY, "out of memory");
        return -1;
    }
    uint32_t base = 0;
    if (jp_entries_reserve(r, out, (uint32_t)cnt, &base) != 0) {
        return -1;
    }
    yq_iter it;
    if (!yq_iter_init(store, node, 0, &it)) {
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: array lost its source");
        return -1;
    }
    for (int64_t i = 0; i < n; i++) {
        uint32_t eh = YEPTRIS_JMES_NONE;
        if (!yq_iter_next(store, &it, NULL, &eh)) {
            yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: array iteration ended early");
            return -1;
        }
        int64_t pos = -1;
        if (step > 0) {
            if (i >= lower && i < upper) {
                int64_t d = i - lower;
                if (d % step == 0) {
                    pos = d / step;
                }
            }
        } else if (i <= upper && i > lower) {
            int64_t d = upper - i;
            int64_t s = -step;
            if (d % s == 0) {
                pos = d / s;
            }
        }
        if (pos >= 0) {
            uint32_t p = jp_path_index(r, path, (uint32_t)i);
            if (path != JP_PATH_NONE && p == JP_PATH_NONE) {
                return -1;
            }
            out->v[base + (uint32_t)pos].val = eh;
            out->v[base + (uint32_t)pos].path = p;
        }
    }
    return 0;
}

static int jp_sel_filter(jp_ctx* c, const jp_selector* sel, uint32_t node, uint32_t path,
                         jp_entries* out) {
    yeptris_jsonpath_result* r = c->r;
    yeptris_jmes_result* store = r->store;
    int kind = jp_node_kind(store, node);
    if (kind != YQV_ARRAY && kind != YQV_OBJECT) {
        return 0;
    }
    int is_map = kind == YQV_OBJECT;
    yq_iter it;
    if (!yq_iter_init(store, node, is_map, &it)) {
        return 0;
    }
    uint32_t idx = 0;
    for (;;) {
        uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
        int more = yq_iter_next(store, &it, is_map ? &kh : NULL, &vh);
        if (store->err != YEPTRIS_OK) {
            return -1;
        }
        if (!more) {
            break;
        }
        int truth = jp_eval_logical(c, sel->expr, vh);
        if (truth < 0) {
            return -1;
        }
        if (truth) {
            uint32_t p;
            if (is_map) {
                size_t klen = 0;
                const char* kp = yq_str(store, kh, &klen);
                p = jp_path_name(r, path, kp, klen);
            } else {
                p = jp_path_index(r, path, idx);
            }
            if (path != JP_PATH_NONE && p == JP_PATH_NONE) {
                return -1;
            }
            if (jp_entries_push(r, out, vh, p) != 0) {
                return -1;
            }
        }
        idx++;
    }
    return 0;
}

static int jp_apply_selector(jp_ctx* c, const jp_selector* sel, uint32_t node, uint32_t path,
                             jp_entries* out) {
    switch (sel->kind) {
    case JPS_NAME:
        return jp_sel_name(c, sel, node, path, out);
    case JPS_WILDCARD:
        return jp_sel_wildcard(c, node, path, out);
    case JPS_INDEX:
        return jp_sel_index(c, sel, node, path, out);
    case JPS_SLICE:
        return jp_sel_slice(c, sel, node, path, out);
    case JPS_FILTER:
        return jp_sel_filter(c, sel, node, path, out);
    default:
        yq_fail(c->r->store, YEPTRIS_ERROR_INTERNAL, "internal error: unknown selector kind");
        return -1;
    }
}

/* Descendant segment: pre-order visit of `node` and its descendants
 * (array order; object member order), applying the segment's child
 * selectors to each visited node (RFC 9535 §2.5.2.2). */
static int jp_descend(jp_ctx* c, const jp_segment* seg, uint32_t node, uint32_t path,
                      jp_entries* out, uint32_t depth) {
    if (depth > 2048) {
        yq_fail(c->r->store, YEPTRIS_ERROR_DEPTH, "nesting depth exceeds the limit");
        return -1;
    }
    yeptris_jsonpath_result* r = c->r;
    yeptris_jmes_result* store = r->store;
    for (uint32_t s = 0; s < seg->sel_count; s++) {
        if (jp_apply_selector(c, &c->q->sels[seg->sel_off + s], node, path, out) != 0) {
            return -1;
        }
    }
    int kind = jp_node_kind(store, node);
    if (kind != YQV_ARRAY && kind != YQV_OBJECT) {
        return 0;
    }
    int is_map = kind == YQV_OBJECT;
    yq_iter it;
    if (!yq_iter_init(store, node, is_map, &it)) {
        return 0;
    }
    uint32_t idx = 0;
    for (;;) {
        uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
        int more = yq_iter_next(store, &it, is_map ? &kh : NULL, &vh);
        if (store->err != YEPTRIS_OK) {
            return -1;
        }
        if (!more) {
            break;
        }
        uint32_t cp;
        if (is_map) {
            size_t klen = 0;
            const char* kp = yq_str(store, kh, &klen);
            cp = jp_path_name(r, path, kp, klen);
        } else {
            cp = jp_path_index(r, path, idx);
        }
        if (path != JP_PATH_NONE && cp == JP_PATH_NONE) {
            return -1;
        }
        if (jp_descend(c, seg, vh, cp, out, depth + 1) != 0) {
            return -1;
        }
        idx++;
    }
    return 0;
}

static int jp_apply_segments(jp_ctx* c, uint32_t seg_off, uint32_t seg_count, uint32_t start_node,
                             uint32_t start_path, jp_entries* out) {
    memset(out, 0, sizeof(*out));
    jp_entries cur;
    memset(&cur, 0, sizeof(cur));
    if (jp_entries_push(c->r, &cur, start_node, start_path) != 0) {
        return -1;
    }
    for (uint32_t si = 0; si < seg_count; si++) {
        const jp_segment* seg = &c->q->segs[seg_off + si];
        jp_entries next;
        memset(&next, 0, sizeof(next));
        for (uint32_t ei = 0; ei < cur.n; ei++) {
            uint32_t node = cur.v[ei].val;
            uint32_t path = cur.v[ei].path;
            if (!seg->descendant) {
                for (uint32_t s = 0; s < seg->sel_count; s++) {
                    if (jp_apply_selector(c, &c->q->sels[seg->sel_off + s], node, path, &next) !=
                        0) {
                        jp_entries_free(&next);
                        jp_entries_free(&cur);
                        return -1;
                    }
                }
            } else if (jp_descend(c, seg, node, path, &next, 0) != 0) {
                jp_entries_free(&next);
                jp_entries_free(&cur);
                return -1;
            }
        }
        jp_entries_free(&cur);
        cur = next;
    }
    *out = cur;
    return 0;
}

/* ---- filter expressions -------------------------------------------------- */

static uint32_t jp_eval_query(jp_ctx* c, const jp_expr* ex, uint32_t cur, jp_entries* out) {
    uint32_t start = (ex->flags & JP_Q_ABS) ? c->root : cur;
    if (jp_apply_segments(c, ex->seg_off, ex->seg_count, start, JP_PATH_NONE, out) != 0) {
        jp_entries_free(out);
        return UINT32_MAX;
    }
    return 0;
}

static uint32_t jp_literal_value(jp_ctx* c, const jp_expr* ex) {
    yeptris_jmes_result* store = c->r->store;
    switch (ex->op) {
    case JPL_NULL:
        return yq_mk_null(store);
    case JPL_BOOL:
        return yq_mk_bool(store, ex->i1 != 0);
    case JPL_INT:
        return yq_mk_int(store, ex->i1);
    case JPL_FLOAT:
        return yq_mk_float(store, ex->f);
    case JPL_STRING: {
        const char* p = ex->str_len != 0 ? c->q->pool + ex->str_off : NULL;
        return yq_mk_str_copy(store, p, ex->str_len);
    }
    default:
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: unknown literal kind");
        return YEPTRIS_JMES_NONE;
    }
}

static uint32_t jp_eval_func_value(jp_ctx* c, const jp_expr* ex, uint32_t cur) {
    yeptris_jmes_result* store = c->r->store;
    const uint32_t* kids =
        ex->kids_count != 0 && ex->kids_off < c->q->nkids ? c->q->kids + ex->kids_off : NULL;
    switch (ex->op) {
    case JPF_LENGTH: {
        uint32_t v = jp_eval_value(c, kids[0], cur);
        if (store->err != YEPTRIS_OK) {
            return YEPTRIS_JMES_NONE;
        }
        if (v == YEPTRIS_JMES_NONE) {
            return YEPTRIS_JMES_NONE; /* Nothing */
        }
        int kind = jp_node_kind(store, v);
        if (kind == YQV_STR) {
            size_t len = 0;
            const char* p = yq_str(store, v, &len);
            int64_t count = 0;
            for (size_t i = 0; i < len; i++) {
                if ((((unsigned char)p[i]) & 0xC0) != 0x80) {
                    count++;
                }
            }
            return yq_mk_int(store, count);
        }
        if (kind == YQV_ARRAY || kind == YQV_OBJECT) {
            uint32_t n = yq_count(store, v);
            if (store->err != YEPTRIS_OK) {
                return YEPTRIS_JMES_NONE;
            }
            return yq_mk_int(store, (int64_t)n);
        }
        return YEPTRIS_JMES_NONE;
    }
    case JPF_COUNT: {
        const jp_expr* qex = &c->q->exprs[kids[0]];
        jp_entries v;
        if (jp_eval_query(c, qex, cur, &v) == UINT32_MAX) {
            return YEPTRIS_JMES_NONE;
        }
        uint32_t n = v.n;
        jp_entries_free(&v);
        return yq_mk_int(store, (int64_t)n);
    }
    case JPF_VALUE: {
        const jp_expr* qex = &c->q->exprs[kids[0]];
        jp_entries v;
        if (jp_eval_query(c, qex, cur, &v) == UINT32_MAX) {
            return YEPTRIS_JMES_NONE;
        }
        uint32_t h = v.n == 1 ? v.v[0].val : YEPTRIS_JMES_NONE;
        jp_entries_free(&v);
        return h;
    }
    default:
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: unknown value function");
        return YEPTRIS_JMES_NONE;
    }
}

static uint32_t jp_eval_value(jp_ctx* c, uint32_t expr_id, uint32_t cur) {
    yeptris_jmes_result* store = c->r->store;
    if (expr_id >= c->q->nexprs) {
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: expression node out of range");
        return YEPTRIS_JMES_NONE;
    }
    const jp_expr* ex = &c->q->exprs[expr_id];
    switch (ex->kind) {
    case JPE_LITERAL:
        return jp_literal_value(c, ex);
    case JPE_SINGULAR: {
        jp_entries v;
        if (jp_eval_query(c, ex, cur, &v) == UINT32_MAX) {
            return YEPTRIS_JMES_NONE;
        }
        uint32_t h = v.n == 1 ? v.v[0].val : YEPTRIS_JMES_NONE;
        jp_entries_free(&v);
        return h;
    }
    case JPE_FUNC:
        return jp_eval_func_value(c, ex, cur);
    default:
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: expected a value expression");
        return YEPTRIS_JMES_NONE;
    }
}

/* eq: 1 equal, 0 different, -1 error; both args may be Nothing (NONE). */
static int jp_cmp_eq(jp_ctx* c, uint32_t a, uint32_t b) {
    yeptris_jmes_result* store = c->r->store;
    if (a == YEPTRIS_JMES_NONE || b == YEPTRIS_JMES_NONE) {
        return a == YEPTRIS_JMES_NONE && b == YEPTRIS_JMES_NONE;
    }
    int eq = yq_equal(store, a, b);
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    return eq;
}

/* lt: 1 a < b, 0 otherwise (including uncomparable), -1 error. */
static int jp_cmp_lt(jp_ctx* c, uint32_t a, uint32_t b) {
    yeptris_jmes_result* store = c->r->store;
    if (a == YEPTRIS_JMES_NONE || b == YEPTRIS_JMES_NONE) {
        return 0;
    }
    int comparable = 0;
    int r = yq_cmp_order(store, a, b, &comparable);
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    return comparable && r < 0;
}

static int jp_compare(jp_ctx* c, uint8_t op, uint32_t a, uint32_t b) {
    switch (op) {
    case JP_CMP_EQ:
        return jp_cmp_eq(c, a, b);
    case JP_CMP_NE: {
        int eq = jp_cmp_eq(c, a, b);
        return eq < 0 ? -1 : !eq;
    }
    case JP_CMP_LT:
        return jp_cmp_lt(c, a, b);
    case JP_CMP_LTE: {
        int eq = jp_cmp_eq(c, a, b);
        if (eq < 0) {
            return -1;
        }
        if (eq) {
            return 1;
        }
        return jp_cmp_lt(c, a, b);
    }
    case JP_CMP_GT:
        return jp_cmp_lt(c, b, a);
    case JP_CMP_GTE: {
        int eq = jp_cmp_eq(c, a, b);
        if (eq < 0) {
            return -1;
        }
        if (eq) {
            return 1;
        }
        return jp_cmp_lt(c, b, a);
    }
    default:
        yq_fail(c->r->store, YEPTRIS_ERROR_INTERNAL, "internal error: unknown comparison operator");
        return -1;
    }
}

static int jp_eval_func_logical(jp_ctx* c, const jp_expr* ex, uint32_t cur) {
    yeptris_jmes_result* store = c->r->store;
    const uint32_t* kids =
        ex->kids_count != 0 && ex->kids_off < c->q->nkids ? c->q->kids + ex->kids_off : NULL;
    switch (ex->op) {
    case JPF_MATCH:
    case JPF_SEARCH: {
        uint32_t a = jp_eval_value(c, kids[0], cur);
        if (store->err != YEPTRIS_OK) {
            return -1;
        }
        uint32_t b = jp_eval_value(c, kids[1], cur);
        if (store->err != YEPTRIS_OK) {
            return -1;
        }
        if (a == YEPTRIS_JMES_NONE || b == YEPTRIS_JMES_NONE) {
            return 0; /* non-string / Nothing argument: LogicalFalse (§2.4.6-7) */
        }
        if (jp_node_kind(store, a) != YQV_STR || jp_node_kind(store, b) != YQV_STR) {
            return 0;
        }
        size_t sl = 0, pl = 0;
        const char* sp = yq_str(store, a, &sl);
        const char* pp = yq_str(store, b, &pl);
        if (sp == NULL) {
            sp = "";
        }
        if (pp == NULL) {
            pp = "";
        }
        int rc = jp_iregexp(pp, pl, sp, sl, ex->op == JPF_MATCH);
        if (rc < 0) {
            yq_fail(store, YEPTRIS_ERROR_MEMORY, "out of memory");
            return -1;
        }
        return rc;
    }
    default:
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: unknown logical function");
        return -1;
    }
}

static int jp_eval_logical(jp_ctx* c, uint32_t expr_id, uint32_t cur) {
    yeptris_jmes_result* store = c->r->store;
    if (expr_id >= c->q->nexprs) {
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: expression node out of range");
        return -1;
    }
    if (c->r->depth >= 4096) {
        yq_fail(store, YEPTRIS_ERROR_DEPTH, "nesting depth exceeds the limit");
        return -1;
    }
    const jp_expr* ex = &c->q->exprs[expr_id];
    const uint32_t* kids =
        ex->kids_count != 0 && ex->kids_off < c->q->nkids ? c->q->kids + ex->kids_off : NULL;
    c->r->depth++;
    int result = -1;
    switch (ex->kind) {
    case JPE_OR: {
        int a = jp_eval_logical(c, kids[0], cur);
        if (a < 0) {
            break;
        }
        result = a ? 1 : jp_eval_logical(c, kids[1], cur);
        break;
    }
    case JPE_AND: {
        int a = jp_eval_logical(c, kids[0], cur);
        if (a < 0) {
            break;
        }
        result = a ? jp_eval_logical(c, kids[1], cur) : 0;
        break;
    }
    case JPE_NOT: {
        int a = jp_eval_logical(c, kids[0], cur);
        result = a < 0 ? -1 : !a;
        break;
    }
    case JPE_CMP: {
        uint32_t a = jp_eval_value(c, kids[0], cur);
        if (store->err != YEPTRIS_OK) {
            break;
        }
        uint32_t b = jp_eval_value(c, kids[1], cur);
        if (store->err != YEPTRIS_OK) {
            break;
        }
        result = jp_compare(c, ex->op, a, b);
        break;
    }
    case JPE_NODES: {
        jp_entries v;
        if (jp_eval_query(c, ex, cur, &v) == UINT32_MAX) {
            break;
        }
        result = v.n > 0 ? 1 : 0;
        jp_entries_free(&v);
        break;
    }
    case JPE_FUNC:
        result = jp_eval_func_logical(c, ex, cur);
        break;
    default:
        yq_fail(store, YEPTRIS_ERROR_INTERNAL, "internal error: expected a logical expression");
        break;
    }
    c->r->depth--;
    if (store->err != YEPTRIS_OK) {
        return -1;
    }
    return result;
}

/* ---- finish -------------------------------------------------------------- */

static YeptrisStatus jp_finish(yeptris_jsonpath_result* r, const jp_entries* entries,
                               yeptris_jsonpath_result** out) {
    yeptris_jmes_result* store = r->store;
    if (store->err == YEPTRIS_OK) {
        uint32_t n = entries->n;
        uint32_t* hs = NULL;
        if (n != 0) {
            hs = malloc((size_t)n * sizeof(*hs));
            if (hs == NULL) {
                yq_fail(store, YEPTRIS_ERROR_MEMORY, "out of memory");
            } else {
                for (uint32_t i = 0; i < n; i++) {
                    hs[i] = entries->v[i].val;
                }
            }
        }
        uint32_t arr = YEPTRIS_JMES_NONE;
        if (store->err == YEPTRIS_OK) {
            arr = yq_array_from(store, hs, n);
        }
        free(hs);
        if (store->err == YEPTRIS_OK && arr != YEPTRIS_JMES_NONE) {
            if (yq_freeze(store, arr) == 0) {
                store->vals[0] = store->vals[arr];
                if (n != 0) {
                    r->list_paths = malloc((size_t)n * sizeof(*r->list_paths));
                    if (r->list_paths == NULL) {
                        yq_fail(store, YEPTRIS_ERROR_MEMORY, "out of memory");
                    } else {
                        for (uint32_t i = 0; i < n; i++) {
                            r->list_paths[i] = entries->v[i].path;
                        }
                        r->count = n;
                    }
                }
            }
        }
    }
    if (store->err != YEPTRIS_OK) {
        YeptrisStatus st = store->err;
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0, "%s",
                      store->msg[0] ? store->msg : "JSONPath error");
        jp_result_dispose(r);
        if (out != NULL) {
            *out = NULL;
        }
        return st;
    }
    *out = r;
    return YEPTRIS_OK;
}

static YeptrisStatus jp_run(yeptris_jsonpath_result* r, const yeptris_jsonpath* e,
                            uint32_t root_val, yeptris_jsonpath_result** out) {
    jp_ctx c;
    c.r = r;
    c.q = e;
    c.root = root_val;
    jp_entries final;
    memset(&final, 0, sizeof(final));
    if (r->store->err == YEPTRIS_OK && root_val != YEPTRIS_JMES_NONE) {
        if (jp_apply_segments(&c, e->top_off, e->top_count, root_val, 0, &final) != 0) {
            jp_entries_free(&final);
            return jp_finish(r, &final, out);
        }
    }
    YeptrisStatus st = jp_finish(r, &final, out);
    jp_entries_free(&final);
    return st;
}

YeptrisStatus jp_eval_tape(const yeptris_json_tape* t, const yeptris_jsonpath* e,
                           yeptris_jsonpath_result** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (t == NULL || e == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0,
                      "invalid argument: NULL tape, query, or result slot");
        return YEPTRIS_ERROR_ARG;
    }
    if (t->count < 2 || !jp_tape_ok(t)) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0,
                      "invalid argument: the tape has no root value");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_jsonpath_result* r = jp_result_new(t, NULL);
    if (r == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0, "out of memory");
        return YEPTRIS_ERROR_MEMORY;
    }
    uint32_t root_val = yq_from_tape(r->store, 1);
    return jp_run(r, e, root_val, out);
}

YeptrisStatus jp_eval_dom(const yep_dom* d, const yeptris_jsonpath* e,
                          yeptris_jsonpath_result** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (d == NULL || e == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0,
                      "invalid argument: NULL document tree, query, or result slot");
        return YEPTRIS_ERROR_ARG;
    }
    if (d->dcount == 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0,
                      "invalid argument: the document has no root value");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_jsonpath_result* r = jp_result_new(NULL, d);
    if (r == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0, "out of memory");
        return YEPTRIS_ERROR_MEMORY;
    }
    uint32_t root_val = yq_from_dom(r->store, d->docs[0]);
    return jp_run(r, e, root_val, out);
}

YEPTRIS_API YeptrisStatus yeptris_tape_jsonpath_eval(const yeptris_json_tape* tape,
                                                     const yeptris_jsonpath* expr,
                                                     yeptris_jsonpath_result** out) {
    return jp_eval_tape(tape, expr, out);
}

YEPTRIS_API YeptrisStatus yeptris_document_jsonpath_eval(YeptrisDocument doc,
                                                         const yeptris_jsonpath* expr,
                                                         yeptris_jsonpath_result** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (doc == NULL || expr == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0,
                      "invalid argument: NULL document, query, or result slot");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_document* d = (yeptris_document*)doc;
    /* a document that still carries its lazy JSON tape answers on the
     * tape with no materialization; the lock keeps a concurrent first
     * touch from dropping the tape under the walk */
    yep_lazy_mutex_lock(&d->lazy_mu);
    if (d->dom == NULL && d->lazy_kind == 0 && d->lazy_tape != NULL) {
        const yeptris_json_tape* t = (const yeptris_json_tape*)d->lazy_tape;
        YeptrisStatus st = jp_eval_tape(t, expr, out);
        yep_lazy_mutex_unlock(&d->lazy_mu);
        return st;
    }
    yep_lazy_mutex_unlock(&d->lazy_mu);
    yep_dom* dom = yep_doc_dom(d);
    if (dom == NULL) {
        yep_lazy_mutex_lock(&d->lazy_mu);
        int pending = d->lazy_tape != NULL;
        yep_lazy_mutex_unlock(&d->lazy_mu);
        if (pending) {
            yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0, "out of memory");
            return YEPTRIS_ERROR_MEMORY;
        }
        yep_error_set(yep_error_tls(), YEP_ERR_JSONPATH, 0, 0, 0,
                      "invalid argument: the document has no root value");
        return YEPTRIS_ERROR_ARG;
    }
    return jp_eval_dom(dom, expr, out);
}
