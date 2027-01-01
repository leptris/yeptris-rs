/* kwindex.c — the compiled keyword plan (issue #2021).
 *
 * The schema's evaluation shape is STATIC: a schema mapping's keyword
 * set never changes between applications. The evaluator used to find
 * each keyword by walking the mapping's pairs (kw_get: snext/sview per
 * pair, ~35 probes per application per schema node — most of them
 * absent). This TU lowers the schema DOM into a read-only per-node
 * index at compile time: a presence bitmask, the tiny slab of the
 * node's PRESENT keyword -> value GLOBAL node ids (first occurrence
 * wins, exactly kw_get's law), and the node's resolved vocabulary
 * mask (js_res_vocab pre-resolved once). Evaluation then reads the
 * mask and touches only the present keywords.
 *
 * The index is part of the compiled handle (compile.c owns it; built
 * after the identifier crawl, immutable afterwards, freed with the
 * handle). One js_kwunit per schema unit, indexed by LOCAL node id —
 * the GLOBAL id splits into (unit, local) like every schema id.
 *
 * Bounds: each node contributes at most JS_KW_COUNT slab entries
 * (first occurrence per keyword id), so the per-node count fits a
 * uint8 and the slab is bounded by JS_KW_COUNT x total schema nodes.
 * Absent/unknown node ids read as "no keyword, standard vocabulary" —
 * the same defaults the DOM probes returned. */

#include <string.h>

#include <yeptris/dom.h>

#include "../memory/allocator.h"
#include "internal.h"

/* The keyword id -> name table (the ONE home of the keyword spellings
 * the index recognizes; jsonschema.c indexes by these ids only). The
 * order pins the bits of js_kwunit.mask. */
static const char* const kw_names[JS_KW_COUNT] = {
    [JS_KW_REF] = "$ref",
    [JS_KW_DYNAMIC_REF] = "$dynamicRef",
    [JS_KW_TYPE] = "type",
    [JS_KW_CONST] = "const",
    [JS_KW_ENUM] = "enum",
    [JS_KW_MINIMUM] = "minimum",
    [JS_KW_MAXIMUM] = "maximum",
    [JS_KW_EXCLUSIVE_MINIMUM] = "exclusiveMinimum",
    [JS_KW_EXCLUSIVE_MAXIMUM] = "exclusiveMaximum",
    [JS_KW_MULTIPLE_OF] = "multipleOf",
    [JS_KW_MIN_LENGTH] = "minLength",
    [JS_KW_MAX_LENGTH] = "maxLength",
    [JS_KW_PATTERN] = "pattern",
    [JS_KW_FORMAT] = "format",
    [JS_KW_MIN_ITEMS] = "minItems",
    [JS_KW_MAX_ITEMS] = "maxItems",
    [JS_KW_UNIQUE_ITEMS] = "uniqueItems",
    [JS_KW_CONTAINS] = "contains",
    [JS_KW_MIN_CONTAINS] = "minContains",
    [JS_KW_MAX_CONTAINS] = "maxContains",
    [JS_KW_PREFIX_ITEMS] = "prefixItems",
    [JS_KW_ITEMS] = "items",
    [JS_KW_ALLOF] = "allOf",
    [JS_KW_ANYOF] = "anyOf",
    [JS_KW_ONEOF] = "oneOf",
    [JS_KW_NOT] = "not",
    [JS_KW_IF] = "if",
    [JS_KW_THEN] = "then",
    [JS_KW_ELSE] = "else",
    [JS_KW_PROPERTIES] = "properties",
    [JS_KW_PATTERN_PROPERTIES] = "patternProperties",
    [JS_KW_ADDITIONAL_PROPERTIES] = "additionalProperties",
    [JS_KW_REQUIRED] = "required",
    [JS_KW_PROPERTY_NAMES] = "propertyNames",
    [JS_KW_MIN_PROPERTIES] = "minProperties",
    [JS_KW_MAX_PROPERTIES] = "maxProperties",
    [JS_KW_DEPENDENT_REQUIRED] = "dependentRequired",
    [JS_KW_DEPENDENT_SCHEMAS] = "dependentSchemas",
    [JS_KW_UNEVALUATED_PROPERTIES] = "unevaluatedProperties",
    [JS_KW_UNEVALUATED_ITEMS] = "unevaluatedItems",
};

const char* yep_js_kw_name(uint32_t kid) {
    return kid < JS_KW_COUNT ? kw_names[kid] : "";
}

