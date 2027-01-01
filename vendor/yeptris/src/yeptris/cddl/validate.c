/* validate.c — CDDL matching over the CBOR wire (#2018).
 *
 * One pass builds a compact item tree from the CBOR bytes (major
 * types, additional information, tags, byte/text spans, float width
 * and value — everything CDDL's representation types name), then the
 * matcher walks the schema AST against it:
 *
 *  - types: choices (ordered, first match wins), containers, tags,
 *    ranges (.int/.float ranges by endpoint kind), controls (.size,
 *    .bits, .regexp, .cbor, .cborseq, .lt/.le/.gt/.ge/.eq/.ne/.default,
 *    .and/.within, and RFC 9165's constant builders .plus/.cat/.det),
 *    unwrap, enumeration, generics.
 *  - groups: arrays match entries in sequence; maps match entries as
 *    an unordered pair set with occurrence indicators, group choices
 *    `//`, named groups, and the cut lock (":" and "^" entries lock a
 *    matching key to that entry).
 *
 * Diagnostics: the deepest leaf mismatch along the attempted match
 * wins — path (JSON Pointer), expected/got detail, byte offset. The
 * match is guarded (recursion depth 1000, a step budget, input nesting
 * 1000) so a pathological schema/instance pair fails bounded instead
 * of hanging the process.
 *
 * Documented semantic choices:
 *  - `#7.25/26/27` match floats by value representability (RFC 8610
 *    section 2.2.3's data-model reading; half/single/double).
 *  - `#N.M` for major types 0..5 constrains the wire additional
 *    information (RFC 8610 section 2.2.3); `#6.N(...)` is a tag number.
 *  - `.default` implies `.ne` (RFC 8610 section 3.8.6).
 *  - `.eq` compares numeric values across int/float (2 == 2.0), and
 *    other values structurally with CBOR's type discrimination (text
 *    never equals bytes).
 *  - Map matching follows the RFC's PEG cut model for ":"/"^" entries;
 *    group choices commit to the first matching alternative.
 *  - .cbor / .cborseq match embedded items semantically (non-minimal
 *    encodings accepted); .cbor requires exactly one item. */
#include "cddl.h"

#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/cddl.h>

#include "../cbor/encode_priv.h"
#include "../common/error.h"
#include "../common/regexp.h"
#include "../encoding/encoding.h"

#define CDDL_NONE UINT32_MAX
#define CDDL_MAX_DEPTH 1000
#define CDDL_MAX_STEPS 8000000u
#define CDDL_MAX_CONST_DEPTH 64
#define CDDL_MAX_ENV_ARGS 64

/* ---- compiled-schema environment (generic bindings) ------------------ */

typedef struct cenv {
    const cddl_rule* rule;
    const cddl_type* args[CDDL_MAX_ENV_ARGS];
    uint32_t n;
    struct cenv* prev;
} cenv;

/* ---- the wire item tree ---------------------------------------------- */

typedef struct {
    uint8_t mt;                /* 0..7 */
    uint8_t ai;                /* initial byte's low 5 bits */
    uint8_t is_float;          /* mt 7, ai 25/26/27 */
    uint8_t indef;             /* indefinite-length string/array/map */
    uint32_t off;              /* byte offset in the validated buffer */
    uint64_t arg;              /* head argument / simple value / tag number / length */
    double fval;               /* mt 7 floats */
    const unsigned char* data; /* bstr/tstr bytes */
    uint32_t data_len;
    uint32_t first; /* first child (containers, tag content) */
    uint32_t last;
    uint32_t next;  /* sibling */
    uint32_t count; /* array elements / map pairs / 1 for a tag */
} cnode;

typedef struct {
    const yeptris_cddl* schema;
    cnode* nodes;
    uint32_t nnodes, ncap;
    void* chunks;
    size_t chunk_off, chunk_cap;
    /* diagnostics */
    char path[YEPTRIS_CDDL_PATH_MAX];
    uint32_t plen;
    char best_path[YEPTRIS_CDDL_PATH_MAX];
    char best_detail[YEPTRIS_CDDL_DETAIL_MAX];
    uint32_t best_off;
    uint32_t best_len;
    int best_set;
    uint32_t quiet;
    uint32_t steps;
    int limit;
    const char* limit_detail;
    int oom;
    cenv* env;
    /* wire-builder status */
    YeptrisStatus bstatus;
    size_t berr_off;
    char berr_msg[128];
} vctx;

static void* cddl_valloc(vctx* c, size_t n) {
    n = (n + 7u) & ~(size_t)7u;
    if (n == 0) {
        n = 8;
    }
    if (c->chunks == NULL || c->chunk_off + n > c->chunk_cap) {
        size_t cap = 16384;
        if (cap < n) {
            cap = n;
        }
        void* chunk = malloc(24 + cap);
        if (chunk == NULL) {
            c->oom = 1;
            return NULL;
        }
        *(void**)chunk = c->chunks;
        c->chunks = chunk;
        c->chunk_off = 0;
        c->chunk_cap = cap;
    }
    char* base = (char*)c->chunks + 24;
    void* p = base + c->chunk_off;
    c->chunk_off += n;
    memset(p, 0, n);
    return p;
}

static uint32_t node_add(vctx* c) {
    if (c->nnodes >= c->ncap) {
        uint32_t cap = c->ncap ? c->ncap * 2 : 64;
        cnode* nn = (cnode*)realloc(c->nodes, (size_t)cap * sizeof(cnode));
        if (nn == NULL) {
            c->oom = 1;
            return CDDL_NONE;
        }
        c->nodes = nn;
        c->ncap = cap;
    }
    uint32_t id = c->nnodes++;
    cnode* n = &c->nodes[id];
    memset(n, 0, sizeof(*n));
    n->first = CDDL_NONE;
    n->last = CDDL_NONE;
    n->next = CDDL_NONE;
    return id;
}

static int build_fail(vctx* c, YeptrisStatus st, size_t off, const char* msg) {
    if (c->bstatus == YEPTRIS_OK) {
        c->bstatus = st;
        c->berr_off = off;
        snprintf(c->berr_msg, sizeof(c->berr_msg), "%s", msg);
    }
    return 0;
}

/* Reads a CBOR head (initial byte + argument) at *ip. Indefinite and
 * reserved additional-information markers are reported to the caller
 * through *ai (31) / failure (28-30). */
static int read_head(const unsigned char* b, size_t blen, size_t* ip, uint8_t* mt, uint8_t* ai,
                     uint64_t* arg, int* indef, vctx* c, size_t base_off) {
    if (*ip >= blen) {
        return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated CBOR head");
    }
    unsigned char ib = b[*ip];
    (*ip)++;
    *mt = (uint8_t)(ib >> 5);
    *ai = (uint8_t)(ib & 0x1F);
    *indef = 0;
    *arg = 0;
    if (*ai == 31) {
        *indef = 1;
        return 1;
    }
    if (*ai >= 28) {
        return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip - 1,
                          "reserved additional information (28-30)");
    }
    if (*ai < 24) {
        *arg = *ai;
        return 1;
    }
    if (*mt == 7) {
        /* major type 7's ai 24..27 bytes are payload (simple value /
         * float bits), read by the caller */
        *arg = *ai;
        return 1;
    }
    static const uint8_t nbytes[4] = {1, 2, 4, 8};
    size_t n = nbytes[*ai - 24];
    if (blen - *ip < n) {
        return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated CBOR head argument");
    }
    uint64_t v = 0;
    for (size_t k = 0; k < n; k++) {
        v = (v << 8) | b[*ip + k];
    }
    *ip += n;
    *arg = v;
    return 1;
}

/* Builds one item (recursively) into c->nodes. `b`/`blen` may be the
 * main input or an embedded .cbor payload; `base_off` is the offset
 * reported for diagnostics. */
