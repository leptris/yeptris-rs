/* ytape_emit.c — the lightweight node tree over the YAML record tape
 * (#2017): the direct emit routes' shared builder.
 *
 * The ytape replay (dom/ytape.c) builds the full DOM: yep_dom_create's
 * header + fact-memo zeroing, the node pool, the map index, the anchor
 * table, the handle pool, the comments pass. The serializers read a
 * slice of that: the node array, the roots, the string region, the
 * input base/ascii fact and the resolver. The builder here produces
 * exactly the node FIELDS the replay's builders produce (kind, style,
 * implicit, flow, tag_id, tag/anchor/value views, the two emit facts,
 * the JSON-clean fact, child links, document roots) into a stack-first
 * node array — no pool, no dom-create zeroing, no bindings — so the
 * writer's own DOM walks run over it unchanged and emit the DOM route's
 * bytes by construction.
 *
 * Every record arm mirrors the replay's builder for the same record
 * (dom/ytape.c's yt_replay + dom.c's dom_tape_* / dom_on_*):
 *   - YTP_EV_COMPACT: stream/document frames (no node; types 1..4)
 *   - YTP_EVENT: SEQ/MAP start (push), SEQ/MAP end (pop; a map's odd
 *     key takes its null), SCALAR, ALIAS
 *   - YTP_SCALAR: a scalar with its recorded tag_id/style/implicit/flow
 *     (the engine route and the fused runner's key-SCALAR forms), or
 *     the item/open-key spans (the item bit / the open-key bit)
 *   - YTP_ITEM: a plain implicit dash item (the resolver types it)
 *   - YTP_PAIR: a classified pair (plain / alias / anchored plain; the
 *     resolver types both spans)
 *   - YTP_OPEN: `key:`'s fresh mapping (the resolver types the key)
 *   - anything else — YTP_FLOW (the staged flow span replays through
 *     dom_on_flow_build's re-walk), an unknown kind, a span word in an
 *     op slot, a truncated record — DECLINES (the caller materializes).
 *
 * A declined or failed build leaves the document untouched: the tape,
 * the finish pool and the lazy state stand exactly as handed over. */

#include "ytape_emit.h"

#include <limits.h>
#include <stddef.h>
#include <string.h>

#include "../memory/allocator.h"
#include "../resolve/resolver.h"
#include "../scan/scan.h"

/* The replay's node seed cap (dom/ytape.c's YTP_SEED_NODES): the guess
 * above it buys virtual block the document may not need, and on macOS
 * malloc the block is priced by its VIRTUAL size. */
#define YT_SEED_NODES 32704u

/* Record kinds — byte 7 of a word (ytape.h). */
#define YT_KIND(w) ((uint8_t)((w) >> 56))

/* The fresh-node template (dom.c's k_dnode_init: one 48 B move seeds
 * every link/sentinel field; the bitfields and views start zero). */
static const yep_dnode k_yt_init = {
    .first_child = UINT32_MAX,
    .last_child = UINT32_MAX,
    .next_sibling = UINT32_MAX,
    .target = UINT32_MAX,
};

/* ---- buffer growth (the document allocator; failure = decline) ---- */

static int yt_nodes_room(yep_ytree* tr, uint32_t need) {
    yep_dom* d = &tr->dom;
    if (d->ncap - d->ncount >= need) {
        return 1;
    }
    uint32_t want = d->ncount + need;
    uint32_t ncap = d->ncap ? d->ncap : 64u;
    if (!tr->sized) {
        /* the replay's grow-once estimate: the seed was a guess (the
         * length heuristic or the record bound) — price the rest from
         * the density seen so far, a quarter margin for a denser tail,
         * capped by the bounded-parse law */
        tr->sized = 1;
        const uint64_t built = d->ncount;
        const uint64_t rest = (uint64_t)(tr->count - tr->i);
        uint64_t est;
        if (tr->i == 0) {
            est = (uint64_t)d->input_len / 2u + 64u + 64u;
        } else {
            est = built + (built * rest) / tr->i + (built * rest) / (4u * tr->i) + 64u;
        }
        if (d->input_len != 0 && est > d->input_len + 1024u) {
            est = d->input_len + 1024u;
        }
        if (est > 0xFFFFFFFFu) {
            est = 0xFFFFFFFFu;
        }
        if ((uint32_t)est > ncap) {
            ncap = (uint32_t)est;
        }
    }
    while (ncap < want) {
        if (ncap > 0x7FFFFFFFu) {
            ncap = want;
            break;
        }
        ncap *= 2u;
    }
    yep_dnode* nd = (yep_dnode*)yep_alloc(tr->sys, (size_t)ncap * sizeof(yep_dnode));
    if (nd == NULL) {
        return 0;
    }
    if (d->ncount > 0) {
        memcpy(nd, d->nodes, (size_t)d->ncount * sizeof(yep_dnode));
    }
    if (tr->n_heap && d->nodes != NULL) {
        yep_free(tr->sys, d->nodes);
    }
    d->nodes = nd;
    d->ncap = ncap;
    tr->n_heap = 1;
    return 1;
}

static int yt_docs_room(yep_ytree* tr) {
    yep_dom* d = &tr->dom;
    if (d->dcount < d->dcap) {
        return 1;
    }
    uint32_t ncap = d->dcap ? d->dcap * 2u : 64u;
    uint32_t* nd = (uint32_t*)yep_alloc(tr->sys, (size_t)ncap * sizeof(uint32_t));
    if (nd == NULL) {
        return 0;
    }
    if (d->dcount > 0) {
        memcpy(nd, d->docs, (size_t)d->dcount * sizeof(uint32_t));
    }
    if (tr->d_heap && d->docs != NULL) {
        yep_free(tr->sys, d->docs);
    }
    d->docs = nd;
    d->dcap = ncap;
    tr->d_heap = 1;
    return 1;
}

/* The string region's room for `len` more bytes. Offsets are 31-bit
 * arena offsets (YEP_SV_OFF) — a region past the ceiling declines
 * rather than wrapping the view encoding. */
static char* yt_str_tail(yep_ytree* tr, uint32_t len) {
    yep_dom* d = &tr->dom;
    if (len > (uint32_t)YEP_SV_OFF || d->str_len > (uint32_t)YEP_SV_OFF - len) {
        return NULL;
    }
    uint64_t need = (uint64_t)d->str_len + len;
    if (need > d->str_cap) {
        uint64_t ncap = d->str_cap ? d->str_cap : 64u;
        while (ncap < need) {
            ncap *= 2u;
            if (ncap > (uint64_t)YEP_SV_OFF) {
                ncap = (uint64_t)YEP_SV_OFF + 1u;
                break;
            }
        }
        char* ns = (char*)yep_alloc(tr->sys, (size_t)ncap);
        if (ns == NULL) {
            return NULL;
        }
        if (d->str_len > 0) {
            memcpy(ns, d->str, d->str_len);
        }
        if (tr->s_heap && d->str != NULL) {
            yep_free(tr->sys, d->str);
        }
        d->str = ns;
        d->str_cap = (uint32_t)ncap;
        tr->s_heap = 1;
    }
    return d->str + d->str_len;
}

/* dom.c's dom_str_in over the tree's regions: a borrowed view inside
 * the input window stays an input offset (zero copy); everything else
 * copies into the arena. The rule is the replay's, so the doc_ascii
 * derivation (the arena scan) sees the same bytes. */
static int yt_sv(yep_ytree* tr, yep_sview* sv, const yep_view* v, int borrowed) {
    yep_dom* d = &tr->dom;
    if (v == NULL || v->len == 0) {
        sv->off = 0;
        sv->len = 0;
        return 1;
    }
    if (borrowed && v->p != NULL && d->input_base != NULL &&
        (size_t)((const char*)v->p - d->input_base) + v->len <= d->input_len) {
        uint64_t off = (uint64_t)((const char*)v->p - d->input_base);
        if (off + v->len > (uint64_t)YEP_SV_OFF) {
            return 0; /* past the 31-bit input offset: the DOM would
                       * encode a wrapped offset too — decline */
        }
        sv->off = (uint32_t)off;
        sv->len = v->len;
        return 1;
    }
    char* dst = yt_str_tail(tr, v->len);
    if (dst == NULL) {
        return 0;
    }
    memcpy(dst, v->p, v->len);
    sv->off = YEP_SV_INPUT | d->str_len;
    sv->len = v->len;
    d->str_len += v->len;
    return 1;
}

/* ---- the bit facts (dom.c's dom_facts_of / the emit-side truth) ---- */

/* The bound the bounded scan may read to: the input's end when the
 * view sits inside the input window, else the view's own start (the
 * bounded form then falls back to the SSOT walk). */
static const char* yt_view_end(const yep_dom* d, const yep_view* v) {
    if (d->input_base != NULL && (const char*)v->p >= d->input_base &&
        (const char*)v->p <= d->input_base + d->input_len) {
        return d->input_base + d->input_len;
    }
    return (const char*)v->p;
}