/* The keyword id of a mapping key's bytes, or -1 for any other key.
 * Bounded linear compare over the fixed table: compile-time only,
 * one call per schema mapping pair. */
static int kw_id_of(const char* p, uint32_t len) {
    for (uint32_t k = 0; k < JS_KW_COUNT; k++) {
        const char* n = kw_names[k];
        size_t nl = strlen(n);
        if (nl == len && (len == 0 || memcmp(p, n, len) == 0)) {
            return (int)k;
        }
    }
    return -1;
}

/* The schema node's key bytes (scalar keys only — kw_get's law). */
static int key_view(const yep_dom* d, const yep_dnode* kn, const char** p, uint32_t* len) {
    if (kn == NULL || kn->kind != YEP_DOM_SCALAR) {
        return 0;
    }
    yep_view v = yep_dom_view(d, kn->value);
    *p = v.p != NULL ? v.p : "";
    *len = v.len;
    return 1;
}

/* One mapping node's first-occurrence keyword set. `fill` 0: writes
 * the mask and counts into *cnt_out; 1: appends the slab slots at
 * ku->off[id]. Returns the number of keyword slots seen. */
static uint32_t node_pairs(const js_kwunit* ku, const js_units* units, uint32_t u, uint32_t id,
                           const yep_dnode* m, int fill, uint8_t* cnt_out) {
    const yep_dom* d = units->u[u].dom;
    uint64_t seen = 0;
    uint32_t cnt = 0;
    uint32_t k = m->first_child;
    while (k != UINT32_MAX) {
        const yep_dnode* kn = yep_dom_node(d, k);
        uint32_t v = kn != NULL ? kn->next_sibling : UINT32_MAX;
        const char* p = NULL;
        uint32_t len = 0;
        if (key_view(d, kn, &p, &len)) {
            int kid = kw_id_of(p, len);
            if (kid >= 0 && (seen & (1ULL << kid)) == 0) {
                seen |= 1ULL << kid;
                if (fill) {
                    js_kwslot* s = &ku->slab[ku->off[id] + cnt];
                    s->kw = (uint8_t)kid;
                    s->gid = v == UINT32_MAX ? UINT32_MAX : YEP_JS_GID(u, v);
                }
                cnt++;
            }
        }
        k = v != UINT32_MAX && yep_dom_node(d, v) != NULL ? yep_dom_node(d, v)->next_sibling
                                                          : UINT32_MAX;
    }
    if (!fill) {
        ku->mask[id] = seen;
        *cnt_out = (uint8_t)cnt;
    }
    return cnt;
}

static int stream_plan_build(js_kwidx* k, const js_units* units, const js_resources* res);
static void ref_cache_build(js_kwidx* k, const js_units* units, const js_resources* res);

void yep_js_kwidx_free(js_kwidx* k) {
    if (k == NULL) {
        return;
    }
    const yep_allocator* sys = yep_system_allocator();
    for (uint32_t u = 0; u < k->n; u++) {
        yep_free(sys, k->u[u].mask);
        yep_free(sys, k->u[u].off);
        yep_free(sys, k->u[u].cnt);
        yep_free(sys, k->u[u].vocab);
        yep_free(sys, k->u[u].slab);
        yep_free(sys, k->u[u].exp_off);
        yep_free(sys, k->u[u].exp_cnt);
        yep_free(sys, k->u[u].sflag);
        yep_free(sys, k->u[u].ref_target);
        yep_free(sys, k->u[u].ref_state);
    }
    yep_free(sys, k->exp_slab);
    yep_free(sys, k->u);
    yep_free(sys, k);
}

