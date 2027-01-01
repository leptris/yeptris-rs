/* validate/internal.h — the validation face's shared internals (#882).
 *
 * Private to src/yeptris/validate/: the report shape, the diagnostic
 * emitter (path capture + line/col resolution), and the JSON-pointer
 * scratch path. The two walks (validate.c's schema family and
 * jsonschema.c's keyword subset) share only this — MECE keeps the
 * checks themselves in their own TUs.
 */
#ifndef YEP_VALIDATE_INTERNAL_H
#define YEP_VALIDATE_INTERNAL_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#include <yeptris/validate.h>

#include "../dom/dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The report cap: a hostile document can carry O(nodes) violations, so
 * the walk stops here and the LIMIT sentinel replaces the last slot. */
#define YEP_VALIDATE_MAX_DIAGS 256

struct yeptris_validate_report {
    yeptris_diagnostic* diags;
    uint32_t count;
    int truncated;
};

typedef struct yep_vctx {
    const yep_dom* dom;
    yeptris_validate_report* rep;
    /* line/col resolution over the node bytes (lazy: built on the
     * first positioned diagnostic; valid documents never pay) */
    const char* input;
    size_t input_len;
    uint32_t* line_off; /* byte offset of every line start */
    uint32_t line_cnt, line_cap;
    /* JSON-pointer path under construction (DFS scratch) */
    char* path;
    size_t path_len, path_cap;
    int depth; /* the walk's nesting guard (never exceeds the DOM's) */
    int oom;   /* an allocation failed: stop diagnosing */
    /* JSON Schema trial suppression (anyOf/oneOf/not probes): emits
     * inside a probe never reach the report and never touch
     * fail_mark — the probe's own validity is ITS trial_fail delta
     * (zero delta = held), the enclosing application's is its
     * fail_mark delta */
    int suppress;
    /* the walks' invalid-application counters: every emit increments
     * exactly one of them (suppressed -> trial_fail, otherwise
     * fail_mark), so an application's validity is one comparison (the
     * unevaluated* annotation model reads fail_mark) */
    int fail_mark;
    int trial_fail;
    int ref_depth; /* consecutive $ref/$dynamicRef expansions */
    /* the event route's staging hook (#902): when set, composed
     * diagnostics join the OPEN mapping's stage (the flush replays
     * [own tag][duplicates][pair content] so report order stays the
     * DOM walk's); the cap counts the walk position (rep count +
     * staged). NULL on the DOM route — the report path, unchanged. */
    void (*stage_put)(void* stage, const yeptris_diagnostic* d);
    void* stage;
    size_t staged;
    /* the tag-driven registry (#906 slice 4): NULL = no bindings —
     * the DOM route only (the event route keeps its lanes). */
    const yeptris_schema_registry* reg;
} yep_vctx;

/* Offset of a node's first positioned byte (the value span of the node
 * itself, or of its first scalar leaf for collections; UINT32_MAX when
 * everything reachable lives in the arena — line/col unknown). */
uint32_t yep_validate_node_off(const yep_dom* d, uint32_t id);

/* ---- the fact cores (shared by the DOM walk and the event route) -------
 *
 * The family checks read five facts per node: kind (yep_dom_kind),
 * explicit-tag presence, the resolved tag id, the plainness law
 * (PLAIN style or the implicit flag), and the value bytes. The DOM
 * walk extracts them from yep_dnode; the event route (#902) extracts
 * the same five from the engine's events — both call THESE cores, so
 * a verdict change lands once and both routes move together. `off` is
 * the caller's position fact (the DOM's node_off law / the event
 * route's borrowed-view law); UINT32_MAX = unpositioned (line/col 0).
 * A zero-length value decodes to {NULL, 0} (the yep_dom_view law). */

/* The scalar tag law: explicit tag wins, then the resolver verdict for
 * plain/implicit scalars, then str for quoted/block styles. */
uint8_t yep_validate_tag_of(uint8_t tag_id, int has_tag, int plainish);