static void yt_set_facts(yep_dnode* n, const yep_view* v, uint8_t style, const char* end) {
    if (style == YEP_STYLE_SINGLE_QUOTED || style == YEP_STYLE_DOUBLE_QUOTED) {
        /* a quoted scalar is never written plain: only the dq-forced
         * sweep is read (the replay's dom_facts_of law) */
        n->no_exotic = (uint8_t)(yep_scan_dq_forced((const char*)v->p, v->len) ? 0u : 1u);
        n->plain_ok = 0;
        return;
    }
    int plain_ok = 0;
    const int no_exotic = yep_scan_scalar_facts_bounded((const char*)v->p, v->len, end, &plain_ok);
    n->no_exotic = (uint8_t)(no_exotic ? 1u : 0u);
    n->plain_ok = (uint8_t)(plain_ok ? 1u : 0u);
}

/* The JSON-clean fact (#739): the YAML DOM nodes carry json_clean 0
 * (dom_set_value leaves it), so the JSON writer's fused pair/item arms
 * never fire on them; the direct route proves the fact per scalar with
 * the SSOT predicate and the writer takes the raw/fused arms — the
 * same bytes (a clean span's escape loop writes the raw bytes). */
static void yt_set_json_clean(yep_ytree* tr, yep_dnode* n) {
    if (tr->mode != YEP_YTREE_JSON) {
        return;
    }
    yep_view v = yep_dom_view(&tr->dom, n->value);
    n->json_clean = (uint8_t)yep_scan_json_clean((const char*)v.p, v.len);
}

/* ---- node creation and placement (dom_open_node / dom_place / dom_link) ---- */

/* A fresh node with the template and the given metadata; the caller
 * has the room (yt_nodes_room). Views/facts are assigned after. */
static uint32_t yt_node(yep_ytree* tr, uint8_t kind, uint8_t style, uint8_t implicit, uint8_t flow,
                        uint8_t tag_id) {
    yep_dom* d = &tr->dom;
    const uint32_t id = d->ncount++;
    yep_dnode* n = &d->nodes[id];
    *n = k_yt_init;
    n->kind = kind;
    n->style = style;
    n->implicit = implicit;
    n->flow = flow;
    n->tag_id = tag_id;
    return id;
}

static void yt_link(yep_ytree* tr, uint32_t parent, uint32_t child) {
    yep_dnode* p = &tr->dom.nodes[parent];
    if (p->count == 0) {
        p->first_child = child;
    } else {
        tr->dom.nodes[p->last_child].next_sibling = child;
    }
    p->last_child = child;
    p->count++;
}

/* dom_place's law: root at depth 0; inside a mapping the key slot then
 * the pair; anything else links under the top. */
static int yt_place(yep_ytree* tr, uint32_t id) {
    yep_dom* d = &tr->dom;
    if (d->depth == 0) {
        if (!yt_docs_room(tr)) {
            return 0;
        }
        d->docs[d->dcount++] = id;
        return 1;
    }
    const uint32_t top = d->stack[d->depth - 1];
    yep_dnode* p = &d->nodes[top];
    if (p->kind == YEP_DOM_MAPPING) {
        if (!d->map_pending_key[d->depth - 1]) {
            d->pending_key_id[d->depth - 1] = id;
            d->map_pending_key[d->depth - 1] = 1;
            return 1;
        }
        d->map_pending_key[d->depth - 1] = 0;
        yt_link(tr, top, d->pending_key_id[d->depth - 1]);
        yt_link(tr, top, id);
        return 1;
    }
    yt_link(tr, top, id);
    return 1;
}

/* The resolver verdict for a plain implicit span (JSON mode only; the
 * YAML writer reads no tag_id outside the canonical/JSON arms). */
static uint8_t yt_resolve(yep_ytree* tr, const yep_view* v) {
    if (tr->mode != YEP_YTREE_JSON || tr->dom.resolver == NULL) {
        return 0;
    }
    return tr->dom.resolver->resolve(NULL, (const char*)v->p, v->len);
}

/* One scalar node: value (borrowed per the record's bit), optional tag
 * (always an arena/borrow decision with borrowed=0 — dom_open_node's
 * law) and anchor (anchor_borrowed), facts from the value's style. The
 * caller has the node room. Returns UINT32_MAX on an arena refusal. */
static uint32_t yt_scalar(yep_ytree* tr, uint8_t kind, const yep_view* value, int borrowed,
                          uint8_t tag_id, uint8_t style, uint8_t implicit, uint8_t flow,
                          const yep_view* tag, const yep_view* anchor, int anchor_borrowed) {
    yep_sview vsv, tsv = {0, 0}, asv = {0, 0};
    if (!yt_sv(tr, &vsv, value, borrowed)) {
        return UINT32_MAX;
    }
    if (tag != NULL && tag->len > 0 && !yt_sv(tr, &tsv, tag, 0)) {
        return UINT32_MAX;
    }
    if (anchor != NULL && anchor->len > 0 && !yt_sv(tr, &asv, anchor, anchor_borrowed)) {
        return UINT32_MAX;
    }
    const uint32_t id = yt_node(tr, kind, style, implicit, flow, tag_id);
    yep_dnode* n = &tr->dom.nodes[id];
    n->value = vsv;
    n->tag = tsv;
    n->anchor = asv;
    /* the two YAML emit facts (no_exotic/plain_ok): the YAML writer's
     * routes read them; the JSON walk never does (only tag_id and the
     * JSON-clean fact) — the JSON mode skips the walk */
    if (tr->mode == YEP_YTREE_YAML) {
        /* len 0 rides the scan's own empty verdict */
        yt_set_facts(n, value, style, yt_view_end(&tr->dom, value));
    }
    yt_set_json_clean(tr, n);
    return id;
}

/* `key:`'s fresh mapping: the map node, its key scalar, the pushed
 * frame (dom_on_block_open / dom_tape_open). Returns 0 on refusal. */
static int yt_open(yep_ytree* tr, const yep_view* key) {
    yep_dom* d = &tr->dom;
    if (d->depth >= YEP_DOM_MAX_DEPTH || !yt_nodes_room(tr, 2)) {
        return 0;
    }
    const uint32_t mid = yt_node(tr, YEP_DOM_MAPPING, 0, 0, 0, 0);
    if (!yt_place(tr, mid)) {
        return 0;
    }
    const uint32_t kid = yt_scalar(tr, YEP_DOM_SCALAR, key, 1, yt_resolve(tr, key), YEP_STYLE_PLAIN,
                                   1, 0, NULL, NULL, 0);
    if (kid == UINT32_MAX) {
        return 0;
    }
    d->map_pending_key[d->depth] = 1;
    d->pending_key_id[d->depth] = kid;
    d->stack[d->depth] = mid;
    d->depth++;
    return 1;
}

/* ---- record reading (ytape.c's yt_read_span) ---- */

static int yt_read_span(yep_ytree* tr, yep_view* v) {
    if (tr->i >= tr->count) {
        return 0;
    }
    const uint64_t word = tr->w[tr->i++];
    const uint8_t k = YT_KIND(word);
    if (k == YTP_SPAN_IN) {
        v->p = tr->dom.input_base + (uint32_t)word;
        v->len = (uint32_t)(word >> 32) & 0xFFFFFFu;
        return 1;
    }
    if (k == YTP_SPAN_POOL) {
        if (tr->i >= tr->count) {
            return 0;
        }
        v->p = (const char*)(uintptr_t)tr->w[tr->i++];
        v->len = (uint32_t)word;
        return 1;
    }
    return 0; /* a props word in a span slot: corruption */
}

static const yep_view k_zero_view = {NULL, 0};

/* ---- the event arm (yt_replay's YTP_EVENT) ---- */

