/* plan.c — the compiled plan walk (TODO.restructure/87, yeptris#293
 * slice one + yeptris#1947 slice two). Compile: the spec parses through
 * the strict JSON DOM, then lands as a column array (each column a
 * compiled path of key / index / iterate steps) plus the collection
 * path. Walk: over a strict/lenient tape's records (no tree) or over a
 * parsed document's DOM — nested leaf paths, list columns ([] steps),
 * optional/default slots and bytes leaves (the spec grammar lives in
 * plan.h). Both legs answer the same values (the route law). */

#include <stdlib.h>
#include <string.h>

#include <yeptris.h>
#include <yeptris/json.h>
#include <yeptris/plan.h>

#include "doc.h"
#include "dom/dom.h"
#include "parse/numbers.h"
#include "parse/scalars.h" /* yep_finish_double_into: tape string unescape */
#include "scan/json.h"

/* sview decode (the writer's wv, over the document's two regions) */
static yep_view sv_view(const yep_dom* d, yep_sview sv) {
    yep_view v = {NULL, 0};
    if (sv.len == 0) {
        return v;
    }
    v.len = sv.len;
    v.p = ((sv.off & YEP_SV_INPUT) ? d->str : d->input_base) + (sv.off & YEP_SV_OFF);
    return v;
}

/* ---- compiled paths (#1947) ------------------------------------------- */

enum {
    YEP_STEP_KEY = 0,
    YEP_STEP_INDEX = 1,
    YEP_STEP_ITER = 2, /* [] projection: iterate a sequence */
};

typedef struct {
    uint8_t kind;
    uint32_t off;  /* KEY: offset into the path's byte arena */
    uint32_t len;  /* KEY: key length */
    int64_t index; /* INDEX: signed index (negative counts from the end) */
} yep_step;

typedef struct {
    yep_step* steps;
    size_t n;
    size_t niter;
    size_t first_iter; /* index of the first ITER step, or SIZE_MAX */
    char* bytes;
    size_t bytes_len;
} yep_path;

static void path_release(yep_path* p) {
    free(p->steps);
    free(p->bytes);
    memset(p, 0, sizeof(*p));
    p->first_iter = SIZE_MAX;
}

static int path_reserve_bytes(yep_path* p, size_t add, uint32_t* off) {
    if (add > UINT32_MAX || p->bytes_len > UINT32_MAX - add) {
        return -1;
    }
    char* nb = (char*)realloc(p->bytes, p->bytes_len + add + 1);
    if (nb == NULL) {
        return -1;
    }
    p->bytes = nb;
    *off = (uint32_t)p->bytes_len;
    p->bytes_len += add;
    p->bytes[p->bytes_len] = 0;
    return 0;
}

static int path_push(yep_path* p, uint8_t kind, uint32_t off, uint32_t len, int64_t idx) {
    yep_step* ns = (yep_step*)realloc(p->steps, (p->n + 1) * sizeof(*ns));
    if (ns == NULL) {
        return -1;
    }
    p->steps = ns;
    ns[p->n].kind = kind;
    ns[p->n].off = off;
    ns[p->n].len = len;
    ns[p->n].index = idx;
    if (kind == YEP_STEP_ITER) {
        if (p->niter == 0) {
            p->first_iter = p->n;
        }
        p->niter++;
    }
    p->n++;
    return 0;
}

static int path_add_key(yep_path* p, const char* s, size_t len) {
    if (len == 0 || len > UINT32_MAX) {
        return -1;
    }
    uint32_t off = 0;
    if (path_reserve_bytes(p, len, &off) != 0) {
        return -1;
    }
    memcpy(p->bytes + off, s, len);
    return path_push(p, YEP_STEP_KEY, off, (uint32_t)len, 0);
}

static int path_add_index(yep_path* p, int64_t idx) {
    return path_push(p, YEP_STEP_INDEX, 0, 0, idx);
}

static int path_add_iter(yep_path* p) {
    return path_push(p, YEP_STEP_ITER, 0, 0, 0);
}

/* Dotted/bracket path string: `a.b[].c`, `m[0]`, `tags[]`, `[-1]`.
 * Segments are mapping keys; `[N]` indexes a sequence (negative from
 * the end); `[]` iterates a sequence. 0 ok, -1 malformed/allocation. */
static int path_parse_dotted(yep_path* p, const char* s, size_t len) {
    size_t i = 0;
    if (len == 0) {
        return 0;
    }
    while (i < len) {
        size_t kstart = i;
        while (i < len && s[i] != '.' && s[i] != '[' && s[i] != ']') {
            i++;
        }
        size_t klen = i - kstart;
        if (klen > 0 && path_add_key(p, s + kstart, klen) != 0) {
            return -1;
        }
        int had_bracket = 0;
        while (i < len && s[i] == '[') {
            had_bracket = 1;
            size_t j = i + 1;
            while (j < len && s[j] != ']' && s[j] != '[' && s[j] != '.') {
                j++;
            }
            if (j >= len || s[j] != ']') {
                return -1;
            }
            size_t ilen = j - (i + 1);
            if (ilen == 0) {
                if (path_add_iter(p) != 0) {
                    return -1;
                }
            } else {
                const char* q = s + i + 1;
                size_t qi = 0;
                int neg = 0;
                if (q[0] == '-') {
                    neg = 1;
                    qi = 1;
                }
                if (qi >= ilen) {
                    return -1;
                }
                int64_t v = 0;
                for (; qi < ilen; qi++) {
                    if (q[qi] < '0' || q[qi] > '9') {
                        return -1;
                    }
                    if (v > (INT64_MAX - 9) / 10) {
                        return -1;
                    }
                    v = v * 10 + (q[qi] - '0');
                }
                if (path_add_index(p, neg ? -v : v) != 0) {
                    return -1;
                }
            }
            i = j + 1;
        }
        if (klen == 0 && !had_bracket) {
            return -1;
        }
        if (i < len) {
            if (s[i] != '.') {
                return -1;
            }
            i++;
            if (i >= len) {
                return -1; /* trailing dot */
            }
        }
    }
    return 0;
}

/* The array form: each segment is one literal key, except the exact
 * segment "[]" (iterate) and a key segment ending in "[]" (key then
 * iterate). Backwards-compatible with slice one's segmented paths. */
static int path_parse_array(yep_path* p, const yep_dom* d, const yep_dnode* seq) {
    for (uint32_t cn = seq->first_child; cn != UINT32_MAX;) {
        const yep_dnode* seg = yep_dom_node(d, cn);
        if (seg == NULL || seg->kind != 0 || seg->tag_id != YEPTRIS_TAG_STR) {
            return -1;
        }
        yep_view sv = sv_view(d, seg->value);
        if (sv.len == 0) {
            return -1;
        }
        if (sv.len == 2 && memcmp(sv.p, "[]", 2) == 0) {
            if (path_add_iter(p) != 0) {
                return -1;
            }
        } else if (sv.len > 2 && sv.p[sv.len - 2] == '[' && sv.p[sv.len - 1] == ']') {
            if (path_add_key(p, sv.p, sv.len - 2) != 0 || path_add_iter(p) != 0) {
                return -1;
            }
        } else {
            if (path_add_key(p, sv.p, sv.len) != 0) {
                return -1;
            }
        }
        cn = seg->next_sibling;
    }
    return 0;
}

/* Compiles a DOM path node (string or string-array). `root` allows the
 * empty string / empty array (the root itself). */
static int path_from_node(yep_path* out, const yep_dom* d, const yep_dnode* n, int root) {
    if (n->kind == 0) {
        if (n->tag_id != YEPTRIS_TAG_STR) {
            return -1;
        }
        yep_view v = sv_view(d, n->value);
        if (v.len == 0) {
            return root ? 0 : -1;
        }
        return path_parse_dotted(out, v.p, v.len);
    }
    if (n->kind == 1) {
        if (n->count == 0 && !root) {
            return -1;
        }
        return path_parse_array(out, d, n);
    }
    return -1;
}

/* The root path's ITER marker is terminal only (a nested flattening
 * path would need a rows merge the walk does not do). */
static int path_validate_root(const yep_path* p) {
    for (size_t i = 0; i < p->n; i++) {
        if (p->steps[i].kind == YEP_STEP_ITER && i + 1 != p->n) {
            return -1;
        }
    }
    return 0;
}

/* ---- the compiled plan ------------------------------------------------- */

typedef struct {
    char* name;
    uint32_t name_len;
    int kind;
    int list;     /* path has an ITER step: a sequence-valued column */
    int optional; /* metadata (the result's null bitmap carries absence) */
    int has_default;
    int64_t def_int;
    double def_float;
    char* def_bytes;
    uint32_t def_len;
    yep_path path;
} yep_plan_col;

struct yeptris_plan {
    yep_plan_col* cols;
    size_t ncols;
    yep_path path; /* the rows container path */
};

typedef struct {
    int kind;
    int list;
    size_t entries;  /* flat lane entries (rows for scalar, sum for list) */
    size_t fill_pos; /* the fill cursor (list columns) */
    int64_t* ints;
    double* floats;
    uint32_t* offs;
    uint32_t* lens;
    yeptris_plan_str* views; /* the DOM leg's str lane */
    uint8_t* nulls;          /* rows bytes: 1 = null/missing */
    uint32_t* seq_offs;      /* list columns: rows entries */
    uint32_t* seq_lens;
    /* bytes lane (result-owned storage) */
    uint32_t* boffs;
    uint32_t* blens;
    yeptris_plan_str* bviews;
    unsigned char* bdata;
    size_t bdata_len;
    size_t bdata_cap;
} yep_result_col;

