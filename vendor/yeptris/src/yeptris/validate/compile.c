/* compile.c — the compiled-schema economy (#885 item 3).
 *
 * The leptris-XSD shape (~/src/leptris/leptris/src/leptris/xsd/):
 * parse the schema ONCE, retain the DOM and the derived state, validate
 * many instance streams against the retained model. The handle owns
 * everything it reads — the schema bytes (copied: the DOM's scalar
 * views borrow them), the parsed document (its DOM, pools and finish
 * pool die with yeptris_document_free), and the compiled pattern
 * programs (the XSD content-model analog: `(a+)+$` compiles once at
 * compile time, not once per validated string). One free call releases
 * it all — no refcounting, the document-ownership law.
 *
 * The pattern programs are populated EAGERLY by a DFS over the schema
 * tree (`pattern` values and `patternProperties` keys — the kernel's
 * only two consumers), so the handle is immutable after compile and
 * `yeptris_schema_validate` is a pure reader: one schema handle per
 * thread like documents; read-only sharing across threads is safe.
 * An invalid pattern is simply not retained — every use then recompiles
 * to the one-shot's -1 (ignored keyword), never a guess.
 *
 * The one-shot face (yeptris_json_schema_validate) routes through the
 * same compile+validate machinery internally: identical parse, walk
 * and report code paths, so its observable statuses and byte-for-byte
 * verdicts are preserved (the 1298-case suite port is the referee).
 */

#include <string.h>

#include <yeptris/dom.h>
#include <yeptris/json.h>
#include <yeptris/validate.h>
#ifdef YEPTRIS_WITH_CBOR
#include <yeptris/cbor.h>
#endif

#include "../common/error.h"
#include "../doc.h"
#include "../memory/allocator.h"
#include "../tape_in.h"
#include "internal.h"

/* The compiled schema. Opaque at the face (validate.h); everything it
 * reads dies with it. One unit per schema document: unit 0 is the root
 * schema, units 1.. are the caller-supplied external documents (#1996). */
struct yeptris_schema {
    char** bytes;            /* owned: the schema bytes (the DOMs' views borrow them) */
    yeptris_document** docs; /* owned: the parsed documents */
    js_unit* units;          /* owned: unit_n entries */
    uint32_t unit_n;
    js_units junits;     /* the view over `units` handed to the walk */
    const yep_dom* dom;  /* unit 0's DOM (yep_doc_dom) */
    uint32_t sroot;      /* unit 0's root (local node id) */
    yep_re_cache* cache; /* owned: pattern source -> compiled NFA; immutable after compile */
    js_resources* res;   /* owned: $id/$anchor/$dynamicAnchor map + ref-site bases + dialects */
    js_kwidx* kw;        /* owned: the compiled keyword plan (kwindex.c, #2021) */
    int force_format;    /* compile option: format assertion in every dialect */
};

/* ---- the pattern collection (compile-time, eager) ----------------------- */

static int collect_patterns(yep_re_cache* t, const yep_dom* d, uint32_t id, int depth);

