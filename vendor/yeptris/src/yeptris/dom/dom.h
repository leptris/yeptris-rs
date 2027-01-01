/* dom.h — minimal event-built DOM (TODO.impl/11 v1).
 *
 * Nodes are dense records in a pool; children are sibling-linked
 * (first_child/last_child/next_sibling) — safe when parent and child
 * collections interleave. Anchors bind to node ids. The builder is a
 * sink over the engine (MECE: the DOM never parses). v1 deviation from
 * the board (recorded there): one dom.c with a kind enum — per-kind
 * vtables land with mutation + emitter integration, where polymorphic
 * behavior actually appears.
 *
 * Lifetime: borrowed event values (from the caller's input) stay views
 * into that input; engine-pool values (folded/escaped) are copied into
 * the DOM's pool. The input buffer must outlive the document.
 */
#ifndef YEP_DOM_H
#define YEP_DOM_H

#include <stdint.h>

#include <yeptris/api.h> /* YEPTRIS_CT_ASSERT (the layout gates) */
#include <yeptris/tape.h> /* yeptris_json_tape (dom_from_tape) */ /* YEPTRIS_CT_ASSERT (the layout gates) */

#include "../common/simd_text.h"

#include "common/nametab.h"
#include "dom/mapindex.h"
#include "memory/allocator.h"
#include "memory/bounded.h" /* the bounded-parse caps (the DOM and the engine share them) */
#include "memory/pool.h"
#include "parse/events.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    YEP_DOM_SCALAR = 0,
    YEP_DOM_SEQUENCE,
    YEP_DOM_MAPPING,
    YEP_DOM_ALIAS,
} yep_dom_kind;

#define YEP_DOM_MAX_DEPTH 1000

/* Compact node strings: (region-tagged offset, length) instead of
 * pointers — the node drops to <= 64 B (TODO.impl/11's gate). Two
 * regions: the borrowed parse input (offset from its base) and the
 * DOM's own contiguous string arena (offset from its start; the
 * arena grows by realloc, which MOVES bytes but never invalidates
 * OFFSETS — the leptris arena discipline). Absence = len 0. */
#define YEP_SV_INPUT 0x80000000u /* region bit: 1 = arena, 0 = input */
#define YEP_SV_OFF 0x7FFFFFFFu   /* 31-bit offsets (2 GiB ceiling) */

typedef struct yep_sview {
    uint32_t off; /* YEP_SV_INPUT | byte offset into the region */
    uint32_t len;
} yep_sview;

/* Compact header (TODO.restructure/64-2a): kind/style/flow/implicit
 * pack into one bitfield byte. The mutation-only attached/depth
 * fields left the record — they live in the DOM's lazily-built side
 * tables (parse pays nothing; dom.c owns them). */
typedef struct yep_dnode {
    uint8_t kind : 2;       /* yep_dom_kind (0-3) */
    uint8_t style : 3;      /* yep_scalar_style (0-5) */
    uint8_t flow : 1;       /* collection opened in flow style */
    uint8_t implicit : 1;   /* scalar written without quotes/tag */
    uint8_t no_exotic : 1;  /* value verified clean of the dq-forced
                             * byte set (#352 lane 2): the serializer's
                             * sc_route skips its rescan. Set at every
                             * value assignment; 0 = unknown = scan. */
    uint8_t plain_ok : 1;   /* value bytes verified yep_scan_plain_safe
                             * (#352 lane 3): the emitter skips its
                             * plain-safety walk (the block kernel's 35%
                             * frame). Same invariant as no_exotic: set
                             * at every dom_set_value; 0 = unknown =
                             * derive. */
    uint8_t json_clean : 1; /* value bytes verified yep_scan_json_clean
                             * (#739): no '"', no '\', no C0 — the JSON
                             * writer's fused quote+memcpy arm takes it
                             * without the per-byte escape loop. Set by
                             * the JSON builders where the grammar (or
                             * one decode scan) proves it; dom_set_value
                             * leaves 0 = unknown = the byte loop, so
                             * the YAML parse path pays nothing. */
    uint8_t tag_id;         /* resolved tag (resolve/resolver.h) */
    uint32_t first_child;   /* child link (mappings: key,value,key,value…) */
    uint32_t last_child;
    uint32_t next_sibling;
    uint32_t count;  /* children (mappings: 2 × pairs) */
    uint32_t target; /* alias: target node id */
    yep_sview value; /* scalar content / alias name */
    yep_sview tag;
    yep_sview anchor;
} yep_dnode; /* 48 B: line/col never left the event stream (64-2c) —
                the pull/push/recorder APIs remain the source */