struct yeptris_plan_result {
    size_t rows;
    size_t ncols;
    yep_result_col* cols;
    void* block;     /* one carved allocation backs every array */
    const char* src; /* tape leg: the source buffer the raw str spans
                        index (borrowed; NULL on the DOM leg, whose
                        str lane is the decoded views array) */
};

/* Copies `len` bytes from the spec view into a NUL-terminated alloc. */
static char* dup_span(const char* p, size_t len) {
    char* s = (char*)malloc(len + 1);
    if (s == NULL) {
        return NULL;
    }
    memcpy(s, p, len);
    s[len] = 0;
    return s;
}

/* Parses a leaf's "default" scalar (the kind's compatible shape). */
static int leaf_parse_default(const yep_dom* d, const yep_dnode* vn, yep_plan_col* col) {
    if (col->list) {
        return -1; /* a sequence column has no scalar default */
    }
    if (vn->kind != 0) {
        return -1;
    }
    yep_view v = sv_view(d, vn->value);
    switch (col->kind) {
    case YEP_PLAN_INT:
        if (vn->tag_id != YEPTRIS_TAG_INT || yep_num_i64(v.p, v.len, &col->def_int) != 0) {
            return -1;
        }
        col->has_default = 1;
        return 0;
    case YEP_PLAN_FLOAT: {
        if (vn->tag_id == YEPTRIS_TAG_FLOAT) {
            if (yep_num_f64(v.p, v.len, &col->def_float) != 0) {
                return -1;
            }
        } else if (vn->tag_id == YEPTRIS_TAG_INT) {
            int64_t iv = 0;
            if (yep_num_i64(v.p, v.len, &iv) != 0) {
                return -1;
            }
            col->def_float = (double)iv;
        } else {
            return -1;
        }
        col->has_default = 1;
        return 0;
    }
    case YEP_PLAN_BOOL:
        if (vn->tag_id != YEPTRIS_TAG_BOOL) {
            return -1;
        }
        col->def_int = yep_num_bool(v.p, v.len);
        col->has_default = 1;
        return 0;
    case YEP_PLAN_BYTES: {
        if (vn->tag_id != YEPTRIS_TAG_STR) {
            return -1;
        }
        col->def_bytes = dup_span(v.p, v.len);
        if (col->def_bytes == NULL && v.len != 0) {
            return -2;
        }
        col->def_len = (uint32_t)v.len;
        col->has_default = 1;
        return 0;
    }
    default:
        /* str defaults are refused: the tape leg's zero-copy spans live
         * in the source buffer, and a plan-owned default has no span */
        return -1;
    }
}

YEPTRIS_API yeptris_plan* yeptris_plan_compile(const char* spec, size_t len, YeptrisStatus* st) {
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    if (spec == NULL && len != 0) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    YeptrisStatus pst = YEPTRIS_OK;
    YeptrisDocument doc = yeptris_parse_json(spec, len, &pst);
    if (doc == NULL) {
        if (st != NULL) {
            *st = pst;
        }
        return NULL;
    }
    yeptris_document* d = (yeptris_document*)doc;
    yeptris_plan* plan =
        (yeptris_plan*)calloc(1, sizeof(*plan)); /* before any goto: out frees it */
    if (plan == NULL) {
        goto mem;
    }
    plan->path.first_iter = SIZE_MAX;
    yep_dom* dd = yep_doc_dom(d); /* #342 lazy: the spec parse may defer */
    if (dd == NULL) {
        goto mem;
    }
    const yep_dnode* root = yep_dom_node(dd, dd->docs[0]);
    if (root == NULL || root->kind != 2) { /* the spec root is a mapping */
        goto bad;
    }
    /* kind: "seq" (rows under the path key or the root itself) or
     * "map" (rows under the path key); children: the leaf columns */
    const yep_dnode* path_node = NULL;
    const yep_dnode* children = NULL;
    int saw_kind = 0;
    uint32_t pair = root->first_child;
    while (pair != UINT32_MAX) {
        const yep_dnode* kn = yep_dom_node(dd, pair);
        const yep_dnode* vn = yep_dom_node(dd, kn->next_sibling);
        yep_view kv = sv_view(dd, kn->value);
        yep_view vv = sv_view(dd, vn->value);
        if (kv.len == 4 && memcmp(kv.p, "kind", 4) == 0) {
            saw_kind = 1;
            if (!(vv.len == 3 && (memcmp(vv.p, "seq", 3) == 0 || memcmp(vv.p, "map", 3) == 0))) {
                goto bad;
            }
        } else if (kv.len == 4 && memcmp(kv.p, "path", 4) == 0) {
            if (vn->kind != 0 && vn->kind != 1) { /* a string or a string seq */
                goto bad;
            }
            path_node = vn;
        } else if (kv.len == 8 && memcmp(kv.p, "children", 8) == 0) {
            if (vn->kind != 1) { /* children is a sequence */
                goto bad;
            }
            children = vn;
        } else {
            goto bad; /* unknown spec key */
        }
        pair = vn->next_sibling;
    }
    if (!saw_kind || children == NULL) {
        goto bad;
    }
    if (path_node != NULL) {
        if (path_from_node(&plan->path, dd, path_node, 1) != 0 ||
            path_validate_root(&plan->path) != 0) {
            goto bad;
        }
    }
    plan->ncols = children->count;
    if (plan->ncols == 0) {
        goto bad;
    }
    plan->cols = (yep_plan_col*)calloc(plan->ncols, sizeof(*plan->cols));
    if (plan->cols == NULL) {
        goto mem;
    }
    uint32_t cn = children->first_child;
    for (size_t i = 0; i < plan->ncols; i++) {
        const yep_dnode* leaf = yep_dom_node(dd, cn);
        if (leaf == NULL || leaf->kind != 2) {
            goto bad;
        }
        plan->cols[i].path.first_iter = SIZE_MAX;
        const yep_dnode* lpath = NULL;
        const yep_dnode* ldefault = NULL;
        const char* name = NULL;
        uint32_t name_len = 0;
        int kind = -1;
        int optional = 0;
        uint32_t lp = leaf->first_child;
        while (lp != UINT32_MAX) {
            const yep_dnode* lk = yep_dom_node(dd, lp);
            const yep_dnode* lv = yep_dom_node(dd, lk->next_sibling);
            yep_view lkv = sv_view(dd, lk->value);
            yep_view lvv = sv_view(dd, lv->value);
            if (lkv.len == 4 && memcmp(lkv.p, "name", 4) == 0) {
                if (lv->kind != 0 || lvv.len == 0) {
                    goto bad;
                }
                name = lvv.p;
                name_len = lvv.len;
            } else if (lkv.len == 4 && memcmp(lkv.p, "kind", 4) == 0) {
                if (lvv.len == 3 && memcmp(lvv.p, "int", 3) == 0) {
                    kind = YEP_PLAN_INT;
                } else if (lvv.len == 5 && memcmp(lvv.p, "float", 5) == 0) {
                    kind = YEP_PLAN_FLOAT;
                } else if (lvv.len == 3 && memcmp(lvv.p, "str", 3) == 0) {
                    kind = YEP_PLAN_STR;
                } else if (lvv.len == 4 && memcmp(lvv.p, "bool", 4) == 0) {
                    kind = YEP_PLAN_BOOL;
                } else if (lvv.len == 5 && memcmp(lvv.p, "bytes", 5) == 0) {
                    kind = YEP_PLAN_BYTES;
                } else {
                    goto bad;
                }
            } else if (lkv.len == 4 && memcmp(lkv.p, "path", 4) == 0) {
                if (lv->kind != 0 && lv->kind != 1) {
                    goto bad;
                }
                lpath = lv;
            } else if (lkv.len == 8 && memcmp(lkv.p, "optional", 8) == 0) {
                if (lv->kind != 0 || lv->tag_id != YEPTRIS_TAG_BOOL) {
                    goto bad;
                }
                optional = yep_num_bool(lvv.p, lvv.len);
            } else if (lkv.len == 7 && memcmp(lkv.p, "default", 7) == 0) {
                ldefault = lv;
            } else {
                goto bad;
            }
            lp = lv->next_sibling;
        }
        if (name == NULL || kind < 0) {
            goto bad;
        }
        plan->cols[i].name = dup_span(name, name_len);
        if (plan->cols[i].name == NULL) {
            goto mem;
        }
        plan->cols[i].name_len = name_len;
        plan->cols[i].kind = kind;
        plan->cols[i].optional = optional;
        /* the leaf path: explicit "path", or the name itself (dotted /
         * bracket syntax when it carries one; a bare key otherwise) */
        if (lpath != NULL) {
            if (path_from_node(&plan->cols[i].path, dd, lpath, 0) != 0) {
                goto bad;
            }
        } else if (memchr(name, '.', name_len) != NULL || memchr(name, '[', name_len) != NULL) {
            if (path_parse_dotted(&plan->cols[i].path, name, name_len) != 0) {
                goto bad;
            }
        } else {
            if (path_add_key(&plan->cols[i].path, name, name_len) != 0) {
                goto mem;
            }
        }
        if (plan->cols[i].path.n == 0) {
            goto bad;
        }
        plan->cols[i].list = plan->cols[i].path.niter > 0;
        if (ldefault != NULL) {
            int rc = leaf_parse_default(dd, ldefault, &plan->cols[i]);
            if (rc == -2) {
                goto mem;
            }
            if (rc != 0) {
                goto bad;
            }
        }
        cn = leaf->next_sibling;
    }
    if (cn != UINT32_MAX) {
        goto bad; /* more children than counted */
    }
    yeptris_document_free(doc);
    return plan;

mem:
    if (st != NULL) {
        *st = YEPTRIS_ERROR_MEMORY;
    }
    goto out;
bad:
    if (st != NULL) {
        *st = YEPTRIS_ERROR_ARG;
    }
out:
    if (doc != NULL) {
        yeptris_document_free(doc);
    }
    yeptris_plan_free(plan);
    return NULL;
}