/* Collects every pattern source of one mapping pair set. 0 ok, -1 OOM. */
static int collect_map(yep_re_cache* t, const yep_dom* d, uint32_t map_id, int depth) {
    const yep_dnode* m = yep_dom_node(d, map_id);
    uint32_t k = m->first_child;
    while (k != UINT32_MAX) {
        uint32_t v = yep_dom_node(d, k) ? yep_dom_node(d, k)->next_sibling : UINT32_MAX;
        const yep_dnode* kn = yep_dom_node(d, k);
        const yep_dnode* vn = v != UINT32_MAX ? yep_dom_node(d, v) : NULL;
        if (kn != NULL && kn->kind == YEP_DOM_SCALAR) {
            yep_view kv = yep_dom_view(d, kn->value);
            /* the keyword names, matched by bytes like the walk's kw_get */
            if (kv.len == 7 && memcmp(kv.p, "pattern", 7) == 0) {
                /* "pattern": the value is the pattern source (a string
                 * scalar, schema_word's exact read) */
                if (vn != NULL && vn->kind == YEP_DOM_SCALAR &&
                    yep_validate_scalar_tag(vn) == YEPTRIS_TAG_STR) {
                    yep_view vv = yep_dom_view(d, vn->value);
                    if (vv.p != NULL && yep_re_cache_add(t, vv.p, vv.len) < 0) {
                        return -1;
                    }
                }
            } else if (kv.len == 17 && memcmp(kv.p, "patternProperties", 17) == 0) {
                /* "patternProperties": its KEYS are the pattern sources */
                if (vn != NULL && vn->kind == YEP_DOM_MAPPING) {
                    uint32_t pk = vn->first_child;
                    while (pk != UINT32_MAX) {
                        uint32_t pv =
                            yep_dom_node(d, pk) ? yep_dom_node(d, pk)->next_sibling : UINT32_MAX;
                        const yep_dnode* pkn = yep_dom_node(d, pk);
                        if (pkn != NULL && pkn->kind == YEP_DOM_SCALAR &&
                            yep_validate_scalar_tag(pkn) == YEPTRIS_TAG_STR) {
                            yep_view pw = yep_dom_view(d, pkn->value);
                            if (pw.p != NULL && yep_re_cache_add(t, pw.p, pw.len) < 0) {
                                return -1;
                            }
                        }
                        pk = pv;
                    }
                }
            }
        }
        /* the rest of the schema rides the values (keys are scalars —
         * nothing under them; the walk reaches nodes the same way) */
        if (v != UINT32_MAX && collect_patterns(t, d, v, depth + 1) != 0) {
            return -1;
        }
        k = v != UINT32_MAX && yep_dom_node(d, v) ? yep_dom_node(d, v)->next_sibling : UINT32_MAX;
    }
    return 0;
}

/* Depth-bounded DFS gathering every pattern the walk can reach. 0 ok,
 * -1 OOM. Aliases are skipped: the walk sees an alias node as opaque
 * (never a mapping), so no reachable pattern hides behind one. */
static int collect_patterns(yep_re_cache* t, const yep_dom* d, uint32_t id, int depth) {
    if (depth > YEP_DOM_MAX_DEPTH) {
        return 0; /* the walk's own guard: deeper nodes are unreachable to it too */
    }
    const yep_dnode* n = yep_dom_node(d, id);
    if (n == NULL) {
        return 0;
    }
    if (n->kind == YEP_DOM_MAPPING) {
        return collect_map(t, d, id, depth);
    }
    if (n->kind == YEP_DOM_SEQUENCE) {
        uint32_t ch = n->first_child;
        while (ch != UINT32_MAX) {
            uint32_t next = yep_dom_node(d, ch) ? yep_dom_node(d, ch)->next_sibling : UINT32_MAX;
            if (collect_patterns(t, d, ch, depth + 1) != 0) {
                return -1;
            }
            ch = next;
        }
    }
    return 0;
}

/* ---- the seam with the explicit status (internal.h) --------------------- */

/* The size-versioned options reads (#1996): every field gates on its
 * own offsetof, never sizeof(*opts). */
static const yeptris_schema_resource* opts_resources(const yeptris_schema_options* o,
                                                     uint32_t* count) {
    *count = 0;
    if (o == NULL) {
        return NULL;
    }
    if (o->size < (uint32_t)(offsetof(yeptris_schema_options, resources) + sizeof(o->resources))) {
        return NULL;
    }
    if (o->size >=
        (uint32_t)(offsetof(yeptris_schema_options, resource_count) + sizeof(o->resource_count))) {
        *count = o->resource_count;
    }
    return o->resources;
}

static int opts_force_format(const yeptris_schema_options* o) {
    if (o == NULL) {
        return 0;
    }
    if (o->size < (uint32_t)(offsetof(yeptris_schema_options, format_assertion) +
                             sizeof(o->format_assertion))) {
        return 0;
    }
    return o->format_assertion != 0;
}