/* 11's node-size gate, tightened by 64-2c: <= 48 B. */
YEPTRIS_CT_ASSERT(sizeof(yep_dnode) <= 48);

/* The replay's span memo: one short span per entry (dom.c owns the law).
 * 128 entries = 3 KiB per document — wider than any table's working set
 * of repeated keys, far under the small-allocation class. */
#define YEP_DOM_FACT_MEMO 128u
typedef struct yep_fact_ent {
    uint64_t lo, hi; /* the span's bytes, zero-padded to 16 */
    uint8_t len;
    uint8_t facts; /* bit 0 no_exotic | bit 1 plain_ok | bit 2 the facts
                    * are filled | bit 3 the tag is filled */
    uint8_t tag;   /* the resolver's verdict for the span */
    uint8_t pad[5];
} yep_fact_ent;

/* The memo's standing (yep_dom.memo_state): the low bits keep its
 * BALANCE — a miss adds one, a hit pays one back; the top bit is STOOD
 * DOWN. A probe costs the walk's own price on a miss (its latency sits in
 * front of the walk it was meant to spare), so a document that repeats
 * nothing — wide-mapping's 200,000 distinct keys — must stop paying it:
 * the ungated table read 0.71x on that shape. ytape.c's replay is
 * compiled once with the memo and once without; the copies hand off at
 * the bit. */
#define YEP_FACT_DOWN 0x80000000u
#define YEP_FACT_COLD 64u

/* One recorded comment span (#1948, the CST-lite comment record). */
typedef struct yep_comment {
    uint32_t off;    /* byte offset of '#' into the dom's input region */
    uint32_t len;    /* bytes from '#' through the line's last non-blank */
    uint32_t node;   /* attached node id; UINT32_MAX = document level */
    uint32_t line;   /* 1-based source line of the '#' */
    uint32_t col;    /* 1-based byte column of the '#' */
    uint32_t indent; /* leading blank count of the comment's source line */
    uint8_t place;   /* yep_comment_place */
    uint8_t pad[3];
} yep_comment;

typedef enum {
    YEP_CMT_LEADING = 0,  /* own-line comment before the attached node */
    YEP_CMT_TRAILING = 1, /* same-line comment after the attached node */
    YEP_CMT_FOOTER = 2,   /* document-level comment after the tree */
} yep_comment_place;

/* #1948: record the input's comment spans on the dom, attached to their
 * neighbouring nodes. Runs once per parsed document (eager parse, or the
 * first materialization of the lazy YAML tape): an input with no '#'
 * byte answers immediately (memchr), a '#'-carrying input is scanned by
 * yep_scan_comments (scan/) and attached by source line:
 *   - an own-line comment attaches LEADING to the first node whose
 *     source line is after the comment (else document FOOTER);
 *   - a trailing comment attaches TRAILING to the last node whose source
 *     line is the comment's line (else LEADING next / FOOTER);
 *   - a node inside a flow collection hoists its target to that
 *     collection (the flow body is emitted as one block line).
 * A node's source line comes from its borrowed value span (input-region
 * scalars/aliases); arena-copied scalars and collections have none and
 * are bridged by document order. Returns 0 (also when there is nothing to
 * record), or -1 on allocation failure (the document works, comments
 * simply are not recorded). */
