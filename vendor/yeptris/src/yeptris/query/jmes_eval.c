/* jmes_eval.c — the JMESPath evaluator and built-in functions.
 *
 * One dispatch switch over the compiled IR (yq_eval_node) plus the
 * function table. Values come from jmes_value.c; the two source routes
 * only differ in how the root value is produced (tape record 1 or the
 * DOM's first document root). Evaluating an expression is a single
 * depth-first pass over the selected values; projections iterate their
 * base once, filters test each element in order, and no step revisits
 * the source.
 */

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/jmespath.h>

#include "common/error.h"
#include "scan/json.h"

#include "query/jmes.h"
#include "query/query_in.h"

/* ---- the function table (ordered by yq_func id) ------------------------- */

const yq_func_spec yq_functions[] = {
    /* name        id             min  max   arg types          rest */
    {"abs", YQF_ABS, 1, 1, {'n'}, 0},
    {"avg", YQF_AVG, 1, 1, {'N'}, 0},
    {"not_null", YQF_NOT_NULL, 1, 0xFF, {0}, 'a'},
    {"to_array", YQF_TO_ARRAY, 1, 1, {'a'}, 0},
    {"to_string", YQF_TO_STRING, 1, 1, {'a'}, 0},
    {"to_number", YQF_TO_NUMBER, 1, 1, {'a'}, 0},
    {"contains", YQF_CONTAINS, 2, 2, {'A', 'a'}, 0},
    {"length", YQF_LENGTH, 1, 1, {'L'}, 0},
    {"ends_with", YQF_ENDS_WITH, 2, 2, {'s', 's'}, 0},
    {"starts_with", YQF_STARTS_WITH, 2, 2, {'s', 's'}, 0},
    {"reverse", YQF_REVERSE, 1, 1, {'A'}, 0},
    {"ceil", YQF_CEIL, 1, 1, {'n'}, 0},
    {"floor", YQF_FLOOR, 1, 1, {'n'}, 0},
    {"join", YQF_JOIN, 2, 2, {'s', 'S'}, 0},
    {"map", YQF_MAP, 2, 2, {'e', 'r'}, 0},
    {"max", YQF_MAX, 1, 1, {'M'}, 0},
    {"merge", YQF_MERGE, 1, 0xFF, {0}, 'o'},
    {"min", YQF_MIN, 1, 1, {'M'}, 0},
    {"sort", YQF_SORT, 1, 1, {'M'}, 0},
    {"sum", YQF_SUM, 1, 1, {'N'}, 0},
    {"keys", YQF_KEYS, 1, 1, {'o'}, 0},
    {"values", YQF_VALUES, 1, 1, {'o'}, 0},
    {"type", YQF_TYPE, 1, 1, {'a'}, 0},
    {"sort_by", YQF_SORT_BY, 2, 2, {'r', 'e'}, 0},
    {"min_by", YQF_MIN_BY, 2, 2, {'r', 'e'}, 0},
    {"max_by", YQF_MAX_BY, 2, 2, {'r', 'e'}, 0},
};

const size_t yq_function_count = sizeof(yq_functions) / sizeof(yq_functions[0]);

/* ---- argument checks ---------------------------------------------------- */

static const char* yq_kind_name(uint8_t kind) {
    switch (kind) {
    case YQV_NULL:
        return "null";
    case YQV_BOOL:
        return "boolean";
    case YQV_INT:
    case YQV_FLOAT:
        return "number";
    case YQV_STR:
        return "string";
    case YQV_ARRAY:
        return "array";
    case YQV_OBJECT:
        return "object";
    case YQV_EXPREF:
        return "expref";
    default:
        return "unknown";
    }
}

static const char* yq_typecode_name(char t) {
    switch (t) {
    case 'a':
        return "any";
    case 'e':
        return "expression reference";
    case 'n':
        return "number";
    case 's':
        return "string";
    case 'o':
        return "object";
    case 'r':
        return "array";
    case 'L':
        return "string, array, or object";
    case 'A':
        return "array or string";
    case 'N':
        return "array of numbers";
    case 'S':
        return "array of strings";
    case 'M':
        return "array of numbers or array of strings";
    default:
        return "value";
    }
}

static int yq_type_fail(yeptris_jmes_result* r, const char* fname, int argno, uint8_t got_kind,
                        char want) {
    yq_fail(r, YEPTRIS_ERROR_JMESPATH_TYPE,
            "invalid-type: function '%s' argument %d expects %s, got %s", fname, argno,
            yq_typecode_name(want), yq_kind_name(got_kind));
    return 0;
}

