/* jsonpath.h — the JSONPath module's internal seams (not public ABI).
 *
 * The compiled query is a flat IR in the query module's style: segment
 * and selector arrays over pooled bytes, plus the filter expressions
 * (a node array with a kids pool). jsonpath_compile.c turns query text
 * into it and checks well-formedness/validity; jsonpath_eval.c walks it
 * against a source (tape records or DOM nodes) producing a nodelist of
 * value handles (the shared value store in jmes_value.c) and Normalized
 * Paths; jsonpath_result.c is the public result surface. The two routes
 * differ only in the source adapter (yq_from_tape / yq_from_dom).
 */
#ifndef YEP_JSONPATH_H
#define YEP_JSONPATH_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/jsonpath.h>
#include <yeptris/tape.h>

#include "doc.h"
#include "dom/dom.h"
#include "query/jmes.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the IR ------------------------------------------------------------ */

enum {
    JPS_NAME = 0, /* name_off/name_len: the decoded member name */
    JPS_WILDCARD,
    JPS_INDEX,  /* i1: the signed element index */
    JPS_SLICE,  /* flags JP_SLICE_*; i1..i3 start/end/step */
    JPS_FILTER, /* expr: the logical-expression node id */
};

#define JP_SLICE_HAS_START 1u
#define JP_SLICE_HAS_END 2u
#define JP_SLICE_HAS_STEP 4u

typedef struct jp_selector {
    uint8_t kind;
    uint8_t flags;
    uint16_t reserved;
    uint32_t name_off; /* expr->pool */
    uint32_t name_len;
    int64_t i1, i2, i3;
    uint32_t expr; /* JPS_FILTER */
} jp_selector;

typedef struct jp_segment {
    uint8_t descendant;
    uint8_t reserved[3];
    uint32_t sel_off;
    uint32_t sel_count;
} jp_segment;

enum {
    JPE_OR = 0,   /* logical: kids left, right */
    JPE_AND,      /* logical: kids left, right */
    JPE_NOT,      /* logical: kids [expr] */
    JPE_CMP,      /* logical: op JP_CMP_*; kids left, right (value operands) */
    JPE_EXISTS,   /* logical: kids [JPE_NODES] */
    JPE_NODES,    /* value: a query yielding a nodelist (flags JP_Q_ABS) */
    JPE_SINGULAR, /* value: a singular query value or Nothing (flags JP_Q_ABS) */
    JPE_LITERAL,  /* value: op JPL_*; i1 / f / str */
    JPE_FUNC,     /* logical (match/search) or value (length/count/value) call:
                   * op JPF_*; kids are the arguments */
};

#define JP_Q_ABS 1u

enum { JP_CMP_EQ = 0, JP_CMP_NE, JP_CMP_LT, JP_CMP_LTE, JP_CMP_GT, JP_CMP_GTE };

enum { JPL_NULL = 0, JPL_BOOL, JPL_INT, JPL_FLOAT, JPL_STRING };

typedef enum {
    JPF_LENGTH = 0,
    JPF_COUNT,
    JPF_MATCH,
    JPF_SEARCH,
    JPF_VALUE,
} jp_func;

typedef enum {
    JPT_VALUE = 0,   /* JSON value or Nothing */
    JPT_LOGICAL = 1, /* LogicalTrue / LogicalFalse */
    JPT_NODES = 2,   /* nodelist */
} jp_type;

typedef struct jp_func_spec {
    const char* name;
    uint8_t id;
    uint8_t min_args;
    uint8_t max_args;
    uint8_t param_types[4]; /* JPT_* per fixed parameter */
    uint8_t result_type;    /* JPT_VALUE | JPT_LOGICAL */
} jp_func_spec;

extern const jp_func_spec jp_functions[];
extern const size_t jp_function_count;

typedef struct jp_expr {
    uint8_t kind;
    uint8_t op;    /* comparison op / jp_func / JPL_* literal kind */
    uint8_t flags; /* JP_Q_ABS */
    uint8_t reserved;
    uint32_t kids_off;
    uint32_t kids_count;
    uint32_t seg_off;
    uint32_t seg_count;
    uint32_t str_off;
    uint32_t str_len;
    int64_t i1;
    double f;
} jp_expr;

struct yeptris_jsonpath {
    char* pool;
    size_t pool_len, pool_cap;
    jp_segment* segs;
    uint32_t nsegs, cap_segs;
    jp_selector* sels;
    uint32_t nsels, cap_sels;
    jp_expr* exprs;
    uint32_t nexprs, cap_exprs;
    uint32_t* kids;
    uint32_t nkids, cap_kids;
    uint32_t top_off, top_count;
};

/* compile.c */
yeptris_jsonpath* jp_compile(const char* expr, size_t len, YeptrisStatus* st);
void jp_expr_destroy(yeptris_jsonpath* e);

/* ---- the Normalized Paths + the result --------------------------------- */

#define JP_PATH_NONE UINT32_MAX

typedef struct jp_path_node {
    uint32_t parent;  /* parent path node, or UINT32_MAX for the root "$" */
    uint32_t key_off; /* result->store->sbuf offset (name component) */
    uint32_t key_len;
    uint32_t index; /* array index component */
    uint8_t is_index;
    uint8_t reserved[3];
} jp_path_node;

struct yeptris_jsonpath_result {
    yeptris_jmes_result* store; /* value store; handle 0 = the nodelist array */
    jp_path_node* path_nodes;
    uint32_t npath_nodes, cap_path_nodes;
    uint32_t* list_paths; /* one path node id per nodelist element */
    size_t count;         /* nodelist length */
    uint32_t depth;       /* transient evaluation recursion depth */
};

/* jsonpath_eval.c */
YeptrisStatus jp_eval_tape(const yeptris_json_tape* t, const yeptris_jsonpath* e,
                           yeptris_jsonpath_result** out);
YeptrisStatus jp_eval_dom(const yep_dom* d, const yeptris_jsonpath* e,
                          yeptris_jsonpath_result** out);

/* jsonpath_regex.c — the RFC 9485 I-Regexp bridge over the bounded
 * regex kernel: 1 match, 0 no match (including a non-conforming
 * pattern), -1 allocation failure. `anchored` = full match. */
int jp_iregexp(const char* pat, size_t pat_len, const char* subj, size_t subj_len, int anchored);

/* The tape's source discipline (same seam as jmes.h). */
static inline int jp_tape_ok(const yeptris_json_tape* t) {
    return t != NULL && ((t->recs != NULL && t->_rec_primary) || t->kinds != NULL);
}

#ifdef __cplusplus
}
#endif

#endif /* YEP_JSONPATH_H */