/* One raw-token span (#2032, YEPTRIS_JSON_F_RAW_TOKENS): byte offset into
 * the document's input region + byte length. len == 0 marks a node with no
 * raw token (collections). */
typedef struct yep_raw_span {
    uint32_t off, len;
} yep_raw_span;

typedef struct yep_dom {
    const yep_allocator* sys;
    /* Memory guard (the bounded-parse law): when input_len > 0 (set by
     * the parse seams), every growth path is capped by the input size —
     * a parse over N bytes allocates O(N), so a grammar/loop bug fails
     * YEP_ERR_MEMORY instead of ballooning. The mutation API (no input)
     * leaves it 0 and is uncapped. */
    size_t input_len;
    /* mutation side tables (64-2a): attached bitmap + depths, grown
     * lazily on first mutation — parse-built docs never pay */
    uint8_t* mut_att;
    uint16_t* mut_depth;
    uint32_t mut_tbl_cap;
    /* the strict-JSON route's fused walk (TODO.restructure/81): when
     * set, dom_on_flow_build's walker enforces RFC 8259 keys — the
     * engine's flow path leaves it 0 (the lenient YAML flow class) */
    int flow_strict;
    /* fused-flow staging (TODO.restructure/53): scratch nodes live at
     * [stage_base, ncount) until commit; rollback restores the counts */
    int flow_staged;
    uint32_t flow_stage_base, flow_stage_str;
    uint32_t flow_stage_root, flow_stage_anchor;
    const struct yep_resolver* resolver; /* implicit typing for direct
        builders (NULL = core12); parse_impl sets it beside the engine's
        so the two paths resolve identically (the typing SSOT) */
    yep_pool* pool;                      /* node/docs arrays (strings live in str) */
    /* string arena: contiguous, realloc-grown; node strings are
     * OFFSETS into it, so growth never dangles (dom_str_put) */
    char* str;
    uint32_t str_len, str_cap;
    /* an arena write failed (str_put under OOM): the value would have
     * silently become the empty view — doc corruption. Sticky; every
     * builder path checks it at dom_place/dom_open_node and fails the
     * parse with the memory status. */
    int oom;
    const char* input_base; /* borrowed parse input (offset base) */
    /* handle arena: thread-safe (atomic bump) — query APIs allocate
     * YeptrisNode wrappers here, so read-only document sharing across
     * threads is safe; parse-path pools stay single-threaded */
    struct yep_hpool* handles;
    /* #377: the lazy indexed-children cache — child ids of the LAST
     * container indexed via seq_at/map_at. Built once per container
     * under the lazy-init mutex (read-only sharing), O(1) after;
     * invalidated by every child-list mutation. NULL when idle. */
    uint32_t* child_cache;
    uint32_t child_cache_id; /* UINT32_MAX = empty */
    uint32_t child_cache_len;
    yep_dnode* nodes;
    uint32_t ncount, ncap;
    uint32_t* docs; /* document root node ids */
    uint32_t dcount, dcap;
    /* anchor ordinal -> binding node id, indexed directly (the engine
     * stamps 1-based ordinals into the events; no name hashing here) */
    uint32_t* anchor_nodes;
    uint32_t anchor_nodes_cap;  /* slots allocated */
    uint32_t anchor_max;        /* highest ordinal seen (clear prefix) */
    struct yep_midx_state midx; /* lazy per-map lookup index (mapindex.c) */
    /* builder state */
    uint32_t stack[YEP_DOM_MAX_DEPTH];
    int depth;
    int doc_open;
    int map_pending_key[YEP_DOM_MAX_DEPTH]; /* per-frame: key seen, value next */
    uint32_t pending_key_id[YEP_DOM_MAX_DEPTH];
    uint32_t pending_key;
    /* #1490's emitter column fact, derived at parse: 1 = the encoding
     * gate proved every input byte gate-safe (< 0x80) and no
     * transcode/normalize copy ran, so input-region views are pure
     * ASCII and the emitter's columns are byte counts. The arena region
     * (decoded/copied strings) is NOT covered — the writer still scans
     * it once per run. LAST FIELD ON PURPOSE: the hot fields above keep
     * their layout. Defaults to 0 (conservative: per-span gates) via
     * yep_dom_create's memset; builder/schema routes stay 0. */
    int input_ascii;
    uint32_t memo_state; /* the span memo's standing (YEP_FACT_DOWN / the miss run) */
    /* The replay's span memo (dom.c, the fused builders): a short span's
     * emit facts and implicit tag by its EXACT bytes. LAST but for the
     * same reason: the hot fields above keep their layout. Zeroed by
     * yep_dom_create (a zero entry matches nothing). */
    yep_fact_ent fact_memo[YEP_DOM_FACT_MEMO];
    /* #1952: the attachment/depth side tables mirror the tree once the
     * first mutation runs (parsed trees link through dom_link, which
     * never touched them). 0 = not synced; yep_dom_mut_sync walks the
     * roots and sets every reachable node's attached bit + depth, then
     * the mutation primitives maintain them incrementally as before.
     * LAST FIELD on purpose: the hot fields above keep their layout. */
    int mut_synced;
    /* #1948 CST-lite: the comment side table — recorded at parse (or at
     * first materialization of a lazy parse), NULL when the input carried
     * no comments (zero allocation, zero cost for comment-free documents).
     * The default emit never reads it; emit with preserve_comments
     * re-emits each span at its recorded place. LAST FIELDS on purpose:
     * the hot fields above keep their layout. */
    struct yep_comment* comments;
    uint32_t ncomments;
    uint32_t ccap;
    /* #2032 raw-token side table (YEPTRIS_JSON_F_RAW_TOKENS): allocated
     * only when the strict-JSON face keeps raw lexemes; indexed by node
     * id; NULL for every other document (zero cost on the normal route).
     * LAST FIELDS on purpose: the hot fields above keep their layout. */
    yep_raw_span* raw_spans;
    uint32_t raw_cap;
} yep_dom;