YEPTRIS_API void yeptris_plan_free(yeptris_plan* plan) {
    if (plan == NULL) {
        return;
    }
    for (size_t i = 0; i < plan->ncols; i++) {
        free(plan->cols[i].name);
        free(plan->cols[i].def_bytes);
        path_release(&plan->cols[i].path);
    }
    free(plan->cols);
    path_release(&plan->path);
    free(plan);
}

YEPTRIS_API size_t yeptris_plan_column_count(const yeptris_plan* plan) {
    return plan == NULL ? 0 : plan->ncols;
}

YEPTRIS_API int yeptris_plan_column_optional(const yeptris_plan* plan, size_t col) {
    if (plan == NULL || col >= plan->ncols) {
        return -1;
    }
    return plan->cols[col].optional;
}

YEPTRIS_API int yeptris_plan_column_list(const yeptris_plan* plan, size_t col) {
    if (plan == NULL || col >= plan->ncols) {
        return -1;
    }
    return plan->cols[col].list;
}

/* ---- the carved result ------------------------------------------------- */

static size_t align8(size_t n) {
    return (n + 7u) & ~(size_t)7u;
}

static int mul_ok(size_t a, size_t b, size_t* out) {
    if (a != 0 && b > SIZE_MAX / a) {
        return 0;
    }
    *out = a * b;
    return 1;
}

static int need_add(size_t* need, size_t n) {
    if (n > SIZE_MAX - *need) {
        return 0;
    }
    *need += n;
    return 1;
}

/* Carves the result: cols array, then each column's typed lanes (8-
 * aligned — an odd-row uint32 lane would otherwise misalign the next
 * double lane), then the null bitmaps last. `entries` carries the flat
 * lane size per column (NULL = rows for every column). dom_views
 * selects the str lane's shape EXPLICITLY (the ILP32 lesson: #2414). */
static yeptris_plan_result* plan_result_carve(const yeptris_plan* plan, size_t rows,
                                              const size_t* entries, int dom_views,
                                              YeptrisStatus* st) {
    size_t ncols = plan->ncols;
    size_t need = 0;
    size_t col_bytes = 0;
    if (!mul_ok(ncols, sizeof(yep_result_col), &col_bytes) || !need_add(&need, align8(col_bytes))) {
        goto mem;
    }
    for (size_t c = 0; c < ncols; c++) {
        const yep_plan_col* pc = &plan->cols[c];
        size_t e = entries != NULL ? entries[c] : rows;
        size_t sz = 0;
        switch (pc->kind) {
        case YEP_PLAN_FLOAT:
            if (!mul_ok(e, sizeof(double), &sz) || !need_add(&need, align8(sz))) {
                goto mem;
            }
            break;
        case YEP_PLAN_STR:
            if (dom_views) {
                if (!mul_ok(e, sizeof(yeptris_plan_str), &sz) || !need_add(&need, align8(sz))) {
                    goto mem;
                }
            } else {
                if (!mul_ok(e, sizeof(uint32_t), &sz) || !need_add(&need, align8(sz)) ||
                    !need_add(&need, align8(sz))) {
                    goto mem;
                }
            }
            break;
        case YEP_PLAN_BYTES:
            if (!mul_ok(e, sizeof(uint32_t), &sz) || !need_add(&need, align8(sz)) ||
                !need_add(&need, align8(sz)) || !mul_ok(e, sizeof(yeptris_plan_str), &sz) ||
                !need_add(&need, align8(sz))) {
                goto mem;
            }
            break;
        default: /* INT and BOOL share the 8-byte lane */
            if (!mul_ok(e, sizeof(int64_t), &sz) || !need_add(&need, align8(sz))) {
                goto mem;
            }
            break;
        }
        if (pc->list) {
            if (!mul_ok(rows, sizeof(uint32_t), &sz) || !need_add(&need, align8(sz)) ||
                !need_add(&need, align8(sz))) {
                goto mem;
            }
        }
    }
    for (size_t c = 0; c < ncols; c++) {
        if (!need_add(&need, align8(rows))) {
            goto mem;
        }
    }
    char* block = (char*)malloc(need == 0 ? 1 : need);
    if (block == NULL) {
        goto mem;
    }
    yeptris_plan_result* r = (yeptris_plan_result*)calloc(1, sizeof(*r));
    if (r == NULL) {
        free(block);
        goto mem;
    }
    r->rows = rows;
    r->ncols = ncols;
    r->block = block;
    r->cols = (yep_result_col*)block;
    memset(r->cols, 0, col_bytes);
    char* p = block + align8(col_bytes);
    for (size_t c = 0; c < ncols; c++) {
        const yep_plan_col* pc = &plan->cols[c];
        yep_result_col* col = &r->cols[c];
        size_t e = entries != NULL ? entries[c] : rows;
        col->kind = pc->kind;
        col->list = pc->list;
        col->entries = e;
        switch (pc->kind) {
        case YEP_PLAN_FLOAT:
            col->floats = (double*)p;
            p += align8(e * sizeof(double));
            break;
        case YEP_PLAN_STR:
            if (dom_views) {
                col->views = (yeptris_plan_str*)p;
                memset(col->views, 0, e * sizeof(yeptris_plan_str));
                p += align8(e * sizeof(yeptris_plan_str));
            } else {
                col->offs = (uint32_t*)p;
                memset(col->offs, 0, e * sizeof(uint32_t));
                p += align8(e * sizeof(uint32_t));
                col->lens = (uint32_t*)p;
                memset(col->lens, 0, e * sizeof(uint32_t));
                p += align8(e * sizeof(uint32_t));
            }
            break;
        case YEP_PLAN_BYTES:
            col->boffs = (uint32_t*)p;
            memset(col->boffs, 0, e * sizeof(uint32_t));
            p += align8(e * sizeof(uint32_t));
            col->blens = (uint32_t*)p;
            memset(col->blens, 0, e * sizeof(uint32_t));
            p += align8(e * sizeof(uint32_t));
            col->bviews = (yeptris_plan_str*)p;
            memset(col->bviews, 0, e * sizeof(yeptris_plan_str));
            p += align8(e * sizeof(yeptris_plan_str));
            break;
        default: /* int and bool share the lane */
            col->ints = (int64_t*)p;
            p += align8(e * sizeof(int64_t));
            break;
        }
        if (pc->list) {
            col->seq_offs = (uint32_t*)p;
            p += align8(rows * sizeof(uint32_t));
            col->seq_lens = (uint32_t*)p;
            p += align8(rows * sizeof(uint32_t));
        }
    }
    for (size_t c = 0; c < ncols; c++) {
        r->cols[c].nulls = (uint8_t*)p;
        memset(r->cols[c].nulls, 1, rows); /* missing until matched */
        p += align8(rows);
    }
    return r;
mem:
    if (st != NULL) {
        *st = YEPTRIS_ERROR_MEMORY;
    }
    return NULL;
}

/* ---- small shared helpers --------------------------------------------- */

static int64_t path_index_resolve(int64_t idx, size_t len) {
    if (idx < 0) {
        int64_t v = (int64_t)len + idx;
        return v < 0 ? -1 : v;
    }
    return (size_t)idx >= len ? -1 : idx;
}

/* Decodes a tape STR span (inner bytes, escapes intact) and compares it
 * with a key. 1 match, 0 no match, -1 allocation failure. */
static int tape_key_eq(const char* src, uint32_t off, uint32_t len, const char* key,
                       uint32_t klen) {
    const char* p = src + off;
    if (memchr(p, '\\', len) == NULL) {
        return len == klen && (len == 0 || memcmp(p, key, len) == 0);
    }
    char inl[128];
    char* heap = NULL;
    char* dst;
    if (len <= sizeof(inl)) {
        dst = inl;
    } else {
        dst = (char*)malloc(len);
        if (dst == NULL) {
            return -1;
        }
        heap = dst;
    }
    uint32_t n = yep_finish_double_into(src, off, off + len, dst, len);
    int eq = n == klen && (n == 0 || memcmp(dst, key, n) == 0);
    free(heap);
    return eq;
}

/* Base64 decode (the DOM/YAML !!binary construction step): standard
 * alphabet, ASCII whitespace ignored, '=' padding at the tail only.
 * Returns 1 decoded (*out malloc'd, *out_len bytes), 0 invalid. */
static int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static int b64_decode(const char* p, size_t n, unsigned char** out, size_t* out_len) {
    unsigned char* o = (unsigned char*)malloc(n / 4 * 3 + 3);
    if (o == NULL) {
        return -1;
    }
    size_t on = 0;
    int q[4];
    int qi = 0;
    int pad = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            continue;
        }
        if (c == '=') {
            q[qi++] = -2;
            pad++;
        } else {
            if (pad > 0) {
                free(o);
                return 0;
            }
            int v = b64_val(c);
            if (v < 0) {
                free(o);
                return 0;
            }
            q[qi++] = v;
        }
        if (qi == 4) {
            if (q[0] < 0 || q[1] < 0 || pad > 2 || (q[2] == -2 && q[3] != -2)) {
                free(o);
                return 0;
            }
            o[on++] = (unsigned char)((q[0] << 2) | (q[1] >> 4));
            if (q[2] != -2) {
                o[on++] = (unsigned char)(((q[1] & 15) << 4) | (q[2] >> 2));
                if (q[3] != -2) {
                    o[on++] = (unsigned char)(((q[2] & 3) << 6) | q[3]);
                }
            }
            qi = 0;
        }
    }
    if (qi != 0) {
        free(o);
        return 0;
    }
    *out = o;
    *out_len = on;
    return 1;
}