static int yq_arg_ok(yeptris_jmes_result* r, uint32_t h, char t, const char* fname, int argno) {
    if (h >= r->nvals) {
        return yq_type_fail(r, fname, argno, YQV_NULL, t);
    }
    yq_val v = r->vals[h];
    switch (t) {
    case 'a':
        return 1;
    case 'e':
        return v.kind == YQV_EXPREF ? 1 : yq_type_fail(r, fname, argno, v.kind, t);
    case 'n':
        return (v.kind == YQV_INT || v.kind == YQV_FLOAT)
                   ? 1
                   : yq_type_fail(r, fname, argno, v.kind, t);
    case 's':
        return v.kind == YQV_STR ? 1 : yq_type_fail(r, fname, argno, v.kind, t);
    case 'o':
        return v.kind == YQV_OBJECT ? 1 : yq_type_fail(r, fname, argno, v.kind, t);
    case 'r':
        return v.kind == YQV_ARRAY ? 1 : yq_type_fail(r, fname, argno, v.kind, t);
    case 'L':
        return (v.kind == YQV_STR || v.kind == YQV_ARRAY || v.kind == YQV_OBJECT)
                   ? 1
                   : yq_type_fail(r, fname, argno, v.kind, t);
    case 'A':
        return (v.kind == YQV_STR || v.kind == YQV_ARRAY)
                   ? 1
                   : yq_type_fail(r, fname, argno, v.kind, t);
    case 'N':
    case 'S':
    case 'M': {
        if (v.kind != YQV_ARRAY) {
            return yq_type_fail(r, fname, argno, v.kind, t);
        }
        uint32_t n = yq_count(r, h);
        if (r->err != YEPTRIS_OK) {
            return 0;
        }
        if (n == 0) {
            return 1;
        }
        int mode = t == 'N' ? 1 : t == 'S' ? 2 : 0; /* 1 number, 2 string */
        yq_iter it;
        if (!yq_iter_init(r, h, 0, &it)) {
            return yq_type_fail(r, fname, argno, v.kind, t);
        }
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    return 0;
                }
                break;
            }
            uint8_t ek = r->vals[eh].kind;
            if (mode == 0) {
                if (ek == YQV_INT || ek == YQV_FLOAT) {
                    mode = 1;
                } else if (ek == YQV_STR) {
                    mode = 2;
                } else {
                    return yq_type_fail(r, fname, argno, ek, t);
                }
            } else if (mode == 1) {
                if (ek != YQV_INT && ek != YQV_FLOAT) {
                    return yq_type_fail(r, fname, argno, ek, t);
                }
            } else if (ek != YQV_STR) {
                return yq_type_fail(r, fname, argno, ek, t);
            }
        }
        return 1;
    }
    default:
        return 0;
    }
}

/* ---- small value helpers ------------------------------------------------- */

static int64_t yq_utf8_len(const char* p, size_t n) {
    int64_t c = 0;
    for (size_t i = 0; i < n; i++) {
        if ((((unsigned char)p[i]) & 0xC0) != 0x80) {
            c++;
        }
    }
    return c;
}

static uint32_t yq_utf8_reverse(yeptris_jmes_result* r, const char* p, size_t n) {
    if (n == 0) {
        return yq_mk_str_borrow(r, NULL, 0);
    }
    char inl[256];
    char* tmp = n <= sizeof(inl) ? inl : malloc(n);
    if (tmp == NULL) {
        yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
        return YEPTRIS_JMES_NONE;
    }
    size_t w = 0;
    size_t i = n;
    while (i > 0) {
        size_t start = i - 1;
        while (start > 0 && (((unsigned char)p[start]) & 0xC0) == 0x80) {
            start--;
        }
        size_t clen = i - start;
        memcpy(tmp + w, p + start, clen);
        w += clen;
        i = start;
    }
    uint32_t h = yq_mk_str_copy(r, tmp, w);
    if (tmp != inl) {
        free(tmp);
    }
    return h;
}

static int yq_collect_elements(yeptris_jmes_result* r, uint32_t h, yq_u32vec* vec) {
    yq_iter it;
    if (!yq_iter_init(r, h, 0, &it)) {
        return 0;
    }
    for (;;) {
        uint32_t eh = YEPTRIS_JMES_NONE;
        if (!yq_iter_next(r, &it, NULL, &eh)) {
            break;
        }
        if (r->err != YEPTRIS_OK) {
            return -1;
        }
        if (yq_vec_push(r, vec, eh) != 0) {
            return -1;
        }
    }
    return 0;
}

typedef struct yq_sort_item {
    uint32_t val;
    uint32_t key;
} yq_sort_item;

/* Stable bottom-up-style recursive merge sort by key (yq_cmp_order). */
static void yq_msort_rec(yeptris_jmes_result* r, yq_sort_item* a, yq_sort_item* t, uint32_t n) {
    if (n < 2 || r->err != YEPTRIS_OK) {
        return;
    }
    uint32_t mid = n / 2;
    yq_msort_rec(r, a, t, mid);
    yq_msort_rec(r, a + mid, t, n - mid);
    if (r->err != YEPTRIS_OK) {
        return;
    }
    uint32_t i = 0, j = mid, k = 0;
    while (i < mid && j < n) {
        int cmp = yq_cmp_order(r, a[i].key, a[j].key, NULL);
        if (cmp <= 0) {
            t[k++] = a[i++];
        } else {
            t[k++] = a[j++];
        }
    }
    while (i < mid) {
        t[k++] = a[i++];
    }
    while (j < n) {
        t[k++] = a[j++];
    }
    memcpy(a, t, n * sizeof(*a));
}

/* ---- built-in functions -------------------------------------------------- */

static uint32_t yq_func_run(yeptris_jmes_result* r, uint8_t id, const uint32_t* a, uint32_t nargs);

/* ---- the evaluator ------------------------------------------------------- */

static uint32_t yq_eval_node(yeptris_jmes_result* r, uint32_t node_id, uint32_t input);

