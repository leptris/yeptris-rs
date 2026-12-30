/* jmes.h — the JMESPath module's internal seams (not public ABI).
 *
 * The compiled expression is a flat IR (yq_node[] over pooled bytes):
 * compile.c turns expression text into it, eval.c walks it against a
 * source (tape records or DOM nodes) producing an immutable value tree
 * (jmes_value.c's value store + the result accessors in
 * jmes_result.c). One node array, one evaluator; the two routes differ
 * only in the source adapter (yq_from_tape / yq_from_dom).
 */
#ifndef YEP_JMES_H
#define YEP_JMES_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/error.h>
#include <yeptris/jmespath.h>
#include <yeptris/tape.h>

#include "doc.h"
#include "dom/dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the IR ------------------------------------------------------------ */

typedef enum {
    YQN_FIELD = 0,         /* str: the member name */
    YQN_SUBEXPR,           /* kids: left, right */
    YQN_INDEX_EXPR,        /* kids: left, index/slice */
    YQN_INDEX,             /* i1: the signed element index */
    YQN_SLICE,             /* flags YQ_SLICE_*; i1..i3 start/stop/step */
    YQN_IDENTITY,          /* the current node (also '@') */
    YQN_STRING,            /* str: a decoded string literal (raw string) */
    YQN_LITERAL,           /* lit_id: a parsed JSON literal */
    YQN_MULTI_SELECT_LIST, /* kids: the element expressions */
    YQN_MULTI_SELECT_HASH, /* kids: value exprs; keys[keys_off + i] */
    YQN_PROJECTION,        /* kids: left (list), rhs */
    YQN_VALUE_PROJECTION,  /* kids: left (object), rhs */
    YQN_FILTER_PROJECTION, /* kids: left (list), rhs, predicate */
    YQN_FLATTEN,           /* kids: [expr] */
    YQN_PIPE,              /* kids: left, right */
    YQN_OR,                /* kids: left, right */
    YQN_AND,               /* kids: left, right */
    YQN_NOT,               /* kids: [expr] */
    YQN_COMPARATOR,        /* op: YQ_CMP_*; kids: left, right */
    YQN_FUNCTION,          /* op: yq_func; kids: args */
    YQN_EXPREF,            /* kids: [expr] */
} yq_nkind;

enum { YQ_CMP_EQ = 0, YQ_CMP_NE, YQ_CMP_LT, YQ_CMP_LTE, YQ_CMP_GT, YQ_CMP_GTE };

#define YQ_SLICE_HAS_START 1u
#define YQ_SLICE_HAS_STOP 2u
#define YQ_SLICE_HAS_STEP 4u

typedef enum {
    YQF_ABS = 0,
    YQF_AVG,
    YQF_NOT_NULL,
    YQF_TO_ARRAY,
    YQF_TO_STRING,
    YQF_TO_NUMBER,
    YQF_CONTAINS,
    YQF_LENGTH,
    YQF_ENDS_WITH,
    YQF_STARTS_WITH,
    YQF_REVERSE,
    YQF_CEIL,
    YQF_FLOOR,
    YQF_JOIN,
    YQF_MAP,
    YQF_MAX,
    YQF_MERGE,
    YQF_MIN,
    YQF_SORT,
    YQF_SUM,
    YQF_KEYS,
    YQF_VALUES,
    YQF_TYPE,
    YQF_SORT_BY,
    YQF_MIN_BY,
    YQF_MAX_BY,
} yq_func;

/* Function table row. Argument type codes (yq_check_arg):
 *   'a' any (a JSON value, or an escaped expression reference)
 *   'n' number   's' string   'o' object   'r' array   'e' expref
 *   'N' array-number   'S' array-string
 *   'M' array-number | array-string (empty ok; one uniform kind)
 *   'L' string | array | object   'A' array | string */
typedef struct yq_func_spec {
    const char* name;
    uint8_t id;
    uint8_t min_args;
    uint8_t max_args;  /* 0xFF = variadic */
    char arg_types[4]; /* fixed-arity argument codes (NUL-padded) */
    char rest_type;    /* variadic argument code, 0 = none */
} yq_func_spec;