/* Appends bytes to a result column's owned byte lane and records the
 * entry's (off,len). Returns 1 ok, 0 allocation failure. */
static int col_bytes_put(yep_result_col* col, size_t entry, const char* p, size_t len) {
    if (len > UINT32_MAX || col->bdata_len > UINT32_MAX - len) {
        return 0;
    }
    if (col->bdata_len + len > col->bdata_cap) {
        size_t nc = col->bdata_cap == 0 ? 256 : col->bdata_cap;
        while (nc < col->bdata_len + len) {
            if (nc > SIZE_MAX / 2) {
                return 0;
            }
            nc *= 2;
        }
        unsigned char* nb = (unsigned char*)realloc(col->bdata, nc);
        if (nb == NULL) {
            return 0;
        }
        col->bdata = nb;
        col->bdata_cap = nc;
    }
    if (len != 0) {
        memcpy(col->bdata + col->bdata_len, p, len);
    }
    col->boffs[entry] = (uint32_t)col->bdata_len;
    col->blens[entry] = (uint32_t)len;
    col->bdata_len += len;
    return 1;
}

/* The result's bytes views: built after the fill so the owned buffer
 * never reallocs under a view. Returns 1 ok, 0 allocation/memory. */
static int plan_result_finish_bytes(yeptris_plan_result* r) {
    for (size_t c = 0; c < r->ncols; c++) {
        yep_result_col* col = &r->cols[c];
        if (col->kind != YEP_PLAN_BYTES) {
            continue;
        }
        for (size_t i = 0; i < col->entries; i++) {
            uint32_t off = col->boffs[i];
            uint32_t len = col->blens[i];
            col->bviews[i].p = len == 0 ? NULL : (const char*)col->bdata + off;
            col->bviews[i].len = len;
        }
    }
    return 1;
}

/* Applies a leaf's default into a scalar slot (entry index). Only
 * int/float/bool/bytes defaults exist (compile refuses the rest). */
static int col_apply_default(const yep_plan_col* pc, yep_result_col* col, size_t entry) {
    switch (pc->kind) {
    case YEP_PLAN_INT:
    case YEP_PLAN_BOOL:
        col->ints[entry] = pc->def_int;
        return 1;
    case YEP_PLAN_FLOAT:
        col->floats[entry] = pc->def_float;
        return 1;
    case YEP_PLAN_BYTES:
        return col_bytes_put(col, entry, pc->def_bytes, pc->def_len);
    default:
        return 0;
    }
}

/* ---- the tape leg ------------------------------------------------------ */

/* One record's kind/off/len from the materialized columns. */
typedef struct {
    uint8_t k;
    uint32_t off;
    uint32_t len;
} plan_trec;

static plan_trec tape_rec(const yeptris_json_tape* t, size_t i) {
    plan_trec r;
    r.k = t->kinds[i];
    r.off = t->offs[i];
    r.len = t->lens[i];
    return r;
}

static size_t tape_rec_next(size_t i, plan_trec r) {
    if (r.k == YEP_T_SEQ_OPEN || r.k == YEP_T_MAP_OPEN) {
        return r.off + 1;
    }
    return i + 1;
}

/* The first key of a column path when it is a key step (for the map
 * container's single-record detection), NULL otherwise. */
static const char* col_first_key(const yep_plan_col* pc, uint32_t* key_len) {
    if (pc->path.n == 0 || pc->path.steps[0].kind != YEP_STEP_KEY) {
        return NULL;
    }
    *key_len = pc->path.steps[0].len;
    return pc->path.bytes + pc->path.steps[0].off;
}

/* Finds the rows container's OPEN record: the root OPEN's child
 * matching each path step in turn (a map root), or the root OPEN
 * itself (a seq root). Returns the record index of the container
 * OPEN, or 0 (the DOC record) when the shape disagrees. */
static size_t find_rows_open(const yeptris_json_tape* t, const yeptris_plan* plan) {
    size_t root = 1; /* the root OPEN (tape records start after DOC) */
    if (root >= t->count) {
        return 0;
    }
    if (t->kinds[root] != YEP_T_SEQ_OPEN && t->kinds[root] != YEP_T_MAP_OPEN) {
        return 0;
    }
    if (plan->path.n == 0) {
        return t->kinds[root] == YEP_T_SEQ_OPEN ? root : 0;
    }
    const char* src = (const char*)t->_src;
    size_t cur = root;
    for (size_t s = 0; s < plan->path.n; s++) {
        const yep_step* st = &plan->path.steps[s];
        plan_trec cr = tape_rec(t, cur);
        if (st->kind == YEP_STEP_ITER) {
            return cr.k == YEP_T_SEQ_OPEN ? cur : 0;
        }
        if (st->kind == YEP_STEP_INDEX) {
            if (cr.k != YEP_T_SEQ_OPEN) {
                return 0;
            }
            size_t n = 0;
            size_t close = cr.off;
            size_t i = cur + 1;
            while (i < close) {
                plan_trec er = tape_rec(t, i);
                i = tape_rec_next(i, er);
                n++;
            }
            int64_t idx = path_index_resolve(st->index, n);
            if (idx < 0) {
                return 0;
            }
            size_t at = cur + 1;
            for (int64_t k = 0; k < idx; k++) {
                plan_trec er = tape_rec(t, at);
                at = tape_rec_next(at, er);
            }
            cur = at;
            continue;
        }
        /* KEY step: a mapping lookup */
        if (cr.k != YEP_T_MAP_OPEN) {
            return 0;
        }
        const char* seg = plan->path.bytes + st->off;
        size_t i = cur + 1;
        size_t close = cr.off;
        int found = 0;
        while (i + 1 < close) {
            plan_trec kr = tape_rec(t, i);
            plan_trec vr = tape_rec(t, i + 1);
            if (kr.k == YEP_T_STR) {
                int eq = tape_key_eq(src, kr.off, kr.len, seg, st->len);
                if (eq < 0) {
                    return 0; /* treated as a shape miss; OOM surfaces below */
                }
                if (eq) {
                    cur = i + 1;
                    found = 1;
                    break;
                }
            }
            i = tape_rec_next(i + 1, vr);
        }
        if (!found) {
            return 0;
        }
    }
    return cur;
}

/* One tape path step from `cur`: returns the next record index or 0. */

/* The step's key pointer (st->off indexes the path's byte arena); the
 * traversal helpers carry the owner path so the step stays compact. */
typedef struct {
    const yeptris_json_tape* t;
    const yep_path* path;
    int oom;
} tape_ctx;

static size_t tape_seq_nth(const yeptris_json_tape* t, size_t seq_rec, int64_t idx) {
    plan_trec sr = tape_rec(t, seq_rec);
    if (sr.k != YEP_T_SEQ_OPEN) {
        return 0;
    }
    size_t n = 0;
    size_t i = seq_rec + 1;
    while (i < sr.off) {
        plan_trec er = tape_rec(t, i);
        i = tape_rec_next(i, er);
        n++;
    }
    int64_t r = path_index_resolve(idx, n);
    if (r < 0) {
        return 0;
    }
    size_t at = seq_rec + 1;
    for (int64_t k = 0; k < r; k++) {
        plan_trec er = tape_rec(t, at);
        at = tape_rec_next(at, er);
    }
    return at;
}

/* Applies steps [0, n) from `cur` (tape). Returns 0 on a missing step. */
static size_t tape_apply_steps(tape_ctx* c, size_t cur, const yep_step* steps, size_t n) {
    const yeptris_json_tape* t = c->t;
    for (size_t i = 0; i < n && cur != 0; i++) {
        const yep_step* st = &steps[i];
        if (st->kind == YEP_STEP_KEY) {
            plan_trec mr = tape_rec(t, cur);
            if (mr.k != YEP_T_MAP_OPEN) {
                return 0;
            }
            const char* src = (const char*)t->_src;
            const char* key = c->path->bytes + st->off;
            size_t p = cur + 1;
            size_t found = 0;
            while (p + 1 < mr.off) {
                plan_trec kr = tape_rec(t, p);
                plan_trec vr = tape_rec(t, p + 1);
                if (kr.k == YEP_T_STR) {
                    int eq = tape_key_eq(src, kr.off, kr.len, key, st->len);
                    if (eq < 0) {
                        c->oom = 1;
                        return 0;
                    }
                    if (eq) {
                        found = p + 1;
                        break;
                    }
                }
                p = tape_rec_next(p + 1, vr);
            }
            cur = found;
        } else if (st->kind == YEP_STEP_INDEX) {
            cur = tape_seq_nth(t, cur, st->index);
        } else {
            return 0; /* ITER is handled by the list collectors */
        }
    }
    return cur;
}

/* Whether a tape record can fill a scalar column of kind pc->kind. */
static int tape_rec_usable(const yeptris_json_tape* t, const yep_plan_col* pc, size_t rec,
                           plan_trec r) {
    const char* src = (const char*)t->_src;
    switch (r.k) {
    case YEP_T_NULL:
        return 0;
    case YEP_T_TRUE:
    case YEP_T_FALSE:
        return pc->kind == YEP_PLAN_BOOL || pc->kind == YEP_PLAN_STR;
    case YEP_T_STR:
        return pc->kind == YEP_PLAN_STR || pc->kind == YEP_PLAN_BYTES;
    case YEP_T_INT:
    case YEP_T_FLOAT:
    case YEP_T_NUM: {
        if (pc->kind != YEP_PLAN_INT && pc->kind != YEP_PLAN_FLOAT && pc->kind != YEP_PLAN_STR) {
            return 0;
        }
        size_t j = 0;
        int shape = 0;
        int64_t iv = 0;
        double dv = 0;
        if (!yep_json_number_scan(src + r.off, r.len, &j, &shape, &iv, &dv) || j != r.len) {
            return 0;
        }
        if (pc->kind == YEP_PLAN_INT) {
            return shape == 0;
        }
        return 1;
    }
    default:
        return 0;
    }
}

