/* jsstream.c — the streaming / early-fail JSON Schema face (issue #2021).
 *
 * The compiled-schema evaluator (jsonschema.c) walks an instance DOM:
 * it needs random access (uniqueItems, contains, the annotation model)
 * and only reports after the parse built the tree. This TU is the
 * streaming twin for the deterministic keyword subset: it rides the
 * parser's event walk (the same sink-entry seam the family lane's
 * stream.c uses — the same front-end, the same positions), validates
 * each value as its events arrive, and ABORTS THE PARSE at the FIRST
 * violation (early fail: the report holds that one diagnostic).
 *
 * THE SUBSET. A schema is STREAMABLE when the compiled stream plan
 * (kwindex.c) says so: every applied schema node uses only keywords
 * whose verdict is decidable from the instance's event order —
 *   type, const/enum (scalar-shaped values), minimum/maximum/
 *   exclusiveMinimum/exclusiveMaximum/multipleOf,
 *   minLength/maxLength/pattern/format,
 *   properties/patternProperties/additionalProperties/required/
 *   minProperties/maxProperties/dependentRequired, items/prefixItems/
 *   minItems/maxItems, allOf, $ref (statically resolved), boolean
 *   schemas.
 * Everything else (anyOf/oneOf/not/if/then/else, dependentSchemas,
 * unevaluated*, uniqueItems, contains, propertyNames, $dynamicRef, a
 * non-scalar const/enum, an unresolvable $ref, a same-location ref
 * cycle) makes the root NON-streamable: yeptris_schema_streamable()
 * answers 0 and yeptris_schema_validate_stream() runs the eager route
 * instead. The same fallback catches input shapes the event walk cannot
 * reproduce incrementally — YAML aliases, complex mapping keys, a
 * duplicate mapping key, a multi-document stream, an allocation
 * failure: the partial streaming state is discarded and the eager
 * evaluator runs on the original bytes. VERDICTS ARE THEREFORE ALWAYS
 * THE EAGER EVALUATOR'S — streaming only changes WHEN the verdict is
 * known (and, for a streamable schema with a JSON-shaped instance, how
 * much of the input was parsed before the first violation aborted it).
 *
 * Diagnostics: the same code rail, JSON-pointer paths, line/col/offset
 * law and report cap as the eager route; the detail strings are the
 * eager evaluator's. The reported diagnostic is the first violation in
 * document order — the eager route enumerates every miss, so the two
 * reports can differ in which miss comes first (and the stream face
 * stops at the first); the VALID/INVALID verdicts agree by
 * construction and by the suite differential gate.
 *
 * Memory: the walk's scratch (frames, path buffer, line index) is one
 * arena of yep_alloc calls freed on every exit; the report is the
 * caller's, freed with yeptris_validate_report_free. The bytes are the
 * parse front-end's (transcoded/normalized copies die with the run) —
 * the report borrows nothing. */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <yeptris/validate.h>

#include "../common/regexp.h"
#include "../doc.h"
#include "../memory/allocator.h"
#include "../parse/events.h"
#include "../parse/numbers.h"
#include "internal.h"

/* One open collection's streaming state. */
typedef struct {
    const char* p;
    uint32_t len;
    uint8_t present;
} st_name;

typedef struct {
    const char* tp;
    uint32_t tl;
    const char* dp;
    uint32_t dl;
    uint8_t trig, dep;
} st_dr;

typedef struct {
    uint8_t kind; /* 0 = sequence, 1 = mapping */
    uint8_t first_seen;
    uint8_t expect_key; /* map: the next event is a key */
    uint8_t from_map;   /* the parent is a map: its expect_key flips on close */
    uint8_t path_pushed;
    uint8_t has_false; /* a false-schema layer applies at this value */
    uint8_t false_done;
    uint8_t c_code; /* a const/enum the value cannot equal: 0 none, else the diag code */
    uint8_t c_done;
    uint8_t t_bad; /* the collection's type word is not allowed by a layer */
    uint8_t t_done;
    uint32_t c_members; /* enum member count for the detail */
    char t_want[24];    /* the expected type word (the eager detail's first word) */
    uint32_t first_off;
    size_t path_mark;
    uint32_t* layers;
    uint32_t nlayers;
    /* map: the pending key's child layers + path mark */
    uint32_t* pend;
    uint32_t npend;
    size_t pend_mark;
    /* map: pair count, required names, dependentRequired entries, key hashes */
    uint32_t pairs;
    st_name* req;
    uint32_t nreq, req_cap;
    st_dr* dr;
    uint32_t ndr, dr_cap;
    uint64_t* kh;
    uint32_t kh_cap, kh_n;
    /* sequence: item index */
    uint32_t index;
} st_frame;

typedef struct {
    yep_vctx v;
    const yep_schema_view* sv;
    st_frame* frames;
    int depth, fcap;
    const char* input_base;
    int saw_doc;
    int root_pending;
    int root_init;
    uint32_t root_layers[JS_EXP_MAX];
    uint32_t nroot;
    int failed;
    int fallback;
} js_st;

/* ---- schema-side reads (the eager evaluator's helpers, on the plan) ------ */