static uint32_t yq_call_function(yeptris_jmes_result* r, const yq_node* n, uint32_t input) {
    const yq_func_spec* spec = &yq_functions[n->op];
    uint32_t nargs = n->kids_count;
    const uint32_t* kids = n->kids_off < r->q->nkids ? r->q->kids + n->kids_off : NULL;
    uint32_t small[8];
    uint32_t* args = small;
    if (nargs > 8) {
        args = malloc((size_t)nargs * sizeof(uint32_t));
        if (args == NULL) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return YEPTRIS_JMES_NONE;
        }
    }
    uint32_t res = YEPTRIS_JMES_NONE;
    for (uint32_t i = 0; i < nargs; i++) {
        args[i] = yq_eval_node(r, kids[i], input);
        if (args[i] == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            goto out;
        }
    }
    for (uint32_t i = 0; i < nargs; i++) {
        char tc = (i < 4 && spec->arg_types[i] != 0) ? spec->arg_types[i] : spec->rest_type;
        if (tc == 0) {
            tc = 'a';
        }
        if (!yq_arg_ok(r, args[i], tc, spec->name, (int)i + 1)) {
            goto out;
        }
    }
    res = yq_func_run(r, spec->id, args, nargs);
out:
    if (args != small) {
        free(args);
    }
    return res;
}