extern const yq_func_spec yq_functions[];
extern const size_t yq_function_count;

typedef struct yq_keyref {
    uint32_t off; /* expr->pool */
    uint32_t len;
} yq_keyref;

typedef struct yq_node {
    uint8_t kind;
    uint8_t op;    /* comparator / function id */
    uint8_t flags; /* YQ_SLICE_* */
    uint8_t reserved;
    uint32_t pos; /* source offset (diagnostics) */
    uint32_t kids_off;
    uint32_t kids_count;
    uint32_t str_off; /* expr->pool: field name / string literal */
    uint32_t str_len;
    uint32_t keys_off; /* expr->keys (multi-select hash) */
    uint32_t lit_id;   /* expr->lits (YQN_LITERAL) */
    int64_t i1, i2, i3;
} yq_node;

/* One compile-time JSON literal: its own strict-JSON DOM, owned by the
 * expression. The DOM's spans borrow `text`, also owned. */
typedef struct yq_lit {
    YeptrisDocument doc;
    char* text;
    const yep_dom* dom;
    uint32_t root;
} yq_lit;

struct yeptris_jmespath {
    char* pool;
    size_t pool_len, pool_cap;
    yq_node* nodes;
    uint32_t nnodes, cap_nodes;
    uint32_t* kids;
    uint32_t nkids, cap_kids;
    yq_keyref* keys;
    uint32_t nkeys, cap_keys;
    yq_lit* lits;
    uint32_t nlits, cap_lits;
    uint32_t root;
};

/* compile.c */
yeptris_jmespath* yq_compile(const char* expr, size_t len, YeptrisStatus* st);
void yq_expr_destroy(yeptris_jmespath* e);

/* ---- the value store + the result ------------------------------------- */

enum {
    YQV_NULL = 0,
    YQV_BOOL,
    YQV_INT,
    YQV_FLOAT,
    YQV_STR,
    YQV_ARRAY,
    YQV_OBJECT,
    YQV_EXPREF,
};

enum {
    YQV_SYNTH = 0, /* arrays/objects in items/pairs; scalars inline */
    YQV_TAPE,      /* borrowed tape record (containers until frozen) */
    YQV_DOM,       /* borrowed DOM node (containers until frozen) */
};

typedef struct yq_val {
    uint8_t kind;
    uint8_t src;
    uint8_t b;
    uint8_t count_known;
    uint8_t str_owned; /* 1: sbuf[str_off]; 0: str_p */
    uint8_t reserved[3];
    int64_t i;
    double f;
    const char* str_p;
    uint32_t str_off;
    uint32_t str_len;
    uint32_t rec;       /* tape record index / DOM node id */
    uint32_t child_off; /* items / pairs offset (YQV_SYNTH containers) */
    uint32_t count;
    uint32_t expref; /* YQV_EXPREF: the IR node id */
} yq_val;

typedef struct yq_pair {
    uint32_t key_off; /* result->sbuf */
    uint32_t key_len;
    uint32_t val; /* value handle */
} yq_pair;

struct yeptris_jmes_result {
    yq_val* vals;
    uint32_t nvals, cap_vals;
    uint32_t* items;
    uint32_t nitems, cap_items;
    yq_pair* pairs;
    uint32_t npairs, cap_pairs;
    char* sbuf;
    size_t slen, scap;
    /* evaluation context (transient while eval runs) */
    const yeptris_jmespath* q;
    const yeptris_json_tape* tape;
    const yep_dom* dom;
    YeptrisStatus err;
    char msg[192];
    uint32_t depth;
};

/* jmes_value.c — the value store, the source adapters, the container
 * operations and the JSON writer. */
yeptris_jmes_result* yq_result_new(const yeptris_jmespath* q, const yeptris_json_tape* t,
                                   const yep_dom* d);