/* Writes one tape scalar record into the column's lane at entry. */
static int tape_store_scalar(const yeptris_json_tape* t, const yep_plan_col* pc,
                             yep_result_col* col, size_t entry, size_t rec, plan_trec r) {
    const char* src = (const char*)t->_src;
    switch (r.k) {
    case YEP_T_TRUE:
    case YEP_T_FALSE:
        if (pc->kind == YEP_PLAN_BOOL) {
            col->ints[entry] = r.k == YEP_T_TRUE ? 1 : 0;
            return 1;
        }
        if (pc->kind == YEP_PLAN_STR) {
            col->offs[entry] = r.off;
            col->lens[entry] = r.len;
            return 1;
        }
        return 0;
    case YEP_T_STR:
        if (pc->kind == YEP_PLAN_STR) {
            col->offs[entry] = r.off;
            col->lens[entry] = r.len;
            return 1;
        }
        if (pc->kind == YEP_PLAN_BYTES) {
            const char* p = src + r.off;
            if (memchr(p, '\\', r.len) == NULL) {
                return col_bytes_put(col, entry, p, r.len);
            }
            char inl[128];
            char* heap = NULL;
            char* dst = inl;
            if (r.len > sizeof(inl)) {
                dst = (char*)malloc(r.len);
                if (dst == NULL) {
                    return 0;
                }
                heap = dst;
            }
            uint32_t n = yep_finish_double_into(src, r.off, r.off + r.len, dst, r.len);
            int ok = col_bytes_put(col, entry, dst, n);
            free(heap);
            return ok;
        }
        return 0;
    case YEP_T_INT:
    case YEP_T_FLOAT:
    case YEP_T_NUM: {
        size_t j = 0;
        int shape = 0;
        int64_t iv = 0;
        double dv = 0;
        if (!yep_json_number_scan(src + r.off, r.len, &j, &shape, &iv, &dv) || j != r.len) {
            return 0;
        }
        if (pc->kind == YEP_PLAN_INT && shape == 0) {
            col->ints[entry] = iv;
            return 1;
        }
        if (pc->kind == YEP_PLAN_FLOAT) {
            col->floats[entry] = shape == 0 ? (double)iv : dv;
            return 1;
        }
        if (pc->kind == YEP_PLAN_STR) {
            col->offs[entry] = r.off;
            col->lens[entry] = r.len;
            return 1;
        }
        return 0;
    }
    default:
        (void)rec;
        return 0;
    }
}

/* Counts (col == NULL) or appends (col != NULL) the scalars reachable
 * by `steps` from a tape record. Returns the number matched. */
static size_t tape_collect(tape_ctx* c, const yep_plan_col* pc, yep_result_col* col, size_t cur,
                           const yep_step* steps, size_t n) {
    const yeptris_json_tape* t = c->t;
    if (cur == 0) {
        return 0;
    }
    if (n == 0) {
        plan_trec r = tape_rec(t, cur);
        if (col == NULL) {
            return tape_rec_usable(t, pc, cur, r) ? 1 : 0;
        }
        if (r.k == YEP_T_NULL) {
            return 0;
        }
        if (col->fill_pos >= col->entries) {
            return 0;
        }
        if (!tape_rec_usable(t, pc, cur, r)) {
            return 0;
        }
        size_t entry = col->fill_pos;
        if (!tape_store_scalar(t, pc, col, entry, cur, r)) {
            return 0;
        }
        col->fill_pos++;
        return 1;
    }
    const yep_step* st = &steps[0];
    if (st->kind == YEP_STEP_ITER) {
        plan_trec sr = tape_rec(t, cur);
        if (sr.k != YEP_T_SEQ_OPEN) {
            return 0;
        }
        size_t total = 0;
        size_t i = cur + 1;
        while (i < sr.off) {
            plan_trec er = tape_rec(t, i);
            total += tape_collect(c, pc, col, i, steps + 1, n - 1);
            i = tape_rec_next(i, er);
        }
        return total;
    }
    size_t next;
    if (st->kind == YEP_STEP_KEY) {
        plan_trec mr = tape_rec(t, cur);
        if (mr.k != YEP_T_MAP_OPEN) {
            return 0;
        }
        const char* src = (const char*)t->_src;
        const char* key = c->path->bytes + st->off;
        size_t p = cur + 1;
        next = 0;
        while (p + 1 < mr.off) {
            plan_trec kr = tape_rec(t, p);
            plan_trec vr = tape_rec(t, p + 1);
            if (kr.k == YEP_T_STR) {
                int eq = tape_key_eq(src, kr.off, kr.len, key, st->len);
                if (eq < 0) {
                    c->oom = 1;
                    return 0;
                }
                if (eq) {
                    next = p + 1;
                    break;
                }
            }
            p = tape_rec_next(p + 1, vr);
        }
    } else if (st->kind == YEP_STEP_INDEX) {
        next = tape_seq_nth(t, cur, st->index);
    } else {
        next = 0;
    }
    return tape_collect(c, pc, col, next, steps + 1, n - 1);
}

/* The row iterator over the rows container. */
typedef struct {
    const yeptris_json_tape* t;
    size_t container;
    size_t close;
    uint8_t container_kind;
    int record_mode;
    size_t pos;
    int done;
} tape_rows;

static void tape_rows_init(tape_rows* it, const yeptris_json_tape* t, size_t container,
                           int record_mode) {
    memset(it, 0, sizeof(*it));
    it->t = t;
    it->container = container;
    it->close = t->offs[container];
    it->container_kind = t->kinds[container];
    it->record_mode = record_mode;
    it->pos = container + 1;
    it->done = record_mode ? 0 : 0;
}

/* Returns the next row's MAP_OPEN record index, or 0 at end. */
static size_t tape_rows_next(tape_rows* it) {
    const yeptris_json_tape* t = it->t;
    if (it->done) {
        return 0;
    }
    if (it->record_mode) {
        it->done = 1;
        return it->container;
    }
    if (it->container_kind == YEP_T_SEQ_OPEN) {
        while (it->pos < it->close) {
            plan_trec r = tape_rec(t, it->pos);
            size_t at = it->pos;
            it->pos = tape_rec_next(it->pos, r);
            if (r.k == YEP_T_MAP_OPEN) {
                return at;
            }
        }
        it->done = 1;
        return 0;
    }
    /* mapping container: pairs (key, value); mapping values are rows */
    while (it->pos + 1 < it->close) {
        /* key */
        it->pos++;
        if (it->pos >= it->close) {
            break;
        }
        plan_trec vr = tape_rec(t, it->pos);
        size_t at = it->pos;
        it->pos = tape_rec_next(it->pos, vr);
        if (vr.k == YEP_T_MAP_OPEN) {
            return at;
        }
    }
    it->done = 1;
    return 0;
}