static uint32_t yq_eval_node(yeptris_jmes_result* r, uint32_t node_id, uint32_t input) {
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    if (r->depth >= 4096) {
        yq_fail(r, YEPTRIS_ERROR_DEPTH, "nesting depth exceeds the limit");
        return YEPTRIS_JMES_NONE;
    }
    const yeptris_jmespath* q = r->q;
    if (q == NULL || node_id >= q->nnodes) {
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: IR node out of range");
        return YEPTRIS_JMES_NONE;
    }
    yq_node n = q->nodes[node_id];
    const uint32_t* kids = n.kids_count != 0 && n.kids_off < q->nkids ? q->kids + n.kids_off : NULL;
    uint32_t res = YEPTRIS_JMES_NONE;
    r->depth++;
    switch (n.kind) {
    case YQN_IDENTITY:
        res = input;
        break;
    case YQN_FIELD: {
        uint32_t out = YEPTRIS_JMES_NONE;
        if (yq_lookup(r, input, q->pool + n.str_off, n.str_len, &out)) {
            res = out;
        } else {
            res = yq_mk_null(r);
        }
        break;
    }
    case YQN_STRING:
        res = yq_mk_str_copy(r, q->pool + n.str_off, n.str_len);
        break;
    case YQN_LITERAL:
        res = yq_from_lit(r, n.lit_id);
        break;
    case YQN_SUBEXPR:
    case YQN_INDEX_EXPR: {
        uint32_t a = yq_eval_node(r, kids[0], input);
        if (a == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        res = yq_eval_node(r, kids[1], a);
        break;
    }
    case YQN_INDEX:
        res = yq_index(r, input, n.i1);
        break;
    case YQN_SLICE:
        res = yq_slice(r, input, n.flags, n.i1, n.i2, n.i3);
        break;
    case YQN_MULTI_SELECT_LIST: {
        if (input >= r->nvals || r->vals[input].kind == YQV_NULL) {
            res = input < r->nvals ? input : yq_mk_null(r);
            break;
        }
        yq_u32vec vec = {0};
        int failed = 0;
        for (uint32_t i = 0; i < n.kids_count; i++) {
            uint32_t v = yq_eval_node(r, kids[i], input);
            if (v == YEPTRIS_JMES_NONE || yq_vec_push(r, &vec, v) != 0) {
                failed = 1;
                break;
            }
        }
        res = failed ? YEPTRIS_JMES_NONE : yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        break;
    }
    case YQN_MULTI_SELECT_HASH: {
        if (input >= r->nvals || r->vals[input].kind == YQV_NULL) {
            res = input < r->nvals ? input : yq_mk_null(r);
            break;
        }
        yq_pairvec vec = {0};
        int failed = 0;
        for (uint32_t i = 0; i < n.kids_count; i++) {
            uint32_t v = yq_eval_node(r, kids[i], input);
            if (v == YEPTRIS_JMES_NONE) {
                failed = 1;
                break;
            }
            const yq_keyref* kr = &q->keys[n.keys_off + i];
            uint32_t koff = 0;
            if (yq_sbuf_put(r, q->pool + kr->off, kr->len, &koff) != 0 ||
                yq_pair_set(r, &vec, koff, kr->len, v) != 0) {
                failed = 1;
                break;
            }
        }
        res = failed ? YEPTRIS_JMES_NONE : yq_object_from(r, vec.v, vec.n);
        yq_pairvec_free(&vec);
        break;
    }
    case YQN_PROJECTION:
    case YQN_VALUE_PROJECTION: {
        int is_map = n.kind == YQN_VALUE_PROJECTION;
        uint32_t base = yq_eval_node(r, kids[0], input);
        if (base == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        if (r->vals[base].kind != (is_map ? YQV_OBJECT : YQV_ARRAY)) {
            res = yq_mk_null(r);
            break;
        }
        yq_iter it;
        if (!yq_iter_init(r, base, is_map, &it)) {
            res = yq_mk_null(r);
            break;
        }
        yq_u32vec vec = {0};
        int failed = 0;
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    failed = 1;
                }
                break;
            }
            uint32_t cur = yq_eval_node(r, kids[1], eh);
            if (cur == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
                failed = 1;
                break;
            }
            if (r->vals[cur].kind != YQV_NULL && yq_vec_push(r, &vec, cur) != 0) {
                failed = 1;
                break;
            }
        }
        res = failed ? YEPTRIS_JMES_NONE : yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        break;
    }
    case YQN_FILTER_PROJECTION: {
        uint32_t base = yq_eval_node(r, kids[0], input);
        if (base == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        if (r->vals[base].kind != YQV_ARRAY) {
            res = yq_mk_null(r);
            break;
        }
        yq_iter it;
        if (!yq_iter_init(r, base, 0, &it)) {
            res = yq_mk_null(r);
            break;
        }
        yq_u32vec vec = {0};
        int failed = 0;
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    failed = 1;
                }
                break;
            }
            uint32_t pred = yq_eval_node(r, kids[2], eh);
            if (pred == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
                failed = 1;
                break;
            }
            int truthy = !yq_is_false_like(r, pred);
            if (r->err != YEPTRIS_OK) {
                failed = 1;
                break;
            }
            if (!truthy) {
                continue;
            }
            uint32_t cur = yq_eval_node(r, kids[1], eh);
            if (cur == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
                failed = 1;
                break;
            }
            if (r->vals[cur].kind != YQV_NULL && yq_vec_push(r, &vec, cur) != 0) {
                failed = 1;
                break;
            }
        }
        res = failed ? YEPTRIS_JMES_NONE : yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        break;
    }
    case YQN_FLATTEN: {
        uint32_t base = yq_eval_node(r, kids[0], input);
        if (base == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        if (r->vals[base].kind != YQV_ARRAY) {
            res = yq_mk_null(r);
            break;
        }
        yq_iter it;
        if (!yq_iter_init(r, base, 0, &it)) {
            res = yq_mk_null(r);
            break;
        }
        yq_u32vec vec = {0};
        int failed = 0;
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    failed = 1;
                }
                break;
            }
            if (r->vals[eh].kind == YQV_ARRAY) {
                yq_iter inner;
                if (!yq_iter_init(r, eh, 0, &inner)) {
                    continue;
                }
                for (;;) {
                    uint32_t ih = YEPTRIS_JMES_NONE;
                    if (!yq_iter_next(r, &inner, NULL, &ih)) {
                        if (r->err != YEPTRIS_OK) {
                            failed = 1;
                        }
                        break;
                    }
                    if (yq_vec_push(r, &vec, ih) != 0) {
                        failed = 1;
                        break;
                    }
                }
                if (failed) {
                    break;
                }
            } else if (yq_vec_push(r, &vec, eh) != 0) {
                failed = 1;
                break;
            }
        }
        res = failed ? YEPTRIS_JMES_NONE : yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        break;
    }
    case YQN_PIPE: {
        uint32_t a = yq_eval_node(r, kids[0], input);
        if (a == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        res = yq_eval_node(r, kids[1], a);
        break;
    }
    case YQN_OR: {
        uint32_t a = yq_eval_node(r, kids[0], input);
        if (a == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        int fl = yq_is_false_like(r, a);
        if (r->err != YEPTRIS_OK) {
            break;
        }
        if (!fl) {
            res = a;
            break;
        }
        res = yq_eval_node(r, kids[1], input);
        break;
    }
    case YQN_AND: {
        uint32_t a = yq_eval_node(r, kids[0], input);
        if (a == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        int fl = yq_is_false_like(r, a);
        if (r->err != YEPTRIS_OK) {
            break;
        }
        if (fl) {
            res = a;
            break;
        }
        res = yq_eval_node(r, kids[1], input);
        break;
    }
    case YQN_NOT: {
        uint32_t a = yq_eval_node(r, kids[0], input);
        if (a == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        int fl = yq_is_false_like(r, a);
        if (r->err != YEPTRIS_OK) {
            break;
        }
        res = yq_mk_bool(r, fl);
        break;
    }
    case YQN_COMPARATOR: {
        uint32_t a = yq_eval_node(r, kids[0], input);
        if (a == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        uint32_t b = yq_eval_node(r, kids[1], input);
        if (b == YEPTRIS_JMES_NONE || r->err != YEPTRIS_OK) {
            break;
        }
        if (n.op == YQ_CMP_EQ || n.op == YQ_CMP_NE) {
            int eq = yq_equal(r, a, b);
            if (r->err != YEPTRIS_OK) {
                break;
            }
            res = yq_mk_bool(r, n.op == YQ_CMP_EQ ? eq : !eq);
            break;
        }
        int comparable = 0;
        int cmp = yq_cmp_order(r, a, b, &comparable);
        if (r->err != YEPTRIS_OK) {
            break;
        }
        if (!comparable) {
            res = yq_mk_null(r);
            break;
        }
        int out = 0;
        switch (n.op) {
        case YQ_CMP_LT:
            out = cmp < 0;
            break;
        case YQ_CMP_LTE:
            out = cmp <= 0;
            break;
        case YQ_CMP_GT:
            out = cmp > 0;
            break;
        case YQ_CMP_GTE:
            out = cmp >= 0;
            break;
        default:
            break;
        }
        res = yq_mk_bool(r, out);
        break;
    }
    case YQN_FUNCTION:
        res = yq_call_function(r, &n, input);
        break;
    case YQN_EXPREF: {
        uint32_t h = yq_alloc_val(r);
        if (h != YEPTRIS_JMES_NONE) {
            r->vals[h].kind = YQV_EXPREF;
            r->vals[h].expref = kids[0];
        }
        res = h;
        break;
    }
    default:
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: unknown IR node kind");
        res = YEPTRIS_JMES_NONE;
        break;
    }
    r->depth--;
    if (r->err != YEPTRIS_OK) {
        return YEPTRIS_JMES_NONE;
    }
    return res;
}

/* ---- the built-in implementations ---------------------------------------- */

static uint32_t yq_func_run(yeptris_jmes_result* r, uint8_t id, const uint32_t* a, uint32_t nargs) {
    switch (id) {
    case YQF_ABS: {
        yq_val v = r->vals[a[0]];
        if (v.kind == YQV_INT) {
            if (v.i == INT64_MIN) {
                return yq_mk_float(r, fabs((double)v.i));
            }
            return yq_mk_int(r, v.i < 0 ? -v.i : v.i);
        }
        return yq_mk_float(r, fabs(v.f));
    }
    case YQF_AVG: {
        uint32_t n = yq_count(r, a[0]);
        if (r->err != YEPTRIS_OK) {
            return YEPTRIS_JMES_NONE;
        }
        if (n == 0) {
            return yq_mk_null(r);
        }
        yq_iter it;
        double sum = 0;
        if (!yq_iter_init(r, a[0], 0, &it)) {
            return yq_mk_null(r);
        }
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                break;
            }
            if (r->err != YEPTRIS_OK) {
                return YEPTRIS_JMES_NONE;
            }
            yq_val v = r->vals[eh];
            sum += v.kind == YQV_INT ? (double)v.i : v.f;
        }
        return yq_mk_float(r, sum / (double)n);
    }
    case YQF_NOT_NULL:
        for (uint32_t i = 0; i < nargs; i++) {
            if (r->vals[a[i]].kind != YQV_NULL) {
                return a[i];
            }
        }
        return yq_mk_null(r);
    case YQF_TO_ARRAY: {
        if (r->vals[a[0]].kind == YQV_ARRAY) {
            return a[0];
        }
        return yq_array_from(r, &a[0], 1);
    }
    case YQF_TO_STRING: {
        if (r->vals[a[0]].kind == YQV_STR) {
            return a[0];
        }
        yq_buf b = {0};
        yq_json_write(r, a[0], &b);
        if (r->err != YEPTRIS_OK || b.oom) {
            yq_buf_free(&b);
            if (b.oom) {
                yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            }
            return YEPTRIS_JMES_NONE;
        }
        uint32_t h = yq_mk_str_copy(r, b.p, b.n);
        yq_buf_free(&b);
        return h;
    }
    case YQF_TO_NUMBER: {
        yq_val v = r->vals[a[0]];
        if (v.kind == YQV_INT || v.kind == YQV_FLOAT) {
            return a[0];
        }
        if (v.kind != YQV_STR) {
            return yq_mk_null(r);
        }
        size_t len = 0;
        const char* p = yq_str(r, a[0], &len);
        if (len == 0 || p == NULL) {
            return yq_mk_null(r);
        }
        size_t j = 0;
        int shape = 0;
        int64_t iv = 0;
        double dv = 0;
        if (!yep_json_number_scan(p, len, &j, &shape, &iv, &dv) || j != len) {
            return yq_mk_null(r);
        }
        return shape == 0 ? yq_mk_int(r, iv) : yq_mk_float(r, dv);
    }
    case YQF_CONTAINS: {
        yq_val subj = r->vals[a[0]];
        if (subj.kind == YQV_ARRAY) {
            yq_iter it;
            if (!yq_iter_init(r, a[0], 0, &it)) {
                return yq_mk_bool(r, 0);
            }
            for (;;) {
                uint32_t eh = YEPTRIS_JMES_NONE;
                if (!yq_iter_next(r, &it, NULL, &eh)) {
                    break;
                }
                if (r->err != YEPTRIS_OK) {
                    return YEPTRIS_JMES_NONE;
                }
                int eq = yq_equal(r, eh, a[1]);
                if (r->err != YEPTRIS_OK) {
                    return YEPTRIS_JMES_NONE;
                }
                if (eq) {
                    return yq_mk_bool(r, 1);
                }
            }
            return yq_mk_bool(r, 0);
        }
        if (r->vals[a[1]].kind != YQV_STR) {
            return yq_mk_bool(r, 0);
        }
        size_t sl = 0, nl = 0;
        const char* sp = yq_str(r, a[0], &sl);
        const char* np = yq_str(r, a[1], &nl);
        if (nl == 0) {
            return yq_mk_bool(r, 1);
        }
        if (nl > sl) {
            return yq_mk_bool(r, 0);
        }
        for (size_t i = 0; i + nl <= sl; i++) {
            if (memcmp(sp + i, np, nl) == 0) {
                return yq_mk_bool(r, 1);
            }
        }
        return yq_mk_bool(r, 0);
    }
    case YQF_LENGTH: {
        yq_val v = r->vals[a[0]];
        if (v.kind == YQV_STR) {
            size_t l = 0;
            const char* p = yq_str(r, a[0], &l);
            return yq_mk_int(r, yq_utf8_len(p, l));
        }
        return yq_mk_int(r, (int64_t)yq_count(r, a[0]));
    }
    case YQF_ENDS_WITH:
    case YQF_STARTS_WITH: {
        size_t sl = 0, nl = 0;
        const char* sp = yq_str(r, a[0], &sl);
        const char* np = yq_str(r, a[1], &nl);
        int out = 0;
        if (nl == 0) {
            out = 1;
        } else if (nl <= sl) {
            out = id == YQF_ENDS_WITH ? memcmp(sp + sl - nl, np, nl) == 0 : memcmp(sp, np, nl) == 0;
        }
        return yq_mk_bool(r, out);
    }
    case YQF_REVERSE: {
        yq_val v = r->vals[a[0]];
        if (v.kind == YQV_STR) {
            size_t l = 0;
            const char* p = yq_str(r, a[0], &l);
            return yq_utf8_reverse(r, p, l);
        }
        yq_u32vec vec = {0};
        if (yq_collect_elements(r, a[0], &vec) != 0) {
            yq_vec_free(&vec);
            return YEPTRIS_JMES_NONE;
        }
        for (uint32_t i = 0; i < vec.n / 2; i++) {
            uint32_t t = vec.v[i];
            vec.v[i] = vec.v[vec.n - 1 - i];
            vec.v[vec.n - 1 - i] = t;
        }
        uint32_t h = yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        return h;
    }
    case YQF_CEIL:
    case YQF_FLOOR: {
        yq_val v = r->vals[a[0]];
        if (v.kind == YQV_INT) {
            return a[0];
        }
        double d = id == YQF_CEIL ? ceil(v.f) : floor(v.f);
        if (d >= -9.2233720368547758e18 && d < 9.2233720368547758e18) {
            return yq_mk_int(r, (int64_t)d);
        }
        return yq_mk_float(r, d);
    }
    case YQF_JOIN: {
        size_t sl = 0;
        const char* sep = yq_str(r, a[0], &sl);
        size_t start = r->slen;
        int first = 1;
        yq_iter it;
        if (yq_iter_init(r, a[1], 0, &it)) {
            for (;;) {
                uint32_t eh = YEPTRIS_JMES_NONE;
                if (!yq_iter_next(r, &it, NULL, &eh)) {
                    if (r->err != YEPTRIS_OK) {
                        return YEPTRIS_JMES_NONE;
                    }
                    break;
                }
                if (!first && yq_sbuf_put(r, sep, sl, NULL) != 0) {
                    return YEPTRIS_JMES_NONE;
                }
                first = 0;
                size_t el = 0;
                const char* ep = yq_str(r, eh, &el);
                if (yq_sbuf_put(r, ep, el, NULL) != 0) {
                    return YEPTRIS_JMES_NONE;
                }
            }
        }
        size_t total = r->slen - start;
        if (total > UINT32_MAX) {
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return YEPTRIS_JMES_NONE;
        }
        return yq_mk_str_sbuf(r, (uint32_t)start, (uint32_t)total);
    }
    case YQF_MAP: {
        uint32_t ex = r->vals[a[0]].expref;
        yq_iter it;
        yq_u32vec vec = {0};
        if (!yq_iter_init(r, a[1], 0, &it)) {
            yq_vec_free(&vec);
            return yq_mk_null(r);
        }
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    yq_vec_free(&vec);
                    return YEPTRIS_JMES_NONE;
                }
                break;
            }
            uint32_t cur = yq_eval_node(r, ex, eh);
            if (cur == YEPTRIS_JMES_NONE || yq_vec_push(r, &vec, cur) != 0) {
                yq_vec_free(&vec);
                return YEPTRIS_JMES_NONE;
            }
        }
        uint32_t h = yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        return h;
    }
    case YQF_MAX:
    case YQF_MIN: {
        uint32_t cnt = yq_count(r, a[0]);
        if (r->err != YEPTRIS_OK) {
            return YEPTRIS_JMES_NONE;
        }
        if (cnt == 0) {
            return yq_mk_null(r);
        }
        yq_iter it;
        if (!yq_iter_init(r, a[0], 0, &it)) {
            return yq_mk_null(r);
        }
        uint32_t best = YEPTRIS_JMES_NONE;
        int have = 0;
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    return YEPTRIS_JMES_NONE;
                }
                break;
            }
            if (!have) {
                best = eh;
                have = 1;
                continue;
            }
            int cmp = yq_cmp_order(r, eh, best, NULL);
            if ((id == YQF_MAX && cmp > 0) || (id == YQF_MIN && cmp < 0)) {
                best = eh;
            }
        }
        return best;
    }
    case YQF_MERGE: {
        yq_pairvec vec = {0};
        for (uint32_t ai = 0; ai < nargs; ai++) {
            yq_iter it;
            if (!yq_iter_init(r, a[ai], 1, &it)) {
                continue;
            }
            for (;;) {
                uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
                if (!yq_iter_next(r, &it, &kh, &vh)) {
                    if (r->err != YEPTRIS_OK) {
                        yq_pairvec_free(&vec);
                        return YEPTRIS_JMES_NONE;
                    }
                    break;
                }
                size_t kl = 0;
                const char* kp = yq_str(r, kh, &kl);
                uint32_t koff = 0;
                if (yq_sbuf_put(r, kp, kl, &koff) != 0 ||
                    yq_pair_set(r, &vec, koff, (uint32_t)kl, vh) != 0) {
                    yq_pairvec_free(&vec);
                    return YEPTRIS_JMES_NONE;
                }
            }
        }
        uint32_t h = yq_object_from(r, vec.v, vec.n);
        yq_pairvec_free(&vec);
        return h;
    }
    case YQF_SORT: {
        uint32_t cnt = yq_count(r, a[0]);
        if (r->err != YEPTRIS_OK) {
            return YEPTRIS_JMES_NONE;
        }
        if (cnt < 2) {
            return a[0];
        }
        yq_u32vec vec = {0};
        if (yq_collect_elements(r, a[0], &vec) != 0) {
            yq_vec_free(&vec);
            return YEPTRIS_JMES_NONE;
        }
        yq_sort_item* items = malloc((size_t)vec.n * sizeof(*items));
        yq_sort_item* tmp = malloc((size_t)vec.n * sizeof(*tmp));
        if (items == NULL || tmp == NULL) {
            free(items);
            free(tmp);
            yq_vec_free(&vec);
            yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
            return YEPTRIS_JMES_NONE;
        }
        for (uint32_t i = 0; i < vec.n; i++) {
            items[i].val = vec.v[i];
            items[i].key = vec.v[i];
        }
        yq_msort_rec(r, items, tmp, vec.n);
        uint32_t h = YEPTRIS_JMES_NONE;
        if (r->err == YEPTRIS_OK) {
            for (uint32_t i = 0; i < vec.n; i++) {
                vec.v[i] = items[i].val;
            }
            h = yq_array_from(r, vec.v, vec.n);
        }
        free(items);
        free(tmp);
        yq_vec_free(&vec);
        return h;
    }
    case YQF_KEYS:
    case YQF_VALUES: {
        int want_keys = id == YQF_KEYS;
        yq_iter it;
        if (!yq_iter_init(r, a[0], 1, &it)) {
            return yq_mk_null(r);
        }
        yq_u32vec vec = {0};
        for (;;) {
            uint32_t kh = YEPTRIS_JMES_NONE, vh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, want_keys ? &kh : NULL, &vh)) {
                if (r->err != YEPTRIS_OK) {
                    yq_vec_free(&vec);
                    return YEPTRIS_JMES_NONE;
                }
                break;
            }
            if (yq_vec_push(r, &vec, want_keys ? kh : vh) != 0) {
                yq_vec_free(&vec);
                return YEPTRIS_JMES_NONE;
            }
        }
        uint32_t h = yq_array_from(r, vec.v, vec.n);
        yq_vec_free(&vec);
        return h;
    }
    case YQF_TYPE: {
        static const char* const names[] = {"null",   "boolean", "number", "number",
                                            "string", "array",   "object"};
        yq_val v = r->vals[a[0]];
        const char* s = v.kind < 7 ? names[v.kind] : "null";
        return yq_mk_str_borrow(r, s, strlen(s));
    }
    case YQF_SORT_BY:
    case YQF_MIN_BY:
    case YQF_MAX_BY: {
        uint32_t ex = r->vals[a[1]].expref;
        uint32_t cnt = yq_count(r, a[0]);
        if (r->err != YEPTRIS_OK) {
            return YEPTRIS_JMES_NONE;
        }
        if (cnt == 0) {
            return id == YQF_SORT_BY ? a[0] : yq_mk_null(r);
        }
        yq_u32vec vals = {0}, keys = {0};
        yq_iter it;
        int failed = !yq_iter_init(r, a[0], 0, &it);
        for (; !failed;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    failed = 1;
                }
                break;
            }
            uint32_t kh = yq_eval_node(r, ex, eh);
            if (kh == YEPTRIS_JMES_NONE || yq_vec_push(r, &vals, eh) != 0 ||
                yq_vec_push(r, &keys, kh) != 0) {
                failed = 1;
                break;
            }
        }
        if (failed) {
            yq_vec_free(&vals);
            yq_vec_free(&keys);
            return YEPTRIS_JMES_NONE;
        }
        int mode = 0;
        for (uint32_t i = 0; i < keys.n; i++) {
            yq_val kv = r->vals[keys.v[i]];
            int km =
                (kv.kind == YQV_INT || kv.kind == YQV_FLOAT) ? 1 : (kv.kind == YQV_STR ? 2 : 0);
            if (km == 0 || (mode != 0 && km != mode)) {
                yq_fail(r, YEPTRIS_ERROR_JMESPATH_TYPE,
                        "invalid-type: function '%s' expression returned %s", yq_functions[id].name,
                        yq_kind_name(kv.kind));
                yq_vec_free(&vals);
                yq_vec_free(&keys);
                return YEPTRIS_JMES_NONE;
            }
            mode = km;
        }
        uint32_t h = YEPTRIS_JMES_NONE;
        if (id == YQF_SORT_BY) {
            if (vals.n < 2) {
                h = a[0];
            } else {
                yq_sort_item* items = malloc((size_t)vals.n * sizeof(*items));
                yq_sort_item* tmp = malloc((size_t)vals.n * sizeof(*tmp));
                if (items == NULL || tmp == NULL) {
                    free(items);
                    free(tmp);
                    yq_vec_free(&vals);
                    yq_vec_free(&keys);
                    yq_fail(r, YEPTRIS_ERROR_MEMORY, "out of memory");
                    return YEPTRIS_JMES_NONE;
                }
                for (uint32_t i = 0; i < vals.n; i++) {
                    items[i].val = vals.v[i];
                    items[i].key = keys.v[i];
                }
                yq_msort_rec(r, items, tmp, vals.n);
                if (r->err == YEPTRIS_OK) {
                    for (uint32_t i = 0; i < vals.n; i++) {
                        vals.v[i] = items[i].val;
                    }
                    h = yq_array_from(r, vals.v, vals.n);
                }
                free(items);
                free(tmp);
            }
        } else {
            uint32_t best = vals.v[0];
            uint32_t bestk = keys.v[0];
            for (uint32_t i = 1; i < vals.n; i++) {
                int cmp = yq_cmp_order(r, keys.v[i], bestk, NULL);
                if ((id == YQF_MIN_BY && cmp < 0) || (id == YQF_MAX_BY && cmp > 0)) {
                    best = vals.v[i];
                    bestk = keys.v[i];
                }
            }
            h = best;
        }
        yq_vec_free(&vals);
        yq_vec_free(&keys);
        return h;
    }
    case YQF_SUM: {
        yq_iter it;
        if (!yq_iter_init(r, a[0], 0, &it)) {
            return yq_mk_int(r, 0);
        }
        int all_int = 1;
        int64_t isum = 0;
        double dsum = 0;
        for (;;) {
            uint32_t eh = YEPTRIS_JMES_NONE;
            if (!yq_iter_next(r, &it, NULL, &eh)) {
                if (r->err != YEPTRIS_OK) {
                    return YEPTRIS_JMES_NONE;
                }
                break;
            }
            yq_val v = r->vals[eh];
            if (v.kind == YQV_INT) {
                if (all_int) {
                    if ((v.i > 0 && isum > INT64_MAX - v.i) ||
                        (v.i < 0 && isum < INT64_MIN - v.i)) {
                        all_int = 0;
                        dsum = (double)isum + (double)v.i;
                    } else {
                        isum += v.i;
                    }
                } else {
                    dsum += (double)v.i;
                }
            } else {
                if (all_int) {
                    all_int = 0;
                    dsum = (double)isum + v.f;
                } else {
                    dsum += v.f;
                }
            }
        }
        if (all_int) {
            return yq_mk_int(r, isum);
        }
        return yq_mk_float(r, dsum);
    }
    default:
        yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: unknown function id");
        return YEPTRIS_JMES_NONE;
    }
}