static int yt_event(yep_ytree* tr) {
    yep_dom* d = &tr->dom;
    const uint64_t word = tr->w[tr->i++];
    const uint32_t flags = (uint32_t)word;
    const uint8_t type = (uint8_t)(flags & 0xFu);
    const uint8_t style = (uint8_t)((flags >> 4) & 7u);
    const uint8_t implicit = (uint8_t)((flags >> 7) & 1u);
    const uint8_t flow = (uint8_t)((flags >> 8) & 1u);
    const int borrowed = (int)((flags >> 10) & 1u);
    const uint32_t tag_mode = (flags >> 11) & 3u;
    const uint32_t anchor_mode = (flags >> 13) & 3u;
    const uint32_t anchor_hi = (flags >> 15) & 1u;
    const uint8_t tag_id = (uint8_t)((flags >> 16) & 0xFFu);
    yep_view value = k_zero_view, tag = k_zero_view, anchor = k_zero_view;
    if (!yt_read_span(tr, &value)) {
        return 0;
    }
    if (tag_mode != 0 && !yt_read_span(tr, &tag)) {
        return 0;
    }
    if (anchor_mode != 0 && !yt_read_span(tr, &anchor)) {
        return 0;
    }
    if (anchor_hi) {
        if (tr->i >= tr->count) {
            return 0;
        }
        tr->i++; /* the full ordinal: bindings are not built (unused by emit) */
    }
    switch (type) {
    case YEP_EV_SEQ_START:
    case YEP_EV_MAP_START: {
        if (d->depth >= YEP_DOM_MAX_DEPTH || !yt_nodes_room(tr, 1)) {
            return 0;
        }
        yep_sview tsv = {0, 0}, asv = {0, 0};
        if (tag.len > 0 && !yt_sv(tr, &tsv, &tag, 0)) {
            return 0;
        }
        if (anchor.len > 0 && !yt_sv(tr, &asv, &anchor, borrowed)) {
            return 0;
        }
        const uint32_t id =
            yt_node(tr, type == YEP_EV_SEQ_START ? YEP_DOM_SEQUENCE : YEP_DOM_MAPPING, style,
                    implicit, flow, tag_id);
        d->nodes[id].tag = tsv;
        d->nodes[id].anchor = asv;
        if (!yt_place(tr, id)) {
            return 0;
        }
        d->map_pending_key[d->depth] = 0;
        d->stack[d->depth++] = id;
        return 1;
    }
    case YEP_EV_SEQ_END:
    case YEP_EV_MAP_END: {
        if (d->depth == 0) {
            return 0;
        }
        if (type == YEP_EV_MAP_END && d->map_pending_key[d->depth - 1]) {
            /* the unpaired key takes its null (dom_tape_end's law): a
             * plain implicit empty scalar, no facts */
            if (!yt_nodes_room(tr, 1)) {
                return 0;
            }
            const uint32_t top = d->stack[d->depth - 1];
            const uint32_t kid = d->pending_key_id[d->depth - 1];
            const uint32_t nid = yt_node(tr, YEP_DOM_SCALAR, YEP_STYLE_PLAIN, 1, 0, 0);
            yt_link(tr, top, kid);
            yt_link(tr, top, nid);
            d->map_pending_key[d->depth - 1] = 0;
        }
        d->depth--;
        return 1;
    }
    case YEP_EV_SCALAR:
    case YEP_EV_ALIAS: {
        if (!yt_nodes_room(tr, 1)) {
            return 0;
        }
        const uint32_t id =
            yt_scalar(tr, type == YEP_EV_ALIAS ? YEP_DOM_ALIAS : YEP_DOM_SCALAR, &value, borrowed,
                      tag_id, style, implicit, flow, &tag, &anchor, borrowed);
        if (id == UINT32_MAX) {
            return 0;
        }
        return yt_place(tr, id);
    }
    default:
        return 0;
    }
}

/* ---- the scalar arm (yt_replay's YTP_SCALAR) ---- */

static int yt_scalar_rec(yep_ytree* tr) {
    const uint64_t word = tr->w[tr->i++];
    const uint32_t flags = (uint32_t)word;
    const int is_item = (int)((flags >> 20) & 1u);
    const int is_open_key = (int)((flags >> 21) & 1u);
    if (is_item || is_open_key) {
        if (is_item && is_open_key) {
            return 0;
        }
        yep_view v;
        if (!yt_read_span(tr, &v)) {
            return 0;
        }
        if (is_open_key) {
            return yt_open(tr, &v);
        }
        const int vb =
            (v.p >= tr->dom.input_base && v.p <= tr->dom.input_base + tr->dom.input_len) ? 1 : 0;
        if (!yt_nodes_room(tr, 1)) {
            return 0;
        }
        const uint32_t id = yt_scalar(tr, YEP_DOM_SCALAR, &v, vb, yt_resolve(tr, &v),
                                      YEP_STYLE_PLAIN, 1, 0, NULL, NULL, 0);
        if (id == UINT32_MAX) {
            return 0;
        }
        return yt_place(tr, id);
    }
    const uint8_t tag_id = (uint8_t)(flags & 0xFFu);
    const uint8_t style = (uint8_t)((flags >> 8) & 7u);
    const uint8_t implicit = (uint8_t)((flags >> 11) & 1u);
    const uint8_t flow = (uint8_t)((flags >> 12) & 1u);
    const int borrowed = (int)((flags >> 13) & 1u);
    const uint32_t tag_mode = (flags >> 14) & 3u;
    const uint32_t anchor_mode = (flags >> 16) & 3u;
    const uint32_t anchor_hi = (flags >> 18) & 1u;
    yep_view value = k_zero_view, tag = k_zero_view, anchor = k_zero_view;
    if (!yt_read_span(tr, &value)) {
        return 0;
    }
    if (tag_mode != 0 && !yt_read_span(tr, &tag)) {
        return 0;
    }
    if (anchor_mode != 0 && !yt_read_span(tr, &anchor)) {
        return 0;
    }
    if (anchor_hi) {
        if (tr->i >= tr->count) {
            return 0;
        }
        tr->i++;
    }
    if (!yt_nodes_room(tr, 1)) {
        return 0;
    }
    const uint32_t id = yt_scalar(tr, YEP_DOM_SCALAR, &value, borrowed, tag_id, style, implicit,
                                  flow, &tag, &anchor, borrowed);
    if (id == UINT32_MAX) {
        return 0;
    }
    return yt_place(tr, id);
}

/* ---- the pair arm (yt_replay's YTP_PAIR / dom_on_block_pair) ---- */

static int yt_pair(yep_ytree* tr) {
    const uint64_t word = tr->w[tr->i++];
    const uint32_t flags = (uint32_t)word;
    const uint8_t cls = (uint8_t)(flags & 7u);
    const int borrowed = (int)((flags >> 3) & 1u);
    const uint32_t anchor_mode = (flags >> 4) & 3u;
    const uint32_t anchor_hi = (flags >> 6) & 1u;
    if (cls != YEP_LVAL_PLAIN && cls != YEP_LVAL_ALIAS && cls != YEP_LVAL_ANCHOR_PLAIN) {
        return 0;
    }
    yep_view key = k_zero_view, val = k_zero_view, anchor = k_zero_view;
    if (!yt_read_span(tr, &key) || !yt_read_span(tr, &val)) {
        return 0;
    }
    if (anchor_mode != 0 && !yt_read_span(tr, &anchor)) {
        return 0;
    }
    if (anchor_hi) {
        if (tr->i >= tr->count) {
            return 0;
        }
        tr->i++;
    }
    if (!yt_nodes_room(tr, 2)) {
        return 0;
    }
    /* the key: plain implicit, input-borrowed, the resolver's verdict */
    const uint32_t kid = yt_scalar(tr, YEP_DOM_SCALAR, &key, 1, yt_resolve(tr, &key),
                                   YEP_STYLE_PLAIN, 1, 0, NULL, NULL, 0);
    if (kid == UINT32_MAX || !yt_place(tr, kid)) {
        return 0;
    }
    uint32_t vid;
    if (cls == YEP_LVAL_ALIAS) {
        /* an alias value: the node carries the name (borrowed per the
         * event path's law); the binding target is not built */
        vid = yt_scalar(tr, YEP_DOM_ALIAS, &val, 1, 0, 0, 0, 0, NULL, NULL, 0);
    } else if (cls == YEP_LVAL_ANCHOR_PLAIN) {
        vid = yt_scalar(tr, YEP_DOM_SCALAR, &val, borrowed, yt_resolve(tr, &val), YEP_STYLE_PLAIN,
                        1, 0, NULL, &anchor, borrowed);
    } else {
        vid = yt_scalar(tr, YEP_DOM_SCALAR, &val, borrowed, yt_resolve(tr, &val), YEP_STYLE_PLAIN,
                        1, 0, NULL, NULL, 0);
    }
    if (vid == UINT32_MAX) {
        return 0;
    }
    return yt_place(tr, vid);
}

/* ---- the item / open spans (YTP_ITEM, YTP_OPEN) ---- */

static int yt_item(yep_ytree* tr, const yep_view* v) {
    if (!yt_nodes_room(tr, 1)) {
        return 0;
    }
    const uint32_t id = yt_scalar(tr, YEP_DOM_SCALAR, v, 1, yt_resolve(tr, v), YEP_STYLE_PLAIN, 1,
                                  0, NULL, NULL, 0);
    if (id == UINT32_MAX) {
        return 0;
    }
    return yt_place(tr, id);
}

/* ---- entry ---- */

