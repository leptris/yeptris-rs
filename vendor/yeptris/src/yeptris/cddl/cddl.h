/* cddl.h — the CDDL validator's internal interface (#2018).
 * The public surface is <yeptris/cddl.h>; parse.c builds the AST and
 * validate.c walks it against the CBOR wire. */
#ifndef YEP_CDDL_H
#define YEP_CDDL_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/cddl.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YEP_CDDL_INF UINT64_MAX

typedef struct {
    const char* p;
    uint32_t n;
} cddl_str;

typedef enum {
    CT_ANY = 0, /* # */
    CT_PRIM,    /* #mt[.ai] */
    CT_TAG,     /* #6[.N](inner) */
    CT_UINT,    /* unsigned integer literal */
    CT_NINT,    /* negative integer literal: value = -1 - arg */
    CT_FLOAT,   /* floating-point literal */
    CT_TEXT,    /* text string literal */
    CT_BYTES,   /* byte string literal */
    CT_CHOICE,  /* type choice: alternatives linked through alt */
    CT_ARRAY,   /* [ group ] */
    CT_MAP,     /* { group } */
    CT_RANGE,   /* inner .. arg2 / inner ... arg2 */
    CT_CTL,     /* inner .op arg2 */
    CT_IDENT,   /* named type reference (str = name, gargs = args) */
    CT_UNWRAP,  /* ~name */
    CT_ENUM     /* &(group) when group != NULL, else &name (str = name) */
} cddl_type_kind;

typedef struct cddl_type cddl_type;
typedef struct cddl_group cddl_group;
typedef struct cddl_entry cddl_entry;
typedef struct cddl_choice cddl_choice;
typedef struct cddl_rule cddl_rule;

struct cddl_type {
    cddl_type_kind kind;
    uint8_t mt;        /* CT_PRIM */
    uint8_t has_ai;    /* CT_PRIM: has head-number; CT_TAG: number present */
    uint8_t excl;      /* CT_RANGE: 1 = "..." (upper exclusive) */
    uint64_t arg;      /* CT_PRIM: head-number; CT_UINT/CT_NINT/TAG: number */
    double fval;       /* CT_FLOAT */
    cddl_str str;      /* CT_TEXT/CT_BYTES bytes; CT_IDENT/CT_UNWRAP/CT_ENUM name;
                          CT_CTL operator name without the dot */
    cddl_type* alt;    /* CT_CHOICE: next alternative */
    cddl_type* inner;  /* CT_RANGE/CT_CTL/CT_TAG/CT_UNWRAP target */
    cddl_type* arg2;   /* CT_RANGE upper bound; CT_CTL controller */
    cddl_group* group; /* CT_ARRAY/CT_MAP/CT_ENUM inline group */
    cddl_type* gargs;  /* generic arguments (linked through gnext) */
    cddl_type* gnext;
    uint32_t n_gargs;
    uint32_t off, len; /* source span for diagnostics */
};

struct cddl_choice {
    cddl_entry* entries;
    cddl_entry* tail;
    uint32_t n;
    cddl_choice* next;
};

struct cddl_group {
    cddl_choice* choices;
    cddl_choice* tail;
    uint32_t n;
    uint32_t off, len;
};

struct cddl_entry {
    uint64_t lo, hi;   /* occurrence range; hi = YEP_CDDL_INF unbounded */
    uint8_t cut;       /* ':' or '^' (map key lock-in) */
    cddl_type* key;    /* member key type, NULL when absent */
    cddl_type* value;  /* entry type (CT_IDENT may resolve to a group rule) */
    cddl_group* group; /* inline parenthesized group (when non-NULL) */
    uint32_t off, len;
    cddl_entry* next;
};

struct cddl_rule {
    cddl_str name;
    cddl_str* params;
    uint32_t n_params;
    uint8_t is_group;
    cddl_type* type;   /* type rules (CT_CHOICE or single) */
    cddl_group* group; /* group rules */
    uint32_t off, len;
    cddl_rule* next;
};

struct yeptris_cddl {
    char* src; /* owned NUL-terminated copy */
    size_t src_len;
    cddl_rule* rules;
    cddl_rule* root;
    void* chunks; /* arena chunk list */
    size_t chunk_off;
    size_t chunk_cap;
};

/* The prelude names (RFC 8610 Appendix D). The table lives in parse.c
 * (one home for name truth); validate.c matches the codes. */
typedef enum {
    CP_NONE = 0,
    CP_ANY,
    CP_UINT,
    CP_NINT,
    CP_INT,
    CP_BSTR,
    CP_TSTR,
    CP_NUMBER,
    CP_FLOAT16,
    CP_FLOAT32,
    CP_FLOAT64,
    CP_FLOAT16_32,
    CP_FLOAT32_64,
    CP_FLOAT,
    CP_FALSE,
    CP_TRUE,
    CP_BOOL,
    CP_NIL,
    CP_NULL,
    CP_UNDEFINED,
    CP_INTEGER,
    CP_UNSIGNED,
    CP_NEGATIVE,
    CP_BIGUINT,
    CP_BIGNINT,
    CP_BIGINT,
    CP_TDATE,
    CP_TIME,
    CP_DECFRAC,
    CP_BIGFLOAT,
    CP_EB64URL,
    CP_EB64LEGACY,
    CP_EB16,
    CP_ENCODED_CBOR,
    CP_URI,
    CP_B64URL,
    CP_B64LEGACY,
    CP_REGEXP_TAG,
    CP_MIME_MESSAGE,
    CP_CBOR_ANY,
    CP_SIMPLE
} cddl_prelude;

cddl_prelude cddl_prelude_lookup(const char* p, uint32_t n);

/* arena allocation (parse.c) — 8-byte aligned, zeroed, NULL on OOM */
void* cddl_alloc(yeptris_cddl* s, size_t n);

/* rule lookup by exact name (NULL when absent) */
const cddl_rule* cddl_rule_find(const yeptris_cddl* s, const char* p, uint32_t n);

#ifdef __cplusplus
}
#endif

#endif /* YEP_CDDL_H */