static const yep_dnode* gnode(const js_st* s, uint32_t gid) {
    if (s->sv->units == NULL || gid == UINT32_MAX) {
        return NULL;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    if (u >= s->sv->units->n) {
        return NULL;
    }
    return yep_dom_node(s->sv->units->u[u].dom, YEP_JS_GID_NODE(gid));
}

static yep_view gview(const js_st* s, uint32_t gid, const yep_dnode* n) {
    yep_view v = {NULL, 0};
    if (n == NULL || gid == UINT32_MAX) {
        return v;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    if (u >= s->sv->units->n) {
        return v;
    }
    return yep_dom_view(s->sv->units->u[u].dom, n->value);
}

/* schema_word's read: a string-tagged scalar view, 0 otherwise. */
static int sv_word(const js_st* s, uint32_t gid, const char** p, uint32_t* len) {
    const yep_dnode* n = gnode(s, gid);
    if (n == NULL || n->kind != YEP_DOM_SCALAR || yep_validate_scalar_tag(n) != YEPTRIS_TAG_STR) {
        return 0;
    }
    yep_view v = gview(s, gid, n);
    if (v.p == NULL) {
        return 0;
    }
    *p = v.p;
    *len = v.len;
    return 1;
}

/* schema_number's read: an int/float scalar, 0 otherwise. */
static int sv_number(const js_st* s, uint32_t gid, double* out) {
    const yep_dnode* n = gnode(s, gid);
    if (n == NULL || n->kind != YEP_DOM_SCALAR) {
        return 0;
    }
    uint8_t tag = yep_validate_scalar_tag(n);
    if (tag != YEPTRIS_TAG_INT && tag != YEPTRIS_TAG_FLOAT) {
        return 0;
    }
    yep_view v = gview(s, gid, n);
    int64_t iv = 0;
    if (v.p != NULL && yep_num_i64(v.p, v.len, &iv) == 0) {
        *out = (double)iv;
        return 1;
    }
    return v.p != NULL && yep_num_f64(v.p, v.len, out) == 0;
}

/* schema_truth's read: a mapping or the boolean scalars. */
static int sv_truth(const js_st* s, uint32_t gid, int* is_false) {
    const yep_dnode* n = gnode(s, gid);
    *is_false = 0;
    if (n == NULL) {
        return 0;
    }
    if (n->kind == YEP_DOM_MAPPING) {
        *is_false = 0;
        return 1;
    }
    if (n->kind == YEP_DOM_SCALAR && yep_validate_scalar_tag(n) == YEPTRIS_TAG_BOOL) {
        yep_view v = gview(s, gid, n);
        *is_false = (v.len == 5 && v.p != NULL && memcmp(v.p, "false", 5) == 0);
        return 1;
    }
    return 0;
}

/* kw_schema's read: the keyword's value when it is a readable schema. */
static int sv_kw_schema(const js_st* s, uint32_t gid, uint32_t kid, uint32_t* val_out,
                        int* is_false) {
    uint32_t val;
    if (!js_kwidx_get(s->sv->kw, gid, kid, &val) || val == UINT32_MAX) {
        return 0;
    }
    if (!sv_truth(s, val, is_false)) {
        return 0;
    }
    *val_out = val;
    return 1;
}

static size_t name_copy(char* buf, size_t cap, const char* p, size_t len) {
    size_t cl = len < cap - 1 ? len : cap - 1;
    if (cl > 0 && p != NULL) {
        memcpy(buf, p, cl);
    }
    buf[cl] = '\0';
    return cl;
}

static int bytes_eq(const char* a, uint32_t al, const char* b, uint32_t bl) {
    return al == bl && (al == 0 || memcmp(a, b, al) == 0);
}

/* ---- scratch growth ------------------------------------------------------- */

static int grow_buf(void** p, uint32_t* cap, uint32_t need, size_t elem) {
    if (need <= *cap) {
        return 1;
    }
    uint32_t c = *cap ? *cap : 8;
    while (c < need) {
        c *= 2;
    }
    void* np = yep_alloc(yep_system_allocator(), (size_t)c * elem);
    if (np == NULL) {
        return 0;
    }
    if (*p != NULL) {
        memcpy(np, *p, (size_t)(*cap) * elem);
        yep_free(yep_system_allocator(), *p);
    }
    *p = np;
    *cap = c;
    return 1;
}

/* ---- diagnostics (the one emit point: every emit is the early fail) ------ */

static void st_emit(js_st* s, uint32_t code, uint32_t off, const char* fmt, ...) {
    char detail[YEPTRIS_DIAG_DETAIL_MAX];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(detail, sizeof(detail), fmt, ap);
    va_end(ap);
    yep_validate_emit(&s->v, (int)code, off, "%s", detail);
    s->failed = 1;
}

/* ---- scalar facts from one event ------------------------------------------ */

typedef struct {
    uint8_t tag;
    yep_view val;
    uint32_t off;
    const char* word;
    int integer;
    int is_num;
    double num;
    int is_str;
    uint32_t chars;
} st_scalar;

static uint32_t st_off(const js_st* s, const yep_view* value) {
    if (value->len > 0 && value->p != NULL && s->input_base != NULL &&
        (const char*)value->p >= s->input_base) {
        return (uint32_t)((const char*)value->p - s->input_base);
    }
    return UINT32_MAX;
}

static void st_scalar_facts(const js_st* s, const yep_event* ev, st_scalar* f) {
    memset(f, 0, sizeof(*f));
    f->tag = yep_validate_tag_of(ev->tag_id, ev->tag.len > 0,
                                 ev->implicit || ev->style == YEP_STYLE_PLAIN);
    f->val = ev->value;
    if (f->val.len > 0 && f->val.p == NULL) {
        f->val.p = "";
    }
    f->off = st_off(s, &ev->value);
    f->word = "string";
    switch (f->tag) {
    case YEPTRIS_TAG_NULL:
        f->word = "null";
        break;
    case YEPTRIS_TAG_BOOL:
        f->word = "boolean";
        break;
    case YEPTRIS_TAG_INT:
        f->word = "integer";
        f->integer = 1;
        break;
    case YEPTRIS_TAG_FLOAT: {
        double dv = 0;
        if (yep_num_f64(f->val.p, f->val.len, &dv) == 0) {
            const int in_i64 = dv >= -9223372036854775808.0 && dv < 9223372036854775808.0;
            if (in_i64 ? dv == (double)(int64_t)dv : dv == dv) {
                f->word = "integer";
                f->integer = 1;
            } else {
                f->word = "number";
            }
        } else {
            f->word = "number";
        }
        break;
    }
    case YEPTRIS_TAG_STR: {
        f->is_str = 1;
        for (uint32_t i = 0; i < f->val.len; i++) {
            f->chars += ((((unsigned char)f->val.p[i]) & 0xC0) != 0x80);
        }
        break;
    }
    default:
        f->word = "string";
        break;
    }
    if (f->tag == YEPTRIS_TAG_INT || f->tag == YEPTRIS_TAG_FLOAT) {
        int64_t iv = 0;
        if (f->val.p != NULL && yep_num_i64(f->val.p, f->val.len, &iv) == 0) {
            f->num = (double)iv;
            f->is_num = 1;
        } else if (f->val.p != NULL && yep_num_f64(f->val.p, f->val.len, &f->num) == 0) {
            f->is_num = 1;
        }
    }
}

/* The scalar equality law (yep_validate_node_equal's scalar arm): numbers
 * compare by value regardless of int/float tag, everything else needs
 * the same tag and bytes. */
static int st_scalar_equal(const st_scalar* f, const js_st* s, uint32_t sgid) {
    const yep_dnode* n = gnode(s, sgid);
    if (n == NULL || n->kind != YEP_DOM_SCALAR) {
        return 0;
    }
    uint8_t stab = yep_validate_scalar_tag(n);
    yep_view sv = gview(s, sgid, n);
    const char* sp = sv.len > 0 && sv.p != NULL ? sv.p : "";
    const char* fp = f->val.len > 0 && f->val.p != NULL ? f->val.p : "";
    int numa = f->tag == YEPTRIS_TAG_INT || f->tag == YEPTRIS_TAG_FLOAT;
    int numb = stab == YEPTRIS_TAG_INT || stab == YEPTRIS_TAG_FLOAT;
    if (numa != numb) {
        return 0;
    }
    if (numa) {
        int64_t ia = 0, ib = 0;
        int oka = yep_num_i64(fp, f->val.len, &ia) == 0;
        int okb = yep_num_i64(sp, sv.len, &ib) == 0;
        if (oka && okb) {
            return ia == ib;
        }
        double fa = 0, fb = 0;
        if (yep_num_f64(fp, f->val.len, &fa) == 0 && yep_num_f64(sp, sv.len, &fb) == 0) {
            return fa == fb;
        }
        return 0;
    }
    if (f->tag != stab) {
        return 0;
    }
    return bytes_eq(fp, f->val.len, sp, sv.len);
}

/* ---- the scalar keyword checks (the eager order) -------------------------- */

static void st_eval_scalar(js_st* s, const uint32_t* layers, uint32_t nl, const st_scalar* f) {
    const js_kwidx* k = s->sv->kw;
    for (uint32_t li = 0; li < nl && !s->failed && !s->fallback; li++) {
        uint32_t gid = layers[li];
        if (js_kwidx_is_false(k, gid)) {
            st_emit(s, YEPTRIS_DIAG_FALSE_SCHEMA, f->off, "the schema is false here");
            return;
        }
        const yep_dnode* n = gnode(s, gid);
        if (n == NULL || n->kind != YEP_DOM_MAPPING) {
            continue;
        }
        uint32_t voc = js_kwidx_vocab(k, gid);
        int voc_val = (voc & YEP_JS_VOC_VALIDATION) != 0;

        /* type */
        if (voc_val) {
            uint32_t tv;
            if (js_kwidx_get(k, gid, JS_KW_TYPE, &tv) && tv != UINT32_MAX) {
                const yep_dnode* tn = gnode(s, tv);
                const char* word = NULL;
                uint32_t wl = 0;
                int have = 0, matched = 0;
                if (tn != NULL && tn->kind == YEP_DOM_SCALAR && sv_word(s, tv, &word, &wl)) {
                    have = 1;
                    matched = (strlen(f->word) == wl && memcmp(f->word, word, wl) == 0);
                    if (!matched && wl == 6 && memcmp(word, "number", 6) == 0 && f->integer) {
                        matched = 1;
                    }
                } else if (tn != NULL && tn->kind == YEP_DOM_SEQUENCE) {
                    have = 1;
                    uint32_t ut = YEP_JS_GID_UNIT(tv);
                    uint32_t ch = tn->first_child;
                    while (ch != UINT32_MAX && !matched) {
                        const yep_dnode* cn = gnode(s, YEP_JS_GID(ut, ch));
                        const char* w2 = NULL;
                        uint32_t l2 = 0;
                        if (sv_word(s, YEP_JS_GID(ut, ch), &w2, &l2)) {
                            matched = (strlen(f->word) == l2 && memcmp(f->word, w2, l2) == 0);
                            if (!matched && l2 == 6 && memcmp(w2, "number", 6) == 0 && f->integer) {
                                matched = 1;
                            }
                        }
                        ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                    }
                }
                if (have && !matched) {
                    char want[24];
                    size_t cl = wl < sizeof(want) - 1 ? wl : sizeof(want) - 1;
                    if (cl > 0 && word != NULL) {
                        memcpy(want, word, cl);
                    }
                    want[cl] = '\0';
                    st_emit(s, YEPTRIS_DIAG_TYPE, f->off, "expected %s, got %s", want, f->word);
                    return;
                }
            }
        }

        /* const / enum */
        if (voc_val) {
            uint32_t cv;
            if (js_kwidx_get(k, gid, JS_KW_CONST, &cv) && cv != UINT32_MAX &&
                gnode(s, cv) != NULL) {
                if (!st_scalar_equal(f, s, cv)) {
                    st_emit(s, YEPTRIS_DIAG_CONST, f->off, "value is not the constant");
                    return;
                }
            }
            uint32_t ev;
            if (js_kwidx_get(k, gid, JS_KW_ENUM, &ev) && ev != UINT32_MAX) {
                const yep_dnode* en = gnode(s, ev);
                if (en != NULL && en->kind == YEP_DOM_SEQUENCE) {
                    int found = 0;
                    uint32_t members = 0;
                    uint32_t ue = YEP_JS_GID_UNIT(ev);
                    uint32_t ch = en->first_child;
                    while (ch != UINT32_MAX) {
                        members++;
                        if (!found && st_scalar_equal(f, s, YEP_JS_GID(ue, ch))) {
                            found = 1;
                        }
                        const yep_dnode* cn = gnode(s, YEP_JS_GID(ue, ch));
                        ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                    }
                    if (!found) {
                        st_emit(s, YEPTRIS_DIAG_ENUM, f->off, "value is not one of %u enum members",
                                members);
                        return;
                    }
                }
            }
        }

        /* the numeric bounds */
        if (voc_val && f->is_num) {
            double iv = f->num;
            uint32_t mv;
            if (js_kwidx_get(k, gid, JS_KW_MINIMUM, &mv) && mv != UINT32_MAX) {
                double b;
                if (sv_number(s, mv, &b) && iv < b) {
                    st_emit(s, YEPTRIS_DIAG_MINIMUM, f->off, "%g is less than the minimum %g", iv,
                            b);
                    return;
                }
            }
            if (js_kwidx_get(k, gid, JS_KW_MAXIMUM, &mv) && mv != UINT32_MAX) {
                double b;
                if (sv_number(s, mv, &b) && iv > b) {
                    st_emit(s, YEPTRIS_DIAG_MAXIMUM, f->off, "%g is greater than the maximum %g",
                            iv, b);
                    return;
                }
            }
            if (js_kwidx_get(k, gid, JS_KW_EXCLUSIVE_MINIMUM, &mv) && mv != UINT32_MAX) {
                double b;
                if (sv_number(s, mv, &b) && iv <= b) {
                    st_emit(s, YEPTRIS_DIAG_EXCLUSIVE_MINIMUM, f->off, "%g is not greater than %g",
                            iv, b);
                    return;
                }
            }
            if (js_kwidx_get(k, gid, JS_KW_EXCLUSIVE_MAXIMUM, &mv) && mv != UINT32_MAX) {
                double b;
                if (sv_number(s, mv, &b) && iv >= b) {
                    st_emit(s, YEPTRIS_DIAG_EXCLUSIVE_MAXIMUM, f->off, "%g is not less than %g", iv,
                            b);
                    return;
                }
            }
            if (js_kwidx_get(k, gid, JS_KW_MULTIPLE_OF, &mv) && mv != UINT32_MAX) {
                double m;
                if (sv_number(s, mv, &m)) {
                    double q = iv / m;
                    int ok = (q == q) && (q - q == 0);
                    if (ok) {
                        double aq = q < 0 ? -q : q;
                        ok = aq >= 9007199254740992.0 || q == (double)(int64_t)q;
                    }
                    if (!ok) {
                        st_emit(s, YEPTRIS_DIAG_MULTIPLE_OF, f->off, "%g is not a multiple of %g",
                                iv, m);
                        return;
                    }
                }
            }
        }

        /* string length + pattern */
        if (voc_val && f->is_str) {
            uint32_t mv;
            if (js_kwidx_get(k, gid, JS_KW_MIN_LENGTH, &mv) && mv != UINT32_MAX) {
                double b;
                if (sv_number(s, mv, &b) && (double)f->chars < b) {
                    st_emit(s, YEPTRIS_DIAG_MIN_LENGTH, f->off, "length %u is shorter than %g",
                            f->chars, b);
                    return;
                }
            }
            if (js_kwidx_get(k, gid, JS_KW_MAX_LENGTH, &mv) && mv != UINT32_MAX) {
                double b;
                if (sv_number(s, mv, &b) && (double)f->chars > b) {
                    st_emit(s, YEPTRIS_DIAG_MAX_LENGTH, f->off, "length %u is longer than %g",
                            f->chars, b);
                    return;
                }
            }
            uint32_t pv;
            if (js_kwidx_get(k, gid, JS_KW_PATTERN, &pv) && pv != UINT32_MAX) {
                const char* pat = NULL;
                uint32_t pl = 0;
                if (sv_word(s, pv, &pat, &pl)) {
                    int rc = yep_re_cache_search(s->sv->cache, pat, pl,
                                                 f->val.p != NULL ? f->val.p : "", f->val.len);
                    if (rc == 0) {
                        st_emit(s, YEPTRIS_DIAG_PATTERN, f->off, "does not match the pattern");
                        return;
                    }
                }
            }
        }

        /* format (vocabulary- or option-asserted) */
        {
            uint32_t fv;
            if (js_kwidx_get(k, gid, JS_KW_FORMAT, &fv) && fv != UINT32_MAX) {
                uint32_t voc2 = js_kwidx_vocab(k, gid);
                int asserted = s->sv->force_format || (voc2 & YEP_JS_VOC_FORMAT_ASSERTION) != 0;
                if (asserted) {
                    const char* fname = NULL;
                    uint32_t fnl = 0;
                    if (sv_word(s, fv, &fname, &fnl) && f->is_str) {
                        int rc = yep_js_format_check(fname, fnl, f->val.p != NULL ? f->val.p : "",
                                                     f->val.len);
                        if (rc == 0 || (rc < 0 && (voc2 & YEP_JS_VOC_FORMAT_ASSERTION) != 0)) {
                            char namebuf[48];
                            name_copy(namebuf, sizeof(namebuf), fname, fnl);
                            st_emit(s, YEPTRIS_DIAG_FORMAT, f->off, "is not a valid \"%s\"",
                                    namebuf);
                            return;
                        }
                    }
                }
            }
        }
    }
}

/* ---- the frame stack ------------------------------------------------------ */

static void frame_free(st_frame* fr) {
    const yep_allocator* sys = yep_system_allocator();
    yep_free(sys, fr->layers);
    yep_free(sys, fr->pend);
    yep_free(sys, fr->req);
    yep_free(sys, fr->dr);
    yep_free(sys, fr->kh);
    memset(fr, 0, sizeof(*fr));
}

/* Appends gid's layer list to fr->pend (fr->npend entries live in a
 * chunked growable buffer: npend + npend_cap encoded by grow_buf). */
typedef struct st_layers {
    uint32_t* p;
    uint32_t n, cap;
} st_layers;

static int layers_append(js_st* s, st_layers* l, uint32_t gid) {
    uint32_t tmp[JS_EXP_MAX];
    uint32_t n = js_kwidx_expand(s->sv->kw, gid, tmp, JS_EXP_MAX);
    if (n == 0) {
        s->fallback = 1;
        return 0;
    }
    if (!grow_buf((void**)&l->p, &l->cap, l->n + n, sizeof(uint32_t))) {
        s->fallback = 1;
        return 0;
    }
    memcpy(l->p + l->n, tmp, (size_t)n * sizeof(uint32_t));
    l->n += n;
    return 1;
}

/* The `type` keyword against a fixed instance word ("object"/"array"
 * for a collection): 1 when the keyword is unreadable or allows the
 * word, 0 when it forbids it (*want_out receives the eager detail's
 * first word — the scalar form's word, "" for a list form). */
static int st_type_allows(const js_st* s, uint32_t gid, const char* cword, char* want_out,
                          size_t wantcap) {
    const js_kwidx* k = s->sv->kw;
    uint32_t tv;
    want_out[0] = '\0';
    if (!js_kwidx_get(k, gid, JS_KW_TYPE, &tv) || tv == UINT32_MAX) {
        return 1;
    }
    const yep_dnode* tn = gnode(s, tv);
    if (tn == NULL) {
        return 1;
    }
    size_t cl = strlen(cword);
    const char* word = NULL;
    uint32_t wl = 0;
    if (tn->kind == YEP_DOM_SCALAR && sv_word(s, tv, &word, &wl)) {
        size_t c = wl < wantcap - 1 ? wl : wantcap - 1;
        memcpy(want_out, word, c);
        want_out[c] = '\0';
        return wl == cl && memcmp(word, cword, cl) == 0;
    }
    if (tn->kind == YEP_DOM_SEQUENCE) {
        uint32_t ut = YEP_JS_GID_UNIT(tv);
        uint32_t ch = tn->first_child;
        while (ch != UINT32_MAX) {
            const char* w2 = NULL;
            uint32_t l2 = 0;
            if (sv_word(s, YEP_JS_GID(ut, ch), &w2, &l2) && l2 == cl &&
                memcmp(w2, cword, cl) == 0) {
                return 1;
            }
            const yep_dnode* cn = gnode(s, YEP_JS_GID(ut, ch));
            ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
        }
        return 0;
    }
    return 1; /* unreadable: ignored, per 2020-12 */
}

/* Opens a collection frame: copies the layer list, initializes the map
 * state (required names, dependentRequired entries). 0 on failure
 * (fallback set). */
static int st_push(js_st* s, uint8_t kind, const uint32_t* layers, uint32_t nl, int path_pushed,
                   size_t mark, int from_map) {
    if (s->depth >= YEP_DOM_MAX_DEPTH) {
        s->fallback = 1; /* the eager route's depth guard owns this */
        return 0;
    }
    if (s->depth >= s->fcap) {
        uint32_t cap = s->fcap ? (uint32_t)s->fcap * 2 : 8;
        st_frame* nf = yep_alloc(yep_system_allocator(), (size_t)cap * sizeof(*nf));
        if (nf == NULL) {
            s->fallback = 1;
            return 0;
        }
        if (s->depth > 0) {
            memcpy(nf, s->frames, (size_t)s->depth * sizeof(*nf));
        }
        yep_free(yep_system_allocator(), s->frames);
        s->frames = nf;
        s->fcap = (int)cap;
    }
    st_frame* fr = &s->frames[s->depth];
    memset(fr, 0, sizeof(*fr));
    fr->kind = kind;
    fr->path_pushed = (uint8_t)path_pushed;
    fr->path_mark = mark;
    fr->from_map = (uint8_t)from_map;
    fr->first_off = UINT32_MAX;
    if (nl > 0) {
        fr->layers = yep_alloc(yep_system_allocator(), (size_t)nl * sizeof(uint32_t));
        if (fr->layers == NULL) {
            s->fallback = 1;
            frame_free(fr);
            return 0;
        }
        memcpy(fr->layers, layers, (size_t)nl * sizeof(uint32_t));
        fr->nlayers = nl;
    }
    for (uint32_t i = 0; i < nl; i++) {
        uint32_t lg = layers[i];
        if (js_kwidx_is_false(s->sv->kw, lg)) {
            fr->has_false = 1;
            continue;
        }
        /* const / enum are scalar-shaped in the streamable subset: a
         * collection instance can never equal them (the eager route
         * compares structurally and fails every member) */
        const yep_dnode* ln = gnode(s, lg);
        if (ln == NULL || ln->kind != YEP_DOM_MAPPING) {
            continue;
        }
        if ((js_kwidx_vocab(s->sv->kw, lg) & YEP_JS_VOC_VALIDATION) == 0) {
            continue;
        }
        if (!fr->t_bad && kind == 1 &&
            !st_type_allows(s, lg, "object", fr->t_want, sizeof fr->t_want)) {
            fr->t_bad = 1;
        }
        if (!fr->t_bad && kind == 0 &&
            !st_type_allows(s, lg, "array", fr->t_want, sizeof fr->t_want)) {
            fr->t_bad = 1;
        }
        if (fr->c_code != 0) {
            continue;
        }
        uint32_t cv;
        if (js_kwidx_get(s->sv->kw, lg, JS_KW_CONST, &cv) && cv != UINT32_MAX &&
            gnode(s, cv) != NULL) {
            fr->c_code = (uint8_t)YEPTRIS_DIAG_CONST;
            continue;
        }
        uint32_t ev;
        if (js_kwidx_get(s->sv->kw, lg, JS_KW_ENUM, &ev) && ev != UINT32_MAX) {
            const yep_dnode* en = gnode(s, ev);
            if (en != NULL && en->kind == YEP_DOM_SEQUENCE) {
                fr->c_code = (uint8_t)YEPTRIS_DIAG_ENUM;
                uint32_t ch = en->first_child;
                while (ch != UINT32_MAX) {
                    fr->c_members++;
                    const yep_dnode* cn = gnode(s, YEP_JS_GID(YEP_JS_GID_UNIT(ev), ch));
                    ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                }
            }
        }
    }
    if (kind == 1) {
        fr->expect_key = 1;
        const js_kwidx* k = s->sv->kw;
        for (uint32_t li = 0; li < nl && !s->fallback; li++) {
            uint32_t gid = layers[li];
            if (js_kwidx_is_false(k, gid)) {
                continue;
            }
            const yep_dnode* n = gnode(s, gid);
            if (n == NULL || n->kind != YEP_DOM_MAPPING) {
                continue;
            }
            uint32_t voc = js_kwidx_vocab(k, gid);
            if ((voc & YEP_JS_VOC_VALIDATION) == 0) {
                continue;
            }
            uint32_t req;
            if (js_kwidx_get(k, gid, JS_KW_REQUIRED, &req) && req != UINT32_MAX) {
                const yep_dnode* rn = gnode(s, req);
                if (rn != NULL && rn->kind == YEP_DOM_SEQUENCE) {
                    uint32_t ur = YEP_JS_GID_UNIT(req);
                    uint32_t ch = rn->first_child;
                    while (ch != UINT32_MAX) {
                        const char* p = NULL;
                        uint32_t pl = 0;
                        if (sv_word(s, YEP_JS_GID(ur, ch), &p, &pl)) {
                            if (!grow_buf((void**)&fr->req, &fr->req_cap, fr->nreq + 1,
                                          sizeof(st_name))) {
                                s->fallback = 1;
                                break;
                            }
                            fr->req[fr->nreq].p = p;
                            fr->req[fr->nreq].len = pl;
                            fr->req[fr->nreq].present = 0;
                            fr->nreq++;
                        }
                        const yep_dnode* cn = gnode(s, YEP_JS_GID(ur, ch));
                        ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                    }
                }
            }
            uint32_t drv;
            if (js_kwidx_get(k, gid, JS_KW_DEPENDENT_REQUIRED, &drv) && drv != UINT32_MAX) {
                const yep_dnode* dm = gnode(s, drv);
                if (dm != NULL && dm->kind == YEP_DOM_MAPPING) {
                    uint32_t ud = YEP_JS_GID_UNIT(drv);
                    uint32_t sk = dm->first_child;
                    while (sk != UINT32_MAX) {
                        const yep_dnode* skn = gnode(s, YEP_JS_GID(ud, sk));
                        uint32_t sv = skn != NULL ? skn->next_sibling : UINT32_MAX;
                        uint32_t nsk = UINT32_MAX;
                        if (skn != NULL) {
                            const yep_dnode* svn =
                                sv != UINT32_MAX ? gnode(s, YEP_JS_GID(ud, sv)) : NULL;
                            nsk = svn != NULL ? svn->next_sibling : UINT32_MAX;
                        }
                        if (skn != NULL && skn->kind == YEP_DOM_SCALAR && sv != UINT32_MAX) {
                            yep_view trig = gview(s, YEP_JS_GID(ud, sk), skn);
                            const yep_dnode* ln = gnode(s, YEP_JS_GID(ud, sv));
                            if (trig.p != NULL && ln != NULL && ln->kind == YEP_DOM_SEQUENCE) {
                                uint32_t rk = ln->first_child;
                                while (rk != UINT32_MAX) {
                                    const char* name = NULL;
                                    uint32_t nl2 = 0;
                                    if (sv_word(s, YEP_JS_GID(ud, rk), &name, &nl2)) {
                                        if (!grow_buf((void**)&fr->dr, &fr->dr_cap, fr->ndr + 1,
                                                      sizeof(st_dr))) {
                                            s->fallback = 1;
                                            break;
                                        }
                                        st_dr* e = &fr->dr[fr->ndr++];
                                        e->tp = trig.p;
                                        e->tl = trig.len;
                                        e->dp = name;
                                        e->dl = nl2;
                                        e->trig = 0;
                                        e->dep = 0;
                                    }
                                    const yep_dnode* rkn = gnode(s, YEP_JS_GID(ud, rk));
                                    rk = rkn != NULL ? rkn->next_sibling : UINT32_MAX;
                                }
                            }
                        }
                        sk = nsk;
                    }
                }
            }
        }
    }
    if (s->fallback) {
        frame_free(fr); /* depth was not incremented: no double free */
        return 0;
    }
    s->depth++;
    return 1;
}

/* Pops the top frame: runs the collection's end-of-value checks, frees
 * it, restores the parent's state. The caller's `fr` fields are read
 * before the pop; the close emits early-fail and stops at the first. */
static void st_pop(js_st* s, int do_checks) {
    st_frame* fr = &s->frames[s->depth - 1];
    const js_kwidx* k = s->sv->kw;
    if (do_checks && !s->failed && !s->fallback) {
        if (!fr->first_seen && fr->t_bad && !fr->t_done) {
            fr->t_done = 1;
            st_emit(s, YEPTRIS_DIAG_TYPE, UINT32_MAX, "expected %s, got %s", fr->t_want,
                    fr->kind == 1 ? "object" : "array");
        }
        if (!s->failed && !fr->first_seen && fr->has_false && !fr->false_done) {
            fr->false_done = 1;
            st_emit(s, YEPTRIS_DIAG_FALSE_SCHEMA, UINT32_MAX, "the schema is false here");
        }
        if (!s->failed && fr->c_code != 0 && !fr->c_done) {
            fr->c_done = 1;
            if (fr->c_code == YEPTRIS_DIAG_CONST) {
                st_emit(s, YEPTRIS_DIAG_CONST, UINT32_MAX, "value is not the constant");
            } else {
                st_emit(s, YEPTRIS_DIAG_ENUM, UINT32_MAX, "value is not one of %u enum members",
                        fr->c_members);
            }
        }
        if (!s->failed && fr->kind == 1) {
            /* required: the collected names in layer order */
            for (uint32_t i = 0; i < fr->nreq && !s->failed; i++) {
                if (fr->req[i].present) {
                    continue;
                }
                char namebuf[64];
                size_t cl = name_copy(namebuf, sizeof(namebuf), fr->req[i].p, fr->req[i].len);
                size_t mark = s->v.path_len;
                int pushed = yep_validate_path_push(&s->v, namebuf, cl);
                yep_validate_emit(&s->v, (int)YEPTRIS_DIAG_REQUIRED, fr->first_off,
                                  "missing required property \"%s\"", namebuf);
                s->failed = 1;
                if (pushed == 0) {
                    yep_validate_path_pop(&s->v, mark);
                }
            }
        }
        if (!s->failed) {
            for (uint32_t li = 0; li < fr->nlayers && !s->failed; li++) {
                uint32_t gid = fr->layers[li];
                if (js_kwidx_is_false(k, gid)) {
                    continue;
                }
                const yep_dnode* n = gnode(s, gid);
                if (n == NULL || n->kind != YEP_DOM_MAPPING) {
                    continue;
                }
                uint32_t voc = js_kwidx_vocab(k, gid);
                if ((voc & YEP_JS_VOC_VALIDATION) == 0) {
                    continue;
                }
                uint32_t mv;
                if (fr->kind == 1) {
                    if (js_kwidx_get(k, gid, JS_KW_MIN_PROPERTIES, &mv) && mv != UINT32_MAX) {
                        double b;
                        if (sv_number(s, mv, &b) && (double)fr->pairs < b) {
                            st_emit(s, YEPTRIS_DIAG_MIN_PROPERTIES, fr->first_off,
                                    "%u properties is fewer than %g", fr->pairs, b);
                        }
                    }
                    if (!s->failed && js_kwidx_get(k, gid, JS_KW_MAX_PROPERTIES, &mv) &&
                        mv != UINT32_MAX) {
                        double b;
                        if (sv_number(s, mv, &b) && (double)fr->pairs > b) {
                            st_emit(s, YEPTRIS_DIAG_MAX_PROPERTIES, fr->first_off,
                                    "%u properties is more than %g", fr->pairs, b);
                        }
                    }
                } else {
                    if (js_kwidx_get(k, gid, JS_KW_MIN_ITEMS, &mv) && mv != UINT32_MAX) {
                        double b;
                        if (sv_number(s, mv, &b) && (double)fr->index < b) {
                            st_emit(s, YEPTRIS_DIAG_MIN_ITEMS, fr->first_off,
                                    "%u items is fewer than %g", fr->index, b);
                        }
                    }
                    if (!s->failed && js_kwidx_get(k, gid, JS_KW_MAX_ITEMS, &mv) &&
                        mv != UINT32_MAX) {
                        double b;
                        if (sv_number(s, mv, &b) && (double)fr->index > b) {
                            st_emit(s, YEPTRIS_DIAG_MAX_ITEMS, fr->first_off,
                                    "%u items is more than %g", fr->index, b);
                        }
                    }
                }
            }
        }
        if (!s->failed && fr->kind == 1) {
            for (uint32_t i = 0; i < fr->ndr && !s->failed; i++) {
                st_dr* e = &fr->dr[i];
                if (!e->trig || e->dep) {
                    continue;
                }
                char trigbuf[64], namebuf[64];
                name_copy(trigbuf, sizeof(trigbuf), e->tp, e->tl);
                size_t cl = name_copy(namebuf, sizeof(namebuf), e->dp, e->dl);
                size_t mark = s->v.path_len;
                int pushed = yep_validate_path_push(&s->v, namebuf, cl);
                yep_validate_emit(&s->v, (int)YEPTRIS_DIAG_DEPENDENT_REQUIRED, fr->first_off,
                                  "\"%s\" requires \"%s\"", trigbuf, namebuf);
                s->failed = 1;
                if (pushed == 0) {
                    yep_validate_path_pop(&s->v, mark);
                }
            }
        }
    }
    size_t mark = fr->path_mark;
    int pushed = fr->path_pushed;
    int from_map = fr->from_map;
    frame_free(fr);
    s->depth--;
    if (pushed) {
        yep_validate_path_pop(&s->v, mark);
    }
    if (from_map && s->depth > 0) {
        s->frames[s->depth - 1].expect_key = 1;
    }
}

/* The first-leaf law (the DOM route's collection position is its first
 * leaf): marks every open frame's first leaf and emits a pending
 * false-schema diagnostic there. */
static void st_note_leaf(js_st* s, const yep_event* ev) {
    uint32_t off = st_off(s, &ev->value);
    for (int i = 0; i < s->depth; i++) {
        st_frame* fr = &s->frames[i];
        if (!fr->first_seen) {
            fr->first_seen = 1;
            fr->first_off = off;
        }
        if (fr->t_bad && !fr->t_done) {
            fr->t_done = 1;
            st_emit(s, YEPTRIS_DIAG_TYPE, off, "expected %s, got %s", fr->t_want,
                    fr->kind == 1 ? "object" : "array");
            return;
        }
        if (fr->has_false && !fr->false_done) {
            fr->false_done = 1;
            st_emit(s, YEPTRIS_DIAG_FALSE_SCHEMA, off, "the schema is false here");
            return;
        }
        if (fr->c_code != 0 && !fr->c_done) {
            fr->c_done = 1;
            if (fr->c_code == YEPTRIS_DIAG_CONST) {
                st_emit(s, YEPTRIS_DIAG_CONST, off, "value is not the constant");
            } else {
                st_emit(s, YEPTRIS_DIAG_ENUM, off, "value is not one of %u enum members",
                        fr->c_members);
            }
            return;
        }
    }
}

/* ---- map key arrival ------------------------------------------------------ */

static uint64_t key_hash(const char* p, uint32_t n) {
    uint64_t h = 1469598103934665603ULL;
    for (uint32_t i = 0; i < n; i++) {
        h ^= (unsigned char)p[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* 1 when the key already appeared in this mapping (a duplicate: the
 * eager route's first-occurrence keyword law owns the verdict). */
static int key_seen(st_frame* fr, const char* p, uint32_t n) {
    if (fr->kh_cap == 0) {
        fr->kh_cap = 16;
        fr->kh = yep_alloc(yep_system_allocator(), (size_t)fr->kh_cap * sizeof(uint64_t));
        if (fr->kh == NULL) {
            return 1; /* fallback */
        }
        memset(fr->kh, 0, (size_t)fr->kh_cap * sizeof(uint64_t));
    }
    if ((fr->kh_n + 1) * 2 >= fr->kh_cap) {
        uint32_t ncap = fr->kh_cap * 2;
        uint64_t* nk = yep_alloc(yep_system_allocator(), (size_t)ncap * sizeof(uint64_t));
        if (nk == NULL) {
            return 1;
        }
        memset(nk, 0, (size_t)ncap * sizeof(uint64_t));
        for (uint32_t i = 0; i < fr->kh_cap; i++) {
            if (fr->kh[i] == 0) {
                continue;
            }
            uint64_t h = fr->kh[i];
            uint32_t slot = (uint32_t)(h & (ncap - 1));
            while (nk[slot] != 0) {
                slot = (slot + 1) & (ncap - 1);
            }
            nk[slot] = h;
        }
        yep_free(yep_system_allocator(), fr->kh);
        fr->kh = nk;
        fr->kh_cap = ncap;
    }
    uint64_t h = key_hash(p, n) | 1ULL;
    uint32_t slot = (uint32_t)(h & (fr->kh_cap - 1));
    while (fr->kh[slot] != 0) {
        if (fr->kh[slot] == h) {
            return 1;
        }
        slot = (slot + 1) & (fr->kh_cap - 1);
    }
    fr->kh[slot] = h;
    fr->kh_n++;
    return 0;
}

/* The instance layers for a mapping key's value: the union of every
 * layer's properties/patternProperties/additionalProperties schema
 * matching the key (additionalProperties: false emits here). */
static int st_key(js_st* s, const yep_event* ev) {
    st_frame* fr = &s->frames[s->depth - 1];
    const js_kwidx* k = s->sv->kw;
    st_note_leaf(s, ev);
    if (s->failed || s->fallback) {
        return 1;
    }
    const char* kp = ev->value.p != NULL ? ev->value.p : "";
    uint32_t kl = ev->value.len;
    uint32_t koff = st_off(s, &ev->value);
    if (key_seen(fr, kp, kl)) {
        s->fallback = 1;
        return 1;
    }
    fr->pairs++;
    for (uint32_t i = 0; i < fr->nreq; i++) {
        if (!fr->req[i].present && bytes_eq(fr->req[i].p, fr->req[i].len, kp, kl)) {
            fr->req[i].present = 1;
        }
    }
    for (uint32_t i = 0; i < fr->ndr; i++) {
        if (bytes_eq(fr->dr[i].tp, fr->dr[i].tl, kp, kl)) {
            fr->dr[i].trig = 1;
        }
        if (bytes_eq(fr->dr[i].dp, fr->dr[i].dl, kp, kl)) {
            fr->dr[i].dep = 1;
        }
    }
    /* the pending-layers buffer: the previous key's buffer is rebuilt
     * (its capacity is not tracked on the frame — the layer list is a
     * handful of gids per key) */
    uint32_t* old_pend = fr->pend;
    fr->pend = NULL;
    fr->npend = 0;
    st_layers pend;
    pend.p = old_pend;
    pend.n = 0;
    pend.cap = 0;
    for (uint32_t li = 0; li < fr->nlayers && !s->fallback && !s->failed; li++) {
        uint32_t gid = fr->layers[li];
        if (js_kwidx_is_false(k, gid)) {
            continue;
        }
        const yep_dnode* n = gnode(s, gid);
        if (n == NULL || n->kind != YEP_DOM_MAPPING) {
            continue;
        }
        uint32_t voc = js_kwidx_vocab(k, gid);
        if ((voc & YEP_JS_VOC_APPLICATOR) == 0) {
            continue;
        }
        int known_prop = 0;
        int matched_pat = 0;
        uint32_t props;
        if (js_kwidx_get(k, gid, JS_KW_PROPERTIES, &props) && props != UINT32_MAX) {
            const yep_dnode* pm = gnode(s, props);
            if (pm != NULL && pm->kind == YEP_DOM_MAPPING) {
                uint32_t up = YEP_JS_GID_UNIT(props);
                uint32_t pk = pm->first_child;
                while (pk != UINT32_MAX) {
                    const yep_dnode* pkn = gnode(s, YEP_JS_GID(up, pk));
                    uint32_t pv = pkn != NULL ? pkn->next_sibling : UINT32_MAX;
                    uint32_t npk = UINT32_MAX;
                    if (pv != UINT32_MAX) {
                        const yep_dnode* pvn = gnode(s, YEP_JS_GID(up, pv));
                        npk = pvn != NULL ? pvn->next_sibling : UINT32_MAX;
                    }
                    if (pkn != NULL && pkn->kind == YEP_DOM_SCALAR) {
                        yep_view pkw = gview(s, YEP_JS_GID(up, pk), pkn);
                        if (bytes_eq(pkw.p != NULL ? pkw.p : "", pkw.len, kp, kl)) {
                            known_prop = 1;
                            if (pv != UINT32_MAX) {
                                layers_append(s, &pend, YEP_JS_GID(up, pv));
                            }
                        }
                    }
                    pk = npk;
                }
            }
        }
        uint32_t pp;
        if (js_kwidx_get(k, gid, JS_KW_PATTERN_PROPERTIES, &pp) && pp != UINT32_MAX) {
            const yep_dnode* pm = gnode(s, pp);
            if (pm != NULL && pm->kind == YEP_DOM_MAPPING) {
                uint32_t upp = YEP_JS_GID_UNIT(pp);
                uint32_t pk = pm->first_child;
                while (pk != UINT32_MAX && !s->fallback) {
                    const yep_dnode* pkn = gnode(s, YEP_JS_GID(upp, pk));
                    uint32_t pv = pkn != NULL ? pkn->next_sibling : UINT32_MAX;
                    uint32_t npk = UINT32_MAX;
                    if (pv != UINT32_MAX) {
                        const yep_dnode* pvn = gnode(s, YEP_JS_GID(upp, pv));
                        npk = pvn != NULL ? pvn->next_sibling : UINT32_MAX;
                    }
                    const char* pat = NULL;
                    uint32_t pl = 0;
                    if (pkn != NULL && pkn->kind == YEP_DOM_SCALAR && pv != UINT32_MAX &&
                        sv_word(s, YEP_JS_GID(upp, pk), &pat, &pl) &&
                        yep_re_cache_search(s->sv->cache, pat, pl, kp, kl) == 1) {
                        matched_pat = 1;
                        layers_append(s, &pend, YEP_JS_GID(upp, pv));
                    }
                    pk = npk;
                }
            }
        }
        uint32_t ap;
        int af = 0;
        if (sv_kw_schema(s, gid, JS_KW_ADDITIONAL_PROPERTIES, &ap, &af)) {
            if (!known_prop && !matched_pat) {
                if (af) {
                    char namebuf[64];
                    name_copy(namebuf, sizeof(namebuf), kp, kl);
                    /* eager positions the diagnostic at the key node
                     * but keeps the OBJECT's instance path */
                    st_emit(s, YEPTRIS_DIAG_ADDITIONAL_PROPERTY, koff, "additional property \"%s\"",
                            namebuf);
                    yep_free(yep_system_allocator(), pend.p);
                    return 1;
                }
                layers_append(s, &pend, ap);
            }
        }
    }
    if (s->fallback) {
        yep_free(yep_system_allocator(), pend.p);
        return 1;
    }
    size_t mark = s->v.path_len;
    if (yep_validate_path_push(&s->v, kp, kl) != 0) {
        yep_free(yep_system_allocator(), pend.p);
        s->fallback = 1;
        return 1;
    }
    fr = &s->frames[s->depth - 1];
    fr->pend = pend.p;
    fr->npend = pend.n;
    fr->pend_mark = mark;
    fr->expect_key = 0;
    return 0;
}

/* ---- the value dispatcher ------------------------------------------------- */

static int st_value(js_st* s, const yep_event* ev, const uint32_t* layers, uint32_t nl,
                    int path_pushed, size_t mark, int from_map) {
    if (ev->type == YEP_EV_SCALAR) {
        st_note_leaf(s, ev);
        if (!s->failed && !s->fallback) {
            st_scalar f;
            st_scalar_facts(s, ev, &f);
            st_eval_scalar(s, layers, nl, &f);
        }
        if (path_pushed) {
            yep_validate_path_pop(&s->v, mark);
        }
        if (from_map && s->depth > 0) {
            s->frames[s->depth - 1].expect_key = 1;
        }
        return s->failed || s->fallback;
    }
    if (ev->type == YEP_EV_SEQ_START || ev->type == YEP_EV_MAP_START) {
        return !st_push(s, ev->type == YEP_EV_MAP_START ? 1 : 0, layers, nl, path_pushed, mark,
                        from_map);
    }
    s->fallback = 1;
    return 1;
}

/* A mapping's value event: the child layers were computed at the key. */
static int st_map_value(js_st* s, const yep_event* ev) {
    st_frame* fr = &s->frames[s->depth - 1];
    uint32_t* layers = fr->pend;
    uint32_t nl = fr->npend;
    size_t mark = fr->pend_mark;
    fr->pend = NULL;
    fr->npend = 0;
    int rc = st_value(s, ev, layers, nl, 1, mark, 1);
    yep_free(yep_system_allocator(), layers);
    return rc;
}

/* A sequence's item event: the child layers follow the item index. */
static int st_seq_item(js_st* s, const yep_event* ev) {
    st_frame* fr = &s->frames[s->depth - 1];
    const js_kwidx* k = s->sv->kw;
    uint32_t i = fr->index++;
    size_t mark = s->v.path_len;
    if (yep_validate_path_push_index(&s->v, i) != 0) {
        s->fallback = 1;
        return 1;
    }
    st_layers pend = {NULL, 0, 0};
    for (uint32_t li = 0; li < fr->nlayers && !s->fallback; li++) {
        uint32_t gid = fr->layers[li];
        if (js_kwidx_is_false(k, gid)) {
            continue;
        }
        const yep_dnode* n = gnode(s, gid);
        if (n == NULL || n->kind != YEP_DOM_MAPPING) {
            continue;
        }
        uint32_t prefix_len = 0;
        uint32_t pv;
        if (js_kwidx_get(k, gid, JS_KW_PREFIX_ITEMS, &pv) && pv != UINT32_MAX) {
            const yep_dnode* pn = gnode(s, pv);
            if (pn != NULL && pn->kind == YEP_DOM_SEQUENCE) {
                uint32_t up = YEP_JS_GID_UNIT(pv);
                uint32_t ch = pn->first_child;
                uint32_t cnt = 0;
                while (ch != UINT32_MAX) {
                    if (cnt == i) {
                        layers_append(s, &pend, YEP_JS_GID(up, ch));
                    }
                    const yep_dnode* cn = gnode(s, YEP_JS_GID(up, ch));
                    ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                    cnt++;
                }
                prefix_len = cnt;
            }
        }
        uint32_t iv;
        if (js_kwidx_get(k, gid, JS_KW_ITEMS, &iv) && iv != UINT32_MAX) {
            const yep_dnode* in = gnode(s, iv);
            if (in != NULL && in->kind == YEP_DOM_SEQUENCE) {
                uint32_t ui = YEP_JS_GID_UNIT(iv);
                uint32_t ch = in->first_child;
                uint32_t cnt = 0;
                while (ch != UINT32_MAX) {
                    if (cnt == i) {
                        layers_append(s, &pend, YEP_JS_GID(ui, ch));
                    }
                    const yep_dnode* cn = gnode(s, YEP_JS_GID(ui, ch));
                    ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                    cnt++;
                }
            } else {
                int is_false = 0;
                if (sv_truth(s, iv, &is_false) && i >= prefix_len) {
                    layers_append(s, &pend, iv);
                }
            }
        }
    }
    if (s->fallback) {
        yep_free(yep_system_allocator(), pend.p);
        yep_validate_path_pop(&s->v, mark);
        return 1;
    }
    int rc = st_value(s, ev, pend.p, pend.n, 1, mark, 0);
    yep_free(yep_system_allocator(), pend.p);
    return rc;
}

/* ---- the sink ------------------------------------------------------------- */

static int st_on_event(void* ctx, const yep_event* ev) {
    js_st* s = ctx;
    if (s->failed || s->fallback) {
        return 1;
    }
    switch (ev->type) {
    case YEP_EV_STREAM_START:
    case YEP_EV_STREAM_END:
        return 0;
    case YEP_EV_DOCUMENT_START:
        if (s->saw_doc) {
            s->fallback = 1; /* multi-document streams: the eager route attributes them */
            return 1;
        }
        s->saw_doc = 1;
        s->root_pending = 1;
        if (!s->root_init) {
            const yep_schema_view* sv = s->sv;
            uint32_t sroot = YEP_JS_GID(0, sv->units->u[0].root);
            s->nroot = js_kwidx_expand(sv->kw, sroot, s->root_layers, JS_EXP_MAX);
            s->root_init = 1;
            if (s->nroot == 0) {
                s->fallback = 1;
                return 1;
            }
        }
        return 0;
    case YEP_EV_DOCUMENT_END:
        if (s->depth != 0 || s->root_pending) {
            s->fallback = 1;
            return 1;
        }
        return 0;
    case YEP_EV_SEQ_END:
        if (s->depth == 0 || s->frames[s->depth - 1].kind != 0) {
            s->fallback = 1;
            return 1;
        }
        st_pop(s, 1);
        return s->failed || s->fallback;
    case YEP_EV_MAP_END:
        if (s->depth == 0 || s->frames[s->depth - 1].kind != 1) {
            s->fallback = 1;
            return 1;
        }
        st_pop(s, 1);
        return s->failed || s->fallback;
    case YEP_EV_SCALAR:
    case YEP_EV_SEQ_START:
    case YEP_EV_MAP_START:
        break;
    default:
        s->fallback = 1; /* aliases and anything else: the eager route */
        return 1;
    }
    if (s->root_pending) {
        s->root_pending = 0;
        return st_value(s, ev, s->root_layers, s->nroot, 0, 0, 0);
    }
    if (s->depth == 0) {
        s->fallback = 1;
        return 1;
    }
    st_frame* fr = &s->frames[s->depth - 1];
    if (fr->kind == 1) {
        if (fr->expect_key) {
            if (ev->type != YEP_EV_SCALAR) {
                s->fallback = 1; /* a complex mapping key: the eager route */
                return 1;
            }
            return st_key(s, ev);
        }
        return st_map_value(s, ev);
    }
    return st_seq_item(s, ev);
}

static void st_on_input(void* ctx, const char* base, size_t len) {
    js_st* s = ctx;
    s->input_base = base;
    s->v.input = base;
    s->v.input_len = len;
}

static void st_free(js_st* s) {
    const yep_allocator* sys = yep_system_allocator();
    while (s->depth > 0) {
        s->depth--;
        frame_free(&s->frames[s->depth]);
    }
    yep_free(sys, s->frames);
    yep_free(sys, s->v.line_off);
    yep_free(sys, s->v.path);
    if (s->v.rep != NULL) {
        yeptris_validate_report_free(s->v.rep);
    }
}

/* ---- the public face (validate.h) ----------------------------------------- */

YEPTRIS_API int yeptris_schema_streamable(const yeptris_schema* s) {
    yep_schema_view v;
    yep_schema_view_of(s, &v);
    return js_kwidx_streamable(v.kw);
}

YEPTRIS_API YeptrisStatus yeptris_schema_validate_stream(yeptris_schema* s, const char* buf,
                                                         size_t len,
                                                         yeptris_validate_report** out) {
    if (out == NULL || s == NULL || (buf == NULL && len != 0)) {
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;
    yep_schema_view sv;
    yep_schema_view_of(s, &sv);
    if (sv.kw == NULL || !js_kwidx_streamable(sv.kw) || sv.units == NULL || sv.units->n == 0) {
        return yeptris_schema_validate(s, buf, len, out); /* non-streamable: the eager route */
    }
    js_st st;
    memset(&st, 0, sizeof(st));
    st.sv = &sv;
    st.v.rep = yep_validate_report_new();
    if (st.v.rep == NULL) {
        return YEPTRIS_ERROR_MEMORY;
    }
    yep_sink sink;
    memset(&sink, 0, sizeof(sink));
    sink.on_event = st_on_event;
    sink.ctx = &st;
    sink.compose = 0; /* event consumers leave aliases to the engine */
    YeptrisStatus pst = yep_parse_events(buf, len, YEPTRIS_SCHEMA_12_CORE, &sink, st_on_input, &st);
    st.input_base = NULL;
    st.v.input = NULL;
    st.v.input_len = 0;
    if (st.fallback) {
        st_free(&st);
        return yeptris_schema_validate(s, buf, len, out); /* the eager route owns the verdict */
    }
    if (st.failed) {
        /* early fail: the first diagnostic aborted the parse; the sink
         * abort's status is the parse channel's, the verdict is SCHEMA */
        yeptris_validate_report* r = st.v.rep;
        st.v.rep = NULL;
        st_free(&st);
        *out = r;
        return YEPTRIS_ERROR_SCHEMA;
    }
    if (pst != YEPTRIS_OK) {
        /* the parse's own failure (before any verdict) */
        st_free(&st);
        return pst;
    }
    yeptris_validate_report* r = st.v.rep;
    st.v.rep = NULL;
    st_free(&st);
    *out = r;
    return r->count > 0 ? YEPTRIS_ERROR_SCHEMA : YEPTRIS_OK;
}