/* Releases every unit document and byte copy the handle owns. */
static void schema_release_units(char** bytes, yeptris_document** docs, uint32_t n) {
    const yep_allocator* sys = yep_system_allocator();
    for (uint32_t i = 0; i < n; i++) {
        yeptris_document_free(docs[i]);
        yep_free(sys, bytes[i]);
    }
}

/* Parses one schema document (the root or an external resource):
 * copies the bytes first (the DOM's scalar views borrow them), parses
 * with the core12 model (the YAML->JSON data model), and demands a
 * document. NULL on failure with *st set (ARG: no document; PARSE:
 * the parse's status; MEMORY). */
static yeptris_document* unit_parse(const char* bytes, size_t n, YeptrisStatus* st,
                                    char** copy_out) {
    *copy_out = NULL;
    const yep_allocator* sys = yep_system_allocator();
    char* copy = NULL;
    if (n > 0) {
        copy = yep_alloc(sys, n);
        if (copy == NULL) {
            *st = YEPTRIS_ERROR_MEMORY;
            return NULL;
        }
        memcpy(copy, bytes, n);
    }
    YeptrisParseOptions opts;
    memset(&opts, 0, sizeof(opts)); /* core12: the YAML->JSON data model */
    YeptrisStatus ps = YEPTRIS_OK;
    yeptris_document* doc = (yeptris_document*)yeptris_parse_eager_ex(copy, n, &opts, &ps);
    if (doc == NULL) {
        yep_free(sys, copy);
        if (ps == YEPTRIS_OK) { /* empty bytes: the stream holds no document */
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                          "the schema bytes hold no document");
            *st = YEPTRIS_ERROR_ARG;
        } else {
            *st = ps; /* the schema did not parse — the engine's own status */
        }
        return NULL;
    }
    const yep_dom* dom = yep_doc_dom(doc);
    if (dom == NULL || dom->dcount == 0) {
        yeptris_document_free(doc);
        yep_free(sys, copy);
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "the schema bytes hold no document");
        *st = YEPTRIS_ERROR_ARG;
        return NULL;
    }
    *copy_out = copy;
    return doc;
}