/* The tape walk body. */
YEPTRIS_API yeptris_plan_result*
yeptris_tape_plan_walk(const yeptris_json_tape* tape, const yeptris_plan* plan, YeptrisStatus* st) {
    /* item 07: the lenient tape's columns are lazy — materialize (a
     * cache write through a const view; idempotent). The columns are the
     * tape's lazy auxiliary block, carved on first touch, so the call
     * can fail there: the contract's failure arm is honored before
     * anything reads the columns (dom.c:1566's law) — a failed column
     * carve reads MEMORY here, never a NULL kinds walk. */
    if (yeptris_tape_columns((yeptris_json_tape*)tape) != 0) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    if (tape == NULL || plan == NULL || tape->count < 2) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    size_t rows_open = find_rows_open(tape, plan);
    if (rows_open == 0) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_PARSE; /* document shape disagreement */
        }
        return NULL;
    }
    uint8_t rows_kind = tape->kinds[rows_open];
    if (rows_kind != YEP_T_SEQ_OPEN && rows_kind != YEP_T_MAP_OPEN) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_PARSE;
        }
        return NULL;
    }
    size_t rows_close = tape->offs[rows_open];

    /* the map container's single-record form: one of its OWN keys
     * names a column's first key step (the scalar-map leaf shape) */
    int record_mode = 0;
    if (rows_kind == YEP_T_MAP_OPEN) {
        const char* src = (const char*)tape->_src;
        size_t p = rows_open + 1;
        while (p + 1 < rows_close && !record_mode) {
            plan_trec kr = tape_rec(tape, p);
            plan_trec vr = tape_rec(tape, p + 1);
            if (kr.k == YEP_T_STR) {
                for (size_t c = 0; c < plan->ncols && !record_mode; c++) {
                    uint32_t kl = 0;
                    const char* key = col_first_key(&plan->cols[c], &kl);
                    if (key == NULL) {
                        continue;
                    }
                    int eq = tape_key_eq(src, kr.off, kr.len, key, kl);
                    if (eq > 0) {
                        record_mode = 1;
                    } else if (eq < 0) {
                        if (st != NULL) {
                            *st = YEPTRIS_ERROR_MEMORY;
                        }
                        return NULL;
                    }
                }
            }
            p = tape_rec_next(p + 1, vr);
        }
    }

    /* pass one: count rows (the row iterator skips non-mapping values) */
    tape_rows it;
    tape_rows_init(&it, tape, rows_open, record_mode);
    size_t rows = 0;
    while (tape_rows_next(&it) != 0) {
        rows++;
    }

    /* list columns: count the flat entries per column (no allocation
     * for scalar columns or the fields the plan does not name) */
    size_t* entries = NULL;
    if (plan->ncols != 0 && rows != 0) {
        int any_list = 0;
        for (size_t c = 0; c < plan->ncols; c++) {
            if (plan->cols[c].list) {
                any_list = 1;
            }
        }
        if (any_list) {
            entries = (size_t*)calloc(plan->ncols, sizeof(size_t));
            if (entries == NULL) {
                if (st != NULL) {
                    *st = YEPTRIS_ERROR_MEMORY;
                }
                return NULL;
            }
            for (size_t c = 0; c < plan->ncols; c++) {
                if (!plan->cols[c].list) {
                    entries[c] = rows;
                    continue;
                }
                const yep_plan_col* pc = &plan->cols[c];
                tape_ctx ctx = {tape, &pc->path, 0};
                tape_rows cit;
                tape_rows_init(&cit, tape, rows_open, record_mode);
                size_t row_rec;
                while ((row_rec = tape_rows_next(&cit)) != 0) {
                    size_t pre =
                        tape_apply_steps(&ctx, row_rec, pc->path.steps, pc->path.first_iter);
                    if (pre != 0 && tape->kinds[pre] == YEP_T_SEQ_OPEN) {
                        size_t i = pre + 1;
                        size_t close = tape->offs[pre];
                        while (i < close) {
                            plan_trec er = tape_rec(tape, i);
                            entries[c] += tape_collect(&ctx, pc, NULL, i,
                                                       pc->path.steps + pc->path.first_iter + 1,
                                                       pc->path.n - pc->path.first_iter - 1);
                            i = tape_rec_next(i, er);
                        }
                    }
                }
                if (ctx.oom) {
                    free(entries);
                    if (st != NULL) {
                        *st = YEPTRIS_ERROR_MEMORY;
                    }
                    return NULL;
                }
            }
        }
    }

    yeptris_plan_result* r = plan_result_carve(plan, rows, entries, 0, st);
    free(entries);
    if (r == NULL) {
        return NULL;
    }
    r->src = (const char*)tape->_src;

    /* pass two: fill. Each row map is evaluated per column against its
     * compiled path; unplanned fields are never touched or allocated. */
    int oom = 0;
    tape_rows fit;
    tape_rows_init(&fit, tape, rows_open, record_mode);
    size_t row_rec;
    size_t row = 0;
    while ((row_rec = tape_rows_next(&fit)) != 0 && row < rows) {
        for (size_t c = 0; c < plan->ncols; c++) {
            const yep_plan_col* pc = &plan->cols[c];
            yep_result_col* col = &r->cols[c];
            tape_ctx ctx = {tape, &pc->path, 0};
            if (!pc->list) {
                size_t rec = tape_apply_steps(&ctx, row_rec, pc->path.steps, pc->path.n);
                if (ctx.oom) {
                    oom = 1;
                    break;
                }
                int present = 0;
                if (rec != 0 && tape->kinds[rec] != YEP_T_NULL) {
                    plan_trec tr = tape_rec(tape, rec);
                    if (tape_rec_usable(tape, pc, rec, tr)) {
                        if (tape_store_scalar(tape, pc, col, row, rec, tr)) {
                            col->nulls[row] = 0;
                            present = 1;
                        }
                    } else {
                        present = -1; /* mistyped: default does not apply */
                    }
                }
                if (!present && present != -1 && pc->has_default) {
                    if (col_apply_default(pc, col, row)) {
                        col->nulls[row] = 0;
                    }
                }
            } else {
                size_t pre = tape_apply_steps(&ctx, row_rec, pc->path.steps, pc->path.first_iter);
                if (ctx.oom) {
                    oom = 1;
                    break;
                }
                size_t start = col->fill_pos;
                col->seq_offs[row] = (uint32_t)start;
                if (pre != 0 && tape->kinds[pre] == YEP_T_SEQ_OPEN) {
                    col->nulls[row] = 0;
                    size_t i = pre + 1;
                    size_t close = tape->offs[pre];
                    while (i < close) {
                        plan_trec er = tape_rec(tape, i);
                        tape_collect(&ctx, pc, col, i, pc->path.steps + pc->path.first_iter + 1,
                                     pc->path.n - pc->path.first_iter - 1);
                        i = tape_rec_next(i, er);
                    }
                    if (ctx.oom) {
                        oom = 1;
                        break;
                    }
                }
                col->seq_lens[row] = (uint32_t)(col->fill_pos - start);
            }
        }
        if (oom) {
            break;
        }
        row++;
    }
    if (oom) {
        yeptris_plan_result_free(r);
        if (st != NULL) {
            *st = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }
    plan_result_finish_bytes(r);
    return r;
}

/* ---- the DOM leg ------------------------------------------------------- */

/* Follows alias chains to their target (bounded: a cycle fails). */
static const yep_dnode* dom_alias_final(const yep_dom* d, const yep_dnode* n) {
    for (int hops = 0; n != NULL && n->kind == YEP_DOM_ALIAS; hops++) {
        if (hops >= 64 || n->target == UINT32_MAX) {
            return NULL;
        }
        n = yep_dom_node(d, n->target);
    }
    return n;
}

/* The rows container: the root (no path), or the node reached by
 * walking the compiled root path. NULL when the shape disagrees. */
static const yep_dnode* dom_find_rows(const yep_dom* d, const yep_dnode* root,
                                      const yeptris_plan* plan) {
    const yep_dnode* cur = dom_alias_final(d, root);
    if (plan->path.n == 0) {
        return (cur != NULL && cur->kind == YEP_DOM_SEQUENCE) ? cur : NULL;
    }
    for (size_t s = 0; s < plan->path.n; s++) {
        const yep_step* st = &plan->path.steps[s];
        if (cur == NULL) {
            return NULL;
        }
        if (st->kind == YEP_STEP_ITER) {
            return cur->kind == YEP_DOM_SEQUENCE ? cur : NULL;
        }
        if (st->kind == YEP_STEP_INDEX) {
            if (cur->kind != YEP_DOM_SEQUENCE) {
                return NULL;
            }
            size_t n = 0;
            for (uint32_t cn = cur->first_child; cn != UINT32_MAX;) {
                const yep_dnode* ch = yep_dom_node(d, cn);
                if (ch == NULL) {
                    break;
                }
                n++;
                cn = ch->next_sibling;
            }
            int64_t idx = path_index_resolve(st->index, n);
            if (idx < 0) {
                return NULL;
            }
            uint32_t cn = cur->first_child;
            for (int64_t k = 0; k < idx && cn != UINT32_MAX; k++) {
                const yep_dnode* ch = yep_dom_node(d, cn);
                cn = ch == NULL ? UINT32_MAX : ch->next_sibling;
            }
            if (cn == UINT32_MAX) {
                return NULL;
            }
            cur = dom_alias_final(d, yep_dom_node(d, cn));
            continue;
        }
        if (cur->kind != YEP_DOM_MAPPING) {
            return NULL;
        }
        const char* seg = plan->path.bytes + st->off;
        const yep_dnode* hit = NULL;
        uint32_t cn = cur->first_child;
        while (cn != UINT32_MAX) {
            const yep_dnode* k = yep_dom_node(d, cn);
            const yep_dnode* v = yep_dom_node(d, k->next_sibling);
            yep_view kv = sv_view(d, k->value);
            if (k->kind == YEP_DOM_SCALAR && kv.len == st->len && memcmp(kv.p, seg, st->len) == 0) {
                hit = dom_alias_final(d, v);
                break;
            }
            cn = v->next_sibling;
        }
        if (hit == NULL) {
            return NULL;
        }
        cur = hit;
    }
    if (cur == NULL || (cur->kind != YEP_DOM_SEQUENCE && cur->kind != YEP_DOM_MAPPING)) {
        return NULL;
    }
    return cur;
}

/* One row iteration: a SEQUENCE container yields its mapping
 * children, a MAPPING container its mapping values. Returns the
 * next cursor (UINT32_MAX at the end); *out is the row (NULL when
 * the child is not a mapping — callers skip it). */
static uint32_t dom_rows_next(const yep_dom* d, const yep_dnode* container, uint32_t cur,
                              const yep_dnode** out) {
    *out = NULL;
    if (cur == UINT32_MAX) {
        return UINT32_MAX;
    }
    if (container->kind == YEP_DOM_SEQUENCE) {
        const yep_dnode* self = yep_dom_node(d, cur);
        const yep_dnode* child = dom_alias_final(d, self);
        uint32_t next = self->next_sibling;
        if (child != NULL && child->kind == YEP_DOM_MAPPING) {
            *out = child;
        }
        return next;
    }
    /* mapping: pairs (key, value) — yield values */
    const yep_dnode* k = yep_dom_node(d, cur);
    const yep_dnode* v = yep_dom_node(d, k->next_sibling);
    const yep_dnode* val = dom_alias_final(d, v);
    if (val != NULL && val->kind == YEP_DOM_MAPPING) {
        *out = val;
    }
    return v->next_sibling;
}

/* The single-record form (yeptris-ruby#430): a MAPPING container one
 * of whose OWN keys names a column's first key step IS the record. */