/* Explicit-tag consistency (both families). */
struct yep_resolver;
void yep_check_tag_facts(yep_vctx* c, int kind, int has_tag, uint8_t tag_id, yep_view value,
                         uint32_t off, const struct yep_resolver* fam, int json_family);

/* json12: a plain scalar must match a JSON production; explicit
 * non-JSON tags rejected. */
void yep_check_json_scalar_facts(yep_vctx* c, int has_tag, uint8_t tag_id, int plainish,
                                 yep_view value, uint32_t off);

/* json12: a SCALAR mapping key's checks (the caller resolves aliases
 * and non-scalar kinds first — the DOM wrapper keeps that recursion). */
void yep_check_json_key_facts(yep_vctx* c, int has_tag, uint8_t tag_id, int plainish,
                              yep_view value, uint32_t off);

/* ---- the canonical digest law (spec 3.2.1.3) --------------------------- */

/* The 64-bit fold primitive behind every canonical fingerprint. */
uint64_t yep_validate_hash_mix(uint64_t h, uint64_t v);

/* Seed constants of the canonical fold (validate.c's DOM hash and the
 * event route's streaming fold must agree bit for bit). */
#define YEP_VAL_DIGEST_SEQ_SEED 0x5EED51ULL  /* sequences: ordered fold */
#define YEP_VAL_DIGEST_MAP_SEED 0x5EED4A9ULL /* mappings: XOR of pairs */
#define YEP_VAL_DIGEST_PAIR_SEED 0x51D1ULL   /* one (key, value) pair */
#define YEP_VAL_DIGEST_ALIAS 0xA11AULL       /* unbound alias fallback */
#define YEP_VAL_DIGEST_SCALAR 0x5CA1AULL     /* scalar base (tag added) */

/* The scalar arm of the canonical hash: base + tag, the numeric VALUE
 * for int/float (the double bits), the raw bytes otherwise. */
uint64_t yep_validate_scalar_digest(uint8_t tag, yep_view v);

/* Emits one diagnostic at the current path. line/col resolve from
 * `off` through the lazy line index; 0/0 when unknown. Detail is
 * printf-composed into the bounded slot. Never fails the caller: the
 * report cap turns the last slot into the LIMIT sentinel. */
void yep_validate_emit(yep_vctx* c, int code, uint32_t off, const char* detail_fmt, ...);

/* The report-path writer (the cap law's one home): appends a RESOLVED
 * diagnostic, or turns the last slot into the LIMIT sentinel once the
 * report is full. The event route's flush replays its staged
 * diagnostics through this — the compose time (and therefore the path
 * and position) stays the walk's. */
void yep_validate_report_put(yep_vctx* c, const yeptris_diagnostic* d);

/* JSON-pointer path scratch: push an escaped segment / a decimal
 * index, pop to a mark. 0 ok, -1 OOM (ctx.oom set; the walk unwinds). */
int yep_validate_path_push(yep_vctx* c, const char* seg, size_t seg_len);
int yep_validate_path_push_index(yep_vctx* c, uint32_t idx);
void yep_validate_path_pop(yep_vctx* c, size_t mark);

/* The stream face's document attribution (#885 item 4): a validated
 * stream is addressed as an array of documents — when it holds MORE
 * THAN ONE document, every diagnostic path is prefixed with the
 * document's index segment, so diagnostics name their document ("/1/k"
 * is key k of document 1; the line/col stay input-absolute). Streams
 * with a single document keep the bare instance pointers (the
 * JSON-Schema-Test-Suite's paths and every single-doc pin are
 * unchanged). Call before a document's walk and pop the returned mark
 * after it; OOM sets ctx.oom and the walk unwinds. */
size_t yep_validate_doc_prefix(yep_vctx* c, int qualified, uint32_t index);

/* The bounded regex kernel lives in common/regexp.c (shared with the
 * JSONPath face): `pattern` uses yep_re_cache_*, match()/search() use
 * yep_re_search. */
#include "../common/regexp.h"

/* Canonical scalar tag of a DOM node (explicit tag, then the parse
 * resolver's plain verdict, then str): the value model both walks
 * compare under. */
uint8_t yep_validate_scalar_tag(const yep_dnode* n);