static int build_item(vctx* c, const unsigned char* b, size_t blen, size_t* ip, uint32_t* out,
                      int depth, size_t base_off) {
    if (depth > CDDL_MAX_DEPTH) {
        return build_fail(c, YEPTRIS_ERROR_DEPTH, base_off + *ip,
                          "CBOR nesting exceeds the depth guard");
    }
    size_t start = *ip;
    uint8_t mt, ai;
    uint64_t arg;
    int indef;
    if (!read_head(b, blen, ip, &mt, &ai, &arg, &indef, c, base_off)) {
        return 0;
    }
    uint32_t id = node_add(c);
    if (id == CDDL_NONE) {
        return 0;
    }
    cnode* n = &c->nodes[id];
    n->mt = mt;
    n->ai = ai;
    n->indef = (uint8_t)indef;
    n->off = (uint32_t)(base_off + start);
    switch (mt) {
    case 0:
    case 1:
        if (indef) {
            return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + start,
                              "indefinite length on an integer");
        }
        n->arg = arg;
        break;
    case 2:
    case 3:
        if (!indef) {
            if (arg > (uint64_t)(blen - *ip)) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated CBOR string");
            }
            if (mt == 3 && !yep_utf8_validate(b + *ip, (size_t)arg, NULL)) {
                return build_fail(c, YEPTRIS_ERROR_ENCODING, base_off + *ip,
                                  "ill-formed UTF-8 in a text string");
            }
            n->data = b + *ip;
            n->data_len = (uint32_t)arg;
            n->arg = arg;
            *ip += (size_t)arg;
        } else {
            unsigned char* tmp = NULL;
            size_t total = 0, cap = 0;
            for (;;) {
                if (*ip >= blen) {
                    free(tmp);
                    return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip,
                                      "unterminated indefinite-length string");
                }
                if (b[*ip] == 0xFF) {
                    (*ip)++;
                    break;
                }
                size_t cstart = *ip;
                uint8_t cmt, cai;
                uint64_t clen;
                int cindef;
                if (!read_head(b, blen, ip, &cmt, &cai, &clen, &cindef, c, base_off)) {
                    free(tmp);
                    return 0;
                }
                if (cindef || cmt != mt) {
                    free(tmp);
                    return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + cstart,
                                      "indefinite-length string chunk must be definite, same "
                                      "major type");
                }
                if (clen > (uint64_t)(blen - *ip)) {
                    free(tmp);
                    return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip,
                                      "truncated string chunk");
                }
                if (mt == 3 && !yep_utf8_validate(b + *ip, (size_t)clen, NULL)) {
                    free(tmp);
                    return build_fail(c, YEPTRIS_ERROR_ENCODING, base_off + *ip,
                                      "ill-formed UTF-8 in a text string chunk");
                }
                if (clen > 0) {
                    if (total + (size_t)clen > cap) {
                        size_t ncap = cap ? cap * 2 : 256;
                        while (ncap < total + (size_t)clen) {
                            ncap *= 2;
                        }
                        unsigned char* ntmp = (unsigned char*)realloc(tmp, ncap);
                        if (ntmp == NULL) {
                            free(tmp);
                            c->oom = 1;
                            return 0;
                        }
                        tmp = ntmp;
                        cap = ncap;
                    }
                    memcpy(tmp + total, b + *ip, (size_t)clen);
                    total += (size_t)clen;
                }
                *ip += (size_t)clen;
            }
            if (total > 0) {
                unsigned char* dst = (unsigned char*)cddl_valloc(c, total);
                if (dst == NULL) {
                    free(tmp);
                    return 0;
                }
                memcpy(dst, tmp, total);
                n = &c->nodes[id];
                n->data = dst;
                n->data_len = (uint32_t)total;
            } else {
                n->data = NULL;
                n->data_len = 0;
            }
            n->arg = total;
            free(tmp);
        }
        break;
    case 4:
    case 5: {
        int is_map = mt == 5;
        uint64_t want = arg;
        if (!indef) {
            uint64_t max_items = (uint64_t)(blen - *ip);
            if (is_map) {
                if (want > max_items / 2) {
                    return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + start,
                                      "map length overruns the input");
                }
                want *= 2; /* map items are key/value children */
            } else if (want > max_items) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + start,
                                  "array length overruns the input");
            }
        }
        uint32_t prev = CDDL_NONE;
        uint32_t nitems = 0;
        for (;;) {
            if (!indef) {
                if (nitems >= want) {
                    break;
                }
            } else {
                if (*ip >= blen) {
                    return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip,
                                      is_map ? "unterminated indefinite-length map"
                                             : "unterminated indefinite-length array");
                }
                if (b[*ip] == 0xFF) {
                    (*ip)++;
                    break;
                }
            }
            uint32_t child;
            if (!build_item(c, b, blen, ip, &child, depth + 1, base_off)) {
                return 0;
            }
            c->nodes[child].next = CDDL_NONE;
            if (prev != CDDL_NONE) {
                c->nodes[prev].next = child;
            } else {
                c->nodes[id].first = child;
            }
            c->nodes[id].last = child;
            prev = child;
            nitems++;
        }
        if (is_map && (nitems % 2) != 0) {
            return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip,
                              "break in a map value position (odd item count)");
        }
        c->nodes[id].count = is_map ? nitems / 2 : nitems;
        break;
    }
    case 6:
        if (indef) {
            return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + start, "indefinite-length tag");
        }
        {
            n->arg = arg;
            uint32_t child;
            if (!build_item(c, b, blen, ip, &child, depth + 1, base_off)) {
                return 0;
            }
            c->nodes[id].first = child;
            c->nodes[id].last = child;
            c->nodes[id].count = 1;
        }
        break;
    default: /* mt 7 */
        if (indef) {
            return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + start,
                              "additional information 31 with major type 7");
        }
        if (ai < 24) {
            n->arg = ai;
        } else if (ai == 24) {
            if (blen - *ip < 1) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated simple value");
            }
            uint64_t v = b[(*ip)++];
            if (v < 32) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip - 1,
                                  "two-byte simple value below 32");
            }
            n->arg = v;
        } else if (ai == 25) {
            if (blen - *ip < 2) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated half float");
            }
            uint16_t h = (uint16_t)(((uint16_t)b[*ip] << 8) | b[*ip + 1]);
            *ip += 2;
            c->nodes[id].is_float = 1;
            c->nodes[id].fval = yep_cbor_half_to_double(h);
        } else if (ai == 26) {
            if (blen - *ip < 4) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated single float");
            }
            uint32_t w = ((uint32_t)b[*ip] << 24) | ((uint32_t)b[*ip + 1] << 16) |
                         ((uint32_t)b[*ip + 2] << 8) | (uint32_t)b[*ip + 3];
            *ip += 4;
            float f;
            memcpy(&f, &w, sizeof(f));
            c->nodes[id].is_float = 1;
            c->nodes[id].fval = (double)f;
        } else { /* 27 */
            if (blen - *ip < 8) {
                return build_fail(c, YEPTRIS_ERROR_PARSE, base_off + *ip, "truncated double float");
            }
            uint64_t w = 0;
            for (int k = 0; k < 8; k++) {
                w = (w << 8) | b[*ip + (size_t)k];
            }
            *ip += 8;
            double dv;
            memcpy(&dv, &w, sizeof(dv));
            c->nodes[id].is_float = 1;
            c->nodes[id].fval = dv;
        }
        break;
    }
    *out = id;
    return 1;
}

/* ---- diagnostics ----------------------------------------------------- */

static void snippet(const char* src, size_t srclen, uint32_t off, uint32_t len, char* out,
                    size_t cap) {
    size_t k = 0;
    int space = 0;
    if (cap == 0) {
        return;
    }
    for (uint32_t i = 0; i < len && off + i < srclen && k + 1 < cap; i++) {
        char ch = src[off + i];
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            if (!space && k > 0) {
                out[k++] = ' ';
            }
            space = 1;
        } else {
            out[k++] = ch;
            space = 0;
        }
    }
    while (k > 0 && out[k - 1] == ' ') {
        k--;
    }
    out[k] = '\0';
    if (k == 0) {
        snprintf(out, cap, "type");
    }
}

static const char* node_kind(const cnode* n) {
    switch (n->mt) {
    case 0:
        return "uint";
    case 1:
        return "nint";
    case 2:
        return "bytes";
    case 3:
        return "text";
    case 4:
        return "array";
    case 5:
        return "map";
    case 6:
        return "tag";
    default:
        if (n->is_float) {
            return "float";
        }
        if (n->ai < 24) {
            switch (n->arg) {
            case 20:
                return "false";
            case 21:
                return "true";
            case 22:
                return "null";
            case 23:
                return "undefined";
            default:
                return "simple";
            }
        }
        return "simple";
    }
}

static void note_here(vctx* c, uint32_t off, const char* fmt, ...) {
    if (c->quiet != 0) {
        return;
    }
    if (c->best_set && c->plen < c->best_len) {
        return;
    }
    c->best_set = 1;
    c->best_len = c->plen;
    c->best_off = off;
    memcpy(c->best_path, c->path, c->plen + 1);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->best_detail, sizeof(c->best_detail), fmt, ap);
    va_end(ap);
}

static void note_type_fail(vctx* c, uint32_t id, const cddl_type* t) {
    if (c->quiet != 0) {
        return;
    }
    char exp[80];
    snippet(c->schema->src, c->schema->src_len, t->off, t->len, exp, sizeof(exp));
    note_here(c, c->nodes[id].off, "expected %s, got %s", exp, node_kind(&c->nodes[id]));
}

static void note_ctl_fail(vctx* c, uint32_t id, const cddl_type* t) {
    if (c->quiet != 0) {
        return;
    }
    char exp[80];
    snippet(c->schema->src, c->schema->src_len, t->off, t->len, exp, sizeof(exp));
    note_here(c, c->nodes[id].off, "value fails constraint %s (got %s)", exp,
              node_kind(&c->nodes[id]));
}

static uint32_t path_save(vctx* c) {
    return c->plen;
}

static void path_restore(vctx* c, uint32_t n) {
    c->plen = n;
    c->path[n] = '\0';
}

static void path_raw(vctx* c, const char* s, size_t n) {
    size_t room = YEPTRIS_CDDL_PATH_MAX - 1 - c->plen;
    if (n > room) {
        n = room;
    }
    memcpy(c->path + c->plen, s, n);
    c->plen += (uint32_t)n;
    c->path[c->plen] = '\0';
}

static void path_index(vctx* c, uint32_t idx) {
    char b[24];
    int n = snprintf(b, sizeof(b), "/%u", idx);
    if (n > 0) {
        path_raw(c, b, (size_t)n);
    }
}

static void path_text(vctx* c, const unsigned char* p, uint32_t n) {
    path_raw(c, "/", 1);
    for (uint32_t k = 0; k < n; k++) {
        char ch = (char)p[k];
        if (ch == '~') {
            path_raw(c, "~0", 2);
        } else if (ch == '/') {
            path_raw(c, "~1", 2);
        } else {
            path_raw(c, &ch, 1);
        }
    }
}

static void path_key(vctx* c, const cnode* key, uint32_t pair_idx) {
    if (key->mt == 3) {
        path_text(c, key->data, key->data_len);
        return;
    }
    char b[32];
    int n;
    if (key->mt == 0) {
        n = snprintf(b, sizeof(b), "/%llu", (unsigned long long)key->arg);
    } else if (key->mt == 1) {
        if (key->arg == UINT64_MAX) {
            n = snprintf(b, sizeof(b), "/-18446744073709551616");
        } else {
            n = snprintf(b, sizeof(b), "/-%llu", (unsigned long long)(key->arg + 1));
        }
    } else {
        n = snprintf(b, sizeof(b), "/#%u", pair_idx);
    }
    if (n > 0) {
        path_raw(c, b, (size_t)n);
    }
}

/* ---- constant evaluation (controls and range endpoints) -------------- */

typedef enum { CK_NONE = 0, CK_UINT, CK_NINT, CK_FLOAT, CK_TEXT, CK_BYTES, CK_SIMPLE } ckind;

typedef struct {
    ckind k;
    uint64_t arg; /* CK_UINT value; CK_NINT argument (value = -1-arg); CK_SIMPLE value */
    double f;
    const char* p; /* CK_TEXT/CK_BYTES */
    uint32_t n;
} cconst;

static int const_int_of(const cconst* v, int* neg, int* big, uint64_t* mag) {
    if (v->k == CK_UINT) {
        *neg = 0;
        *big = 0;
        *mag = v->arg;
        return 1;
    }
    if (v->k == CK_NINT) {
        *neg = 1;
        *big = v->arg == UINT64_MAX ? 1 : 0;
        *mag = v->arg + 1;
        return 1;
    }
    return 0;
}