int yep_dom_capture_comments(yep_dom* d);

/* Decodes to the pointer view callers use (defined after yep_dom).
 * Absent views (len 0) decode to a valid base pointer with length
 * 0 — callers test len. */
static inline yep_view yep_dom_view(const yep_dom* d, yep_sview sv) {
    yep_view v = {NULL, 0};
    if (sv.len == 0) {
        return v; /* NULL+0 would be UB on a regionless document */
    }
    v.len = sv.len;
    v.p = (sv.off & YEP_SV_INPUT ? d->str : d->input_base) + (sv.off & YEP_SV_OFF);
    return v;
}

/* Input-region encoding; arena copies go through dom_str_put. */
static inline yep_sview yep_sv_input(const yep_dom* d, yep_view v) {
    yep_sview sv = {(uint32_t)((const char*)v.p - d->input_base), v.len};
    return sv;
}

yep_dom* yep_dom_create(const yep_allocator* sys);

/* Pre-sizes the node array and string arena from content-derived
 * hints (TODO.impl/06: one SIMD count pass -> reserves -> at most
 * logarithmic growth remains instead of doubling from empty).
 * Hints are advisory: overshoot wastes memory, undershoot falls
 * back to normal growth. 0 hint skips that reserve. */
void yep_dom_reserve(yep_dom* d, uint32_t node_hint, uint32_t str_hint);

/* The tape routes' reservation to an EXACT node total (a bound, not a
 * guess: no power-of-two rounding — see dom.c). 0 ok / allocation or the
 * bounded-parse cap refused it (advisory: the per-node growth remains). */
int dom_reserve_total(yep_dom* d, uint32_t total);

/* One-shot sizing from the input (count passes + reserve above) —
 * the single home of the heuristic; parse_impl and the memory bench
 * both call it so the measure and the product can't drift. */
void yep_dom_prepare(yep_dom* d, const yep_text_stats* st);