static const yep_dnode* dom_single_record(const yep_dom* d, const yep_dnode* container,
                                          const yeptris_plan* plan) {
    if (container->kind != YEP_DOM_MAPPING) {
        return NULL;
    }
    for (uint32_t cn = container->first_child; cn != UINT32_MAX;) {
        const yep_dnode* k = yep_dom_node(d, cn);
        const yep_dnode* v = yep_dom_node(d, k->next_sibling);
        yep_view kv = sv_view(d, k->value);
        if (k->kind == YEP_DOM_SCALAR) {
            for (size_t c = 0; c < plan->ncols; c++) {
                uint32_t kl = 0;
                const char* key = col_first_key(&plan->cols[c], &kl);
                if (key != NULL && kv.len == kl && memcmp(kv.p, key, kl) == 0) {
                    return container;
                }
            }
        }
        cn = v->next_sibling;
    }
    return NULL;
}

/* One DOM key step: the value node of member key, or NULL. */
static const yep_dnode* dom_step_key(const yep_dom* d, const yep_dnode* cur, const char* key,
                                     uint32_t klen) {
    if (cur == NULL || cur->kind != YEP_DOM_MAPPING) {
        return NULL;
    }
    for (uint32_t cn = cur->first_child; cn != UINT32_MAX;) {
        const yep_dnode* k = yep_dom_node(d, cn);
        const yep_dnode* v = yep_dom_node(d, k->next_sibling);
        yep_view kv = sv_view(d, k->value);
        if (k->kind == YEP_DOM_SCALAR && kv.len == klen &&
            (klen == 0 || memcmp(kv.p, key, klen) == 0)) {
            return dom_alias_final(d, v);
        }
        cn = v->next_sibling;
    }
    return NULL;
}

static const yep_dnode* dom_step_index(const yep_dom* d, const yep_dnode* cur, int64_t idx) {
    if (cur == NULL || cur->kind != YEP_DOM_SEQUENCE) {
        return NULL;
    }
    size_t n = 0;
    for (uint32_t cn = cur->first_child; cn != UINT32_MAX;) {
        const yep_dnode* ch = yep_dom_node(d, cn);
        if (ch == NULL) {
            break;
        }
        n++;
        cn = ch->next_sibling;
    }
    int64_t r = path_index_resolve(idx, n);
    if (r < 0) {
        return NULL;
    }
    uint32_t cn = cur->first_child;
    for (int64_t k = 0; k < r && cn != UINT32_MAX; k++) {
        const yep_dnode* ch = yep_dom_node(d, cn);
        cn = ch == NULL ? UINT32_MAX : ch->next_sibling;
    }
    if (cn == UINT32_MAX) {
        return NULL;
    }
    return dom_alias_final(d, yep_dom_node(d, cn));
}

static const yep_dnode* dom_apply_steps(const yep_dom* d, const yep_dnode* node,
                                        const yep_path* path, size_t n) {
    const yep_dnode* cur = dom_alias_final(d, node);
    for (size_t i = 0; i < n && cur != NULL; i++) {
        const yep_step* st = &path->steps[i];
        if (st->kind == YEP_STEP_KEY) {
            cur = dom_step_key(d, cur, path->bytes + st->off, st->len);
        } else if (st->kind == YEP_STEP_INDEX) {
            cur = dom_step_index(d, cur, st->index);
        } else {
            return NULL;
        }
    }
    return cur;
}

/* Whether a DOM node can fill a scalar column of kind pc->kind. */
static int dom_node_usable(const yep_dom* d, const yep_plan_col* pc, const yep_dnode* val) {
    if (val == NULL || val->kind != YEP_DOM_SCALAR || val->tag_id == YEPTRIS_TAG_NULL) {
        return 0;
    }
    yep_view sv = sv_view(d, val->value);
    switch (pc->kind) {
    case YEP_PLAN_STR:
        return 1;
    case YEP_PLAN_INT: {
        int64_t iv;
        return val->tag_id == YEPTRIS_TAG_INT && yep_num_i64(sv.p, sv.len, &iv) == 0;
    }
    case YEP_PLAN_FLOAT: {
        double dv;
        if (val->tag_id == YEPTRIS_TAG_FLOAT) {
            return yep_num_f64(sv.p, sv.len, &dv) == 0;
        }
        if (val->tag_id == YEPTRIS_TAG_INT) {
            int64_t iv;
            return yep_num_i64(sv.p, sv.len, &iv) == 0;
        }
        return 0;
    }
    case YEP_PLAN_BOOL:
        return val->tag_id == YEPTRIS_TAG_BOOL;
    case YEP_PLAN_BYTES:
        return val->tag_id == YEPTRIS_TAG_STR || val->tag_id == YEPTRIS_TAG_BINARY;
    default:
        return 0;
    }
}

/* Writes one DOM scalar node into the column's lane at entry. */
static int dom_store_scalar(const yep_dom* d, const yep_plan_col* pc, yep_result_col* col,
                            size_t entry, int dom_views, const yep_dnode* val) {
    yep_view sv = sv_view(d, val->value);
    switch (pc->kind) {
    case YEP_PLAN_STR:
        if (dom_views) {
            col->views[entry].p = sv.p;
            col->views[entry].len = sv.len;
        } else {
            return 0;
        }
        return 1;
    case YEP_PLAN_INT: {
        int64_t iv;
        if (val->tag_id == YEPTRIS_TAG_INT && yep_num_i64(sv.p, sv.len, &iv) == 0) {
            col->ints[entry] = iv;
            return 1;
        }
        return 0;
    }
    case YEP_PLAN_FLOAT: {
        double dv;
        if (val->tag_id == YEPTRIS_TAG_FLOAT && yep_num_f64(sv.p, sv.len, &dv) == 0) {
            col->floats[entry] = dv;
            return 1;
        }
        if (val->tag_id == YEPTRIS_TAG_INT) {
            int64_t iv;
            if (yep_num_i64(sv.p, sv.len, &iv) == 0) {
                col->floats[entry] = (double)iv;
                return 1;
            }
        }
        return 0;
    }
    case YEP_PLAN_BOOL:
        if (val->tag_id == YEPTRIS_TAG_BOOL) {
            col->ints[entry] = yep_num_bool(sv.p, sv.len);
            return 1;
        }
        return 0;
    case YEP_PLAN_BYTES:
        if (val->tag_id == YEPTRIS_TAG_BINARY) {
            unsigned char* raw = NULL;
            size_t raw_len = 0;
            if (b64_decode(sv.p, sv.len, &raw, &raw_len) != 1) {
                return 0;
            }
            int ok = col_bytes_put(col, entry, (const char*)raw, raw_len);
            free(raw);
            return ok;
        }
        if (val->tag_id == YEPTRIS_TAG_STR) {
            return col_bytes_put(col, entry, sv.p, sv.len);
        }
        return 0;
    default:
        return 0;
    }
}

/* Counts (col == NULL) or appends (col != NULL) the scalars reachable
 * by `steps` from a DOM node. Returns the number matched. */
static size_t dom_collect(const yep_dom* d, const yep_plan_col* pc, yep_result_col* col,
                          int dom_views, const yep_dnode* node, const yep_step* steps, size_t n) {
    const yep_dnode* cur = dom_alias_final(d, node);
    if (cur == NULL) {
        return 0;
    }
    if (n == 0) {
        if (col == NULL) {
            return dom_node_usable(d, pc, cur) ? 1 : 0;
        }
        if (cur->kind != YEP_DOM_SCALAR || cur->tag_id == YEPTRIS_TAG_NULL) {
            return 0;
        }
        if (col->fill_pos >= col->entries) {
            return 0;
        }
        if (!dom_node_usable(d, pc, cur)) {
            return 0;
        }
        size_t entry = col->fill_pos;
        if (!dom_store_scalar(d, pc, col, entry, dom_views, cur)) {
            return 0;
        }
        col->fill_pos++;
        return 1;
    }
    const yep_step* st = &steps[0];
    if (st->kind == YEP_STEP_ITER) {
        if (cur->kind != YEP_DOM_SEQUENCE) {
            return 0;
        }
        size_t total = 0;
        for (uint32_t cn = cur->first_child; cn != UINT32_MAX;) {
            const yep_dnode* ch = yep_dom_node(d, cn);
            if (ch == NULL) {
                break;
            }
            total += dom_collect(d, pc, col, dom_views, ch, steps + 1, n - 1);
            cn = ch->next_sibling;
        }
        return total;
    }
    const yep_dnode* child;
    if (st->kind == YEP_STEP_KEY) {
        child = dom_step_key(d, cur, pc->path.bytes + st->off, st->len);
    } else if (st->kind == YEP_STEP_INDEX) {
        child = dom_step_index(d, cur, st->index);
    } else {
        child = NULL;
    }
    if (child == NULL) {
        return 0;
    }
    return dom_collect(d, pc, col, dom_views, child, steps + 1, n - 1);
}