static long double const_to_ld(const cconst* v) {
    if (v->k == CK_FLOAT) {
        return (long double)v->f;
    }
    if (v->k == CK_UINT) {
        return (long double)v->arg;
    }
    if (v->k == CK_NINT) {
        if (v->arg == UINT64_MAX) {
            return -((long double)UINT64_MAX + 1.0L);
        }
        return -((long double)v->arg + 1.0L);
    }
    return 0.0L;
}

static int eval_const(vctx* c, const cddl_type* t, int depth, cconst* out);

/* dedent (RFC 9165 section 2.3): strip the common leading-space count
 * from every non-blank line; blank lines lose all leading spaces. */
static int dedent_span(vctx* c, const char* p, uint32_t n, const char** outp, uint32_t* outn) {
    uint32_t min_indent = UINT32_MAX;
    for (uint32_t i = 0; i < n;) {
        uint32_t line_start = i;
        uint32_t lead = 0;
        while (i < n && p[i] == ' ') {
            lead++;
            i++;
        }
        int blank = (i >= n || p[i] == '\n' || p[i] == '\r');
        if (!blank && lead < min_indent) {
            min_indent = lead;
        }
        while (i < n && p[i] != '\n') {
            i++;
        }
        if (i < n) {
            i++;
        }
        (void)line_start;
    }
    if (min_indent == UINT32_MAX) {
        min_indent = 0;
    }
    char* out = (char*)cddl_valloc(c, (size_t)n + 1);
    if (out == NULL) {
        return 0;
    }
    uint32_t on = 0;
    for (uint32_t i = 0; i < n;) {
        uint32_t lead = 0;
        while (i < n && p[i] == ' ' && lead < min_indent) {
            lead++;
            i++;
        }
        /* after removing min_indent spaces, skip any extra spaces only
         * on blank lines */
        uint32_t save = i;
        uint32_t extra = 0;
        while (i < n && p[i] == ' ') {
            extra++;
            i++;
        }
        int blank = (i >= n || p[i] == '\n' || p[i] == '\r');
        if (!blank) {
            i = save;
        }
        (void)extra;
        while (i < n && p[i] != '\n') {
            out[on++] = p[i++];
        }
        if (i < n) {
            out[on++] = p[i++];
        }
    }
    *outp = out;
    *outn = on;
    return 1;
}

static int eval_const(vctx* c, const cddl_type* t, int depth, cconst* out) {
    if (t == NULL || depth > CDDL_MAX_CONST_DEPTH) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    switch (t->kind) {
    case CT_UINT:
        out->k = CK_UINT;
        out->arg = t->arg;
        return 1;
    case CT_NINT:
        out->k = CK_NINT;
        out->arg = t->arg;
        return 1;
    case CT_FLOAT:
        out->k = CK_FLOAT;
        out->f = t->fval;
        return 1;
    case CT_TEXT:
        out->k = CK_TEXT;
        out->p = t->str.p;
        out->n = t->str.n;
        return 1;
    case CT_BYTES:
        out->k = CK_BYTES;
        out->p = t->str.p;
        out->n = t->str.n;
        return 1;
    case CT_IDENT: {
        /* generic parameter */
        for (cenv* e = c->env; e != NULL; e = e->prev) {
            for (uint32_t k = 0; k < e->rule->n_params; k++) {
                if (e->rule->params[k].n == t->str.n &&
                    memcmp(e->rule->params[k].p, t->str.p, t->str.n) == 0) {
                    if (k >= e->n) {
                        return 0;
                    }
                    return eval_const(c, e->args[k], depth + 1, out);
                }
            }
        }
        const cddl_rule* r = cddl_rule_find(c->schema, t->str.p, t->str.n);
        if (r != NULL) {
            if (r->is_group) {
                return 0;
            }
            return eval_const(c, r->type, depth + 1, out);
        }
        cddl_prelude cp = cddl_prelude_lookup(t->str.p, t->str.n);
        switch (cp) {
        case CP_FALSE:
            out->k = CK_SIMPLE;
            out->arg = 20;
            return 1;
        case CP_TRUE:
            out->k = CK_SIMPLE;
            out->arg = 21;
            return 1;
        case CP_NIL:
        case CP_NULL:
            out->k = CK_SIMPLE;
            out->arg = 22;
            return 1;
        case CP_UNDEFINED:
            out->k = CK_SIMPLE;
            out->arg = 23;
            return 1;
        default:
            return 0;
        }
    }
    case CT_CTL: {
        if (t->str.n != 4 && t->str.n != 3) {
            return 0;
        }
        int is_plus = t->str.n == 4 && memcmp(t->str.p, "plus", 4) == 0;
        int is_cat = t->str.n == 3 && memcmp(t->str.p, "cat", 3) == 0;
        int is_det = t->str.n == 3 && memcmp(t->str.p, "det", 3) == 0;
        if (!is_plus && !is_cat && !is_det) {
            return 0;
        }
        cconst a, b;
        if (!eval_const(c, t->inner, depth + 1, &a) || !eval_const(c, t->arg2, depth + 1, &b)) {
            return 0;
        }
        if (is_plus) {
            int an, bn;
            long double av = const_to_ld(&a), bv = const_to_ld(&b);
            int a_num = a.k == CK_UINT || a.k == CK_NINT || a.k == CK_FLOAT;
            int b_num = b.k == CK_UINT || b.k == CK_NINT || b.k == CK_FLOAT;
            (void)an;
            (void)bn;
            if (!a_num || !b_num) {
                return 0;
            }
            if (a.k == CK_FLOAT) {
                out->k = CK_FLOAT;
                out->f = (double)(av + bv);
                return 1;
            }
            if (b.k == CK_FLOAT) {
                /* sum converted to the target's (integer) type: floor */
                long double s = av + bv;
                if (s != s || s > 9.0e18L || s < -9.0e18L) {
                    return 0;
                }
                long double fl =
                    s >= 0 ? (long double)(long long)s
                           : (long double)((long long)s - (s == (long double)(long long)s ? 0 : 1));
                if (fl >= 0) {
                    out->k = CK_UINT;
                    out->arg = (uint64_t)fl;
                } else {
                    double mag = (double)(-fl);
                    out->k = CK_NINT;
                    out->arg = (uint64_t)mag - 1;
                }
                return 1;
            }
            /* integer + integer: exact sign-magnitude */
            int aneg, abig, bneg, bbig;
            uint64_t amag, bmag;
            if (!const_int_of(&a, &aneg, &abig, &amag) || !const_int_of(&b, &bneg, &bbig, &bmag)) {
                return 0;
            }
            int rneg = 0, rbig = 0;
            uint64_t rmag = 0;
            if (aneg == bneg) {
                if (abig || bbig) {
                    if (abig && bbig) {
                        return 0;
                    }
                    if ((abig && bmag != 0) || (bbig && amag != 0)) {
                        return 0;
                    }
                    rbig = 1;
                    rmag = 0;
                } else {
                    if (amag > UINT64_MAX - bmag) {
                        return 0;
                    }
                    rmag = amag + bmag;
                }
                rneg = aneg;
            } else {
                int aneg_big = abig, bneg_big = bbig;
                uint64_t am = amag, bm = bmag;
                int a_larger;
                if (aneg_big != bneg_big) {
                    a_larger = aneg_big;
                } else if (am != bm) {
                    a_larger = am > bm;
                } else {
                    out->k = CK_UINT;
                    out->arg = 0;
                    return 1;
                }
                const int lneg = aneg, lbig = aneg_big, sneg = bneg, sbig = bneg_big;
                const uint64_t lmag = am, smag = bm;
                if (!a_larger) {
                    rneg = sneg;
                    rmag = 0;
                    rbig = 0;
                    if (sbig) {
                        if (lmag == 0) {
                            rbig = 1;
                        } else {
                            rmag = (uint64_t)(0 - lmag);
                        }
                    } else {
                        rmag = smag - lmag;
                    }
                } else {
                    rneg = lneg;
                    rmag = 0;
                    rbig = 0;
                    if (lbig) {
                        if (smag == 0) {
                            rbig = 1;
                        } else {
                            rmag = (uint64_t)(0 - smag);
                        }
                    } else {
                        rmag = lmag - smag;
                    }
                }
            }
            if (rmag == 0 && !rbig) {
                out->k = CK_UINT;
                out->arg = 0;
            } else if (rneg) {
                out->k = CK_NINT;
                out->arg = rbig ? UINT64_MAX : rmag - 1;
            } else if (rbig) {
                return 0;
            } else {
                out->k = CK_UINT;
                out->arg = rmag;
            }
            return 1;
        }
        /* .cat / .det: string + string (text target yields text) */
        if ((a.k != CK_TEXT && a.k != CK_BYTES) || (b.k != CK_TEXT && b.k != CK_BYTES)) {
            return 0;
        }
        const char *ap = a.p, *bp = b.p;
        uint32_t an = a.n, bn = b.n;
        if (is_det) {
            const char* dp = NULL;
            uint32_t dn = 0;
            if (!dedent_span(c, ap, an, &dp, &dn)) {
                return 0;
            }
            ap = dp;
            an = dn;
            if (!dedent_span(c, bp, bn, &dp, &dn)) {
                return 0;
            }
            bp = dp;
            bn = dn;
        }
        uint32_t total = an + bn;
        char* dst = (char*)cddl_valloc(c, (size_t)total + 1);
        if (dst == NULL) {
            return 0;
        }
        if (an > 0) {
            memcpy(dst, ap, an);
        }
        if (bn > 0) {
            memcpy(dst + an, bp, bn);
        }
        if (a.k == CK_TEXT && !yep_utf8_validate((const unsigned char*)dst, total, NULL)) {
            return 0;
        }
        out->k = a.k;
        out->p = dst;
        out->n = total;
        return 1;
    }
    default:
        return 0;
    }
}

/* ---- matching: forward declarations ---------------------------------- */

static int match_type(vctx* c, uint32_t id, const cddl_type* t, int depth);

/* ---- environment binding --------------------------------------------- */

static int bind_env(cenv* frame, const cddl_rule* r, const cddl_type* ref) {
    if (ref->n_gargs != r->n_params || r->n_params > CDDL_MAX_ENV_ARGS) {
        return 0;
    }
    frame->rule = r;
    frame->n = ref->n_gargs;
    frame->prev = NULL;
    const cddl_type* a = ref->gargs;
    for (uint32_t k = 0; k < ref->n_gargs; k++) {
        if (a == NULL) {
            return 0;
        }
        frame->args[k] = a;
        a = a->gnext;
    }
    return 1;
}