int yep_ytree_build(yep_ytree* tr, const yep_ytape* t, const yeptris_document* doc, int mode) {
    if (tr == NULL || t == NULL || t->w == NULL || doc == NULL) {
        return 0;
    }
    yep_dom* d = &tr->dom;
    tr->w = t->w;
    tr->count = t->count;
    tr->i = 0;
    tr->sys = (doc->sys != NULL) ? doc->sys : yep_system_allocator();
    tr->mode = mode;
    tr->sized = 0;
    tr->n_heap = 0;
    tr->d_heap = 0;
    tr->s_heap = 0;
    /* the writer's read contract (ytape_emit.h): only these fields are
     * valid — the builder fills them explicitly (no dom-create zero) */
    d->input_base = t->input;
    d->input_len = t->input_len;
    d->input_ascii = doc->lazy_input_ascii;
    d->resolver = resolver_for_schema((YeptrisSchema)doc->schema);
    d->ncount = 0;
    d->ncap = 0;
    d->nodes = NULL;
    d->dcount = 0;
    d->dcap = 0;
    d->docs = NULL;
    d->str = NULL;
    d->str_len = 0;
    d->str_cap = 0;
    d->depth = 0;
    d->oom = 0;
    d->comments = NULL;
    d->ncomments = 0;

    /* the stack-first seeds: the node seed is the record bound / the
     * length heuristic (the replay's YTP_SEED_NODES cap), the docs and
     * string regions are tiny by construction */
    {
        uint64_t bound = (uint64_t)t->count * 2u + 8u;
        uint64_t guess = (uint64_t)t->input_len / 2u + 64u;
        if (guess > YT_SEED_NODES) {
            guess = YT_SEED_NODES;
        }
        uint64_t init = bound < guess ? bound : guess;
        if (init < 16u) {
            init = 16u;
        }
        if (init <= YEP_YTREE_SBUF_NODES) {
            d->nodes = tr->nbuf;
            d->ncap = YEP_YTREE_SBUF_NODES;
        } else {
            yep_dnode* nd = (yep_dnode*)yep_alloc(tr->sys, (size_t)init * sizeof(yep_dnode));
            if (nd == NULL) {
                return 0;
            }
            d->nodes = nd;
            d->ncap = (uint32_t)init;
            tr->n_heap = 1;
        }
        d->docs = tr->dbuf;
        d->dcap = YEP_YTREE_SBUF_DOCS;
        d->str = tr->sbuf;
        d->str_cap = YEP_YTREE_SBUF_STR;
    }

    while (tr->i < tr->count) {
        const uint64_t word = tr->w[tr->i];
        const uint8_t kind = YT_KIND(word);
        int ok = 0;
        switch (kind) {
        case YTP_EV_COMPACT: {
            const uint8_t ev = (uint8_t)(word & 0xFFu);
            if (ev < YEP_EV_STREAM_START || ev > YEP_EV_DOCUMENT_END) {
                goto decline;
            }
            tr->i++;
            ok = 1;
            break;
        }
        case YTP_EVENT:
            ok = yt_event(tr);
            break;
        case YTP_SCALAR:
            ok = yt_scalar_rec(tr);
            break;
        case YTP_ITEM: {
            yep_view v;
            v.p = d->input_base + (uint32_t)word;
            v.len = (uint32_t)(word >> 32) & 0xFFFFFFu;
            tr->i++;
            ok = yt_item(tr, &v);
            break;
        }
        case YTP_PAIR:
            ok = yt_pair(tr);
            break;
        case YTP_OPEN: {
            yep_view key;
            key.p = d->input_base + (uint32_t)word;
            key.len = (uint32_t)(word >> 32) & 0xFFFFFFu;
            tr->i++;
            ok = yt_open(tr, &key);
            break;
        }
        default:
            /* YTP_FLOW (the staged flow span replays through a re-walk),
             * a span word in an op slot, an unknown kind: not ours */
            goto decline;
        }
        if (!ok) {
            goto decline;
        }
    }
    if (d->depth != 0) {
        goto decline; /* an unbalanced tape: not this route's document */
    }
    return 1;

decline:
    yep_ytree_free(tr);
    return 0;
}

void yep_ytree_free(yep_ytree* tr) {
    if (tr == NULL) {
        return;
    }
    if (tr->n_heap && tr->dom.nodes != NULL) {
        yep_free(tr->sys, tr->dom.nodes);
    }
    if (tr->d_heap && tr->dom.docs != NULL) {
        yep_free(tr->sys, tr->dom.docs);
    }
    if (tr->s_heap && tr->dom.str != NULL) {
        yep_free(tr->sys, tr->dom.str);
    }
    tr->dom.nodes = NULL;
    tr->dom.docs = NULL;
    tr->dom.str = NULL;
    tr->n_heap = 0;
    tr->d_heap = 0;
    tr->s_heap = 0;
}

/* ===== the direct YAML emit (#2017 fast tier) =====
 *
 * The #1815 cut-1 shape for the YAML generation lane: the serialbench
 * small/medium/large fixtures are pure block documents whose records
 * carry everything the writer's fused block walks read — a plain key, a
 * plain / flat single-quoted / clean double-quoted scalar, a nested
 * block collection. This walk writes the SAME bytes straight from the
 * record stream, reproducing the writer's emit_block_map_n fast loop
 * and emit_block_seq_n scalar arm over the records with the writer's
 * column and last-byte arithmetic — nothing is built at all.
 *
 * The route's configuration is the default the caller pre-checks
 * (best_width 80, indent 2, block_fold on, no canonical/json/pretty,
 * no properties, no comments) and an ASCII input (doc->lazy_input_ascii
 * → byte columns, the writer's doc_ascii 1 paths).
 *
 * Subset — anything else DECLINES to the tree builder tier (whose
 * writer walk is the DOM route's by construction):
 *   - exactly one document (t->docs == 1) and a block-collection root;
 *   - input-relative spans only (a pool span declines);
 *   - mapping members: a plain key (style 1, no tag/anchor, plain-safe,
 *     1..255 bytes) with a plain value (plain-safe or empty), a flat
 *     single-quoted value (yep_scan_sq_flat, not dq-forced), a clean
 *     double-quoted value (wr_dq_clean_run), a block collection value,
 *     or an empty collection value;
 *   - sequence items: a plain scalar, a block collection, or an empty
 *     collection (a seq item that is a map rides compact: "- k: v");
 *   - no tags, anchors, aliases, flow collections, literal/folded
 *     styles, complex keys, or block scalars;
 *   - a plain or double-quoted member line that would FOLD (past
 *     best_width 80 with a space) declines: the fold walks stay in the
 *     writer. */

#define YTD_MAX_FRAMES 128
#define YTD_BEST_WIDTH 80
#define YTD_INDENT 2

typedef struct ytd_frame {
    uint8_t kind;    /* 0 = mapping, 1 = sequence */
    uint8_t has_key; /* mapping: a pending plain key */
    const char* kp;
    uint32_t klen;
    uint8_t ktag;    /* JSON: the pending key's resolved tag id */
    int content_col; /* the column the frame's member/item lines start at */
    uint32_t idx;    /* members / items started */
} ytd_frame;

typedef struct ytd {
    yep_writer* w;
    const uint64_t* words;
    const char* input;
    const char* iend; /* input + input_len: the bounded scans' window end */
    uint32_t count;
    uint32_t i;
    ytd_frame st[YTD_MAX_FRAMES];
    int depth;
    int root_seen;
    int oomed;
    /* the JSON direct tier's configuration */
    int json_compact;
    const struct yep_resolver* resolver;
    /* the cursor (the writer's len/last/col held in locals) */
    char* p;
    char* q;
    char* end; /* p + cap - 1: the terminator's slot */
    size_t len;
    char last;
    int col;
} ytd;

/* The cursor's grow door: syncs the writer, takes its growth, rebases.
 * Out of line: the hot writes compare against `end` and never enter. */
static int ytd_refit(ytd* d, size_t need) {
    if ((size_t)(d->end - d->q) >= need) {
        return 1;
    }
    yep_writer* w = d->w;
    w->p = d->p;
    w->len = d->len;
    w->last = d->last;
    w->col = d->col;
    w->reserve = 0;
    wr_grow(w, need);
    if (w->oom) {
        d->oomed = 1;
        return 0;
    }
    d->p = w->p;
    d->len = w->len;
    d->q = d->p + d->len;
    d->end = d->p + w->cap - 1;
    return 1;
}

static int ytd_byte(ytd* d, char c) {
    if (d->end == d->q && !ytd_refit(d, 1)) {
        return 0;
    }
    *d->q++ = c;
    d->len++;
    d->last = c;
    if (c == '\n') {
        d->col = 0;
    } else {
        d->col++;
    }
    return 1;
}

/* A span proven to carry no break (plain-safe, sq-flat, dq-clean, a
 * fixed separator): the column is arithmetic, as wr_put_nonl's. */
static int ytd_put(ytd* d, const char* p, uint32_t n) {
    if (n == 0) {
        return 1;
    }
    if ((size_t)(d->end - d->q) < n && !ytd_refit(d, n)) {
        return 0;
    }
    wr_copy(d->q, p, n);
    d->q += n;
    d->len += n;
    d->last = p[n - 1];
    d->col += (int)n;
    return 1;
}

static int ytd_indent(ytd* d, int n) {
    if (n <= 0) {
        return 1;
    }
    if ((size_t)(d->end - d->q) < (size_t)n && !ytd_refit(d, (size_t)n)) {
        return 0;
    }
    memset(d->q, ' ', (size_t)n);
    d->q += n;
    d->len += (size_t)n;
    d->last = ' ';
    d->col += n;
    return 1;
}

/* ---- record reading over the direct cursor ---- */