/* Length-heuristic pre-sizing (TODO.restructure/66): real corpora
 * run ~0.2-0.35 nodes/byte (the legal worst, deep bracket chains,
 * reaches ~1/byte and regrows once). No input pre-pass needed. */
void yep_dom_prepare_len(yep_dom* d, size_t len);

/* builder helpers shared with mutate.c (dom-internal) */
int dom_grow_nodes(yep_dom* d, uint32_t need);
int dom_grow_docs(yep_dom* d, uint32_t need);
uint32_t dom_new_node(yep_dom* d, const yep_event* ev, uint8_t kind);
/* Node-init law shared by the event sink, the mutation builder and the
 * direct builders (no yep_event plumbing): creates and initializes a
 * node; UINT32_MAX = OOM. */
uint32_t dom_open_node(yep_dom* d, uint8_t kind, const yep_view* tag, const yep_view* anchor,
                       int anchor_borrowed, uint8_t style, uint8_t implicit, uint8_t flow);
void dom_link(yep_dom* d, uint32_t parent, uint32_t child);

/* Places a built node: at depth 0 it becomes a document root, inside a
 * sequence it links as a child, inside a map the pairing law applies
 * (first placement = key, second = value). Shared by the event sink,
 * the direct builders, and the CBOR decoder. 0 ok, -1 OOM. */
int dom_place(yep_dom* d, uint32_t id);

/* The replay loop is compiled once per memo state (ytape.c), and THAT is
 * what the attribute is for: a single call site with a loop-carried flag
 * compiled one copy with a runtime test instead. It rides the DEFINITIONS
 * only — the declarations here stay plain, so ThinLTO carries the bodies
 * across the TU boundary and a build without LTO (or MSVC) simply calls.
 * The builders below are plain functions: forcing them into the replay
 * measured a wash (medium 0.995x, wide-mapping 0.978x, deep-nesting
 * 1.000x — bands straddling 1.0), so they keep the sixteen-register
 * prologue LTO's own cost model asked for. */
#if defined(__GNUC__) || defined(__clang__)
#define YEP_DOM_ARM __attribute__((always_inline))
#else
#define YEP_DOM_ARM
#endif

/* The tape replay's fused builders (the generation lane): the hot
 * record shapes — a plain `key: value` pair, a scalar, a `key:` open —
 * built in registers and placed in one round-trip, under the generic
 * builders' own laws (dom_open_node / dom_set_value / dom_place). Each
 * answers 1 = built, or 0 = DECLINED having touched no state (the shape
 * is not its own: capacity, a tag/anchor/alias, an arena copy, a
 * different frame) — the caller then runs the generic builder, so the
 * tree is the eager path's either way (the tape differential pins it). */
int dom_tape_pair(yep_dom* d, const yep_view* key, const yep_view* val, int val_borrowed,
                  const int memo);
int dom_tape_scalar(yep_dom* d, const yep_view* value, int borrowed, uint8_t tag_id, uint8_t style,
                    uint8_t implicit, uint8_t flow, const int memo);
int dom_tape_item(yep_dom* d, const yep_view* value, int borrowed, const int memo); /* the dash
                                    item: the builder types it (dom_on_block_item's law) */
int dom_tape_open(yep_dom* d, const yep_view* key, const int memo);
int dom_tape_start(yep_dom* d, uint8_t kind, uint8_t style, uint8_t implicit, uint8_t flow,
                   uint8_t tag_id);       /* a collection's START event */
int dom_tape_end(yep_dom* d, int is_map); /* a collection's END event (the
                                    odd child's null included) */
int dom_tape_alias(yep_dom* d, const yep_view* value, int borrowed, uint8_t tag_id, uint8_t style,
                   uint8_t implicit, uint8_t flow, uint32_t anchor_id, const int memo); /* the
                                    ALIAS event (anchor_id = the TARGET's ordinal) */