static int rule_is_group(const yeptris_cddl* s, const cddl_rule* r, int depth) {
    if (r == NULL || depth > 8) {
        return 0;
    }
    if (r->is_group) {
        return 1;
    }
    if (r->type != NULL && r->type->kind == CT_IDENT) {
        const cddl_rule* tgt = cddl_rule_find(s, r->type->str.p, r->type->str.n);
        if (tgt != NULL) {
            return rule_is_group(s, tgt, depth + 1);
        }
    }
    return 0;
}

/* Follows a type-rule alias chain to the group rule it names (NULL when
 * the name is not a group). */
static const cddl_rule* group_rule_of(const yeptris_cddl* s, const cddl_rule* r, int depth) {
    if (r == NULL || depth > 8) {
        return NULL;
    }
    if (r->is_group) {
        return r;
    }
    if (r->type != NULL && r->type->kind == CT_IDENT) {
        const cddl_rule* tgt = cddl_rule_find(s, r->type->str.p, r->type->str.n);
        return group_rule_of(s, tgt, depth + 1);
    }
    return NULL;
}

static const cddl_group* unwrap_group_of(const yeptris_cddl* s, const cddl_rule* r, int depth) {
    if (r == NULL || depth > 8 || r->is_group) {
        return NULL;
    }
    if (r->type == NULL) {
        return NULL;
    }
    if (r->type->kind == CT_MAP || r->type->kind == CT_ARRAY) {
        return r->type->group;
    }
    if (r->type->kind == CT_IDENT) {
        const cddl_rule* tgt = cddl_rule_find(s, r->type->str.p, r->type->str.n);
        return unwrap_group_of(s, tgt, depth + 1);
    }
    return NULL;
}

/* Resolves a type against the environment: a generic parameter's
 * argument, or the rule's body (with a fresh env frame pushed). */
static int match_named(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    for (cenv* e = c->env; e != NULL; e = e->prev) {
        for (uint32_t k = 0; k < e->rule->n_params; k++) {
            if (e->rule->params[k].n == t->str.n &&
                memcmp(e->rule->params[k].p, t->str.p, t->str.n) == 0) {
                if (k >= e->n) {
                    return 0;
                }
                return match_type(c, id, e->args[k], depth + 1);
            }
        }
    }
    const cddl_rule* r = cddl_rule_find(c->schema, t->str.p, t->str.n);
    if (r != NULL) {
        if (r->is_group) {
            note_type_fail(c, id, t);
            return 0;
        }
        if (r->n_params > 0) {
            cenv frame;
            if (!bind_env(&frame, r, t)) {
                note_type_fail(c, id, t);
                return 0;
            }
            frame.prev = c->env;
            c->env = &frame;
            int ok = match_type(c, id, r->type, depth + 1);
            c->env = frame.prev;
            return ok;
        }
        return match_type(c, id, r->type, depth + 1);
    }
    cddl_prelude cp = cddl_prelude_lookup(t->str.p, t->str.n);
    if (cp != CP_NONE) {
        /* handled by match_prelude below */
        return -2;
    }
    if (t->str.n > 0 && t->str.p[0] == '$') {
        note_type_fail(c, id, t); /* an undefined socket matches nothing */
        return 0;
    }
    note_type_fail(c, id, t);
    return 0;
}

/* ---- prelude matching ------------------------------------------------- */

static uint32_t tag_child(const cnode* n, uint64_t tag) {
    if (n->mt == 6 && n->arg == tag) {
        return n->first;
    }
    return CDDL_NONE;
}

static int match_prelude(vctx* c, uint32_t id, cddl_prelude cp, int depth);

static int match_prelude_kids(vctx* c, uint32_t id, cddl_prelude first, cddl_prelude second,
                              int depth) {
    const cnode* n = &c->nodes[id];
    if (n->mt != 4 || n->count != 2) {
        return 0;
    }
    uint32_t a = n->first;
    uint32_t b = c->nodes[a].next;
    return match_prelude(c, a, first, depth + 1) && match_prelude(c, b, second, depth + 1);
}

static int match_prelude(vctx* c, uint32_t id, cddl_prelude cp, int depth) {
    if (++c->steps > CDDL_MAX_STEPS) {
        c->limit = 1;
        c->limit_detail = "validation complexity limit exceeded";
        return 0;
    }
    const cnode* n = &c->nodes[id];
    switch (cp) {
    case CP_ANY:
        return 1;
    case CP_UINT:
        return n->mt == 0;
    case CP_NINT:
        return n->mt == 1;
    case CP_INT:
        return n->mt == 0 || n->mt == 1;
    case CP_BSTR:
        return n->mt == 2;
    case CP_TSTR:
        return n->mt == 3;
    case CP_NUMBER:
        return n->mt == 0 || n->mt == 1 || (n->mt == 7 && n->is_float);
    case CP_FLOAT16:
        return n->mt == 7 && n->is_float && yep_cbor_float_width(n->fval) == 2;
    case CP_FLOAT32:
        return n->mt == 7 && n->is_float && yep_cbor_float_width(n->fval) <= 4;
    case CP_FLOAT64:
    case CP_FLOAT32_64:
    case CP_FLOAT:
        return n->mt == 7 && n->is_float;
    case CP_FLOAT16_32:
        return n->mt == 7 && n->is_float && yep_cbor_float_width(n->fval) <= 4;
    case CP_FALSE:
        return n->mt == 7 && !n->is_float && n->arg == 20;
    case CP_TRUE:
        return n->mt == 7 && !n->is_float && n->arg == 21;
    case CP_BOOL:
        return n->mt == 7 && !n->is_float && (n->arg == 20 || n->arg == 21);
    case CP_NIL:
    case CP_NULL:
        return n->mt == 7 && !n->is_float && n->arg == 22;
    case CP_UNDEFINED:
        return n->mt == 7 && !n->is_float && n->arg == 23;
    case CP_SIMPLE:
        return n->mt == 7 && !n->is_float;
    case CP_BIGUINT: {
        uint32_t k = tag_child(n, 2);
        return k != CDDL_NONE && c->nodes[k].mt == 2;
    }
    case CP_BIGNINT: {
        uint32_t k = tag_child(n, 3);
        return k != CDDL_NONE && c->nodes[k].mt == 2;
    }
    case CP_BIGINT: {
        uint32_t k = tag_child(n, 2);
        if (k != CDDL_NONE && c->nodes[k].mt == 2) {
            return 1;
        }
        k = tag_child(n, 3);
        return k != CDDL_NONE && c->nodes[k].mt == 2;
    }
    case CP_INTEGER:
        if (n->mt == 0 || n->mt == 1) {
            return 1;
        }
        {
            uint32_t k = tag_child(n, 2);
            if (k != CDDL_NONE && c->nodes[k].mt == 2) {
                return 1;
            }
            k = tag_child(n, 3);
            return k != CDDL_NONE && c->nodes[k].mt == 2;
        }
    case CP_UNSIGNED:
        if (n->mt == 0) {
            return 1;
        }
        {
            uint32_t k = tag_child(n, 2);
            return k != CDDL_NONE && c->nodes[k].mt == 2;
        }
    case CP_NEGATIVE:
        if (n->mt == 1) {
            return 1;
        }
        {
            uint32_t k = tag_child(n, 3);
            return k != CDDL_NONE && c->nodes[k].mt == 2;
        }
    case CP_TDATE: {
        uint32_t k = tag_child(n, 0);
        return k != CDDL_NONE && c->nodes[k].mt == 3;
    }
    case CP_TIME: {
        uint32_t k = tag_child(n, 1);
        return k != CDDL_NONE && match_prelude(c, k, CP_NUMBER, depth + 1);
    }
    case CP_DECFRAC: {
        uint32_t k = tag_child(n, 4);
        return k != CDDL_NONE && match_prelude_kids(c, k, CP_INT, CP_INTEGER, depth + 1);
    }
    case CP_BIGFLOAT: {
        uint32_t k = tag_child(n, 5);
        return k != CDDL_NONE && match_prelude_kids(c, k, CP_INT, CP_INTEGER, depth + 1);
    }
    case CP_EB64URL:
    case CP_EB64LEGACY:
    case CP_EB16:
    case CP_CBOR_ANY: {
        uint64_t tag = cp == CP_EB64URL      ? 21
                       : cp == CP_EB64LEGACY ? 22
                       : cp == CP_EB16       ? 23
                                             : 55799;
        return tag_child(n, tag) != CDDL_NONE;
    }
    case CP_ENCODED_CBOR: {
        uint32_t k = tag_child(n, 24);
        return k != CDDL_NONE && c->nodes[k].mt == 2;
    }
    case CP_URI: {
        uint32_t k = tag_child(n, 32);
        return k != CDDL_NONE && c->nodes[k].mt == 3;
    }
    case CP_B64URL: {
        uint32_t k = tag_child(n, 33);
        return k != CDDL_NONE && c->nodes[k].mt == 3;
    }
    case CP_B64LEGACY: {
        uint32_t k = tag_child(n, 34);
        return k != CDDL_NONE && c->nodes[k].mt == 3;
    }
    case CP_REGEXP_TAG: {
        uint32_t k = tag_child(n, 35);
        return k != CDDL_NONE && c->nodes[k].mt == 3;
    }
    case CP_MIME_MESSAGE: {
        uint32_t k = tag_child(n, 36);
        return k != CDDL_NONE && c->nodes[k].mt == 3;
    }
    default:
        return 0;
    }
}

/* ---- numeric helpers -------------------------------------------------- */

/* Compares two sign-magnitude integers; values up to 2^64 (big flag). */
static int int_cmp(int aneg, int abig, uint64_t amag, int bneg, int bbig, uint64_t bmag) {
    if (aneg != bneg) {
        return aneg ? -1 : 1;
    }
    int am = abig ? 2 : (amag != 0 ? 1 : 0);
    int bm = bbig ? 2 : (bmag != 0 ? 1 : 0);
    int c;
    if (am != bm) {
        c = am < bm ? -1 : 1;
    } else if (abig) {
        c = 0;
    } else if (amag != bmag) {
        c = amag < bmag ? -1 : 1;
    } else {
        c = 0;
    }
    return aneg ? -c : c;
}

/* Numeric view of an item: returns 0 when not numeric (simple/floats
 * excluded from ints). */