static int ytd_span_in(ytd* d, yep_view* v) {
    if (d->i >= d->count) {
        return 0;
    }
    const uint64_t word = d->words[d->i++];
    if (YT_KIND(word) != YTP_SPAN_IN) {
        return 0; /* a pool span: the tree tier owns it */
    }
    v->p = d->input + (uint32_t)word;
    v->len = (uint32_t)(word >> 32) & 0xFFFFFFu;
    return 1;
}

/* One span of any kind (a dead value: the collection events' empty
 * span, which the recorder writes in the pool form too). */
static int ytd_span_any(ytd* d) {
    if (d->i >= d->count) {
        return 0;
    }
    const uint64_t word = d->words[d->i++];
    const uint8_t k = YT_KIND(word);
    if (k == YTP_SPAN_IN) {
        return 1;
    }
    if (k == YTP_SPAN_POOL) {
        if (d->i >= d->count) {
            return 0;
        }
        d->i++;
        return 1;
    }
    return 0;
}

/* The plain-safety + no-exotic verdict (the SSOT the DOM's dom_facts_of
 * reads, through its bounded short-span inlined form — input-relative
 * spans sit inside the input window the scan may read to). */
static int ytd_plain_facts(const ytd* d, const yep_view* v) {
    int plain_ok = 0;
    const int no_exotic =
        yep_scan_scalar_facts_bounded((const char*)v->p, v->len, d->iend, &plain_ok);
    return plain_ok && no_exotic;
}

/* ---- the writer's block walks over the record stream ---- */

static int ytd_map_prefix(ytd* d, const ytd_frame* fr) {
    if (fr->idx > 0) {
        if (d->last != '\n' && !ytd_byte(d, '\n')) {
            return 0;
        }
        if (!ytd_indent(d, fr->content_col)) {
            return 0;
        }
    }
    return 1;
}

/* A scalar value for the top mapping's pending key: the member line
 * (emit_block_map_n's plain / DQ classes, and the general member's SQ
 * spelling), fold checks first. */
static int ytd_map_member_scalar(ytd* d, const yep_view* v, uint8_t style) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind != 0 || !fr->has_key) {
        return 0;
    }
    const int is_plain = (style == YEP_STYLE_PLAIN);
    const int is_sq = (style == YEP_STYLE_SINGLE_QUOTED);
    const int is_dq = (style == YEP_STYLE_DOUBLE_QUOTED || style == YEP_STYLE_ANY);
    if (is_plain) {
        if (v->len > 0 && !ytd_plain_facts(d, v)) {
            return 0;
        }
        if (v->len > 0) {
            /* the fold-possible member hands the writer back (its
             * plain fold walk); the line ends inside the width or
             * carries no space otherwise */
            const int m_start = (fr->idx == 0 || d->last == '\n') ? fr->content_col : d->col;
            const int64_t fits = (int64_t)m_start + fr->klen + v->len + 2 <= YTD_BEST_WIDTH;
            if (!fits && yep_span_has((const char*)v->p, v->len, ' ')) {
                return 0;
            }
        }
    } else if (is_sq) {
        /* sc_route: the dq-forced sweep first (style 2), then the
         * single-quoted route; emit_sq_folded's flat arm spells a
         * breakless, apostrophe-free, space-free span raw */
        if (yep_scan_dq_forced((const char*)v->p, v->len) ||
            !yep_scan_sq_flat((const char*)v->p, v->len)) {
            return 0;
        }
    } else if (is_dq) {
        /* the fast loop's clean DQ class: the whole span spells raw */
        if (wr_dq_clean_run((const char*)v->p, v->len) != v->len) {
            return 0;
        }
        const int m_start = (fr->idx == 0 || d->last == '\n') ? fr->content_col : d->col;
        const int64_t line = (int64_t)m_start + fr->klen + v->len + 4;
        if (line > YTD_BEST_WIDTH && yep_span_has((const char*)v->p, v->len, ' ')) {
            return 0;
        }
    } else {
        return 0; /* literal/folded and the rest: the tree tier */
    }
    if (!ytd_map_prefix(d, fr) || !ytd_put(d, fr->kp, fr->klen) || !ytd_byte(d, ':')) {
        return 0;
    }
    fr->has_key = 0;
    fr->idx++;
    if (is_plain) {
        if (v->len > 0) {
            return ytd_byte(d, ' ') && ytd_put(d, v->p, v->len);
        }
        return 1; /* an empty plain value rides bare ("k:") */
    }
    const char qc = is_sq ? '\'' : '"';
    return ytd_byte(d, ' ') && ytd_byte(d, qc) && ytd_put(d, v->p, v->len) && ytd_byte(d, qc);
}

/* A collection value for the top mapping's pending key. `kind` 0 =
 * mapping, 1 = sequence; an empty collection rides inline ("k: []"). */
static int ytd_map_member_coll(ytd* d, int kind, int empty) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind != 0 || !fr->has_key) {
        return 0;
    }
    if (!empty && d->depth >= YTD_MAX_FRAMES) {
        return 0;
    }
    if (!ytd_map_prefix(d, fr) || !ytd_put(d, fr->kp, fr->klen) || !ytd_byte(d, ':')) {
        return 0;
    }
    fr->has_key = 0;
    fr->idx++;
    if (empty) {
        return ytd_byte(d, ' ') && ytd_put(d, kind == 1 ? "[]" : "{}", 2);
    }
    /* libyaml parity: a SEQUENCE value sits at the key's column, a
     * mapping indents one level (the writer's val_col law) */
    const int val_col = kind == 1 ? fr->content_col : fr->content_col + YTD_INDENT;
    if (!ytd_byte(d, '\n') || !ytd_indent(d, val_col)) {
        return 0;
    }
    ytd_frame* nf = &d->st[d->depth++];
    nf->kind = (uint8_t)kind;
    nf->has_key = 0;
    nf->kp = NULL;
    nf->klen = 0;
    nf->content_col = val_col;
    nf->idx = 0;
    return 1;
}

/* A plain scalar item for the top sequence (emit_block_seq_n's scalar
 * arm: the break, the indent, the dash, the value — a bare "-" for an
 * empty plain item). */
static int ytd_seq_scalar(ytd* d, const yep_view* v) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind != 1) {
        return 0;
    }
    if (v->len > 0) {
        const int col0 = fr->content_col > 0 ? fr->content_col : 0;
        const int64_t line = (int64_t)col0 + v->len;
        if (line > YTD_BEST_WIDTH && yep_span_has((const char*)v->p, v->len, ' ')) {
            return 0;
        }
        if (!ytd_plain_facts(d, v)) {
            return 0;
        }
    }
    if (fr->idx > 0) {
        if (d->last != '\n' && !ytd_byte(d, '\n')) {
            return 0;
        }
        if (!ytd_indent(d, fr->content_col)) {
            return 0;
        }
    }
    fr->idx++;
    if (!ytd_byte(d, '-')) {
        return 0;
    }
    if (v->len == 0) {
        return ytd_byte(d, '\n'); /* libyaml: a null item is a bare dash */
    }
    return ytd_byte(d, ' ') && ytd_put(d, v->p, v->len);
}

/* A collection item for the top sequence (the compact form: "- " then
 * the collection's first line; a mapping item's first member rides the
 * dash line, the rest indent to content_col + 2). */
static int ytd_seq_coll(ytd* d, int kind, int empty) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind != 1) {
        return 0;
    }
    if (!empty && d->depth >= YTD_MAX_FRAMES) {
        return 0;
    }
    if (fr->idx > 0) {
        if (d->last != '\n' && !ytd_byte(d, '\n')) {
            return 0;
        }
        if (!ytd_indent(d, fr->content_col)) {
            return 0;
        }
    }
    if (!ytd_put(d, "- ", 2)) {
        return 0;
    }
    fr->idx++;
    if (empty) {
        return ytd_put(d, kind == 1 ? "[]" : "{}", 2);
    }
    const int cc = fr->content_col + YTD_INDENT;
    ytd_frame* nf = &d->st[d->depth++];
    nf->kind = (uint8_t)kind;
    nf->has_key = 0;
    nf->kp = NULL;
    nf->klen = 0;
    nf->content_col = cc;
    nf->idx = 0;
    return 1;
}

/* A block-collection root (content_col 0); an empty root spells its
 * inline form and takes the run-end newline. */
static int ytd_root_coll(ytd* d, int kind, int empty) {
    if (d->root_seen || d->depth != 0) {
        return 0;
    }
    d->root_seen = 1;
    if (empty) {
        return ytd_put(d, kind == 1 ? "[]" : "{}", 2);
    }
    if (d->depth >= YTD_MAX_FRAMES) {
        return 0;
    }
    ytd_frame* nf = &d->st[d->depth++];
    nf->kind = (uint8_t)kind;
    nf->has_key = 0;
    nf->kp = NULL;
    nf->klen = 0;
    nf->content_col = 0;
    nf->idx = 0;
    return 1;
}