js_kwidx* yep_js_kwidx_build(const js_units* units, const js_resources* res) {
    const yep_allocator* sys = yep_system_allocator();
    if (units == NULL || units->n == 0) {
        return NULL;
    }
    js_kwidx* k = yep_alloc(sys, sizeof(*k));
    if (k == NULL) {
        return NULL;
    }
    memset(k, 0, sizeof(*k));
    k->u = yep_alloc(sys, (size_t)units->n * sizeof(*k->u));
    if (k->u == NULL) {
        yep_free(sys, k);
        return NULL;
    }
    memset(k->u, 0, (size_t)units->n * sizeof(*k->u));
    k->n = units->n;
    for (uint32_t u = 0; u < k->n; u++) {
        js_kwunit* ku = &k->u[u];
        const yep_dom* d = units->u[u].dom;
        uint32_t n = d != NULL ? d->ncount : 0;
        ku->n = n;
        if (n == 0) {
            continue;
        }
        ku->mask = yep_alloc(sys, (size_t)n * sizeof(*ku->mask));
        ku->off = yep_alloc(sys, (size_t)n * sizeof(*ku->off));
        ku->cnt = yep_alloc(sys, (size_t)n * sizeof(*ku->cnt));
        ku->vocab = yep_alloc(sys, (size_t)n * sizeof(*ku->vocab));
        if (ku->mask == NULL || ku->off == NULL || ku->cnt == NULL || ku->vocab == NULL) {
            yep_js_kwidx_free(k);
            return NULL;
        }
        memset(ku->mask, 0, (size_t)n * sizeof(*ku->mask));
        memset(ku->cnt, 0, (size_t)n * sizeof(*ku->cnt));
        /* pass 1: masks, per-node keyword counts, vocabularies */
        uint32_t total = 0;
        for (uint32_t id = 0; id < n; id++) {
            const yep_dnode* m = yep_dom_node(d, id);
            if (m != NULL && m->kind == YEP_DOM_MAPPING) {
                ku->off[id] = 0;
                total += node_pairs(ku, units, u, id, m, 0, &ku->cnt[id]);
            } else {
                ku->off[id] = 0;
                ku->cnt[id] = 0;
            }
            uint32_t ri = res != NULL ? js_res_of_node(res, YEP_JS_GID(u, id)) : UINT32_MAX;
            ku->vocab[id] =
                (ri != UINT32_MAX && ri < res->res_n) ? res->res[ri].vocab : YEP_JS_VOC_STANDARD;
        }
        if (total == 0) {
            continue;
        }
        ku->slab = yep_alloc(sys, (size_t)total * sizeof(*ku->slab));
        if (ku->slab == NULL) {
            yep_js_kwidx_free(k);
            return NULL;
        }
        ku->slab_n = total;
        /* pass 2: the slab offsets (prefix of the counts), then fill */
        uint32_t at = 0;
        for (uint32_t id = 0; id < n; id++) {
            ku->off[id] = at;
            at += ku->cnt[id];
        }
        for (uint32_t id = 0; id < n; id++) {
            const yep_dnode* m = yep_dom_node(d, id);
            if (m != NULL && m->kind == YEP_DOM_MAPPING) {
                uint8_t dummy = 0;
                node_pairs(ku, units, u, id, m, 1, &dummy);
            }
        }
    }
    /* the stream plan (#2021): per-node layer expansions + the root's
     * streamability verdict. A non-streamable schema is not an error —
     * the stream face falls back to the eager route; only OOM fails. */
    for (uint32_t u = 0; u < k->n; u++) {
        js_kwunit* ku = &k->u[u];
        if (ku->n == 0) {
            continue;
        }
        ku->exp_off = yep_alloc(sys, (size_t)ku->n * sizeof(*ku->exp_off));
        ku->exp_cnt = yep_alloc(sys, (size_t)ku->n * sizeof(*ku->exp_cnt));
        ku->sflag = yep_alloc(sys, (size_t)ku->n * sizeof(*ku->sflag));
        ku->ref_target = yep_alloc(sys, (size_t)ku->n * sizeof(*ku->ref_target));
        ku->ref_state = yep_alloc(sys, (size_t)ku->n * sizeof(*ku->ref_state));
        if (ku->exp_off == NULL || ku->exp_cnt == NULL || ku->sflag == NULL ||
            ku->ref_target == NULL || ku->ref_state == NULL) {
            yep_js_kwidx_free(k);
            return NULL;
        }
        memset(ku->exp_off, 0, (size_t)ku->n * sizeof(*ku->exp_off));
        memset(ku->exp_cnt, 0, (size_t)ku->n * sizeof(*ku->exp_cnt));
        memset(ku->sflag, 0, (size_t)ku->n * sizeof(*ku->sflag));
        memset(ku->ref_target, 0, (size_t)ku->n * sizeof(*ku->ref_target));
        memset(ku->ref_state, 0, (size_t)ku->n * sizeof(*ku->ref_state));
    }
    if (stream_plan_build(k, units, res) != 0) {
        yep_js_kwidx_free(k);
        return NULL;
    }
    return k;
}