/* The codec sinks' fused scalars (#1935 remainder 2): the CBOR and
 * MessagePack DOM sinks compose one node whole and place it under the
 * stack top, under dom_open_node + dom_place's own laws (the template,
 * the bitfields, the placement machine) without their call frames — the
 * CBOR profile put dom_open_node + dom_place at ~40% of the medium
 * decode. `span` borrows the input window (borrowed = 1) or copies into
 * the arena; `text` copies the caller's bytes into the arena. Both
 * answer 1 = built, or 0 = DECLINED having touched no state (no node
 * room, depth 0 — the root — or a refused arena grow) so the caller
 * runs the generic builder on exactly the state it had. No facts and no
 * tag/anchor are recorded (the emitters derive them from the value). */
int dom_raw_scalar_span(yep_dom* d, const unsigned char* p, uint32_t n, int borrowed, uint8_t style,
                        uint8_t implicit, uint8_t tag_id);
int dom_raw_scalar_text(yep_dom* d, const char* s, uint32_t n, uint8_t style, uint8_t implicit,
                        uint8_t tag_id);
/* The CBOR decode's fused map-pair arm (#2018): a text key borrowed
 * from the input window and one value scalar (borrowed input span or an
 * arena text copy), two nodes linked as a pair under the mapping on the
 * stack top in one round-trip — the dom_tape_pair shape for the codec
 * sink, with explicit value style/implicit/tag (no facts, no resolver:
 * CBOR's node ledger is the sink's). Declines untouched (0) when the
 * frame is not a mapping with its key slot free, two nodes are not in
 * hand, or the value's arena copy is refused. */
int dom_raw_pair(yep_dom* d, const unsigned char* kp, uint32_t kn, const unsigned char* vp,
                 uint32_t vn, int v_borrowed, uint8_t v_style, uint8_t v_implicit,
                 uint8_t v_tag_id);

/* Mutation-only facts (64-2a): the attached flag and node depth read
 * through lazily-grown side tables; parse-built nodes are unattached
 * with depth 0 until a mutation touches them. */
int dom_mut_att(const yep_dom* d, uint32_t id);
void dom_mut_set_att(yep_dom* d, uint32_t id, int v);
uint16_t dom_mut_depth(const yep_dom* d, uint32_t id);
void dom_mut_set_depth(yep_dom* d, uint32_t id, uint16_t depth);

/* thread-safe handle arena (see hpool.c) */
struct yep_hpool* yep_hpool_create(const yep_allocator* sys);
/* Lazy handle-pool acquisition (#157): NULL dom or OOM stays NULL. */
struct yep_hpool* yep_dom_handles(yep_dom* d);
/* #377: the lazy indexed-children cache (seq_at/map_at's O(1) leg) */
void dom_invalidate_child_cache(yep_dom* d);
uint32_t dom_indexed_child(yep_dom* d, uint32_t cid, size_t index, uint32_t* count_out);
void yep_hpool_destroy(struct yep_hpool* p);
void* yep_hpool_alloc(struct yep_hpool* p, size_t size, size_t align);

/* mutate.c — the from-scratch builder (TODO.impl/11 phase 3).
 *
 * Values passed at runtime have no input buffer to borrow from, so
 * they are copied into the DOM pool. Plain scalars are typed by the
 * core12 resolver (the typing SSOT — mutation never invents types);
 * quoted/block styles are strings. Synthesized documents resolve with
 * the default schema; a compat-mode constructor arrives with 15.
 *
 * Returns: node ids (UINT32_MAX = OOM); statuses 0 ok, -1 invalid
 * argument / OOM, -2 duplicate key (add), -3 would exceed
 * YEP_DOM_MAX_DEPTH, -4 node already attached (would alias a parent).
 */