/* A pending plain key on the top mapping frame. */
static int ytd_set_key(ytd* d, const yep_view* k, uint8_t style) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind != 0 || fr->has_key) {
        return 0;
    }
    if (style != YEP_STYLE_PLAIN || k->len == 0 || k->len > 255) {
        return 0;
    }
    if (!ytd_plain_facts(d, k)) {
        return 0;
    }
    fr->has_key = 1;
    fr->kp = (const char*)k->p;
    fr->klen = k->len;
    return 1;
}

/* `key:`'s fresh mapping (YTP_OPEN / the SCALAR open-key form): the map
 * node placed where the current frame places a value or item — under
 * the pending key, as a sequence item, or as the root — and `key`
 * becomes its pending key. */
static int ytd_open(ytd* d, const yep_view* key) {
    if (d->depth == 0) {
        if (!ytd_root_coll(d, 0, 0)) {
            return 0;
        }
    } else if (d->st[d->depth - 1].kind == 0) {
        if (!ytd_map_member_coll(d, 0, 0)) {
            return 0;
        }
    } else {
        if (!ytd_seq_coll(d, 0, 0)) {
            return 0;
        }
    }
    if (d->depth <= 0 || d->st[d->depth - 1].kind != 0) {
        return 0;
    }
    return ytd_set_key(d, key, YEP_STYLE_PLAIN);
}

/* Consumes an EVENT END record at the cursor (its props word is
 * d->words[d->i]); checks it matches `end_t` and carries no props. */
static int ytd_consume_end(ytd* d, uint8_t end_t) {
    if (d->i >= d->count) {
        return 0;
    }
    const uint32_t flags = (uint32_t)d->words[d->i++];
    if ((uint8_t)(flags & 0xFu) != end_t || ((flags >> 11) & 3u) != 0 ||
        ((flags >> 13) & 3u) != 0 || ((flags >> 15) & 1u) != 0) {
        return 0;
    }
    return ytd_span_any(d);
}

int yep_ytape_yaml_direct(yep_writer* w, const yep_ytape* t, const yeptris_document* doc) {
    if (w == NULL || t == NULL || t->w == NULL || doc == NULL) {
        return 0;
    }
    /* one document, an ASCII input (the writer's doc_ascii 1 paths: byte
     * columns — the fast tier's arithmetic IS that path) */
    if (t->docs != 1 || doc->lazy_input_ascii != 1) {
        return 0;
    }
    ytd d;
    d.w = w;
    d.words = t->w;
    d.input = t->input;
    d.iend = t->input + t->input_len;
    d.count = t->count;
    d.i = 0;
    d.depth = 0;
    d.root_seen = 0;
    d.oomed = 0;
    d.p = w->p;
    d.len = w->len;
    d.q = d.p + d.len;
    d.end = (w->cap > 0) ? d.p + w->cap - 1 : d.p;
    d.last = w->last;
    d.col = w->col;

    while (d.i < d.count) {
        const uint64_t word = d.words[d.i];
        const uint8_t kind = YT_KIND(word);
        switch (kind) {
        case YTP_EV_COMPACT: {
            const uint8_t ev = (uint8_t)(word & 0xFFu);
            d.i++;
            if (ev < YEP_EV_STREAM_START || ev > YEP_EV_DOCUMENT_END) {
                goto decline;
            }
            break;
        }
        case YTP_OPEN: {
            yep_view key;
            key.p = d.input + (uint32_t)word;
            key.len = (uint32_t)(word >> 32) & 0xFFFFFFu;
            d.i++;
            if (!ytd_open(&d, &key)) {
                goto decline;
            }
            break;
        }
        case YTP_ITEM: {
            yep_view v;
            v.p = d.input + (uint32_t)word;
            v.len = (uint32_t)(word >> 32) & 0xFFFFFFu;
            d.i++;
            if (d.depth == 0 || !ytd_seq_scalar(&d, &v)) {
                goto decline;
            }
            break;
        }
        case YTP_PAIR: {
            const uint32_t flags = (uint32_t)word;
            d.i++;
            const uint8_t cls = (uint8_t)(flags & 7u);
            const uint32_t anchor_mode = (flags >> 4) & 3u;
            const uint32_t anchor_hi = (flags >> 6) & 1u;
            if (cls != YEP_LVAL_PLAIN || anchor_mode != 0 || anchor_hi) {
                goto decline;
            }
            yep_view key, val;
            if (!ytd_span_in(&d, &key) || !ytd_span_in(&d, &val)) {
                goto decline;
            }
            if (d.depth == 0 || d.st[d.depth - 1].kind != 0 || d.st[d.depth - 1].has_key) {
                goto decline;
            }
            if (!ytd_set_key(&d, &key, YEP_STYLE_PLAIN) ||
                !ytd_map_member_scalar(&d, &val, YEP_STYLE_PLAIN)) {
                goto decline;
            }
            break;
        }
        case YTP_SCALAR: {
            const uint32_t flags = (uint32_t)word;
            d.i++;
            const int is_item = (int)((flags >> 20) & 1u);
            const int is_open_key = (int)((flags >> 21) & 1u);
            if (is_item || is_open_key) {
                if (is_item && is_open_key) {
                    goto decline;
                }
                yep_view v;
                if (!ytd_span_in(&d, &v)) {
                    goto decline;
                }
                if (is_open_key) {
                    if (!ytd_open(&d, &v)) {
                        goto decline;
                    }
                } else if (d.depth == 0 || !ytd_seq_scalar(&d, &v)) {
                    goto decline;
                }
                break;
            }
            const uint8_t style = (uint8_t)((flags >> 8) & 7u);
            const uint32_t tag_mode = (flags >> 14) & 3u;
            const uint32_t anchor_mode = (flags >> 16) & 3u;
            const uint32_t anchor_hi = (flags >> 18) & 1u;
            if (tag_mode != 0 || anchor_mode != 0 || anchor_hi) {
                goto decline;
            }
            yep_view v;
            if (!ytd_span_in(&d, &v)) {
                goto decline;
            }
            if (d.depth == 0) {
                goto decline; /* a scalar root is not this route's */
            }
            if (d.st[d.depth - 1].kind == 0) {
                if (!d.st[d.depth - 1].has_key) {
                    if (!ytd_set_key(&d, &v, style)) {
                        goto decline;
                    }
                } else if (!ytd_map_member_scalar(&d, &v, style)) {
                    goto decline;
                }
            } else {
                if (style != YEP_STYLE_PLAIN || !ytd_seq_scalar(&d, &v)) {
                    goto decline;
                }
            }
            break;
        }
        case YTP_EVENT: {
            const uint32_t flags = (uint32_t)word;
            d.i++;
            const uint8_t type = (uint8_t)(flags & 0xFu);
            const uint8_t style = (uint8_t)((flags >> 4) & 7u);
            const uint8_t flow = (uint8_t)((flags >> 8) & 1u);
            const uint32_t tag_mode = (flags >> 11) & 3u;
            const uint32_t anchor_mode = (flags >> 13) & 3u;
            const uint32_t anchor_hi = (flags >> 15) & 1u;
            if (tag_mode != 0 || anchor_mode != 0 || anchor_hi) {
                goto decline;
            }
            if (type == YEP_EV_SCALAR) {
                yep_view v;
                if (!ytd_span_in(&d, &v) || d.depth == 0) {
                    goto decline;
                }
                if (d.st[d.depth - 1].kind == 0) {
                    if (!d.st[d.depth - 1].has_key) {
                        if (!ytd_set_key(&d, &v, style)) {
                            goto decline;
                        }
                    } else if (!ytd_map_member_scalar(&d, &v, style)) {
                        goto decline;
                    }
                } else if (style != YEP_STYLE_PLAIN || !ytd_seq_scalar(&d, &v)) {
                    goto decline;
                }
                break;
            }
            if (type != YEP_EV_SEQ_START && type != YEP_EV_MAP_START && type != YEP_EV_SEQ_END &&
                type != YEP_EV_MAP_END) {
                goto decline; /* alias and the rest: the tree tier */
            }
            if (!ytd_span_any(&d) || flow) {
                goto decline;
            }
            if (type == YEP_EV_SEQ_START || type == YEP_EV_MAP_START) {
                const int coll_kind = (type == YEP_EV_SEQ_START) ? 1 : 0;
                const uint8_t end_t =
                    (type == YEP_EV_SEQ_START) ? (uint8_t)YEP_EV_SEQ_END : (uint8_t)YEP_EV_MAP_END;
                /* an immediately following END: the empty collection */
                int empty = 0;
                if (d.i < d.count && YT_KIND(d.words[d.i]) == YTP_EVENT &&
                    (uint8_t)(d.words[d.i] & 0xFu) == end_t) {
                    if (!ytd_consume_end(&d, end_t)) {
                        goto decline;
                    }
                    empty = 1;
                }
                int ok;
                if (d.depth == 0) {
                    ok = ytd_root_coll(&d, coll_kind, empty);
                } else if (d.st[d.depth - 1].kind == 0) {
                    ok = ytd_map_member_coll(&d, coll_kind, empty);
                } else {
                    ok = ytd_seq_coll(&d, coll_kind, empty);
                }
                if (!ok) {
                    goto decline;
                }
            } else {
                if (d.depth == 0) {
                    goto decline;
                }
                ytd_frame* fr = &d.st[d.depth - 1];
                if ((type == YEP_EV_MAP_END) != (fr->kind == 0)) {
                    goto decline;
                }
                if (type == YEP_EV_MAP_END && fr->has_key) {
                    /* the unpaired key takes its empty plain value */
                    const yep_view empty_v = {NULL, 0};
                    if (!ytd_map_member_scalar(&d, &empty_v, YEP_STYLE_PLAIN)) {
                        goto decline;
                    }
                }
                d.depth--;
            }
            break;
        }
        default:
            goto decline; /* YTP_FLOW and the rest: the tree tier */
        }
        if (d.oomed) {
            return 2;
        }
    }
    if (d.depth != 0 || !d.root_seen) {
        goto decline;
    }
    /* the run-end law: a collection root closes with a newline */
    if (d.last != '\n' && !ytd_byte(&d, '\n')) {
        return 2;
    }
    w->p = d.p;
    w->len = d.len;
    w->cap = (size_t)(d.end - d.p + 1);
    w->last = d.last;
    w->col = d.col;
    w->reserve = 0;
    return 1;
decline:
    if (d.oomed) {
        return 2;
    }
    return 0;
}