/* ---- evaluation entry points --------------------------------------------- */

static YeptrisStatus yq_finish(yeptris_jmes_result* r, uint32_t root_h, yeptris_jmes_result** out) {
    if (r->err == YEPTRIS_OK) {
        if (root_h == YEPTRIS_JMES_NONE || root_h >= r->nvals) {
            yq_fail(r, YEPTRIS_ERROR_INTERNAL, "internal error: evaluation produced no value");
        } else if (r->vals[root_h].kind == YQV_EXPREF) {
            yq_fail(r, YEPTRIS_ERROR_JMESPATH_TYPE,
                    "invalid-type: an expression reference is not a result value");
        } else if (yq_freeze(r, root_h) != 0) {
            /* yq_fail already recorded the cause */
        }
    }
    if (r->err != YEPTRIS_OK) {
        YeptrisStatus st = r->err;
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0, "%s",
                      r->msg[0] ? r->msg : "JMESPath error");
        yq_result_dispose(r);
        return st;
    }
    r->vals[0] = r->vals[root_h];
    *out = r;
    return YEPTRIS_OK;
}

YeptrisStatus yq_eval_tape(const yeptris_json_tape* t, const yeptris_jmespath* e,
                           yeptris_jmes_result** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (t == NULL || e == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0,
                      "invalid argument: NULL tape, expression, or result slot");
        return YEPTRIS_ERROR_ARG;
    }
    if (t->count < 2 || !yq_tape_ok(t)) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0,
                      "invalid argument: the tape has no root value");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_jmes_result* r = yq_result_new(e, t, NULL);
    if (r == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0, "out of memory");
        return YEPTRIS_ERROR_MEMORY;
    }
    uint32_t root_val = yq_from_tape(r, 1);
    uint32_t res = root_val;
    if (root_val != YEPTRIS_JMES_NONE && r->err == YEPTRIS_OK) {
        res = yq_eval_node(r, e->root, root_val);
    }
    return yq_finish(r, res, out);
}