/* Canonical-form hash and equality over DOM subtrees (spec 3.2.1.3:
 * same tag + canonical form; numbers numerically within a tag). The
 * equality may cross documents — the schema's enum/const live in a
 * different DOM than the instance. Depth-bounded. */
uint64_t yep_validate_node_hash(const yep_dom* d, uint32_t id, int depth);
int yep_validate_node_equal(const yep_dom* da, uint32_t a, const yep_dom* db, uint32_t b,
                            int depth);

/* ---- the schema identifier map (resources.c) ----------------------------- */

/* Bounded identifier tables: an identifier past a cap (or a URI over
 * the length cap) is not registered — the reference then fails to
 * resolve at validation (DIAG_REF), exactly like any other unknown
 * target. Nothing loops, nothing guesses. */
#define YEP_JS_MAX_RESOURCES 4096
#define YEP_JS_MAX_ANCHORS 4096
#define YEP_JS_MAX_REFSITES 16384
#define YEP_JS_URI_MAX 512
#define YEP_JS_MAX_SCOPE 256 /* the runtime dynamic-scope stack */

/* ---- schema compilation units (#1996) ------------------------------------
 *
 * A compiled schema is a set of UNITS: the root schema document
 * (unit 0) plus every caller-supplied external document. Node ids are
 * GLOBAL across the units: (unit << 22) | local node id — up to 1024
 * units of 4M nodes each (a document past the bound is refused at
 * compile). The walk's every schema-side node id is a global id; child
 * links read from a DOM are local and re-qualify through GID with the
 * parent's unit. A unit whose index is >= YEP_JS_UNIT_MAX is rejected
 * (the public compile caps resource_count well below it). */
#define YEP_JS_UNIT_SHIFT 22u
#define YEP_JS_NODE_MASK 0x3FFFFFu
#define YEP_JS_MAX_UNITS 1024u
#define YEP_JS_GID(unit, node) (((uint32_t)(unit) << YEP_JS_UNIT_SHIFT) | (uint32_t)(node))
#define YEP_JS_GID_UNIT(gid) ((uint32_t)(gid) >> YEP_JS_UNIT_SHIFT)
#define YEP_JS_GID_NODE(gid) ((uint32_t)(gid) & YEP_JS_NODE_MASK)

/* One unit: a parsed schema document (borrowed — the handle owns the
 * document). `root` is the document-0 root's LOCAL node id. `uri` is
 * the retrieval URI the caller supplied (unit 0's is ""), the base an
 * external document's relative references resolve against when the
 * document carries no "$id". */
typedef struct {
    const yep_dom* dom;
    uint32_t root;
    const char* uri;
    size_t uri_len;
} js_unit;

typedef struct {
    const js_unit* u;
    uint32_t n;
} js_units;

/* Vocabulary mask (2020-12 core spec section 8.1): one bit per
 * vocabulary an implementation recognizes. The standard 2020-12
 * metaschema selects YEP_JS_VOC_STANDARD; a custom metaschema's
 * "$vocabulary" map selects its subset; format-assertion is the
 * separate assertion switch (validation spec section 7.2.2). */
#define YEP_JS_VOC_CORE (1u << 0)
#define YEP_JS_VOC_APPLICATOR (1u << 1)
#define YEP_JS_VOC_UNEVALUATED (1u << 2)
#define YEP_JS_VOC_VALIDATION (1u << 3)
#define YEP_JS_VOC_META_DATA (1u << 4)
#define YEP_JS_VOC_FORMAT_ANNOTATION (1u << 5)
#define YEP_JS_VOC_FORMAT_ASSERTION (1u << 6)
#define YEP_JS_VOC_CONTENT (1u << 7)
#define YEP_JS_VOC_STANDARD                                                                        \
    (YEP_JS_VOC_CORE | YEP_JS_VOC_APPLICATOR | YEP_JS_VOC_UNEVALUATED | YEP_JS_VOC_VALIDATION |    \
     YEP_JS_VOC_META_DATA | YEP_JS_VOC_FORMAT_ANNOTATION | YEP_JS_VOC_CONTENT)