static int node_int(const cnode* n, int* neg, int* big, uint64_t* mag) {
    if (n->mt == 0) {
        *neg = 0;
        *big = 0;
        *mag = n->arg;
        return 1;
    }
    if (n->mt == 1) {
        *neg = 1;
        *big = n->arg == UINT64_MAX ? 1 : 0;
        *mag = n->arg + 1;
        return 1;
    }
    return 0;
}

static int node_num_ld(const cnode* n, long double* out, int* unordered) {
    *unordered = 0;
    if (n->mt == 0) {
        *out = (long double)n->arg;
        return 1;
    }
    if (n->mt == 1) {
        *out = n->arg == UINT64_MAX ? -((long double)UINT64_MAX + 1.0L)
                                    : -((long double)n->arg + 1.0L);
        return 1;
    }
    if (n->mt == 7 && n->is_float) {
        if (n->fval != n->fval) {
            *unordered = 1;
            *out = 0.0L;
            return 1;
        }
        *out = (long double)n->fval;
        return 1;
    }
    return 0;
}

static int const_numeric(const cconst* v) {
    return v->k == CK_UINT || v->k == CK_NINT || v->k == CK_FLOAT;
}

static int const_unordered(const cconst* v) {
    return v->k == CK_FLOAT && v->f != v->f;
}

static int numeric_cmp_node_const(vctx* c, uint32_t id, const cconst* v, int* unordered) {
    long double a;
    int ua = 0;
    if (!node_num_ld(&c->nodes[id], &a, &ua)) {
        return 2;
    }
    if (ua || const_unordered(v)) {
        *unordered = 1;
        return 2;
    }
    long double b = const_to_ld(v);
    *unordered = 0;
    return a < b ? -1 : a > b ? 1 : 0;
}

static int match_const_node(vctx* c, uint32_t id, const cconst* v) {
    const cnode* n = &c->nodes[id];
    switch (v->k) {
    case CK_UINT:
        return n->mt == 0 && n->arg == v->arg;
    case CK_NINT:
        return n->mt == 1 && n->arg == v->arg;
    case CK_FLOAT:
        return n->mt == 7 && n->is_float && n->fval == v->f;
    case CK_TEXT:
        return n->mt == 3 && n->data_len == v->n && (v->n == 0 || memcmp(n->data, v->p, v->n) == 0);
    case CK_BYTES:
        return n->mt == 2 && n->data_len == v->n && (v->n == 0 || memcmp(n->data, v->p, v->n) == 0);
    case CK_SIMPLE:
        return n->mt == 7 && !n->is_float && n->arg == v->arg;
    default:
        return 0;
    }
}

static int value_equals_const(vctx* c, uint32_t id, const cconst* v) {
    if (const_numeric(v)) {
        long double a;
        int ua = 0;
        if (node_num_ld(&c->nodes[id], &a, &ua)) {
            if (ua || const_unordered(v)) {
                return 0;
            }
            return a == const_to_ld(v);
        }
        return 0;
    }
    return match_const_node(c, id, v);
}

/* ---- controls --------------------------------------------------------- */

static int match_value_uint(vctx* c, uint64_t value, const cddl_type* ctl, int depth) {
    /* a synthetic uint item: matched through the ordinary type matcher */
    uint32_t id = node_add(c);
    if (id == CDDL_NONE) {
        return 0;
    }
    cnode* n = &c->nodes[id];
    n->mt = 0;
    n->arg = value;
    n->first = CDDL_NONE;
    n->last = CDDL_NONE;
    n->next = CDDL_NONE;
    int ok = match_type(c, id, ctl, depth + 1);
    /* The synthetic node is never referenced again: hand the slot back
     * (the matcher never points into this id beyond the call). */
    if (c->nnodes == id + 1) {
        c->nnodes = id;
    }
    return ok;
}