uint32_t yep_mut_scalar(yep_dom* d, const char* value, size_t len, uint8_t style);
uint32_t yep_mut_seq(yep_dom* d, uint8_t flow);
uint32_t yep_mut_map(yep_dom* d, uint8_t flow);
int yep_mut_seq_add(yep_dom* d, uint32_t seq, uint32_t child);
int yep_mut_map_add(yep_dom* d, uint32_t map, const char* key, size_t klen, uint32_t value);
/* Replace-in-place (json-c semantics: position kept); 1 = replaced. */
int yep_mut_map_set(yep_dom* d, uint32_t map, const char* key, size_t klen, uint32_t value);
int yep_mut_seq_del(yep_dom* d, uint32_t seq, uint32_t index);

/* Node props on synthesized trees (15's YAMLTree): values are copied
 * into the arena. set_alias_target links an alias node at the target
 * (the emitter resolves and re-emits the name). */
int yep_mut_set_anchor(yep_dom* d, uint32_t node, const char* name, size_t len);
int yep_mut_set_tag(yep_dom* d, uint32_t node, const char* tag, size_t len);
uint32_t yep_mut_new_alias(yep_dom* d, uint32_t target, const char* name, size_t len);
/* Replace the entry at index (json-c array_put_idx): unlinks the old
 * subtree and splices the new node in at the SAME position. */
int yep_mut_seq_set(yep_dom* d, uint32_t seq, uint32_t index, uint32_t value);
/* Insert BEFORE index (RFC 6902's array `add` — the entries at and
 * after index shift one slot right); index == count appends. 0 ok,
 * -1 invalid/bad index, -3 depth, -4 node already attached. */
int yep_mut_seq_insert(yep_dom* d, uint32_t seq, uint32_t index, uint32_t value);
int yep_mut_map_del(yep_dom* d, uint32_t map, const char* key, size_t klen);

/* Appends a pre-built (key,value) pair (the generator path: keys are
 * constructed nodes, not caller strings). Duplicate keys are
 * REJECTED like map_add. */
int yep_mut_map_add_node(yep_dom* d, uint32_t map, uint32_t key, uint32_t value);
int yep_mut_map_append(yep_dom* d, uint32_t map, uint32_t key, uint32_t value);
int yep_mut_add_root(yep_dom* d, uint32_t node);
/* Replaces document `index`'s root with `node` (RFC 6902's root add/
 * replace): the old root is unlinked (its arena lifetime is unchanged —
 * handles stay valid until document_free) and the new root takes its
 * slot. 0 ok, -1 invalid/attached, -3 depth. */
int yep_mut_doc_set_root(yep_dom* d, uint32_t index, uint32_t node);
void yep_mut_set_depths(yep_dom* d, uint32_t id, uint16_t depth);

/* #1952 — in-place editing on a parsed or built tree.
 * yep_dom_mut_sync: on the first mutation of a dom whose tree was
 * built through the event/tape builders (attachment side tables never
 * written), walk every document root and set the attached flag and
 * depth for every reachable node; after that the mutation primitives
 * maintain them incrementally. Cheap branch once synced. */
void yep_dom_mut_sync(yep_dom* d);
/* Replace a scalar node's content and style in place (same node id and
 * position; anchors and alias targets stay on the node; the plain-style
 * copy is typed through the document's resolver, quoted/block styles
 * force string — the same typing SSOT as yep_mut_scalar). The emit
 * fact bits clear (the bytes changed: derived again on demand).
 * 0 ok, MUT_ERR (-1) for a NULL/invalid id, a non-scalar node, or an
 * arena write that failed (d->oom restored). */
int yep_mut_set_scalar(yep_dom* d, uint32_t node, const char* value, size_t len, uint8_t style);
/* Detach `node` from its parent: a sequence entry unlinks alone; a
 * mapping KEY or VALUE detaches its whole pair (the pair is the unit —
 * a mapping's children always alternate key/value, so one side can
 * never leave alone) and invalidates the map's lookup index. A
 * document root has no parent and is refused. The detached subtree's
 * internal links and depths are unchanged (only the subtree root's
 * attached bit clears), so it can be re-attached by add/set/insert.
 * 0 ok, MUT_ERR (-1) when the node is a root or not attached. */
int yep_mut_detach(yep_dom* d, uint32_t node);