/* One schema RESOURCE: a canonical (fragment-free) URI naming the
 * schema object that established it with "$id" — pointer fragments
 * walk from that node. The document root is resource 0 (the empty
 * base "" when the schema has no "$id"); an external document's
 * retrieval URI names an additional resource at its root. */
typedef struct {
    char* uri;
    uint32_t root;    /* GLOBAL node id */
    uint32_t parent;  /* enclosing resource index, UINT32_MAX at a unit root */
    char* schema_uri; /* its "$schema" value (owned) or NULL */
    uint32_t vocab;   /* resolved vocabulary mask (YEP_JS_VOC_*) */
} js_resource;

/* A plain-name fragment: canonical URI + '#' + name -> the node.
 * `dynamic` distinguishes "$dynamicAnchor" (the $dynamicRef
 * extension points) from "$anchor". `res` is the owning resource
 * index (anchors belong to the resource of their nearest "$id"). */
typedef struct {
    char* key;
    uint32_t node; /* GLOBAL node id */
    uint32_t res;
    uint8_t dynamic;
} js_anchor;

/* A "$ref"/"$dynamicRef" site: the canonical base URI it resolves
 * against, and that base resource's root (where fragment-only
 * pointers start walking). */
typedef struct {
    uint32_t site; /* GLOBAL node id */
    char* base;
    uint32_t base_root; /* GLOBAL node id */
} js_refsite;

/* The compiled schema's identifier map (built once by the crawl at
 * compile time, read-only afterwards — the document law). Everything
 * it owns dies with yep_js_resources_free. `units` is BORROWED: the
 * handle owns both and frees the map first. rindex is per unit: node
 * local id -> owning resource index (UINT32_MAX unvisited). */
typedef struct {
    js_units units; /* the units array it was crawled over (owned by the handle) */
    js_resource* res;
    uint32_t res_n;
    js_anchor* anc;
    uint32_t anc_n;
    js_refsite* site;
    uint32_t site_n;
    uint32_t** rindex;  /* per unit: local node id -> resource index */
    uint32_t* rindex_n; /* per unit: the array's length */
    int refused;        /* a required vocabulary this implementation does not recognize */
} js_resources;

/* The constructor: one bounded DFS over every unit's schema DOM
 * collecting every $id/$anchor/$dynamicAnchor and $ref/$dynamicRef
 * site, then the dialect pass (each resource's "$schema" -> the
 * metaschema's "$vocabulary" -> its mask; a child resource inherits).
 * NULL on allocation failure or a refused vocabulary (the caller
 * checks `refused` only through the NULL: the message rides the error
 * channel). */
js_resources* yep_js_resources_crawl(const js_units* units, int* refused);
void yep_js_resources_free(js_resources* r);

/* The owning resource index of a GLOBAL schema node id; UINT32_MAX
 * when the node was never crawled. */
uint32_t js_res_of_node(const js_resources* r, uint32_t gid);
/* The vocabulary mask of a GLOBAL schema node id's resource (the
 * standard mask when the map is NULL or the node is unknown). */
uint32_t js_res_vocab(const js_resources* r, uint32_t gid);

/* Lookups (linear over the bounded tables): resource by canonical
 * URI; anchor by key (URI + '#' + name); a resource's DYNAMIC anchor
 * by plain name (the dynamic-scope search's per-resource probe); a
 * ref site's base. Each returns 1 found, 0 absent. */
int js_res_find(const js_resources* r, const char* uri, uint32_t* idx_out);
int js_anchor_find(const js_resources* r, const char* key, size_t key_len, uint32_t* node_out,
                   uint8_t* dyn_out);
int js_anchor_dynamic_in_res(const js_resources* r, uint32_t res_idx, const char* name,
                             size_t name_len, uint32_t* node_out);
int js_refsite_find(const js_resources* r, uint32_t site_node, const char** base,
                    uint32_t* base_root);

/* URI-reference resolution (RFC 3986 section 5.2, the exercised
 * subset: schemes, authorities, path merge with dot-segment removal,
 * query carry). Produces the canonical fragment-free form. 0 ok, -1
 * overlong (out holds ""). */