yeptris_schema* yep_schema_compile_ex(const char* bytes, size_t n,
                                      const yeptris_schema_options* opts, YeptrisStatus* st) {
    *st = YEPTRIS_OK;
    if (bytes == NULL && n != 0) {
        *st = YEPTRIS_ERROR_ARG;
        return NULL;
    }
    const yep_allocator* sys = yep_system_allocator();
    uint32_t res_count = 0;
    const yeptris_schema_resource* resources = opts_resources(opts, &res_count);
    if (res_count > YEP_JS_MAX_UNITS - 1 || (res_count > 0 && resources == NULL)) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "too many external schema documents (max %u)", YEP_JS_MAX_UNITS - 1);
        *st = YEPTRIS_ERROR_ARG;
        return NULL;
    }
    uint32_t unit_n = 1 + res_count;
    char** ubytes = yep_alloc(sys, (size_t)unit_n * sizeof(*ubytes));
    yeptris_document** udocs = yep_alloc(sys, (size_t)unit_n * sizeof(*udocs));
    js_unit* units = yep_alloc(sys, (size_t)unit_n * sizeof(*units));
    if (ubytes == NULL || udocs == NULL || units == NULL) {
        yep_free(sys, ubytes);
        yep_free(sys, udocs);
        yep_free(sys, units);
        *st = YEPTRIS_ERROR_MEMORY;
        return NULL;
    }
    memset(ubytes, 0, (size_t)unit_n * sizeof(*ubytes));
    memset(udocs, 0, (size_t)unit_n * sizeof(*udocs));
    memset(units, 0, (size_t)unit_n * sizeof(*units));
    uint32_t parsed = 0;

    /* unit 0: document 0 of the root schema stream (the one-shot's rule) */
    udocs[0] = unit_parse(bytes, n, st, &ubytes[0]);
    if (udocs[0] == NULL) {
        schema_release_units(ubytes, udocs, parsed);
        yep_free(sys, ubytes);
        yep_free(sys, udocs);
        yep_free(sys, units);
        return NULL;
    }
    parsed = 1;
    const yep_dom* dom0 = yep_doc_dom(udocs[0]);
    units[0].dom = dom0;
    units[0].root = dom0->docs[0];
    units[0].uri = "";
    units[0].uri_len = 0;

    /* the caller's external documents, one unit each */
    for (uint32_t r = 0; r < res_count; r++) {
        const yeptris_schema_resource* re = &resources[r];
        /* every external document is addressed by its retrieval URI
         * (non-empty, within the URI cap — the identifier map's bound) */
        if ((re->schema == NULL && re->schema_len != 0) || re->uri == NULL || re->uri_len == 0 ||
            re->uri_len >= YEP_JS_URI_MAX) {
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                          "external schema document %u has no usable retrieval URI", r);
            *st = YEPTRIS_ERROR_ARG;
            schema_release_units(ubytes, udocs, parsed);
            yep_free(sys, ubytes);
            yep_free(sys, udocs);
            yep_free(sys, units);
            return NULL;
        }
        uint32_t u = 1 + r;
        udocs[u] = unit_parse(re->schema, re->schema_len, st, &ubytes[u]);
        if (udocs[u] == NULL) {
            schema_release_units(ubytes, udocs, parsed);
            yep_free(sys, ubytes);
            yep_free(sys, udocs);
            yep_free(sys, units);
            return NULL;
        }
        parsed++;
        const yep_dom* d = yep_doc_dom(udocs[u]);
        units[u].dom = d;
        units[u].root = d->docs[0];
        units[u].uri = re->uri;
        units[u].uri_len = re->uri_len;
    }

    js_units js;
    js.u = units;
    js.n = unit_n;

    /* the pattern programs: compiled once, here (a failure to retain is
     * an allocation failure — loud, like every constructor's OOM) */
    yep_re_cache* cache = yep_re_cache_new();
    int pat_ok = cache != NULL;
    for (uint32_t u = 0; pat_ok && u < unit_n; u++) {
        if (collect_patterns(cache, units[u].dom, units[u].root, 0) != 0) {
            pat_ok = 0;
        }
    }
    if (!pat_ok) {
        yep_re_cache_free(cache);
        schema_release_units(ubytes, udocs, parsed);
        yep_free(sys, ubytes);
        yep_free(sys, udocs);
        yep_free(sys, units);
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0,
                      "the schema's pattern programs failed to compile");
        *st = YEPTRIS_ERROR_MEMORY;
        return NULL;
    }

    /* the identifier map: $id resources, anchors, ref-site bases, the
     * dialect vocabularies — built once by the crawl, read-only
     * afterwards (OOM and a refused required vocabulary are loud) */
    int refused = 0;
    js_resources* res = yep_js_resources_crawl(&js, &refused);
    if (res == NULL) {
        yep_re_cache_free(cache);
        schema_release_units(ubytes, udocs, parsed);
        yep_free(sys, ubytes);
        yep_free(sys, udocs);
        yep_free(sys, units);
        if (refused) {
            yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                          "the schema requires a vocabulary this implementation does not "
                          "recognize");
            *st = YEPTRIS_ERROR_ARG;
        } else {
            yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0,
                          "the schema's identifier map failed to build");
            *st = YEPTRIS_ERROR_MEMORY;
        }
        return NULL;
    }

    /* the compiled keyword plan (#2021): each schema node's present
     * keywords and resolved vocabulary, lowered once — the evaluator
     * reads this instead of walking the schema mapping per keyword */
    js_kwidx* kw = yep_js_kwidx_build(&js, res);
    if (kw == NULL) {
        yep_js_resources_free(res);
        yep_re_cache_free(cache);
        schema_release_units(ubytes, udocs, parsed);
        yep_free(sys, ubytes);
        yep_free(sys, udocs);
        yep_free(sys, units);
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0,
                      "the schema's keyword plan failed to build");
        *st = YEPTRIS_ERROR_MEMORY;
        return NULL;
    }

    yeptris_schema* s = yep_alloc(sys, sizeof(*s));
    if (s == NULL) {
        yep_js_kwidx_free(kw);
        yep_js_resources_free(res);
        yep_re_cache_free(cache);
        schema_release_units(ubytes, udocs, parsed);
        yep_free(sys, ubytes);
        yep_free(sys, udocs);
        yep_free(sys, units);
        *st = YEPTRIS_ERROR_MEMORY;
        return NULL;
    }
    s->bytes = ubytes;
    s->docs = udocs;
    s->units = units;
    s->unit_n = unit_n;
    s->dom = units[0].dom;
    s->sroot = units[0].root;
    s->cache = cache;
    s->res = res;
    s->kw = kw;
    s->junits.u = s->units;
    s->junits.n = unit_n;
    s->force_format = opts_force_format(opts);
    return s;
}

