/* doc.h — the internal document shape (TODO.impl/11/13).
 *
 * Private: parse.c builds it, the emitter reads it. The public header
 * only ever sees the opaque handle. */
#ifndef YEP_DOC_H
#define YEP_DOC_H

#include <stddef.h>

#include "common/mutex.h"
#include "dom/dom.h"
#include "memory/allocator.h"

#include <yeptris/error.h>
#include <yeptris/resolve.h> /* YeptrisSchema */

typedef struct yeptris_document {
    yep_dom* dom;
    const yep_allocator* sys;
    int schema;                /* the parse's schema (YEPTRIS_SCHEMA_*): document
                                * property — host policies (Psych float quirks) are
                                * conditioned on it (TODO.restructure/32) */
    unsigned char* transcoded; /* owned when non-NULL */
    size_t transcoded_len;
    const char* input;      /* borrowed input (lifetime documentation) */
    void* finish_pool;      /* engine finish pool: resolved tags, folded and
                               escaped scalars outlive the engine through the
                               document */
    void* lazy_tape;        /* #342 slice 2: the parsed tape when the tree is
                             * deferred (gate-clean strict JSON; #378: the YAML
                             * record tape). dom==NULL until the first tree
                             * access materializes; freed with the document.
                             * void* to avoid a header cycle — parse.c casts
                             * per lazy_kind */
    int lazy_kind;          /* 0 = none/json (yeptris_json_tape), 1 = yaml
                             * (yep_ytape) — every constructor must set it
                             * (the field-by-field ctor trap) */
    yep_lazy_mutex lazy_mu; /* materialization lock: the first tree
                             * access builds; concurrent first accesses
                             * wait (read-only sharing stays lock-free
                             * once dom is set — every constructor must
                             * yep_lazy_mutex_init it, the ctor trap).
                             * Lazy init (#2016): the parse+free lane
                             * never touches the pthread mutex inside */
    int lazy_input_ascii;   /* #1490: the parse's column fact for the
                             * lazy tape, handed to the dom at
                             * materialization (parse.c's encoding gate).
                             * Every constructor must set it (0 =
                             * conservative, like the ctor trap above). */
} yeptris_document;

/* Node handle: a (document, node-id) pair so nodes stay usable even if
 * the node pool grows (ids are stable; pointers are not). Defined here
 * (not parse.c) since the query layer and the builder share it. */
/* #342 slice 2: the lazy-tree choke point. Returns the document's dom,
 * materializing it from lazy_tape on first access (NULL when materialization
 * fails — callers treat it as an empty/unusable tree). Every consumer that
 * reads ->dom on a parse-produced document routes through here; the builder
 * and CBOR decode paths set dom eagerly and are unaffected. parse.c owns it. */
typedef struct yeptris_node {
    yeptris_document* doc;
    uint32_t id;
} yeptris_node;

#ifdef __cplusplus
extern "C" {
#endif

yep_dom* yep_doc_dom(yeptris_document* doc);
yeptris_node* yep_handle_new(yeptris_document* doc, uint32_t id);

/* The lazy JSON tape's per-record escape bits (#1935 remainder 2,
 * parse.c): the bitset yeptris_parse_json appends after the tape
 * struct that yep_json_tape_route owns — valid only for that tape (a
 * tape from any other constructor has none, and yep_emit_json_tape
 * declines to the tree walk on a NULL bitset). */
const uint8_t* yep_lazy_esc_bits(const yeptris_json_tape* t);

/* Releases everything the document owns (dom, lazy tape, finish pool,
 * the transcoded copy) but keeps the handle and its mutex — the query
 * patch face's atomic swap-in (query/patch.c frees the caller's old
 * contents, then adopts the scratch document's fields). The document
 * holds no root afterwards. */
void yep_doc_release_contents(yeptris_document* doc);

/* parse.c's sink-entry seam (#902): the DOM route's exact front-end and
 * engine run into a caller sink — no DOM, no tape. Statuses are the
 * parse route's (OK, or PARSE / DEPTH / ENCODING / MEMORY; the sink's
 * own failure rides MEMORY like the DOM builder's). on_input (may be
 * NULL) receives the run's input view — the DOM route's input_base law
 * (the transcoded copy, or the caller's bytes) and its post-BOM length
 * — immediately before the engine runs, because the events' borrowed
 * views subtract from it. The bytes live only for the run. */
typedef void (*yep_input_fn)(void* ctx, const char* base, size_t len);
YeptrisStatus yep_parse_events(const char* buf, size_t len, YeptrisSchema schema,
                               const yep_sink* sink, yep_input_fn on_input, void* on_ctx);

#ifdef __cplusplus
}
#endif

/* The typing SSOT's one switch (parse.c owns it; the stream iterator
 * and any future bytes->document route select through it too). */
struct yep_resolver; /* resolve/resolver.h's fwd — doc.h stays leaf */
const struct yep_resolver* resolver_for_schema(YeptrisSchema schema);

#endif /* YEP_DOC_H */