int js_uri_resolve(const char* base, const char* ref, size_t ref_len, char* out, size_t cap);

/* ---- the compiled keyword plan (kwindex.c, issue #2021) ------------------
 *
 * The schema node's keyword set, lowered ONCE at compile time into a
 * presence bitmask + the slab of present keyword -> value GLOBAL node
 * ids + the node's resolved vocabulary mask. kw_get and vocab_has read
 * this instead of walking the schema mapping's pairs per application.
 * First-occurrence-wins matches kw_get's law; absent/unknown nodes read
 * as "no keyword, standard vocabulary". */

/* Keyword ids (the bit positions of js_kwunit.mask; the names live in
 * kwindex.c's one table). Kept in a fixed order — append only. */
typedef enum {
    JS_KW_REF = 0,
    JS_KW_DYNAMIC_REF,
    JS_KW_TYPE,
    JS_KW_CONST,
    JS_KW_ENUM,
    JS_KW_MINIMUM,
    JS_KW_MAXIMUM,
    JS_KW_EXCLUSIVE_MINIMUM,
    JS_KW_EXCLUSIVE_MAXIMUM,
    JS_KW_MULTIPLE_OF,
    JS_KW_MIN_LENGTH,
    JS_KW_MAX_LENGTH,
    JS_KW_PATTERN,
    JS_KW_FORMAT,
    JS_KW_MIN_ITEMS,
    JS_KW_MAX_ITEMS,
    JS_KW_UNIQUE_ITEMS,
    JS_KW_CONTAINS,
    JS_KW_MIN_CONTAINS,
    JS_KW_MAX_CONTAINS,
    JS_KW_PREFIX_ITEMS,
    JS_KW_ITEMS,
    JS_KW_ALLOF,
    JS_KW_ANYOF,
    JS_KW_ONEOF,
    JS_KW_NOT,
    JS_KW_IF,
    JS_KW_THEN,
    JS_KW_ELSE,
    JS_KW_PROPERTIES,
    JS_KW_PATTERN_PROPERTIES,
    JS_KW_ADDITIONAL_PROPERTIES,
    JS_KW_REQUIRED,
    JS_KW_PROPERTY_NAMES,
    JS_KW_MIN_PROPERTIES,
    JS_KW_MAX_PROPERTIES,
    JS_KW_DEPENDENT_REQUIRED,
    JS_KW_DEPENDENT_SCHEMAS,
    JS_KW_UNEVALUATED_PROPERTIES,
    JS_KW_UNEVALUATED_ITEMS,
    JS_KW_COUNT
} js_kw_id;

/* One present keyword: the id and the value node's GLOBAL id. */
typedef struct {
    uint32_t gid;
    uint8_t kw; /* js_kw_id */
} js_kwslot;

/* One schema unit's lowered keyword plan (arrays indexed by LOCAL node
 * id; `n` is the unit DOM's node count). */
typedef struct {
    uint32_t n;
    uint64_t* mask;  /* bit js_kw_id set when the keyword is present */
    uint32_t* off;   /* slab start index per node */
    uint8_t* cnt;    /* slab entries per node (<= JS_KW_COUNT) */
    uint32_t* vocab; /* resolved YEP_JS_VOC_* mask per node */
    js_kwslot* slab; /* all nodes' present keywords, in node order */
    uint32_t slab_n;
    /* the STREAM plan (#2021): per-node expansion (the layer list the
     * streaming evaluator applies at one instance location: $ref
     * targets, the node itself, allOf branches — each recursively
     * flattened) for the nodes that are applied as schemas. exp_off
     * indexes the kwidx-wide slab; exp_cnt 0 = not an applied schema
     * node. sflag holds the build state (JS_SF_*). */
    uint32_t* exp_off;
    uint16_t* exp_cnt;
    uint8_t* sflag;
    /* the static $ref cache (#2021): a $ref site's target is a
     * property of the schema text (no dynamic scope), so it is
     * resolved once at compile time. ref_state: 0 none, 1 resolved
     * (ref_target holds the GLOBAL target id), 2 unresolvable. */
    uint32_t* ref_target;
    uint8_t* ref_state;
} js_kwunit;