/* ===== the direct JSON emit (#2017 fast tier) =====
 *
 * The JSON walk's own bytes over the record stream: the single-document
 * block shapes the serialbench fixtures are made of (plain/quoted
 * scalars, nested block collections, empty collections, aliases), the
 * same record subset the direct YAML tier takes. The writer's JSON
 * rules are reproduced exactly:
 *   - collections nest with ", " (compact: ",") separators and ": "
 *     (compact: ":") after a key; emit_json_flow_p's spelling, so the
 *     flow flag on a collection event is irrelevant here (JSON renders
 *     everything flow);
 *   - a scalar's spelling is json_typed_token's for the typed tags
 *     (null/true/false, a JSON-number int, a float through the d2s
 *     printer) — the declination of that resolver (a non-JSON int's
 *     compat decode, an overflow float token) DECLINES to the tree
 *     tier; every other tag is quoted, raw when yep_scan_json_clean
 *     proves the span JSON-clean (the same bytes the escape loop writes
 *     for a clean span), the escape loop otherwise;
 *   - an alias projects to null; an unpaired map key takes the
 *     materializer's null node — a STR-tagged empty scalar, `""`;
 *   - a collection root closes with the run-end newline; a non-single
 *     document is not this tier's (the DOM walk writes nothing for
 *     dcount != 1 — the tree tier answers that).
 * Declines (tags, anchors, aliases as keys, flow-rooted FLOW records,
 * pool spans, multi-document streams, root scalars, json_typed_token's
 * refusals) fall to the tree builder tier, then the DOM. */
static int ytd_writer_escape(ytd* d, const char* p, uint32_t len) {
    yep_writer* w = d->w;
    w->p = d->p;
    w->len = d->len;
    w->last = d->last;
    w->col = d->col;
    w->reserve = 0;
    emit_dq_json(w, p, len);
    d->p = w->p;
    d->len = w->len;
    d->q = d->p + d->len;
    d->end = d->p + w->cap - 1;
    d->last = w->last;
    d->col = w->col;
    return !w->oom;
}

/* One scalar's JSON token (emit_canonical_scalar's JSON arms). */
static int jtd_scalar(ytd* d, const yep_view* v, uint8_t tag_id) {
    char numbuf[48];
    const char* tp = NULL;
    uint32_t tl = 0;
    int quoted = 0;
    if (tag_id == YEPTRIS_TAG_NULL || tag_id == YEPTRIS_TAG_BOOL || tag_id == YEPTRIS_TAG_INT ||
        tag_id == YEPTRIS_TAG_FLOAT) {
        if (!json_typed_token(d->w, tag_id, (const char*)v->p, v->len, numbuf, &tp, &tl, &quoted)) {
            return 0; /* the general path respells it: the tree tier */
        }
        if (quoted) {
            return ytd_byte(d, '"') && ytd_put(d, tp, tl) && ytd_byte(d, '"');
        }
        return ytd_put(d, tp, tl);
    }
    /* every non-typed tag is a string (emit_canonical_scalar's default
     * arm): quoted, raw when the SSOT proves the span clean */
    if (yep_scan_json_clean_bounded((const char*)v->p, v->len, d->iend)) {
        return ytd_byte(d, '"') && ytd_put(d, v->p, v->len) && ytd_byte(d, '"');
    }
    return ytd_writer_escape(d, (const char*)v->p, v->len);
}

static int jtd_sep(ytd* d) {
    if (d->json_compact) {
        return ytd_byte(d, ',');
    }
    return ytd_put(d, ", ", 2);
}

/* The top mapping's pending key: separator, key token, colon. */
static int jtd_key_colon(ytd* d, ytd_frame* fr) {
    if (fr->idx > 0 && !jtd_sep(d)) {
        return 0;
    }
    const yep_view k = {(const char*)fr->kp, fr->klen};
    if (!jtd_scalar(d, &k, fr->ktag)) {
        return 0;
    }
    if (d->json_compact) {
        return ytd_byte(d, ':');
    }
    return ytd_put(d, ": ", 2);
}

/* A scalar value (top mapping's pending key or top sequence's item). */
static int jtd_value_scalar(ytd* d, const yep_view* v, uint8_t tag_id) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind == 0) {
        if (!fr->has_key || !jtd_key_colon(d, fr)) {
            return 0;
        }
        fr->has_key = 0;
    } else if (fr->idx > 0 && !jtd_sep(d)) {
        return 0;
    }
    fr->idx++;
    return jtd_scalar(d, v, tag_id);
}

/* An alias value: JSON projects it to null (emit_alias_ex's JSON arm). */
static int jtd_value_alias(ytd* d) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind == 0) {
        if (!fr->has_key || !jtd_key_colon(d, fr)) {
            return 0;
        }
        fr->has_key = 0;
    } else if (fr->idx > 0 && !jtd_sep(d)) {
        return 0;
    }
    fr->idx++;
    return ytd_put(d, "null", 4);
}

/* A collection start (empty collections ride inline). Returns 1 and
 * pushes the frame for a non-empty collection. */
static int jtd_coll_open(ytd* d, int kind, int empty) {
    const char open = kind == 1 ? '[' : '{';
    const char close = kind == 1 ? ']' : '}';
    if (d->depth == 0) {
        if (d->root_seen) {
            return 0;
        }
        d->root_seen = 1;
        if (!ytd_byte(d, open)) {
            return 0;
        }
        if (empty) {
            return ytd_byte(d, close);
        }
    } else {
        ytd_frame* fr = &d->st[d->depth - 1];
        if (fr->kind == 0) {
            if (!fr->has_key || !jtd_key_colon(d, fr)) {
                return 0;
            }
            fr->has_key = 0;
        } else if (fr->idx > 0 && !jtd_sep(d)) {
            return 0;
        }
        fr->idx++;
        if (!ytd_byte(d, open)) {
            return 0;
        }
        if (empty) {
            return ytd_byte(d, close);
        }
    }
    if (d->depth >= YTD_MAX_FRAMES) {
        return 0;
    }
    ytd_frame* nf = &d->st[d->depth++];
    nf->kind = (uint8_t)kind;
    nf->has_key = 0;
    nf->kp = NULL;
    nf->klen = 0;
    nf->ktag = 0;
    nf->content_col = 0;
    nf->idx = 0;
    return 1;
}

static uint8_t jtd_resolve(ytd* d, const yep_view* v) {
    if (d->resolver == NULL) {
        return 0;
    }
    return d->resolver->resolve(NULL, (const char*)v->p, v->len);
}

static int jtd_set_key(ytd* d, const yep_view* k, uint8_t tag_id) {
    ytd_frame* fr = &d->st[d->depth - 1];
    if (fr->kind != 0 || fr->has_key) {
        return 0;
    }
    fr->has_key = 1;
    fr->kp = (const char*)k->p;
    fr->klen = k->len;
    fr->ktag = tag_id;
    return 1;
}

/* `key:`'s fresh mapping: the map value is opened (or the root, or a
 * sequence item), then the OPEN record's key becomes its pending key. */
static int jtd_open(ytd* d, const yep_view* key) {
    if (!jtd_coll_open(d, 0, 0)) {
        return 0;
    }
    return jtd_set_key(d, key, jtd_resolve(d, key));
}

/* Consumes an EVENT END record at the cursor (the props word at
 * d->words[d->i]); checks it matches `end_t` and carries no props. */
static int jtd_consume_end(ytd* d, uint8_t end_t) {
    if (d->i >= d->count) {
        return 0;
    }
    const uint32_t flags = (uint32_t)d->words[d->i++];
    if ((uint8_t)(flags & 0xFu) != end_t || ((flags >> 11) & 3u) != 0 ||
        ((flags >> 13) & 3u) != 0 || ((flags >> 15) & 1u) != 0) {
        return 0;
    }
    return ytd_span_any(d);
}