/* The static $ref cache (#2021): every $ref site whose value is a
 * readable string gets its target resolved once, here, through the
 * same static resolver (the evaluator no longer walks the identifier
 * map per application). Sites whose $ref is unreadable stay 0
 * (the evaluator's own path ignores them identically). */
static void ref_cache_build(js_kwidx* k, const js_units* units, const js_resources* res) {
    uint32_t sroot = YEP_JS_GID(0, units->u[0].root);
    for (uint32_t u = 0; u < k->n; u++) {
        js_kwunit* ku = &k->u[u];
        const yep_dom* d = units->u[u].dom;
        for (uint32_t id = 0; id < ku->n; id++) {
            uint32_t gid = YEP_JS_GID(u, id);
            if ((ku->mask[id] & (1ULL << JS_KW_REF)) == 0) {
                continue;
            }
            uint32_t rv = UINT32_MAX;
            if (!js_kwidx_get(k, gid, JS_KW_REF, &rv) || rv == UINT32_MAX) {
                continue;
            }
            const yep_dnode* rn = yep_dom_node(d, YEP_JS_GID_NODE(rv));
            uint32_t ur = YEP_JS_GID_UNIT(rv);
            if (ur >= units->n) {
                continue;
            }
            rn = yep_dom_node(units->u[ur].dom, YEP_JS_GID_NODE(rv));
            if (rn == NULL || rn->kind != YEP_DOM_SCALAR ||
                yep_validate_scalar_tag(rn) != YEPTRIS_TAG_STR) {
                continue; /* unreadable: the evaluator ignores it too */
            }
            yep_view v = yep_dom_view(units->u[ur].dom, rn->value);
            if (v.p == NULL) {
                continue;
            }
            uint32_t target = UINT32_MAX;
            if (yep_js_resolve_ref_static(units, res, sroot, gid, v.p, v.len, &target) &&
                target != UINT32_MAX) {
                ku->ref_target[id] = target;
                ku->ref_state[id] = 1;
            } else {
                ku->ref_state[id] = 2;
            }
        }
    }
}

int js_kwidx_ref(const js_kwidx* k, uint32_t gid, uint32_t* target_out) {
    if (k == NULL || gid == UINT32_MAX) {
        return -1;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        return -1;
    }
    const js_kwunit* ku = &k->u[u];
    if (ku->ref_state[local] == 0) {
        return -1;
    }
    if (ku->ref_state[local] == 1) {
        *target_out = ku->ref_target[local];
        return 1;
    }
    return 0;
}

/* The keyword's value GLOBAL node id; 1 + *val_out, 0 absent. The mask
 * bit is the fast negative; a hit scans the node's tiny slab (only
 * PRESENT keywords are there). */
int js_kwidx_get(const js_kwidx* k, uint32_t gid, uint32_t kid, uint32_t* val_out) {
    if (k == NULL || gid == UINT32_MAX || kid >= JS_KW_COUNT) {
        return 0;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        return 0;
    }
    const js_kwunit* ku = &k->u[u];
    if ((ku->mask[local] & (1ULL << kid)) == 0) {
        return 0;
    }
    uint32_t off = ku->off[local];
    uint32_t end = off + ku->cnt[local];
    for (uint32_t i = off; i < end; i++) {
        if (ku->slab[i].kw == kid) {
            if (val_out != NULL) {
                *val_out = ku->slab[i].gid;
            }
            return 1;
        }
    }
    return 0;
}

uint32_t js_kwidx_vocab(const js_kwidx* k, uint32_t gid) {
    if (k == NULL || gid == UINT32_MAX) {
        return YEP_JS_VOC_STANDARD;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        return YEP_JS_VOC_STANDARD;
    }
    return k->u[u].vocab[local];
}

