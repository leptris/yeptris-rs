/* ytape_emit.h — the direct ytape emit routes (#2017).
 *
 * The #1815 cut-1 twin for YAML-parsed documents: the lazy document
 * carries the yep_ytape record stream (#378), not a tree, and the YAML
 * and JSON serializers are its first tree touch — every serialize_json
 * or serialize on a fresh parse paid dom_from_ytape (the materializer's
 * yep_dom_create, node pool, replay facts; 55-78% of the small YAML
 * generation lane) only to walk the nodes back out as bytes.
 *
 * The builder below turns the SAME records into a lightweight node
 * array under the writer's own read contract (a yep_dom header whose
 * nodes/docs/str fields the emit walks read; no pool, no handle table,
 * no map index, no comments pass, no anchor bindings — the writer
 * reads none of them). The writer's DOM walks then run over it
 * unchanged, so the bytes are the DOM route's by construction; any
 * record shape the builder does not own (a staged FLOW span, an
 * unclassified class, a truncated/broken tape) DECLINES — the caller
 * leaves the document untouched for the materializing route (route law:
 * byte-identical output, never a second byte stream). */
#ifndef YEP_YTAPE_EMIT_H
#define YEP_YTAPE_EMIT_H

#include <stdint.h>

#include "../doc.h"
#include "../dom/dom.h"
#include "../dom/ytape.h"
#include "writer.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Build modes: the YAML emit needs neither the resolver's tag verdicts
 * nor the JSON-clean fact (the writer reads tag_id and json_clean only
 * in the JSON/canonical arms); the JSON emit needs both to build the
 * exact node fields the DOM route's nodes carry. */
#define YEP_YTREE_YAML 0
#define YEP_YTREE_JSON 1

/* Stack-first scratch sizes (small documents build without an
 * allocation): the node buffer covers the serialbench small fixture
 * (47 tape words, 21 nodes), the docs buffer the common single-document
 * stream, the string region the arena copies a small quoted/escaped
 * document needs. Past these the builder allocates through the
 * document's allocator. */
#define YEP_YTREE_SBUF_NODES 128u
#define YEP_YTREE_SBUF_DOCS 8u
#define YEP_YTREE_SBUF_STR 256u

typedef struct yep_ytree {
    /* The writer's view: nodes/ncount/ncap, docs/dcount/dcap, str/
     * str_len/str_cap, input_base/input_len/input_ascii, resolver,
     * comments/ncomments, oom, and the builder's frame stacks (stack,
     * map_pending_key, pending_key_id, depth). The other yep_dom fields
     * are never read by the emit walks and stay uninitialized: this is
     * NOT a created DOM — never hand it to yep_dom_destroy or any dom
     * API beyond yep_dom_node. */
    yep_dom dom;
    yep_dnode nbuf[YEP_YTREE_SBUF_NODES];
    uint32_t dbuf[YEP_YTREE_SBUF_DOCS];
    char sbuf[YEP_YTREE_SBUF_STR];
    /* builder scratch */
    const uint64_t* w;
    uint32_t count;
    uint32_t i;
    const yep_allocator* sys;
    int mode;
    int sized; /* the tape-sized node growth ran (grow-once law) */
    unsigned char n_heap;
    unsigned char d_heap;
    unsigned char s_heap;
} yep_ytree;

/* Builds the lightweight tree from the tape. 1 = built (tr->dom holds
 * the writer's view; yep_ytree_free releases it), 0 = declined (the
 * document is untouched; tr holds nothing to free). */
int yep_ytree_build(yep_ytree* tr, const yep_ytape* t, const yeptris_document* doc, int mode);

/* Releases the builder's heap buffers (the stack buffers need nothing;
 * safe to call after any build verdict). */
void yep_ytree_free(yep_ytree* tr);

/* The direct YAML emit over the record stream (#2017 fast tier): writes
 * the default-configuration bytes straight from the records (no node
 * array at all) for the block shapes the serialbench fixtures are made
 * of — a plain key with a plain / flat single-quoted / clean double-
 * quoted scalar, a nested block collection, or an empty collection.
 * Returns 1 = wrote the document into w (w->p/w->len hold it; w->p may
 * have been realloc'd by a growth), 0 = declined (the caller takes the
 * tree builder tier, then the DOM), 2 = memory failure (w->oom). */
int yep_ytape_yaml_direct(yep_writer* w, const yep_ytape* t, const yeptris_document* doc);

/* The direct JSON emit over the record stream (#2017 fast tier): the
 * JSON walk's bytes straight from the records for the single-document
 * block shapes (see ytape_emit.c) — no node array. Returns 1 = wrote
 * (w->p/w->len), 0 = declined (the caller takes the tree builder tier,
 * then the DOM), 2 = memory failure (w->oom). */
int yep_ytape_json_direct(yep_writer* w, const yep_ytape* t, const yeptris_document* doc);

#ifdef __cplusplus
}
#endif

#endif /* YEP_YTAPE_EMIT_H */