static int match_size(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    if (!match_type(c, id, t->inner, depth + 1)) {
        return 0;
    }
    const cnode* n = &c->nodes[id];
    if (n->mt == 2 || n->mt == 3) {
        if (!match_value_uint(c, n->data_len, t->arg2, depth)) {
            note_ctl_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    if (n->mt == 0) {
        uint64_t v = c->nodes[id].arg;
        uint64_t bytes = 0;
        while (v != 0) {
            bytes++;
            v >>= 8;
        }
        if (!match_value_uint(c, bytes, t->arg2, depth)) {
            note_ctl_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    note_ctl_fail(c, id, t);
    return 0;
}

static int match_bits(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    if (!match_type(c, id, t->inner, depth + 1)) {
        return 0;
    }
    const cnode* n = &c->nodes[id];
    if (n->mt == 2) {
        const unsigned char* p = n->data;
        uint32_t len = n->data_len;
        for (uint32_t bi = 0; bi < len; bi++) {
            unsigned v = p[bi];
            for (unsigned k = 0; k < 8; k++) {
                if ((v & (1u << k)) != 0) {
                    if (!match_value_uint(c, (uint64_t)bi * 8u + k, t->arg2, depth)) {
                        note_ctl_fail(c, id, t);
                        return 0;
                    }
                }
            }
        }
        return 1;
    }
    if (n->mt == 0) {
        uint64_t v = n->arg;
        uint64_t pos = 0;
        while (v != 0) {
            if ((v & 1u) != 0) {
                if (!match_value_uint(c, pos, t->arg2, depth)) {
                    note_ctl_fail(c, id, t);
                    return 0;
                }
            }
            v >>= 1;
            pos++;
        }
        return 1;
    }
    note_ctl_fail(c, id, t);
    return 0;
}

static int match_regexp(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    if (!match_type(c, id, t->inner, depth + 1)) {
        return 0;
    }
    const cnode* n = &c->nodes[id];
    if (n->mt != 3) {
        note_ctl_fail(c, id, t);
        return 0;
    }
    cconst pat;
    if (!eval_const(c, t->arg2, 0, &pat) || pat.k != CK_TEXT) {
        note_ctl_fail(c, id, t);
        return 0;
    }
    /* XSD regexps match the whole string: anchor the shared kernel */
    size_t plen = pat.n;
    if (plen > (size_t)UINT32_MAX - 6) { /* the kernel's pattern length is uint32_t */
        c->oom = 1;
        return 0;
    }
    char* buf = (char*)malloc(plen + 8);
    if (buf == NULL) {
        c->oom = 1;
        return 0;
    }
    buf[0] = '^';
    buf[1] = '(';
    buf[2] = '?';
    buf[3] = ':';
    if (plen > 0) {
        memcpy(buf + 4, pat.p, plen);
    }
    buf[4 + plen] = ')';
    buf[5 + plen] = '$';
    int rc = yep_re_search(buf, (uint32_t)(plen + 6), (const char*)n->data, n->data_len);
    free(buf);
    if (rc != 1) {
        note_ctl_fail(c, id, t);
        return 0;
    }
    return 1;
}

static int match_cbor(vctx* c, uint32_t id, const cddl_type* t, int depth, int sequence) {
    if (!match_type(c, id, t->inner, depth + 1)) {
        return 0;
    }
    const cnode* n = &c->nodes[id];
    if (n->mt != 2) {
        note_ctl_fail(c, id, t);
        return 0;
    }
    const unsigned char* data = n->data;
    size_t dlen = n->data_len;
    uint32_t off = n->off;
    if (!sequence) {
        size_t ip = 0;
        uint32_t eid = CDDL_NONE;
        if (!build_item(c, data, dlen, &ip, &eid, depth + 1, 0) || ip != dlen) {
            c->bstatus = YEPTRIS_OK; /* an invalid embed is a mismatch, not input error */
            note_ctl_fail(c, id, t);
            return 0;
        }
        if (!match_type(c, eid, t->arg2, depth + 1)) {
            note_ctl_fail(c, id, t);
            return 0;
        }
        (void)off;
        return 1;
    }
    /* .cborseq: decode the items, wrap as an array, match the controller */
    uint32_t first = CDDL_NONE, last = CDDL_NONE, prev = CDDL_NONE;
    uint32_t count = 0;
    size_t ip = 0;
    while (ip < dlen) {
        uint32_t eid = CDDL_NONE;
        if (!build_item(c, data, dlen, &ip, &eid, depth + 1, 0)) {
            c->bstatus = YEPTRIS_OK;
            note_ctl_fail(c, id, t);
            return 0;
        }
        if (prev != CDDL_NONE) {
            c->nodes[prev].next = eid;
        } else {
            first = eid;
        }
        prev = eid;
        last = eid;
        count++;
    }
    uint32_t aid = node_add(c);
    if (aid == CDDL_NONE) {
        return 0;
    }
    cnode* an = &c->nodes[aid];
    an->mt = 4;
    an->first = first;
    an->last = last;
    an->count = count;
    an->next = CDDL_NONE;
    an->off = off;
    if (!match_type(c, aid, t->arg2, depth + 1)) {
        note_ctl_fail(c, id, t);
        return 0;
    }
    return 1;
}

static int match_ctl(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    cddl_str op = t->str;
#define OP_IS(lit) ((size_t)op.n == sizeof(lit) - 1 && memcmp(op.p, lit, sizeof(lit) - 1) == 0)
    if (OP_IS("size")) {
        return match_size(c, id, t, depth);
    }
    if (OP_IS("bits")) {
        return match_bits(c, id, t, depth);
    }
    if (OP_IS("regexp")) {
        return match_regexp(c, id, t, depth);
    }
    if (OP_IS("cbor")) {
        return match_cbor(c, id, t, depth, 0);
    }
    if (OP_IS("cborseq")) {
        return match_cbor(c, id, t, depth, 1);
    }
    if (OP_IS("and") || OP_IS("within")) {
        return match_type(c, id, t->inner, depth + 1) && match_type(c, id, t->arg2, depth + 1);
    }
    if (OP_IS("feature")) {
        /* RFC 9165 section 4: an annotation; the instance validates
         * against the target type unchanged. */
        return match_type(c, id, t->inner, depth + 1);
    }
    if (OP_IS("plus") || OP_IS("cat") || OP_IS("det")) {
        cconst cv;
        if (!eval_const(c, t, 0, &cv) || !match_const_node(c, id, &cv)) {
            note_ctl_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    int is_lt = OP_IS("lt");
    int is_le = OP_IS("le");
    int is_gt = OP_IS("gt");
    int is_ge = OP_IS("ge");
    int is_eq = OP_IS("eq");
    int is_ne = OP_IS("ne") || OP_IS("default");
    if (is_lt || is_le || is_gt || is_ge || is_eq || is_ne) {
        if (!match_type(c, id, t->inner, depth + 1)) {
            return 0;
        }
        cconst v;
        if (!eval_const(c, t->arg2, 0, &v)) {
            note_ctl_fail(c, id, t);
            return 0;
        }
        if (is_eq || is_ne) {
            int eq = value_equals_const(c, id, &v);
            int ok = is_eq ? eq : !eq;
            if (!ok) {
                note_ctl_fail(c, id, t);
            }
            return ok;
        }
        int unordered = 0;
        int cmp = numeric_cmp_node_const(c, id, &v, &unordered);
        if (cmp == 2) {
            note_ctl_fail(c, id, t);
            return 0;
        }
        int ok = is_lt ? cmp < 0 : is_le ? cmp <= 0 : is_gt ? cmp > 0 : cmp >= 0;
        if (!ok) {
            note_ctl_fail(c, id, t);
        }
        return ok;
    }
#undef OP_IS
    note_ctl_fail(c, id, t);
    return 0;
}

/* ---- ranges ----------------------------------------------------------- */

static int match_range(vctx* c, uint32_t id, const cddl_type* t) {
    cconst lo, hi;
    if (!eval_const(c, t->inner, 0, &lo) || !eval_const(c, t->arg2, 0, &hi)) {
        note_type_fail(c, id, t);
        return 0;
    }
    int lo_float = lo.k == CK_FLOAT;
    int hi_float = hi.k == CK_FLOAT;
    int lo_int = lo.k == CK_UINT || lo.k == CK_NINT;
    int hi_int = hi.k == CK_UINT || hi.k == CK_NINT;
    const cnode* n = &c->nodes[id];
    if (lo_float && hi_float) {
        if (n->mt != 7 || !n->is_float || n->fval != n->fval) {
            note_type_fail(c, id, t);
            return 0;
        }
        double v = n->fval;
        int ok = v >= lo.f && (t->excl ? v < hi.f : v <= hi.f) && lo.f <= hi.f;
        if (!ok) {
            note_type_fail(c, id, t);
        }
        return ok;
    }
    if (lo_int && hi_int) {
        int nneg, nbig;
        uint64_t nmag;
        if (!node_int(n, &nneg, &nbig, &nmag)) {
            note_type_fail(c, id, t);
            return 0;
        }
        int lneg, lbig, hneg, hbig;
        uint64_t lmag, hmag;
        const_int_of(&lo, &lneg, &lbig, &lmag);
        const_int_of(&hi, &hneg, &hbig, &hmag);
        int c1 = int_cmp(nneg, nbig, nmag, lneg, lbig, lmag);
        int c2 = int_cmp(nneg, nbig, nmag, hneg, hbig, hmag);
        int ok = c1 >= 0 && (t->excl ? c2 < 0 : c2 <= 0) &&
                 int_cmp(lneg, lbig, lmag, hneg, hbig, hmag) <= 0;
        if (!ok) {
            note_type_fail(c, id, t);
        }
        return ok;
    }
    note_type_fail(c, id, t);
    return 0;
}

/* ---- enumeration &(...) ----------------------------------------------- */

static int enum_group_match(vctx* c, uint32_t id, const cddl_group* g, int depth);
static int enum_value_match(vctx* c, uint32_t id, const cddl_type* t, int depth);

static int enum_entries_match(vctx* c, uint32_t id, const cddl_entry* e, int depth) {
    for (; e != NULL; e = e->next) {
        if (e->group != NULL) {
            if (enum_group_match(c, id, e->group, depth + 1)) {
                return 1;
            }
            continue;
        }
        if (e->value == NULL) {
            continue;
        }
        if (e->key == NULL && e->value->kind == CT_IDENT) {
            const cddl_rule* r = cddl_rule_find(c->schema, e->value->str.p, e->value->str.n);
            const cddl_rule* gr = group_rule_of(c->schema, r, 0);
            if (gr != NULL) {
                cenv frame;
                cenv* old = c->env;
                if (gr->n_params > 0 && bind_env(&frame, gr, e->value)) {
                    frame.prev = old;
                    c->env = &frame;
                }
                int ok = enum_group_match(c, id, gr->group, depth + 1);
                c->env = old;
                if (ok) {
                    return 1;
                }
                continue;
            }
            if (r == NULL && e->value->str.n > 0 && e->value->str.p[0] == '$' &&
                e->value->str.n > 1 && e->value->str.p[1] == '$') {
                continue; /* undefined group socket */
            }
        }
        if (enum_value_match(c, id, e->value, depth + 1)) {
            return 1;
        }
    }
    return 0;
}

static int enum_choice_match(vctx* c, uint32_t id, const cddl_choice* ch, int depth) {
    return enum_entries_match(c, id, ch->entries, depth);
}

static int enum_group_match(vctx* c, uint32_t id, const cddl_group* g, int depth) {
    if (g == NULL || depth > 64) {
        return 0;
    }
    for (const cddl_choice* ch = g->choices; ch != NULL; ch = ch->next) {
        if (enum_choice_match(c, id, ch, depth + 1)) {
            return 1;
        }
    }
    return 0;
}

static int enum_value_match(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    return match_type(c, id, t, depth + 1);
}

/* ---- entry resolution (group vs value) -------------------------------- */

typedef struct {
    const cddl_group* group; /* non-NULL: match as a group */
    int empty_group;         /* undefined $$socket: no choice matches */
    cenv frame;
    int frame_used;
    const cddl_type* value; /* non-NULL: match as a value type */
} eres;

static const cddl_group empty_socket_group = {NULL, NULL, 0, 0, 0};

static int resolve_entry(vctx* c, const cddl_entry* e, eres* r, int depth) {
    memset(r, 0, sizeof(*r));
    if (e->key != NULL) {
        if (e->group != NULL || e->value == NULL) {
            return 0; /* keyed group is not a valid entry */
        }
        r->value = e->value;
        return 1;
    }
    if (e->group != NULL) {
        r->group = e->group;
        return 1;
    }
    if (e->value == NULL) {
        return 0;
    }
    if (e->value->kind == CT_IDENT) {
        /* a generic parameter used as an entry is a value type */
        for (cenv* en = c->env; en != NULL; en = en->prev) {
            for (uint32_t k = 0; k < en->rule->n_params; k++) {
                if (en->rule->params[k].n == e->value->str.n &&
                    memcmp(en->rule->params[k].p, e->value->str.p, e->value->str.n) == 0) {
                    r->value = e->value;
                    return 1;
                }
            }
        }
        const cddl_rule* rule = cddl_rule_find(c->schema, e->value->str.p, e->value->str.n);
        if (rule != NULL && rule_is_group(c->schema, rule, 0)) {
            if (rule->is_group) {
                r->group = rule->group;
                if (rule->n_params > 0) {
                    if (!bind_env(&r->frame, rule, e->value)) {
                        return 0;
                    }
                    r->frame_used = 1;
                }
                return 1;
            }
            /* alias to a group rule: follow */
            const cddl_rule* tgt = rule;
            for (int hop = 0; hop < 8 && tgt != NULL && !tgt->is_group && tgt->type != NULL &&
                              tgt->type->kind == CT_IDENT;
                 hop++) {
                tgt = cddl_rule_find(c->schema, tgt->type->str.p, tgt->type->str.n);
            }
            if (tgt != NULL && tgt->is_group) {
                r->group = tgt->group;
                return 1;
            }
        }
        if (rule == NULL && e->value->str.n > 1 && e->value->str.p[0] == '$' &&
            e->value->str.p[1] == '$') {
            r->group = &empty_socket_group;
            r->empty_group = 1;
            return 1;
        }
        r->value = e->value;
        return 1;
    }
    if (e->value->kind == CT_UNWRAP) {
        const cddl_rule* rule = cddl_rule_find(c->schema, e->value->str.p, e->value->str.n);
        if (rule != NULL) {
            const cddl_group* g = unwrap_group_of(c->schema, rule, 0);
            if (g != NULL) {
                r->group = g;
                return 1;
            }
        }
        r->value = e->value; /* tag unwrap / prelude tag: match_type handles it */
        return 1;
    }
    r->value = e->value;
    (void)depth;
    return 1;
}

/* ---- map matching ----------------------------------------------------- */

typedef struct {
    vctx* c;
    uint32_t map_id;
    const uint32_t* kids; /* 2*npairs child ids: k0,v0,k1,v1,... */
    uint32_t npairs;
    uint8_t* used;
    uint32_t* undo; /* claimed pair indices */
    uint32_t nundo;
    uint32_t ucap;
} mstate;

static int ms_claim(mstate* ms, uint32_t p) {
    if (ms->used[p]) {
        return 0;
    }
    if (ms->nundo >= ms->ucap) {
        uint32_t cap = ms->ucap ? ms->ucap * 2 : 16;
        uint32_t* nu = (uint32_t*)realloc(ms->undo, (size_t)cap * sizeof(uint32_t));
        if (nu == NULL) {
            ms->c->oom = 1;
            return 0;
        }
        ms->undo = nu;
        ms->ucap = cap;
    }
    ms->used[p] = 1;
    ms->undo[ms->nundo++] = p;
    return 1;
}

static void ms_rollback(mstate* ms, uint32_t mark) {
    while (ms->nundo > mark) {
        ms->used[ms->undo[--ms->nundo]] = 0;
    }
}

static int map_group(vctx* c, mstate* ms, const cddl_group* g, int depth);
static int map_entries(vctx* c, mstate* ms, const cddl_entry* e, int depth);

static int note_missing_key(vctx* c, uint32_t map_id, const cddl_type* key) {
    uint32_t save = path_save(c);
    char kb[64];
    snippet(c->schema->src, c->schema->src_len, key->off, key->len, kb, sizeof(kb));
    if (key->kind == CT_TEXT) {
        path_text(c, (const unsigned char*)key->str.p, key->str.n);
    } else if (key->kind == CT_UINT || key->kind == CT_NINT) {
        path_raw(c, "/", 1);
        if (key->kind == CT_NINT) {
            path_raw(c, "-", 1);
        }
        char nb[32];
        snprintf(nb, sizeof(nb), "%llu",
                 (unsigned long long)(key->kind == CT_NINT ? key->arg + 1 : key->arg));
        path_raw(c, nb, strlen(nb));
    }
    note_here(c, c->nodes[map_id].off, "missing required key %s", kb);
    path_restore(c, save);
    return 0;
}

/* One keyed pair entry (cut or not) with occurrence [lo, hi]. */
static int map_entry_keyed(vctx* c, mstate* ms, const cddl_entry* e, int depth) {
    uint32_t np = ms->npairs;
    uint32_t* cand = (uint32_t*)malloc((size_t)(np ? np : 1) * sizeof(uint32_t));
    if (cand == NULL) {
        c->oom = 1;
        return 0;
    }
    uint32_t nc = 0;
    for (uint32_t p = 0; p < np; p++) {
        if (ms->used[p]) {
            continue;
        }
        uint32_t kid = ms->kids[p * 2];
        uint32_t vid = ms->kids[p * 2 + 1];
        c->quiet++;
        int km = match_type(c, kid, e->key, depth + 1);
        c->quiet--;
        if (!km) {
            continue;
        }
        uint32_t save = path_save(c);
        path_key(c, &c->nodes[kid], p);
        int vm = match_type(c, vid, e->value, depth + 1);
        path_restore(c, save);
        if (e->cut) {
            if (!vm) {
                free(cand);
                return 0; /* the cut locks the pair to this entry: no fallthrough */
            }
            cand[nc++] = p;
        } else if (vm) {
            cand[nc++] = p;
        }
    }
    if (e->cut) {
        if ((uint64_t)nc < e->lo || (uint64_t)nc > e->hi) {
            free(cand);
            if (nc == 0) {
                note_missing_key(c, ms->map_id, e->key);
            }
            return 0;
        }
        uint32_t mark = ms->nundo;
        for (uint32_t k = 0; k < nc; k++) {
            if (!ms_claim(ms, cand[k])) {
                free(cand);
                return 0;
            }
        }
        free(cand);
        if (map_entries(c, ms, e->next, depth)) {
            return 1;
        }
        ms_rollback(ms, mark);
        return 0;
    }
    if ((uint64_t)nc < e->lo) {
        free(cand);
        note_missing_key(c, ms->map_id, e->key);
        return 0;
    }
    /* PEG greedy: claim as many matching pairs as the occurrence allows;
     * a failed continuation does not hand them back (RFC 8610 App. A). */
    uint64_t k = e->hi == YEP_CDDL_INF ? (uint64_t)nc : (uint64_t)nc < e->hi ? nc : e->hi;
    for (uint64_t q = 0; q < k; q++) {
        if (!ms_claim(ms, cand[q])) {
            free(cand);
            return 0;
        }
    }
    free(cand);
    return map_entries(c, ms, e->next, depth);
}

/* One group entry repeated greedily (PEG): each pass matches the group
 * once; a pass that claims no pair ends the repetition without failing
 * an optional (lo == 0) entry. */
static int map_rep_group(vctx* c, mstate* ms, const cddl_group* grp, const cddl_entry* e,
                         int depth) {
    uint64_t count = 0;
    while (count < e->hi) {
        uint32_t mark = ms->nundo;
        if (!map_group(c, ms, grp, depth + 1)) {
            ms_rollback(ms, mark);
            break;
        }
        if (ms->nundo == mark) {
            ms_rollback(ms, mark); /* zero-width group: stop, avoid a loop */
            if (count < e->lo) {
                count = e->lo;
            }
            break;
        }
        count++;
    }
    if (count < e->lo) {
        return 0;
    }
    return map_entries(c, ms, e->next, depth);
}

static int map_entries(vctx* c, mstate* ms, const cddl_entry* e, int depth) {
    if (e == NULL) {
        return 1;
    }
    if (depth > CDDL_MAX_DEPTH) {
        c->limit = 1;
        c->limit_detail = "validation recursion depth exceeded";
        return 0;
    }
    if (++c->steps > CDDL_MAX_STEPS) {
        c->limit = 1;
        c->limit_detail = "validation complexity limit exceeded";
        return 0;
    }
    eres r;
    if (!resolve_entry(c, e, &r, depth)) {
        return 0;
    }
    if (r.group != NULL) {
        if (r.empty_group) {
            /* an undefined group socket is an empty group choice */
            if (e->lo == 0) {
                return map_entries(c, ms, e->next, depth);
            }
            return 0;
        }
        cenv* old = c->env;
        if (r.frame_used) {
            r.frame.prev = old;
            c->env = &r.frame;
        }
        int ok = map_rep_group(c, ms, r.group, e, depth);
        c->env = old;
        return ok;
    }
    if (e->key == NULL) {
        return 0; /* unkeyed type entries match arrays only (RFC 8610 C) */
    }
    return map_entry_keyed(c, ms, e, depth);
}

static int map_group(vctx* c, mstate* ms, const cddl_group* g, int depth) {
    if (g == NULL) {
        return 0;
    }
    for (const cddl_choice* ch = g->choices; ch != NULL; ch = ch->next) {
        uint32_t mark = ms->nundo;
        if (map_entries(c, ms, ch->entries, depth + 1)) {
            return 1;
        }
        ms_rollback(ms, mark);
    }
    return 0;
}

static int match_map_node(vctx* c, uint32_t id, const cddl_group* g, int depth) {
    const cnode* n = &c->nodes[id];
    uint32_t np = n->count;
    if (np > 1000000u) {
        c->limit = 1;
        c->limit_detail = "map is too large to validate";
        return 0;
    }
    uint32_t* kids = NULL;
    if (np > 0) {
        kids = (uint32_t*)malloc((size_t)np * 2 * sizeof(uint32_t));
        if (kids == NULL) {
            c->oom = 1;
            return 0;
        }
        uint32_t child = n->first;
        for (uint32_t k = 0; k < np * 2; k++) {
            if (child == CDDL_NONE) {
                free(kids);
                return 0;
            }
            kids[k] = child;
            child = c->nodes[child].next;
        }
    }
    uint8_t* used = (uint8_t*)calloc(np ? np : 1, 1);
    if (used == NULL) {
        free(kids);
        c->oom = 1;
        return 0;
    }
    mstate ms;
    memset(&ms, 0, sizeof(ms));
    ms.c = c;
    ms.map_id = id;
    ms.kids = kids;
    ms.npairs = np;
    ms.used = used;
    uint32_t off = c->nodes[id].off;
    int ok = map_group(c, &ms, g, depth);
    if (ok && ms.nundo != np) {
        /* leftover pairs: point at the first unconsumed one */
        uint32_t p = 0;
        while (p < np && used[p]) {
            p++;
        }
        ok = 0;
        if (p < np) {
            uint32_t save = path_save(c);
            path_key(c, &c->nodes[kids[p * 2]], p);
            note_here(c, c->nodes[kids[p * 2]].off, "unexpected key");
            path_restore(c, save);
        }
    }
    if (!ok && !c->best_set) {
        note_here(c, off, "map does not match the group");
    }
    free(ms.undo);
    free(used);
    free(kids);
    if (c->oom) {
        return 0;
    }
    return ok;
}

/* ---- array matching --------------------------------------------------- */

typedef struct {
    vctx* c;
    const uint32_t* kids;
    uint32_t n;
} astate;

static int arr_group(vctx* c, astate* st, uint32_t pos, const cddl_group* g, int depth,
                     uint32_t* out);
static int arr_choice(vctx* c, astate* st, uint32_t pos, const cddl_entry* e, int depth,
                      uint32_t* out);

static int arr_rep_value(vctx* c, astate* st, uint32_t pos, const cddl_entry* e, int depth,
                         uint32_t* out) {
    uint32_t k = 0;
    while (pos + k < st->n && (uint64_t)k < e->hi) {
        uint32_t save = path_save(c);
        path_index(c, pos + k);
        int m = match_type(c, st->kids[pos + k], e->value, depth + 1);
        path_restore(c, save);
        if (!m) {
            break;
        }
        k++;
    }
    if ((uint64_t)k < e->lo) {
        return 0;
    }
    return arr_choice(c, st, pos + k, e->next, depth, out);
}

static int arr_rep_group(vctx* c, astate* st, uint32_t pos, const cddl_group* grp, int depth,
                         const cddl_entry* e, uint32_t* out) {
    uint64_t count = 0;
    uint32_t cur = pos;
    while (count < e->hi) {
        uint32_t np = 0;
        if (!arr_group(c, st, cur, grp, depth + 1, &np)) {
            break;
        }
        if (np == cur) {
            if (count < e->lo) {
                count = e->lo; /* zero-width match satisfies the lower bound */
            }
            break;
        }
        cur = np;
        count++;
    }
    if (count < e->lo) {
        return 0;
    }
    return arr_choice(c, st, cur, e->next, depth, out);
}

static int arr_choice(vctx* c, astate* st, uint32_t pos, const cddl_entry* e, int depth,
                      uint32_t* out) {
    if (e == NULL) {
        *out = pos;
        return 1;
    }
    if (depth > CDDL_MAX_DEPTH) {
        c->limit = 1;
        c->limit_detail = "validation recursion depth exceeded";
        return 0;
    }
    if (++c->steps > CDDL_MAX_STEPS) {
        c->limit = 1;
        c->limit_detail = "validation complexity limit exceeded";
        return 0;
    }
    eres r;
    if (!resolve_entry(c, e, &r, depth)) {
        return 0;
    }
    if (r.group != NULL) {
        if (r.empty_group) {
            if (e->lo == 0) {
                return arr_choice(c, st, pos, e->next, depth, out);
            }
            return 0;
        }
        cenv* old = c->env;
        if (r.frame_used) {
            r.frame.prev = old;
            c->env = &r.frame;
        }
        int ok = arr_rep_group(c, st, pos, r.group, depth, e, out);
        c->env = old;
        return ok;
    }
    return arr_rep_value(c, st, pos, e, depth, out);
}

static int arr_group(vctx* c, astate* st, uint32_t pos, const cddl_group* g, int depth,
                     uint32_t* out) {
    if (g == NULL) {
        return 0;
    }
    for (const cddl_choice* ch = g->choices; ch != NULL; ch = ch->next) {
        uint32_t p = 0;
        if (arr_choice(c, st, pos, ch->entries, depth + 1, &p)) {
            *out = p;
            return 1;
        }
    }
    return 0;
}

static int match_array_node(vctx* c, uint32_t id, const cddl_group* g, int depth) {
    const cnode* n = &c->nodes[id];
    uint32_t ne = n->count;
    uint32_t* kids = NULL;
    if (ne > 0) {
        kids = (uint32_t*)malloc((size_t)ne * sizeof(uint32_t));
        if (kids == NULL) {
            c->oom = 1;
            return 0;
        }
        uint32_t child = n->first;
        for (uint32_t k = 0; k < ne; k++) {
            if (child == CDDL_NONE) {
                free(kids);
                return 0;
            }
            kids[k] = child;
            child = c->nodes[child].next;
        }
    }
    astate st;
    st.c = c;
    st.kids = kids;
    st.n = ne;
    uint32_t end = 0;
    int ok = arr_group(c, &st, 0, g, depth, &end);
    if (ok && end != ne) {
        uint32_t save = path_save(c);
        path_index(c, end);
        note_here(c, c->nodes[kids[end]].off, "unexpected array entry");
        path_restore(c, save);
        ok = 0;
    }
    if (!ok && !c->best_set) {
        note_here(c, c->nodes[id].off, "array does not match the group");
    }
    free(kids);
    return ok;
}

/* ---- type matching ---------------------------------------------------- */

static int match_prim(vctx* c, uint32_t id, const cddl_type* t) {
    const cnode* n = &c->nodes[id];
    if (n->mt != t->mt) {
        note_type_fail(c, id, t);
        return 0;
    }
    if (!t->has_ai) {
        return 1;
    }
    uint64_t h = t->arg;
    if (t->mt == 6) {
        if (n->arg != h) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    if (t->mt == 7) {
        int ok = 0;
        if (h <= 23) {
            ok = !n->is_float && n->arg == h;
        } else if (h >= 32 && h <= 255) {
            ok = !n->is_float && n->arg == h;
        } else if (h == 24) {
            ok = !n->is_float && n->ai == 24;
        } else if (h == 25) {
            ok = n->is_float && yep_cbor_float_width(n->fval) == 2;
        } else if (h == 26) {
            ok = n->is_float && yep_cbor_float_width(n->fval) <= 4;
        } else if (h == 27) {
            ok = n->is_float;
        }
        if (!ok) {
            note_type_fail(c, id, t);
        }
        return ok;
    }
    /* major types 0..5: the head-number is the wire additional information */
    if (n->ai != h) {
        note_type_fail(c, id, t);
        return 0;
    }
    return 1;
}

static int match_type(vctx* c, uint32_t id, const cddl_type* t, int depth) {
    if (t == NULL) {
        return 0;
    }
    if (depth > CDDL_MAX_DEPTH) {
        c->limit = 1;
        c->limit_detail = "validation recursion depth exceeded";
        return 0;
    }
    if (++c->steps > CDDL_MAX_STEPS) {
        c->limit = 1;
        c->limit_detail = "validation complexity limit exceeded";
        return 0;
    }
    switch (t->kind) {
    case CT_ANY:
        return 1;
    case CT_PRIM:
        return match_prim(c, id, t);
    case CT_TAG: {
        const cnode* n = &c->nodes[id];
        if (n->mt != 6 || (t->has_ai && n->arg != t->arg)) {
            note_type_fail(c, id, t);
            return 0;
        }
        return match_type(c, n->first, t->inner, depth + 1);
    }
    case CT_UINT: {
        const cnode* n = &c->nodes[id];
        if (n->mt != 0 || n->arg != t->arg) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    case CT_NINT: {
        const cnode* n = &c->nodes[id];
        if (n->mt != 1 || n->arg != t->arg) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    case CT_FLOAT: {
        const cnode* n = &c->nodes[id];
        if (n->mt != 7 || !n->is_float || n->fval != t->fval) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    case CT_TEXT: {
        const cnode* n = &c->nodes[id];
        if (n->mt != 3 || n->data_len != t->str.n ||
            (t->str.n > 0 && memcmp(n->data, t->str.p, t->str.n) != 0)) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    case CT_BYTES: {
        const cnode* n = &c->nodes[id];
        if (n->mt != 2 || n->data_len != t->str.n ||
            (t->str.n > 0 && memcmp(n->data, t->str.p, t->str.n) != 0)) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    case CT_CHOICE: {
        for (const cddl_type* a = t->alt; a != NULL; a = a->alt) {
            if (match_type(c, id, a, depth + 1)) {
                return 1;
            }
        }
        note_type_fail(c, id, t);
        return 0;
    }
    case CT_ARRAY: {
        if (c->nodes[id].mt != 4) {
            note_type_fail(c, id, t);
            return 0;
        }
        return match_array_node(c, id, t->group, depth);
    }
    case CT_MAP: {
        if (c->nodes[id].mt != 5) {
            note_type_fail(c, id, t);
            return 0;
        }
        return match_map_node(c, id, t->group, depth);
    }
    case CT_RANGE:
        return match_range(c, id, t);
    case CT_CTL:
        return match_ctl(c, id, t, depth);
    case CT_IDENT: {
        int r = match_named(c, id, t, depth);
        if (r != -2) {
            return r;
        }
        cddl_prelude cp = cddl_prelude_lookup(t->str.p, t->str.n);
        if (!match_prelude(c, id, cp, depth)) {
            note_type_fail(c, id, t);
            return 0;
        }
        return 1;
    }
    case CT_UNWRAP: {
        const cddl_rule* rule = cddl_rule_find(c->schema, t->str.p, t->str.n);
        if (rule != NULL) {
            if (rule->type != NULL && rule->type->kind == CT_TAG) {
                return match_type(c, id, rule->type->inner, depth + 1);
            }
            if (rule->type != NULL && rule->type->kind == CT_IDENT) {
                const cddl_rule* tgt = rule;
                for (int hop = 0;
                     hop < 8 && tgt != NULL && tgt->type != NULL && tgt->type->kind == CT_IDENT;
                     hop++) {
                    tgt = cddl_rule_find(c->schema, tgt->type->str.p, tgt->type->str.n);
                }
                if (tgt != NULL && tgt->type != NULL && tgt->type->kind == CT_TAG) {
                    return match_type(c, id, tgt->type->inner, depth + 1);
                }
            }
        }
        cddl_prelude cp = cddl_prelude_lookup(t->str.p, t->str.n);
        switch (cp) {
        case CP_TDATE:
            return match_prelude(c, id, CP_TSTR, depth);
        case CP_TIME:
            return match_prelude(c, id, CP_NUMBER, depth);
        case CP_BIGUINT:
        case CP_BIGNINT:
        case CP_ENCODED_CBOR:
            return match_prelude(c, id, CP_BSTR, depth);
        case CP_URI:
        case CP_B64URL:
        case CP_B64LEGACY:
        case CP_REGEXP_TAG:
        case CP_MIME_MESSAGE:
            return match_prelude(c, id, CP_TSTR, depth);
        case CP_CBOR_ANY:
            return 1;
        default:
            break;
        }
        note_type_fail(c, id, t);
        return 0;
    }
    case CT_ENUM: {
        c->quiet++;
        int ok;
        if (t->group != NULL) {
            ok = enum_group_match(c, id, t->group, depth + 1);
        } else {
            const cddl_rule* rule = cddl_rule_find(c->schema, t->str.p, t->str.n);
            const cddl_rule* gr = group_rule_of(c->schema, rule, 0);
            if (gr != NULL) {
                cenv frame;
                cenv* old = c->env;
                if (gr->n_params > 0 && bind_env(&frame, gr, t)) {
                    frame.prev = old;
                    c->env = &frame;
                }
                ok = enum_group_match(c, id, gr->group, depth + 1);
                c->env = old;
            } else {
                ok = 0;
            }
        }
        c->quiet--;
        if (!ok) {
            note_type_fail(c, id, t);
        }
        return ok;
    }
    default:
        return 0;
    }
}

/* ---- public API -------------------------------------------------------- */

YEPTRIS_API YeptrisStatus yeptris_cddl_validate(const yeptris_cddl* schema, const void* buf,
                                                size_t len, yeptris_cddl_diag* diag) {
    if (diag != NULL) {
        memset(diag, 0, sizeof(*diag));
    }
    if (schema == NULL || (buf == NULL && len != 0) || schema->root == NULL ||
        schema->root->is_group) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0, "cddl validate: bad arguments");
        return YEPTRIS_ERROR_ARG;
    }
    vctx c;
    memset(&c, 0, sizeof(c));
    c.schema = schema;
    c.bstatus = YEPTRIS_OK;
    const unsigned char* b = (const unsigned char*)buf;
    if (len == 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "cddl validate: empty CBOR input: truncated head at byte 0");
        return YEPTRIS_ERROR_PARSE;
    }
    size_t ip = 0;
    uint32_t root = CDDL_NONE;
    YeptrisStatus st = YEPTRIS_OK;
    if (!build_item(&c, b, len, &ip, &root, 0, 0)) {
        st = c.oom ? YEPTRIS_ERROR_MEMORY : c.bstatus;
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, c.berr_off, "%s at byte %zu",
                      c.berr_msg[0] ? c.berr_msg : "malformed CBOR", c.berr_off);
        goto done;
    }
    if (ip != len) {
        st = YEPTRIS_ERROR_PARSE;
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, ip,
                      "trailing bytes after the CBOR data item at byte %zu", ip);
        goto done;
    }
    {
        const cddl_rule* root_rule = schema->root;
        int ok = 0;
        if (root_rule->n_params > 0) {
            ok = 0; /* a generic root with unbound parameters cannot validate */
        } else {
            ok = match_type(&c, root, root_rule->type, 0);
        }
        if (c.oom) {
            st = YEPTRIS_ERROR_MEMORY;
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                          "cddl validate: out of memory");
            goto done;
        }
        if (!ok) {
            st = YEPTRIS_ERROR_SCHEMA;
            const char* path = c.best_path[0] != '\0' ? c.best_path : "$";
            const char* detail = c.best_detail[0] != '\0' ? c.best_detail
                                 : c.limit                ? c.limit_detail
                                                          : "does not match the root rule";
            uint32_t off = c.best_set ? c.best_off : 0;
            if (diag != NULL) {
                snprintf(diag->path, sizeof(diag->path), "%s", c.best_path);
                snprintf(diag->detail, sizeof(diag->detail), "%s", detail);
                diag->offset = off;
            }
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, off,
                          "CDDL validation failed at %s: %s (byte %u)", path, detail, off);
            goto done;
        }
        st = YEPTRIS_OK;
    }
done:
    free(c.nodes);
    void* ch = c.chunks;
    while (ch != NULL) {
        void* nx = *(void**)ch;
        free(ch);
        ch = nx;
    }
    return st;
}