void yq_result_dispose(yeptris_jmes_result* r);
void yq_fail(yeptris_jmes_result* r, YeptrisStatus st, const char* fmt, ...);
int yq_fill_value(const yeptris_jmes_result* r, uint32_t h, YeptrisJmesValue* out);
uint32_t yq_alloc_val(yeptris_jmes_result* r);
const char* yq_str(const yeptris_jmes_result* r, uint32_t h, size_t* len);
int yq_sbuf_put(yeptris_jmes_result* r, const char* p, size_t len, uint32_t* off);
uint32_t yq_mk_null(yeptris_jmes_result* r);
uint32_t yq_mk_bool(yeptris_jmes_result* r, int b);
uint32_t yq_mk_int(yeptris_jmes_result* r, int64_t i);
uint32_t yq_mk_float(yeptris_jmes_result* r, double f);
uint32_t yq_mk_str_borrow(yeptris_jmes_result* r, const char* p, size_t len);
uint32_t yq_mk_str_copy(yeptris_jmes_result* r, const char* p, size_t len);
uint32_t yq_mk_str_sbuf(yeptris_jmes_result* r, uint32_t off, uint32_t len);
uint32_t yq_from_tape(yeptris_jmes_result* r, size_t rec);
uint32_t yq_from_dom(yeptris_jmes_result* r, uint32_t node);
uint32_t yq_from_lit(yeptris_jmes_result* r, uint32_t lit_id);

typedef struct yq_u32vec {
    uint32_t* v;
    uint32_t n, cap;
} yq_u32vec;

typedef struct yq_pairvec {
    yq_pair* v;
    uint32_t n, cap;
} yq_pairvec;

int yq_vec_push(yeptris_jmes_result* r, yq_u32vec* vec, uint32_t x);
void yq_vec_free(yq_u32vec* vec);
int yq_pair_push(yeptris_jmes_result* r, yq_pairvec* vec, yq_pair p);
int yq_pair_set(yeptris_jmes_result* r, yq_pairvec* vec, uint32_t key_off, uint32_t key_len,
                uint32_t val);
void yq_pairvec_free(yq_pairvec* vec);
uint32_t yq_array_from(yeptris_jmes_result* r, const uint32_t* hs, uint32_t n);
uint32_t yq_object_from(yeptris_jmes_result* r, const yq_pair* pairs, uint32_t n);

typedef struct yq_iter {
    yeptris_jmes_result* r;
    uint32_t h;
    uint8_t src;
    uint8_t is_map;
    uint32_t pos;
    uint32_t end;
} yq_iter;

int yq_iter_init(yeptris_jmes_result* r, uint32_t h, int is_map, yq_iter* it);
int yq_iter_next(yeptris_jmes_result* r, yq_iter* it, uint32_t* key_h, uint32_t* val_h);
uint32_t yq_count(yeptris_jmes_result* r, uint32_t h);
int yq_lookup(yeptris_jmes_result* r, uint32_t obj, const char* name, size_t name_len,
              uint32_t* out);
uint32_t yq_index(yeptris_jmes_result* r, uint32_t h, int64_t idx);
uint32_t yq_slice(yeptris_jmes_result* r, uint32_t h, unsigned flags, int64_t s, int64_t st,
                  int64_t sp);
int yq_equal(yeptris_jmes_result* r, uint32_t a, uint32_t b);
int yq_cmp_order(yeptris_jmes_result* r, uint32_t a, uint32_t b, int* comparable);
int yq_is_false_like(yeptris_jmes_result* r, uint32_t h);
int yq_freeze(yeptris_jmes_result* r, uint32_t h);

typedef struct yq_buf {
    char* p;
    size_t n, cap;
    int oom;
} yq_buf;

void yq_json_write(yeptris_jmes_result* r, uint32_t h, yq_buf* b);
void yq_buf_free(yq_buf* b);

/* jmes_eval.c */
YeptrisStatus yq_eval_tape(const yeptris_json_tape* t, const yeptris_jmespath* e,
                           yeptris_jmes_result** out);
YeptrisStatus yq_eval_dom(const yep_dom* d, const yeptris_jmespath* e, yeptris_jmes_result** out);

/* The tape's source discipline: a valid tape is either record-primary
 * (recs carry the tokens; the columns are a lazy auxiliary) or
 * column-primary (kinds/offs/lens). */
static inline int yq_tape_ok(const yeptris_json_tape* t) {
    return t != NULL && ((t->recs != NULL && t->_rec_primary) || t->kinds != NULL);
}

#ifdef __cplusplus
}
#endif

#endif /* YEP_JMES_H */