int yep_ytape_json_direct(yep_writer* w, const yep_ytape* t, const yeptris_document* doc) {
    if (w == NULL || t == NULL || t->w == NULL || doc == NULL) {
        return 0;
    }
    if (t->docs != 1) {
        return 0; /* multi-document streams: the tree tier */
    }
    ytd d;
    d.w = w;
    d.words = t->w;
    d.input = t->input;
    d.iend = t->input + t->input_len;
    d.count = t->count;
    d.i = 0;
    d.depth = 0;
    d.root_seen = 0;
    d.oomed = 0;
    d.json_compact = w->json_compact;
    d.resolver = resolver_for_schema((YeptrisSchema)doc->schema);
    d.p = w->p;
    d.len = w->len;
    d.q = d.p + d.len;
    d.end = (w->cap > 0) ? d.p + w->cap - 1 : d.p;
    d.last = w->last;
    d.col = w->col;

    while (d.i < d.count) {
        const uint64_t word = d.words[d.i];
        const uint8_t kind = YT_KIND(word);
        switch (kind) {
        case YTP_EV_COMPACT: {
            const uint8_t ev = (uint8_t)(word & 0xFFu);
            d.i++;
            if (ev < YEP_EV_STREAM_START || ev > YEP_EV_DOCUMENT_END) {
                goto decline;
            }
            break;
        }
        case YTP_OPEN: {
            yep_view key;
            key.p = d.input + (uint32_t)word;
            key.len = (uint32_t)(word >> 32) & 0xFFFFFFu;
            d.i++;
            if (!jtd_open(&d, &key)) {
                goto decline;
            }
            break;
        }
        case YTP_ITEM: {
            yep_view v;
            v.p = d.input + (uint32_t)word;
            v.len = (uint32_t)(word >> 32) & 0xFFFFFFu;
            d.i++;
            if (d.depth == 0 || d.st[d.depth - 1].kind != 1 ||
                !jtd_value_scalar(&d, &v, jtd_resolve(&d, &v))) {
                goto decline;
            }
            break;
        }
        case YTP_PAIR: {
            const uint32_t flags = (uint32_t)word;
            d.i++;
            const uint8_t cls = (uint8_t)(flags & 7u);
            const uint32_t anchor_mode = (flags >> 4) & 3u;
            const uint32_t anchor_hi = (flags >> 6) & 1u;
            if (anchor_mode != 0 || anchor_hi) {
                goto decline;
            }
            if (cls != YEP_LVAL_PLAIN && cls != YEP_LVAL_ALIAS) {
                goto decline;
            }
            yep_view key, val;
            if (!ytd_span_in(&d, &key) || !ytd_span_in(&d, &val)) {
                goto decline;
            }
            if (d.depth == 0 || d.st[d.depth - 1].kind != 0 || d.st[d.depth - 1].has_key) {
                goto decline;
            }
            if (!jtd_set_key(&d, &key, jtd_resolve(&d, &key))) {
                goto decline;
            }
            if (cls == YEP_LVAL_ALIAS) {
                if (!jtd_value_alias(&d)) {
                    goto decline;
                }
            } else if (!jtd_value_scalar(&d, &val, jtd_resolve(&d, &val))) {
                goto decline;
            }
            break;
        }
        case YTP_SCALAR: {
            const uint32_t flags = (uint32_t)word;
            d.i++;
            const int is_item = (int)((flags >> 20) & 1u);
            const int is_open_key = (int)((flags >> 21) & 1u);
            if (is_item || is_open_key) {
                if (is_item && is_open_key) {
                    goto decline;
                }
                yep_view v;
                if (!ytd_span_in(&d, &v)) {
                    goto decline;
                }
                if (is_open_key) {
                    if (!jtd_open(&d, &v)) {
                        goto decline;
                    }
                } else if (d.depth == 0 || d.st[d.depth - 1].kind != 1 ||
                           !jtd_value_scalar(&d, &v, jtd_resolve(&d, &v))) {
                    goto decline;
                }
                break;
            }
            const uint8_t tag_id = (uint8_t)(flags & 0xFFu);
            const uint32_t tag_mode = (flags >> 14) & 3u;
            const uint32_t anchor_mode = (flags >> 16) & 3u;
            const uint32_t anchor_hi = (flags >> 18) & 1u;
            if (tag_mode != 0 || anchor_mode != 0 || anchor_hi) {
                goto decline;
            }
            yep_view v;
            if (!ytd_span_in(&d, &v) || d.depth == 0) {
                goto decline;
            }
            if (d.st[d.depth - 1].kind == 0) {
                if (!d.st[d.depth - 1].has_key) {
                    if (!jtd_set_key(&d, &v, tag_id)) {
                        goto decline;
                    }
                } else if (!jtd_value_scalar(&d, &v, tag_id)) {
                    goto decline;
                }
            } else if (!jtd_value_scalar(&d, &v, tag_id)) {
                goto decline;
            }
            break;
        }
        case YTP_EVENT: {
            const uint32_t flags = (uint32_t)word;
            d.i++;
            const uint8_t type = (uint8_t)(flags & 0xFu);
            const uint8_t tag_id = (uint8_t)((flags >> 16) & 0xFFu);
            const uint32_t tag_mode = (flags >> 11) & 3u;
            const uint32_t anchor_mode = (flags >> 13) & 3u;
            const uint32_t anchor_hi = (flags >> 15) & 1u;
            if (tag_mode != 0 || anchor_mode != 0 || anchor_hi) {
                goto decline;
            }
            if (type == YEP_EV_SCALAR) {
                yep_view v;
                if (!ytd_span_in(&d, &v) || d.depth == 0) {
                    goto decline;
                }
                if (d.st[d.depth - 1].kind == 0) {
                    if (!d.st[d.depth - 1].has_key) {
                        if (!jtd_set_key(&d, &v, tag_id)) {
                            goto decline;
                        }
                    } else if (!jtd_value_scalar(&d, &v, tag_id)) {
                        goto decline;
                    }
                } else if (!jtd_value_scalar(&d, &v, tag_id)) {
                    goto decline;
                }
                break;
            }
            if (type == YEP_EV_ALIAS) {
                yep_view v;
                if (!ytd_span_in(&d, &v) || d.depth == 0 ||
                    (d.st[d.depth - 1].kind == 0 && !d.st[d.depth - 1].has_key)) {
                    goto decline; /* an alias KEY rides the explicit "? key :" form */
                }
                if (!jtd_value_alias(&d)) {
                    goto decline;
                }
                break;
            }
            if (type != YEP_EV_SEQ_START && type != YEP_EV_MAP_START && type != YEP_EV_SEQ_END &&
                type != YEP_EV_MAP_END) {
                goto decline;
            }
            if (!ytd_span_any(&d)) {
                goto decline;
            }
            if (type == YEP_EV_SEQ_START || type == YEP_EV_MAP_START) {
                const int coll_kind = (type == YEP_EV_SEQ_START) ? 1 : 0;
                const uint8_t end_t =
                    (type == YEP_EV_SEQ_START) ? (uint8_t)YEP_EV_SEQ_END : (uint8_t)YEP_EV_MAP_END;
                int empty = 0;
                if (d.i < d.count && YT_KIND(d.words[d.i]) == YTP_EVENT &&
                    (uint8_t)(d.words[d.i] & 0xFu) == end_t) {
                    if (!jtd_consume_end(&d, end_t)) {
                        goto decline;
                    }
                    empty = 1;
                }
                if (!jtd_coll_open(&d, coll_kind, empty)) {
                    goto decline;
                }
            } else {
                if (d.depth == 0) {
                    goto decline;
                }
                ytd_frame* fr = &d.st[d.depth - 1];
                if ((type == YEP_EV_MAP_END) != (fr->kind == 0)) {
                    goto decline;
                }
                if (type == YEP_EV_MAP_END && fr->has_key) {
                    /* the unpaired key takes the materializer's null node:
                     * a STR-tagged empty scalar (`""`) */
                    const yep_view empty_v = {NULL, 0};
                    if (!jtd_value_scalar(&d, &empty_v, 0)) {
                        goto decline;
                    }
                }
                if (!ytd_byte(&d, fr->kind == 0 ? '}' : ']')) {
                    goto decline;
                }
                d.depth--;
            }
            break;
        }
        default:
            goto decline; /* YTP_FLOW and the rest: the tree tier */
        }
        if (d.oomed) {
            return 2;
        }
    }
    if (d.depth != 0 || !d.root_seen) {
        goto decline;
    }
    /* the run-end law: a collection root closes with a newline */
    if (d.last != '\n' && !ytd_byte(&d, '\n')) {
        return 2;
    }
    w->p = d.p;
    w->len = d.len;
    w->cap = (size_t)(d.end - d.p + 1);
    w->last = d.last;
    w->col = d.col;
    w->reserve = 0;
    return 1;
decline:
    if (d.oomed) {
        return 2;
    }
    return 0;
}