YeptrisStatus yq_eval_dom(const yep_dom* d, const yeptris_jmespath* e, yeptris_jmes_result** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (d == NULL || e == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0,
                      "invalid argument: NULL document tree, expression, or result slot");
        return YEPTRIS_ERROR_ARG;
    }
    if (d->dcount == 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0,
                      "invalid argument: the document has no root value");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_jmes_result* r = yq_result_new(e, NULL, d);
    if (r == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0, "out of memory");
        return YEPTRIS_ERROR_MEMORY;
    }
    uint32_t root_val = yq_from_dom(r, d->docs[0]);
    uint32_t res = root_val;
    if (root_val != YEPTRIS_JMES_NONE && r->err == YEPTRIS_OK) {
        res = yq_eval_node(r, e->root, root_val);
    }
    return yq_finish(r, res, out);
}

YEPTRIS_API YeptrisStatus yeptris_tape_jmespath_eval(const yeptris_json_tape* tape,
                                                     const yeptris_jmespath* expr,
                                                     yeptris_jmes_result** out) {
    return yq_eval_tape(tape, expr, out);
}

YEPTRIS_API YeptrisStatus yeptris_document_jmespath_eval(YeptrisDocument doc,
                                                         const yeptris_jmespath* expr,
                                                         yeptris_jmes_result** out) {
    if (out != NULL) {
        *out = NULL;
    }
    if (doc == NULL || expr == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0,
                      "invalid argument: NULL document, expression, or result slot");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_document* d = (yeptris_document*)doc;
    /* a document that still carries its lazy JSON tape answers on the
     * tape with no materialization; the lock keeps a concurrent first
     * touch from dropping the tape under the walk */
    yep_lazy_mutex_lock(&d->lazy_mu);
    if (d->dom == NULL && d->lazy_kind == 0 && d->lazy_tape != NULL) {
        const yeptris_json_tape* t = (const yeptris_json_tape*)d->lazy_tape;
        YeptrisStatus st = yq_eval_tape(t, expr, out);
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
            yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0, "out of memory");
            return YEPTRIS_ERROR_MEMORY;
        }
        yep_error_set(yep_error_tls(), YEP_ERR_JMESPATH, 0, 0, 0,
                      "invalid argument: the document has no root value");
        return YEPTRIS_ERROR_ARG;
    }
    return yq_eval_dom(dom, expr, out);
}