/* The sink's flow fast path (TODO.restructure/50): builds the
 * strictly-validated span [open, close] directly through the DOM's own
 * placement/link/anchor laws — node-for-node identical to the event
 * path (the flow-direct-diff ctest pins it). 1 = built, <0 = abort. */
/* dom_from_tape — the lazy-DOM seam (#342 slice 1): builds the node
 * tree from the tape's records, mirroring dom_on_flow_build's arms
 * (borrowed spans for clean strings, an arena unescape for escaped
 * ones, typed literals by kind). The records are pre-validated, so
 * the walk is placement only. Returns 0, or -1 (allocation/depth/an
 * unexpected record). STRICT tapes only — YEP_T_NUM (the lenient
 * route's deferred numbers) is rejected. */
int dom_from_tape(yep_dom* d, const yeptris_json_tape* t);

int dom_on_flow_build(void* ctx, const char* p, size_t open, size_t len, uint32_t line,
                      size_t line_start, yep_view anchor, yep_view tag, uint32_t anchor_id,
                      int max_depth, size_t* close);
int dom_on_flow_commit(void* ctx);
void dom_on_flow_rollback(void* ctx);
struct yep_block_value;

/* The direct scalar sink path (TODO.restructure/79). */
int dom_on_scalar(void* ctx, const yep_view* value, const yep_view* tag, const yep_view* anchor,
                  uint32_t anchor_id, uint8_t tag_id, uint8_t style, uint8_t implicit, uint8_t flow,
                  int borrowed);

int dom_on_block_pair(void* ctx, const yep_view* key, const struct yep_block_value* v,
                      uint32_t line, uint32_t key_col, uint32_t val_col);
int dom_on_block_open(void* ctx, const yep_view* key, uint32_t line, uint32_t key_col);
int dom_on_block_item(void* ctx, const yep_block_value* v);

/* Direct DOM construction from a strict-validated JSON buffer
 * (TODO.impl/27): no engine, no event pipeline. The caller validated
 * with yep_json_document; 0 on success, -1 OOM, -2 grammar surprise
 * (defensive). */
int yep_dom_build_json(yep_dom* d, const char* buf, size_t len);

/* #2032: records a scalar node's raw source-token span (offset into the
 * dom's input region, byte length) in the raw side table, growing it on
 * demand. Returns 1 ok (also when the table is already big enough), 0 on
 * allocation failure (d->oom set). */
int yep_dom_raw_set(yep_dom* d, uint32_t id, uint32_t off, uint32_t len);

/* #2032: the builders' shared value wire (dom_set_value): assigns a
 * scalar node's value view (borrowed input-window views stay zero-copy
 * input offsets; anything else copies into the arena) and derives the
 * emit fact bits from the span. */
void yep_dom_assign_value(yep_dom* d, uint32_t id, const yep_view* v, int borrowed);

/* Appends len bytes to the string arena; returns the ARENA-offset
 * encoding (input_base-relative encodings use yep_sv_input). */
yep_sview yep_dom_str_put(yep_dom* d, const char* p, uint32_t len);

/* Reserve/commit for in-place decoding (the JSON builder's escape
 * path): tail ensures capacity and returns the write position at
 * str_len; commit advances by the written length and returns the
 * arena-encoded view. */
char* yep_dom_str_tail(yep_dom* d, uint32_t cap);
yep_sview yep_dom_str_commit(yep_dom* d, uint32_t written);
void yep_dom_destroy(yep_dom* d);

/* The document's implicit-typing resolver (its own, or the core-12
 * default) — the SSOT the mutation and build paths must share. */
struct yep_resolver;
const struct yep_resolver* yep_dom_resolver(const yep_dom* d);
int yep_dom_on_event(void* ctx, const yep_event* ev);

/* Node id accessor for the public API layer. */
const yep_dnode* yep_dom_node(const yep_dom* d, uint32_t id);

#ifdef __cplusplus
}
#endif

#endif /* YEP_DOM_H */