/* sflag bits (stream plan build) */
#define JS_SF_EXPANDING 1u /* on the current expansion chain (a cycle) */
#define JS_SF_DONE 2u      /* exp_off/exp_cnt final */
#define JS_SF_FALSE 4u     /* a false-schema layer (the bool "false") */
#define JS_SF_VISITED 8u   /* the subschema-position DFS reached the node */

/* The stream plan's expansion slab entry ceiling and per-node layer cap
 * (over either: the schema is not streamable — the stream face falls
 * back to the eager route). */
#define JS_EXP_MAX 256u
#define JS_EXP_SLAB_MAX (1u << 20)

typedef struct js_kwidx {
    js_kwunit* u;
    uint32_t n;
    uint32_t* exp_slab; /* the expansion slab (GLOBAL node ids) */
    uint32_t exp_n, exp_cap;
    int exp_bad;         /* a non-streamable node / unresolved ref / cycle met */
    int root_streamable; /* the root's verdict after the build */
} js_kwidx;

/* The constructor: lowers every unit's schema DOM. NULL on OOM (or no
 * units). Immutable afterwards; freed with yep_js_kwidx_free. */
js_kwidx* yep_js_kwidx_build(const js_units* units, const js_resources* res);
void yep_js_kwidx_free(js_kwidx* k);

/* The keyword's value GLOBAL node id: 1 + *val_out found, 0 absent. */
int js_kwidx_get(const js_kwidx* k, uint32_t gid, uint32_t kid, uint32_t* val_out);

/* The node's resolved vocabulary mask (the standard mask when the map
 * is NULL or the node is unknown). */
uint32_t js_kwidx_vocab(const js_kwidx* k, uint32_t gid);

/* The keyword id's wire spelling (kwindex.c's one table; the fallback
 * walk reads it when no index is attached). */
const char* yep_js_kw_name(uint32_t kid);

/* The streaming layer list of a schema node: copies the node's
 * expansion into out[0..cap-1] and returns the count; 0 when the node
 * is not an applied schema node or the schema is not streamable. */
uint32_t js_kwidx_expand(const js_kwidx* k, uint32_t gid, uint32_t* out, uint32_t cap);

/* 1 when the node is a false-schema layer (the schema text "false"). */
int js_kwidx_is_false(const js_kwidx* k, uint32_t gid);

/* 1 when the compiled schema's root is streamable (the stream face can
 * run it incrementally; 0 -> the eager route owns it). */
int js_kwidx_streamable(const js_kwidx* k);

/* The cached static $ref target of a schema node: 1 resolved
 * (*target_out set, != UINT32_MAX), 0 cached-unresolvable, -1 not
 * cached (the caller resolves through the reference machinery). */
int js_kwidx_ref(const js_kwidx* k, uint32_t gid, uint32_t* target_out);

/* jsonschema.c's static $ref resolution (no instance, no dynamic
 * scope): the compile-time seam the stream plan lowers refs through.
 * 1 + *out, 0 unresolvable. */
int yep_js_resolve_ref_static(const js_units* units, const js_resources* res, uint32_t sroot,
                              uint32_t site, const char* rp, uint32_t rl, uint32_t* out);

/* ---- the format assertion vocabulary (format.c, #1996) ------------------
 *
 * The published 2020-12 format attributes, each a syntactic check of
 * the instance string: 1 valid, 0 invalid, -1 not a recognized format
 * (the caller decides the unknown-format verdict from the vocabulary:
 * ignored under a forced assertion in the annotation dialect, a
 * diagnostic under the format-assertion vocabulary). */
int yep_js_format_check(const char* name, size_t nlen, const char* s, size_t len);