/* ---- the stream plan (#2021) ---------------------------------------------
 *
 * The streaming face evaluates a deterministic keyword subset on the
 * parse-event walk. What it applies at an instance location is the
 * node's LAYER LIST: the schema object itself plus every $ref target
 * and allOf branch it composes with (2020-12: those compose with the
 * sibling keywords), each recursively flattened. The list is static —
 * a property of the schema text — so it is lowered here once:
 *
 *  - exp_node(gid) builds a node's layer list into the slab (self, the
 *    $ref target's list, then the allOf branches' lists — the order
 *    eager's walk applies them: the ref first, the node's own keywords,
 *    allOf last). A same-location cycle ($ref/allOf back to a node on
 *    the current chain) or an unresolvable $ref marks the schema not
 *    streamable: the eager route owns those verdicts (DIAG_REF / the
 *    ref-chain guard).
 *  - visit(gid) walks the applied-schema graph: a node's layer list,
 *    then every subschema position of every node in the list
 *    (properties/patternProperties/additionalProperties values, items,
 *    prefixItems, plus the ref/allOf targets' own positions). Cycles
 *    through subschema positions are FINE (a recursive tree schema
 *    descends the instance); the VISITED bit terminates them.
 *  - A node is non-streamable when it carries a keyword the streaming
 *    evaluator does not run deterministically (anyOf, oneOf, not,
 *    if/then/else, dependentSchemas, unevaluated*, uniqueItems,
 *    $dynamicRef) or a const/enum value that is not scalar-shaped
 *    (structural equality needs the DOM). Anything non-streamable ->
 *    root_streamable = 0 -> the stream face falls back to the eager
 *    route; verdicts are always the eager evaluator's. */

static const uint64_t kStream_forbidden =
    (1ULL << JS_KW_ANYOF) | (1ULL << JS_KW_ONEOF) | (1ULL << JS_KW_NOT) | (1ULL << JS_KW_IF) |
    (1ULL << JS_KW_THEN) | (1ULL << JS_KW_ELSE) | (1ULL << JS_KW_DEPENDENT_SCHEMAS) |
    (1ULL << JS_KW_UNEVALUATED_PROPERTIES) | (1ULL << JS_KW_UNEVALUATED_ITEMS) |
    (1ULL << JS_KW_UNIQUE_ITEMS) | (1ULL << JS_KW_DYNAMIC_REF) | (1ULL << JS_KW_CONTAINS) |
    (1ULL << JS_KW_MIN_CONTAINS) | (1ULL << JS_KW_MAX_CONTAINS) | (1ULL << JS_KW_PROPERTY_NAMES);