yeptris_schema* yep_schema_compile_st(const char* bytes, size_t n, YeptrisStatus* st) {
    return yep_schema_compile_ex(bytes, n, NULL, st);
}

/* ---- the public face (validate.h) --------------------------------------- */

YEPTRIS_API yeptris_schema* yeptris_schema_compile(const char* bytes, size_t n) {
    YeptrisStatus st = YEPTRIS_OK;
    return yep_schema_compile_ex(bytes, n, NULL, &st); /* the error channel carries the why */
}

YEPTRIS_API yeptris_schema* yeptris_schema_compile_ex(const char* bytes, size_t n,
                                                      const yeptris_schema_options* opts) {
    YeptrisStatus st = YEPTRIS_OK;
    return yep_schema_compile_ex(bytes, n, opts, &st);
}

/* The tag-driven hook's read-only view (internal.h, #906 slice 4):
 * everything the subtree walk reads, borrowed from the handle — the
 * REGISTRY LAW keeps the handle alive underneath it. */
void yep_schema_view_of(const yeptris_schema* s, yep_schema_view* out) {
    if (out == NULL) {
        return;
    }
    if (s == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    out->units = &s->junits;
    out->cache = s->cache;
    out->res = s->res;
    out->kw = s->kw;
    out->force_format = s->force_format;
}

YEPTRIS_API void yeptris_schema_free(yeptris_schema* s) {
    if (s == NULL) {
        return;
    }
    const yep_allocator* sys = yep_system_allocator();
    yep_js_kwidx_free(s->kw);
    yep_js_resources_free(s->res);
    yep_re_cache_free(s->cache);
    schema_release_units(s->bytes, s->docs, s->unit_n); /* DOMs and every pool under them */
    yep_free(sys, s->bytes);                            /* the views' homes */
    yep_free(sys, s->docs);
    yep_free(sys, s->units);
    yep_free(sys, s);
}

YEPTRIS_API YeptrisStatus yeptris_schema_validate(yeptris_schema* s, const char* buf, size_t len,
                                                  yeptris_validate_report** out) {
    if (out == NULL || s == NULL || (buf == NULL && len != 0)) {
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;

    /* the instance stream: strict JSON rides the JSON fast path (the
     * JSON gate proves the input is pure JSON, and the tape-derived
     * DOM carries the same values the YAML front-end builds for JSON
     * text); anything else falls to the eager core12 parse — the
     * face's own front-end, the same walk, the same diagnostics. */
    YeptrisStatus st = YEPTRIS_OK;
    YeptrisDocument idoc = len > 0 ? yeptris_parse_json(buf, len, &st) : NULL;
    if (idoc == NULL) {
        YeptrisParseOptions opts;
        memset(&opts, 0, sizeof(opts));
        st = YEPTRIS_OK;
        idoc = yeptris_parse_eager_ex(buf, len, &opts, &st);
    }
    if (idoc == NULL) {
        if (st == YEPTRIS_OK) {
            /* an empty instance stream: nothing to invalidate */
            yeptris_validate_report* r = yep_validate_report_new();
            if (r == NULL) {
                return YEPTRIS_ERROR_MEMORY;
            }
            *out = r;
            return YEPTRIS_OK;
        }
        return st; /* the parse's own error */
    }
    yep_dom* idom = yep_doc_dom((yeptris_document*)idoc);
    if (idom == NULL) {
        yeptris_document_free(idoc);
        return YEPTRIS_ERROR_MEMORY;
    }

    yeptris_validate_report* r = yep_validate_report_new();
    if (r == NULL) {
        yeptris_document_free(idoc);
        return YEPTRIS_ERROR_MEMORY;
    }
    /* the handle is a pure reader here (its cache and identifier map
     * are immutable): the same walk, the same report shape, the
     * one-shot's verdicts */
    int rc = yep_jsonschema_run(&s->junits, idom, idom->docs, idom->dcount, r, s->cache, s->res,
                                s->kw, s->force_format);
    yeptris_document_free(idoc);
    if (rc != 0) {
        yeptris_validate_report_free(r);
        return YEPTRIS_ERROR_MEMORY;
    }
    *out = r;
    return r->count > 0 ? YEPTRIS_ERROR_SCHEMA : YEPTRIS_OK;
}

/* The document face (#2021): the already-parsed tree, the same walk
 * and report law as the byte face (the parse simply happened outside).
 * A NULL / empty document is the empty stream — valid, empty report. */
YEPTRIS_API YeptrisStatus yeptris_schema_validate_document(yeptris_schema* s, YeptrisDocument doc,
                                                           yeptris_validate_report** out) {
    if (out == NULL || s == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;
    yep_dom* idom = doc != NULL ? yep_doc_dom((yeptris_document*)doc) : NULL;
    if (doc != NULL && idom == NULL) {
        return YEPTRIS_ERROR_MEMORY; /* a lazy tree that failed to build */
    }
    yeptris_validate_report* r = yep_validate_report_new();
    if (r == NULL) {
        return YEPTRIS_ERROR_MEMORY;
    }
    if (idom == NULL) {
        *out = r; /* the empty stream */
        return YEPTRIS_OK;
    }
    int rc = yep_jsonschema_run(&s->junits, idom, idom->docs, idom->dcount, r, s->cache, s->res,
                                s->kw, s->force_format);
    if (rc != 0) {
        yeptris_validate_report_free(r);
        return YEPTRIS_ERROR_MEMORY;
    }
    *out = r;
    return r->count > 0 ? YEPTRIS_ERROR_SCHEMA : YEPTRIS_OK;
}

#ifdef YEPTRIS_WITH_CBOR
/* The CBOR face (#2021): decode the item to the same DOM the YAML/JSON
 * faces build (CBOR is the JSON data model in binary), run the same
 * walk. The binary has no lines: the byte offset is kept, line/col are
 * zeroed after the walk (a 0x0A byte inside a bytestring is not a
 * newline). */
YEPTRIS_API YeptrisStatus yeptris_schema_validate_cbor(yeptris_schema* s, const void* buf,
                                                       size_t len, uint32_t cbor_opts,
                                                       yeptris_validate_report** out) {
    if (out == NULL || s == NULL || (buf == NULL && len != 0)) {
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;
    YeptrisStatus dst = YEPTRIS_OK;
    YeptrisDocument idoc = yeptris_cbor_decode(buf, len, cbor_opts, &dst);
    if (idoc == NULL) {
        return dst != YEPTRIS_OK ? dst : YEPTRIS_ERROR_PARSE;
    }
    YeptrisStatus st = yeptris_schema_validate_document(s, idoc, out);
    yeptris_document_free(idoc);
    if (*out != NULL) {
        yeptris_validate_report* r = *out;
        for (uint32_t i = 0; i < r->count; i++) {
            r->diags[i].line = 0;
            r->diags[i].col = 0;
        }
    }
    return st;
}
#endif /* YEPTRIS_WITH_CBOR */