YEPTRIS_API yeptris_plan_result*
yeptris_document_plan_walk(YeptrisDocument doc, const yeptris_plan* plan, YeptrisStatus* st) {
    if (st != NULL) {
        *st = YEPTRIS_OK;
    }
    const yep_dom* dd = doc == NULL ? NULL : yep_doc_dom((yeptris_document*)doc);
    if (doc == NULL || plan == NULL || dd == NULL || dd->dcount == 0) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_ARG;
        }
        return NULL;
    }
    const yep_dnode* root = yep_dom_node(dd, dd->docs[0]);
    const yep_dnode* container = dom_find_rows(dd, root, plan);
    if (container == NULL) {
        if (st != NULL) {
            *st = YEPTRIS_ERROR_PARSE; /* document shape disagreement */
        }
        return NULL;
    }

    /* the single-record form wins over the mapping-values form */
    const yep_dnode* single = dom_single_record(dd, container, plan);
    size_t rows = 0;
    if (single != NULL) {
        rows = 1;
    } else {
        for (uint32_t cur = container->first_child; cur != UINT32_MAX;) {
            const yep_dnode* row;
            cur = dom_rows_next(dd, container, cur, &row);
            if (row != NULL) {
                rows++;
            }
        }
    }

    /* list columns: count the flat entries per column */
    size_t* entries = NULL;
    if (plan->ncols != 0 && rows != 0) {
        int any_list = 0;
        for (size_t c = 0; c < plan->ncols; c++) {
            if (plan->cols[c].list) {
                any_list = 1;
            }
        }
        if (any_list) {
            entries = (size_t*)calloc(plan->ncols, sizeof(size_t));
            if (entries == NULL) {
                if (st != NULL) {
                    *st = YEPTRIS_ERROR_MEMORY;
                }
                return NULL;
            }
            for (size_t c = 0; c < plan->ncols; c++) {
                if (!plan->cols[c].list) {
                    entries[c] = rows;
                    continue;
                }
                const yep_plan_col* pc = &plan->cols[c];
                if (single != NULL) {
                    const yep_dnode* pre =
                        dom_apply_steps(dd, single, &pc->path, pc->path.first_iter);
                    if (pre != NULL && pre->kind == YEP_DOM_SEQUENCE) {
                        for (uint32_t cn = pre->first_child; cn != UINT32_MAX;) {
                            const yep_dnode* ch = yep_dom_node(dd, cn);
                            if (ch == NULL) {
                                break;
                            }
                            entries[c] += dom_collect(dd, pc, NULL, 1, ch,
                                                      pc->path.steps + pc->path.first_iter + 1,
                                                      pc->path.n - pc->path.first_iter - 1);
                            cn = ch->next_sibling;
                        }
                    }
                    continue;
                }
                for (uint32_t cur = container->first_child; cur != UINT32_MAX;) {
                    const yep_dnode* row;
                    cur = dom_rows_next(dd, container, cur, &row);
                    if (row == NULL) {
                        continue;
                    }
                    const yep_dnode* pre = dom_apply_steps(dd, row, &pc->path, pc->path.first_iter);
                    if (pre == NULL || pre->kind != YEP_DOM_SEQUENCE) {
                        continue;
                    }
                    for (uint32_t cn = pre->first_child; cn != UINT32_MAX;) {
                        const yep_dnode* ch = yep_dom_node(dd, cn);
                        if (ch == NULL) {
                            break;
                        }
                        entries[c] += dom_collect(dd, pc, NULL, 1, ch,
                                                  pc->path.steps + pc->path.first_iter + 1,
                                                  pc->path.n - pc->path.first_iter - 1);
                        cn = ch->next_sibling;
                    }
                }
            }
        }
    }

    yeptris_plan_result* r = plan_result_carve(plan, rows, entries, 1, st);
    free(entries);
    if (r == NULL) {
        return NULL;
    }

    /* fill: one call per column per row (single record or iterator) */
    size_t row_i = 0;
    uint32_t cur = container->first_child;
    while (row_i < rows) {
        const yep_dnode* row;
        if (single != NULL) {
            row = single;
        } else {
            cur = dom_rows_next(dd, container, cur, &row);
            if (row == NULL) {
                if (cur == UINT32_MAX) {
                    break;
                }
                continue;
            }
        }
        for (size_t c = 0; c < plan->ncols; c++) {
            const yep_plan_col* pc = &plan->cols[c];
            yep_result_col* col = &r->cols[c];
            if (!pc->list) {
                const yep_dnode* val = dom_apply_steps(dd, row, &pc->path, pc->path.n);
                int present = 0;
                if (val != NULL && val->kind == YEP_DOM_SCALAR && val->tag_id != YEPTRIS_TAG_NULL) {
                    if (dom_node_usable(dd, pc, val)) {
                        if (dom_store_scalar(dd, pc, col, row_i, 1, val)) {
                            col->nulls[row_i] = 0;
                            present = 1;
                        }
                    } else {
                        present = -1;
                    }
                }
                if (!present && present != -1 && pc->has_default) {
                    if (col_apply_default(pc, col, row_i)) {
                        col->nulls[row_i] = 0;
                    }
                }
            } else {
                const yep_dnode* pre = dom_apply_steps(dd, row, &pc->path, pc->path.first_iter);
                size_t start = col->fill_pos;
                col->seq_offs[row_i] = (uint32_t)start;
                if (pre != NULL && pre->kind == YEP_DOM_SEQUENCE) {
                    col->nulls[row_i] = 0;
                    for (uint32_t cn = pre->first_child; cn != UINT32_MAX;) {
                        const yep_dnode* ch = yep_dom_node(dd, cn);
                        if (ch == NULL) {
                            break;
                        }
                        dom_collect(dd, pc, col, 1, ch, pc->path.steps + pc->path.first_iter + 1,
                                    pc->path.n - pc->path.first_iter - 1);
                        cn = ch->next_sibling;
                    }
                }
                col->seq_lens[row_i] = (uint32_t)(col->fill_pos - start);
            }
        }
        row_i++;
        if (single != NULL) {
            continue;
        }
        if (cur == UINT32_MAX) {
            break;
        }
    }
    plan_result_finish_bytes(r);
    return r;
}

YEPTRIS_API void yeptris_plan_result_free(yeptris_plan_result* r) {
    if (r == NULL) {
        return;
    }
    for (size_t c = 0; c < r->ncols; c++) {
        free(r->cols[c].bdata);
    }
    free(r->block);
    free(r);
}

YEPTRIS_API size_t yeptris_plan_result_rows(const yeptris_plan_result* r) {
    return r == NULL ? 0 : r->rows;
}

YEPTRIS_API int yeptris_plan_result_kind(const yeptris_plan_result* r, size_t col) {
    if (r == NULL || col >= r->ncols) {
        return -1;
    }
    return r->cols[col].kind;
}

#define YEP_RESULT_ARR(name, type)                                                                 \
    YEPTRIS_API const type* yeptris_plan_result_##name(const yeptris_plan_result* r, size_t col) { \
        if (r == NULL || col >= r->ncols) {                                                        \
            return NULL;                                                                           \
        }                                                                                          \
        return r->cols[col].name;                                                                  \
    }

YEP_RESULT_ARR(ints, int64_t)
YEP_RESULT_ARR(floats, double)
YEP_RESULT_ARR(nulls, uint8_t)

YEPTRIS_API const uint32_t* yeptris_plan_result_str_offs(const yeptris_plan_result* r, size_t col) {
    if (r == NULL || col >= r->ncols) {
        return NULL;
    }
    return r->cols[col].offs;
}

YEPTRIS_API const yeptris_plan_str* yeptris_plan_result_strs(const yeptris_plan_result* r,
                                                             size_t col) {
    if (r == NULL || col >= r->ncols) {
        return NULL;
    }
    return r->cols[col].views;
}

YEPTRIS_API const uint32_t* yeptris_plan_result_str_lens(const yeptris_plan_result* r, size_t col) {
    if (r == NULL || col >= r->ncols) {
        return NULL;
    }
    return r->cols[col].lens;
}

YEPTRIS_API YeptrisStatus yeptris_plan_result_str_view(const yeptris_plan_result* r, size_t col,
                                                       size_t entry, YeptrisStringView* out) {
    if (out == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (r == NULL || col >= r->ncols) {
        return YEPTRIS_ERROR_ARG;
    }
    const yep_result_col* c = &r->cols[col];
    if (c->kind != YEP_PLAN_STR || entry >= c->entries) {
        return YEPTRIS_ERROR_ARG;
    }
    if (c->views != NULL) {
        /* the DOM leg: the document's own decoded scalar, borrowed */
        const yeptris_plan_str* v = &c->views[entry];
        out->p = v->len ? v->p : NULL;
        out->len = v->len;
        return YEPTRIS_OK;
    }
    /* the tape leg: offs/lens are the raw JSON string spans (escapes
     * intact) into the tape's source */
    uint32_t off = c->offs[entry];
    uint32_t len = c->lens[entry];
    if (len == 0) {
        return YEPTRIS_OK;
    }
    const char* src = r->src;
    if (src == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    const char* p = src + off;
    if (memchr(p, '\\', len) == NULL) {
        out->p = p; /* zero-copy: the raw span IS the decoded string */
        out->len = len;
        return YEPTRIS_OK;
    }
    char* dst = (char*)malloc(len);
    if (dst == NULL) {
        return YEPTRIS_ERROR_MEMORY;
    }
    uint32_t n = yep_finish_double_into(src, off, off + len, dst, len);
    out->p = dst;
    out->len = n;
    out->owned = 1;
    return YEPTRIS_OK;
}

YEPTRIS_API const uint32_t* yeptris_plan_result_seq_offs(const yeptris_plan_result* r, size_t col) {
    if (r == NULL || col >= r->ncols || !r->cols[col].list) {
        return NULL;
    }
    return r->cols[col].seq_offs;
}

YEPTRIS_API const uint32_t* yeptris_plan_result_seq_lens(const yeptris_plan_result* r, size_t col) {
    if (r == NULL || col >= r->ncols || !r->cols[col].list) {
        return NULL;
    }
    return r->cols[col].seq_lens;
}

YEPTRIS_API const yeptris_plan_str* yeptris_plan_result_bytes(const yeptris_plan_result* r,
                                                              size_t col) {
    if (r == NULL || col >= r->ncols || r->cols[col].kind != YEP_PLAN_BYTES) {
        return NULL;
    }
    return r->cols[col].bviews;
}