/* jsonschema.c's driver: applies the schema units' root (unit 0's) to
 * every instance document root, emitting into `rep`. `cache` is the
 * compiled schema's retained pattern programs (NULL: none — the
 * one-shot face). `res` is the compiled schema's identifier map (the
 * resources/anchors/ref-site bases the reference machinery resolves
 * through; NULL: none — every reference beyond a bare "#/..." pointer
 * stays unresolvable). `kw` is the compiled keyword plan (kwindex.c;
 * NULL falls back to the schema-DOM walk — identical verdicts).
 * `force_format` is the compile option forcing format assertion in
 * every dialect (0: vocabulary-driven). Returns 0, -1 on OOM. */
int yep_jsonschema_run(const js_units* units, const yep_dom* instance_dom,
                       const uint32_t* doc_roots, uint32_t doc_count, yeptris_validate_report* rep,
                       const yep_re_cache* cache, const js_resources* res, const js_kwidx* kw,
                       int force_format);

/* The report constructor (validate.c owns the report machinery): a
 * fresh empty report, NULL on allocation failure. */
yeptris_validate_report* yep_validate_report_new(void);

/* compile.c's seam (#885 item 3): the compiled-schema constructor with
 * an explicit status — the one-shot face preserves its exact observable
 * statuses through it. NULL on failure with *st = YEPTRIS_ERROR_ARG
 * (NULL bytes with length, or bytes that hold no document; the thread
 * error channel carries the message), the failed parse's status, or
 * YEPTRIS_ERROR_MEMORY. */
struct yeptris_schema;
yeptris_schema* yep_schema_compile_st(const char* bytes, size_t n, YeptrisStatus* st);
yeptris_schema* yep_schema_compile_ex(const char* bytes, size_t n,
                                      const yeptris_schema_options* opts, YeptrisStatus* st);

/* The validation-family selector shared by both routes (#902): CORE_12
 * and JSON_12 resolve to their resolvers (json_family set for the
 * strict lane); every other schema is a parse-compat resolver, not a
 * family — 0 with the thread error channel set, exactly like the DOM
 * face's ARG rejection. */
int yep_validate_schema_family(YeptrisSchema schema, const struct yep_resolver** fam,
                               int* json_family);

/* ---- the tag-driven schema hook (#906 slice 4) --------------------------- */

/* The compiled schema's read-only evaluation view: everything the
 * keyword walk reads, borrowed from the handle (the REGISTRY LAW
 * applies — the handle must outlive every view taken from it). */
typedef struct {
    const js_units* units;     /* the schema units (unit 0 = the root schema) */
    const yep_re_cache* cache; /* retained pattern programs */
    const js_resources* res;   /* the identifier map */
    const js_kwidx* kw;        /* the compiled keyword plan (kwindex.c) */
    int force_format;          /* compile option: format assertion in every dialect */
} yep_schema_view;

/* compile.c: fills *out from the handle. NULL handle fills zeros. */
void yep_schema_view_of(const yeptris_schema* s, yep_schema_view* out);

/* jsonschema.c: applies the bound schema's root to ONE instance
 * subtree. `inst` is the CALLER'S walk context (the DOM route's
 * yep_vctx) — its path prefix (the tag site), report, line index and
 * guards are shared, so the subtree's misses land at the tag site's
 * path + the schema's instance pointers with the offending node's
 * position, and the cap law holds across the whole report. The
 * context's scratch pointers (path buffer, line index) may have been
 * reallocated on return — the caller frees them as before. Returns 0,
 * -1 on OOM (ctx.oom set; the walk unwinds). */
int yep_jsonschema_apply_subtree(const js_units* units, yep_vctx* inst, uint32_t inst_root,
                                 const yep_re_cache* cache, const js_resources* res,
                                 const js_kwidx* kw, int force_format);

/* ---- the structured output face (#906 slice 5) ---------------------------
 *
 * output.c: the report -> JSON transform (the published BASIC shape;
 * the byte contract lives on the public header). The keyword names
 * behind the code-derived keywordLocation pointers — the one table
 * (the output SSOT): a code without a keyword row writes the root
 * pointer "". */
const char* yep_validate_output_keyword(uint32_t code);

#ifdef __cplusplus
}
#endif

#endif /* YEP_VALIDATE_INTERNAL_H */