/* The schema node behind a GLOBAL id (its unit's DOM), or NULL. */
static const yep_dnode* gnode(const js_units* units, uint32_t gid) {
    if (units == NULL || gid == UINT32_MAX) {
        return NULL;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    if (u >= units->n) {
        return NULL;
    }
    return yep_dom_node(units->u[u].dom, YEP_JS_GID_NODE(gid));
}

/* schema_word's read on a schema node: the scalar view when it is a
 * string-tagged scalar (0 otherwise). */
static int s_word(const js_units* units, uint32_t gid, const char** p, uint32_t* len) {
    const yep_dnode* n = gnode(units, gid);
    if (n == NULL || n->kind != YEP_DOM_SCALAR || yep_validate_scalar_tag(n) != YEPTRIS_TAG_STR) {
        return 0;
    }
    yep_view v = yep_dom_view(units->u[YEP_JS_GID_UNIT(gid)].dom, n->value);
    if (v.p == NULL) {
        return 0;
    }
    *p = v.p;
    *len = v.len;
    return 1;
}

static int exp_slab_append(js_kwidx* k, const uint32_t* gids, uint32_t cnt, uint32_t* off_out) {
    if (cnt == 0) {
        *off_out = k->exp_n;
        return 1;
    }
    if (k->exp_n + cnt > JS_EXP_SLAB_MAX) {
        k->exp_bad = 1;
        return 0;
    }
    if (k->exp_n + cnt > k->exp_cap) {
        uint32_t cap = k->exp_cap ? k->exp_cap : 256;
        while (cap < k->exp_n + cnt) {
            cap *= 2;
        }
        uint32_t* grown = yep_alloc(yep_system_allocator(), (size_t)cap * sizeof(*grown));
        if (grown == NULL) {
            return -1;
        }
        if (k->exp_n > 0) {
            memcpy(grown, k->exp_slab, (size_t)k->exp_n * sizeof(*grown));
        }
        yep_free(yep_system_allocator(), k->exp_slab);
        k->exp_slab = grown;
        k->exp_cap = cap;
    }
    memcpy(k->exp_slab + k->exp_n, gids, (size_t)cnt * sizeof(*gids));
    *off_out = k->exp_n;
    k->exp_n += cnt;
    return 1;
}

/* Builds `gid`'s layer list into out[0..JS_EXP_MAX). 1 ok (out/ *n_out
 * set, node marked DONE), 0 non-streamable, -1 OOM. */
static int exp_node(js_kwidx* k, const js_units* units, const js_resources* res, uint32_t sroot,
                    uint32_t gid, uint32_t* out, uint32_t* n_out, int depth) {
    if (k->exp_bad) {
        return 0;
    }
    if (gid == UINT32_MAX || depth > 64) {
        k->exp_bad = 1;
        return 0;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        k->exp_bad = 1;
        return 0;
    }
    js_kwunit* ku = &k->u[u];
    uint8_t st = ku->sflag[local];
    if (st & JS_SF_DONE) {
        uint32_t cnt = ku->exp_cnt[local];
        if (cnt > JS_EXP_MAX) {
            k->exp_bad = 1;
            return 0;
        }
        if (cnt > 0) {
            memcpy(out, k->exp_slab + ku->exp_off[local], (size_t)cnt * sizeof(*out));
        }
        *n_out = cnt;
        return 1;
    }
    if (st & JS_SF_EXPANDING) {
        k->exp_bad = 1; /* a same-location cycle: the eager ref guard owns it */
        return 0;
    }
    ku->sflag[local] = (uint8_t)(st | JS_SF_EXPANDING);
    const yep_dnode* n = gnode(units, gid);
    if (n == NULL) {
        k->exp_bad = 1;
        return 0;
    }
    uint32_t cnt = 0;
    int flag_false = 0;
    if (n->kind == YEP_DOM_MAPPING) {
        uint64_t mask = ku->mask[local];
        if ((mask & kStream_forbidden) != 0) {
            ku->sflag[local] = st;
            k->exp_bad = 1;
            return 0;
        }
        /* const / enum: only scalar-shaped values are streamable */
        uint32_t cv;
        if (js_kwidx_get(k, gid, JS_KW_CONST, &cv) && cv != UINT32_MAX) {
            const yep_dnode* cn = gnode(units, cv);
            if (cn != NULL && cn->kind != YEP_DOM_SCALAR) {
                ku->sflag[local] = st;
                k->exp_bad = 1;
                return 0;
            }
        }
        uint32_t ev;
        if (js_kwidx_get(k, gid, JS_KW_ENUM, &ev) && ev != UINT32_MAX) {
            const yep_dnode* en = gnode(units, ev);
            if (en != NULL && en->kind == YEP_DOM_SEQUENCE) {
                uint32_t ue = YEP_JS_GID_UNIT(ev);
                uint32_t ch = en->first_child;
                while (ch != UINT32_MAX) {
                    const yep_dnode* cn = gnode(units, YEP_JS_GID(ue, ch));
                    if (cn != NULL && cn->kind != YEP_DOM_SCALAR) {
                        ku->sflag[local] = st;
                        k->exp_bad = 1;
                        return 0;
                    }
                    const yep_dnode* cc = gnode(units, YEP_JS_GID(ue, ch));
                    ch = cc != NULL ? cc->next_sibling : UINT32_MAX;
                }
            }
        }
        /* the $ref target's list first (eager applies the ref before
         * the node's own keywords) — only a readable $ref expands */
        uint32_t rv;
        if (js_kwidx_get(k, gid, JS_KW_REF, &rv) && rv != UINT32_MAX) {
            const char* rp = NULL;
            uint32_t rl = 0;
            if (s_word(units, rv, &rp, &rl)) {
                uint32_t target = UINT32_MAX;
                if (!yep_js_resolve_ref_static(units, res, sroot, gid, rp, rl, &target) ||
                    target == UINT32_MAX) {
                    ku->sflag[local] = st;
                    k->exp_bad = 1;
                    return 0;
                }
                uint32_t sub = 0;
                int rc = exp_node(k, units, res, sroot, target, out, &sub, depth + 1);
                if (rc <= 0) {
                    ku->sflag[local] = st;
                    return rc;
                }
                if (sub > JS_EXP_MAX - cnt) {
                    ku->sflag[local] = st;
                    k->exp_bad = 1;
                    return 0;
                }
                cnt += sub;
            }
        }
        /* self */
        if (cnt >= JS_EXP_MAX) {
            ku->sflag[local] = st;
            k->exp_bad = 1;
            return 0;
        }
        out[cnt++] = gid;
        /* allOf branches last */
        uint32_t av;
        if (js_kwidx_get(k, gid, JS_KW_ALLOF, &av) && av != UINT32_MAX) {
            const yep_dnode* an = gnode(units, av);
            if (an != NULL && an->kind == YEP_DOM_SEQUENCE) {
                uint32_t ua = YEP_JS_GID_UNIT(av);
                uint32_t ch = an->first_child;
                while (ch != UINT32_MAX) {
                    uint32_t cgid = YEP_JS_GID(ua, ch);
                    const yep_dnode* cn = gnode(units, cgid);
                    if (cn == NULL) {
                        ku->sflag[local] = st;
                        k->exp_bad = 1;
                        return 0;
                    }
                    uint32_t sub = 0;
                    int rc = exp_node(k, units, res, sroot, cgid, out + cnt, &sub, depth + 1);
                    if (rc <= 0) {
                        ku->sflag[local] = st;
                        return rc;
                    }
                    if (sub > JS_EXP_MAX - cnt) {
                        ku->sflag[local] = st;
                        k->exp_bad = 1;
                        return 0;
                    }
                    cnt += sub;
                    ch = cn->next_sibling;
                }
            }
        }
    } else {
        if (n->kind == YEP_DOM_SCALAR && yep_validate_scalar_tag(n) == YEPTRIS_TAG_BOOL) {
            yep_view v = yep_dom_view(units->u[u].dom, n->value);
            if (v.len == 5 && memcmp(v.p, "false", 5) == 0) {
                flag_false = 1;
            }
        }
        out[cnt++] = gid;
    }
    if (cnt == 0 || cnt > JS_EXP_MAX) {
        ku->sflag[local] = st;
        k->exp_bad = 1;
        return 0;
    }
    uint32_t off = 0;
    int arc = exp_slab_append(k, out, cnt, &off);
    if (arc <= 0) {
        ku->sflag[local] = st;
        return arc; /* -1 OOM */
    }
    ku->exp_off[local] = off;
    ku->exp_cnt[local] = (uint16_t)cnt;
    ku->sflag[local] = (uint8_t)(st | JS_SF_DONE | (flag_false ? JS_SF_FALSE : 0));
    *n_out = cnt;
    return 1;
}

/* Visits a node's layer list, then the subschema positions of every
 * node in it (properties / patternProperties / additionalProperties /
 * items / prefixItems). 1 ok, 0 non-streamable, -1 OOM. */
static int exp_visit(js_kwidx* k, const js_units* units, const js_resources* res, uint32_t sroot,
                     uint32_t gid, int depth) {
    if (k->exp_bad) {
        return 0;
    }
    if (depth > 64) {
        k->exp_bad = 1;
        return 0;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        k->exp_bad = 1;
        return 0;
    }
    js_kwunit* ku = &k->u[u];
    if (ku->sflag[local] & JS_SF_VISITED) {
        return 1;
    }
    uint32_t layers[JS_EXP_MAX];
    uint32_t nl = 0;
    int rc = exp_node(k, units, res, sroot, gid, layers, &nl, depth);
    if (rc <= 0) {
        return rc;
    }
    ku->sflag[local] |= JS_SF_VISITED;
    for (uint32_t i = 0; i < nl; i++) {
        uint32_t lg = layers[i];
        uint32_t lu = YEP_JS_GID_UNIT(lg);
        uint32_t ll = YEP_JS_GID_NODE(lg);
        if (lu >= k->n || ll >= k->u[lu].n) {
            k->exp_bad = 1;
            return 0;
        }
        const yep_dnode* n = gnode(units, lg);
        if (n == NULL || n->kind != YEP_DOM_MAPPING) {
            continue;
        }
        /* the mapping-valued subschema keywords: values are schemas */
        static const uint32_t k_value_maps[] = {JS_KW_PROPERTIES, JS_KW_PATTERN_PROPERTIES};
        for (size_t wi = 0; wi < sizeof(k_value_maps) / sizeof(k_value_maps[0]); wi++) {
            uint32_t mv;
            if (!js_kwidx_get(k, lg, k_value_maps[wi], &mv) || mv == UINT32_MAX) {
                continue;
            }
            const yep_dnode* mn = gnode(units, mv);
            if (mn == NULL || mn->kind != YEP_DOM_MAPPING) {
                continue;
            }
            uint32_t um = YEP_JS_GID_UNIT(mv);
            uint32_t pk = mn->first_child;
            while (pk != UINT32_MAX) {
                const yep_dnode* pkn = gnode(units, YEP_JS_GID(um, pk));
                uint32_t pv = pkn != NULL ? pkn->next_sibling : UINT32_MAX;
                if (pv != UINT32_MAX) {
                    int r = exp_visit(k, units, res, sroot, YEP_JS_GID(um, pv), depth + 1);
                    if (r <= 0) {
                        return r;
                    }
                }
                pk = pv != UINT32_MAX ? (gnode(units, YEP_JS_GID(um, pv))
                                             ? gnode(units, YEP_JS_GID(um, pv))->next_sibling
                                             : UINT32_MAX)
                                      : UINT32_MAX;
            }
        }
        /* single-schema keywords */
        static const uint32_t k_one_schema[] = {JS_KW_ADDITIONAL_PROPERTIES, JS_KW_ITEMS};
        for (size_t wi = 0; wi < sizeof(k_one_schema) / sizeof(k_one_schema[0]); wi++) {
            uint32_t sv;
            if (!js_kwidx_get(k, lg, k_one_schema[wi], &sv) || sv == UINT32_MAX) {
                continue;
            }
            const yep_dnode* sn = gnode(units, sv);
            if (sn == NULL) {
                continue;
            }
            if (sn->kind == YEP_DOM_SEQUENCE && k_one_schema[wi] == JS_KW_ITEMS) {
                /* the draft-07 tuple form: per-index schemas */
                uint32_t us = YEP_JS_GID_UNIT(sv);
                uint32_t ch = sn->first_child;
                while (ch != UINT32_MAX) {
                    const yep_dnode* cn = gnode(units, YEP_JS_GID(us, ch));
                    int r = exp_visit(k, units, res, sroot, YEP_JS_GID(us, ch), depth + 1);
                    if (r <= 0) {
                        return r;
                    }
                    ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                }
            } else {
                int r = exp_visit(k, units, res, sroot, sv, depth + 1);
                if (r <= 0) {
                    return r;
                }
            }
        }
        /* prefixItems: a sequence of schemas */
        uint32_t pv;
        if (js_kwidx_get(k, lg, JS_KW_PREFIX_ITEMS, &pv) && pv != UINT32_MAX) {
            const yep_dnode* pn = gnode(units, pv);
            if (pn != NULL && pn->kind == YEP_DOM_SEQUENCE) {
                uint32_t up = YEP_JS_GID_UNIT(pv);
                uint32_t ch = pn->first_child;
                while (ch != UINT32_MAX) {
                    const yep_dnode* cn = gnode(units, YEP_JS_GID(up, ch));
                    int r = exp_visit(k, units, res, sroot, YEP_JS_GID(up, ch), depth + 1);
                    if (r <= 0) {
                        return r;
                    }
                    ch = cn != NULL ? cn->next_sibling : UINT32_MAX;
                }
            }
        }
    }
    return 1;
}

static int stream_plan_build(js_kwidx* k, const js_units* units, const js_resources* res) {
    if (units == NULL || units->n == 0) {
        return 0;
    }
    uint32_t sroot = YEP_JS_GID(0, units->u[0].root);
    int rc = exp_visit(k, units, res, sroot, sroot, 0);
    if (rc < 0) {
        return -1;
    }
    k->root_streamable = rc == 1 && !k->exp_bad;
    /* the static $ref cache (every unit, streamable or not) */
    ref_cache_build(k, units, res);
    return 0;
}

uint32_t js_kwidx_expand(const js_kwidx* k, uint32_t gid, uint32_t* out, uint32_t cap) {
    if (k == NULL || !k->root_streamable || gid == UINT32_MAX) {
        return 0;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        return 0;
    }
    const js_kwunit* ku = &k->u[u];
    if ((ku->sflag[local] & JS_SF_DONE) == 0) {
        return 0;
    }
    uint32_t cnt = ku->exp_cnt[local];
    if (cnt == 0 || cnt > cap) {
        return 0;
    }
    memcpy(out, k->exp_slab + ku->exp_off[local], (size_t)cnt * sizeof(*out));
    return cnt;
}

int js_kwidx_is_false(const js_kwidx* k, uint32_t gid) {
    if (k == NULL || gid == UINT32_MAX) {
        return 0;
    }
    uint32_t u = YEP_JS_GID_UNIT(gid);
    uint32_t local = YEP_JS_GID_NODE(gid);
    if (u >= k->n || local >= k->u[u].n) {
        return 0;
    }
    return (k->u[u].sflag[local] & JS_SF_FALSE) != 0;
}

int js_kwidx_streamable(const js_kwidx* k) {
    return k != NULL && k->root_streamable != 0;
}
