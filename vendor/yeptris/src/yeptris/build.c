/* build.c — the public from-scratch construction API (TODO.impl/11
 * phase 3). Thin: argument checking + handle wrapping over the dom
 * mutation primitives. The emitter and every query API work on
 * synthesized documents unchanged — same nodes, same invariants. */

#include <stdio.h>
#include <string.h>

#include <yeptris.h>

#include "common/error.h"
#include "common/simd_text.h"
#include "doc.h"
#include "dom/dom.h"
#include "encoding/encoding.h"
#include "memory/allocator.h"
#include "resolve/resolver.h"
#include "scan/scan.h"

static yeptris_document* doc_of(YeptrisDocument handle) {
    return (yeptris_document*)handle;
}

static yeptris_node* node_of(YeptrisNode handle) {
    return (yeptris_node*)handle;
}

/* #1952 materialize-on-edit: a document parsed through the lazy record
 * tape (YAML) or the strict-JSON tape carries no tree until first tree
 * access; every mutation entry point materializes it here, so editing a
 * parsed document works exactly like editing a built one. NULL when the
 * document is NULL or materialization failed. */
static yep_dom* edit_dom(yeptris_document* doc) {
    return doc == NULL ? NULL : yep_doc_dom(doc);
}

/* ---- the encoding gate (issue #1882) ------------------------------------
 *
 * The builder is the system boundary: the bytes handed to it are host
 * input, and until now they went straight into a document that yeptris
 * itself refused to read back — an overlong form, a lone continuation
 * byte, a truncated sequence, a surrogate, a code point above U+10FFFF
 * or a raw FE/FF serialized RAW (plain, or inside the quotes), and the
 * re-parse died at status 4. YAML 1.2.2 §5.1 requires a processor to
 * "only produce characters in this printable subset", with "characters
 * outside this set presented using escape sequences" — and §5.2 defines
 * every character as a code point written as one or more bytes of the
 * stream's encoding. A byte sequence that spells no code point is not a
 * character at all: there is nothing to print and nothing to escape, so
 * the only answer is to refuse it here, where the caller still has it.
 *
 * ONE validator: yep_utf8_validate is the parser front-end's own check
 * (parse.c's gate, the tape walk's span face, the CBOR decoder's text
 * strings) — the same rule applied at the other boundary. Well-formedness
 * ALONE: the charset half (c-printable) is the emitter's business, and a
 * well-formed but non-printable code point is legal input that rides out
 * as an escape (#1877 — DEL and the C1 controls are why this must not
 * call yep_printable_validate).
 *
 * The reason lands on the error channel with the offending byte offset,
 * the same shape the parse route writes for the same bytes.
 *
 * Content only: scalar values and mapping keys, the bytes the emitter must
 * spell back inside the document. A TAG is not content — the emitter writes
 * it in the verbatim form and percent-escapes what is not a URI byte
 * (`!<a%FFb>`), so an ill-formed tag round-trips and is left alone (the
 * bulk builder's TAG slice rides that path, and pinning its acceptance is
 * part of the matrix). Props with no quoting syntax — an ANCHOR name — are
 * not content either: they have their own gate, the name gate below.
 *
 * The gate's ASCII fast path is not a second validator: a span with no high
 * byte is well-formed by construction (every byte below 0x80 is a one-byte
 * sequence), so it answers from a SWAR sweep and never calls the DFA. That
 * is the difference between in-band and out-of-band on the bulk builder's
 * million-slice shapes (json-users: 1,000,005 entries over a 3.9 MB blob,
 * all ASCII — 1M calls at ~6 ns each was +5% CPU on the whole lane, 8/8
 * pairs). The verdict for any span that DOES carry a high byte stays
 * yep_utf8_validate's, unchanged. Same gate shape as the validator's own
 * START-state ASCII run and scan/'s fact sweeps. */
static inline int build_span_ascii(const unsigned char* p, size_t len) {
    size_t k = 0;
    while (k + 8 <= len) {
        uint64_t w;
        memcpy(&w, p + k, 8);
        if ((w & 0x8080808080808080ull) != 0) {
            return 0;
        }
        k += 8;
    }
    for (; k < len; k++) {
        if ((p[k] & 0x80u) != 0) {
            return 0;
        }
    }
    return 1;
}

static int build_utf8_ok(const unsigned char* p, size_t len, size_t base) {
    if (build_span_ascii(p, len)) {
        return 1;
    }
    size_t at = 0;
    if (yep_utf8_validate(p, len, &at)) {
        return 1;
    }
    yep_error_set(yep_error_tls(), YEP_ERR_ENCODING, 0, 0, base + at,
                  "ill-formed UTF-8 at byte %zu in a value handed to the builder", base + at);
    return 0;
}

/* ---- the NAME gate (issue #1888) -----------------------------------------
 *
 * An anchor or alias name is the one span the emitter spells with NO
 * quoting syntax and NO escape: "&name" / "*name" go out raw (YAML 1.2.2
 * §6.9.2 [101] c-ns-anchor-property ::= '&' ns-anchor-name; §7.1 [104]
 * c-ns-alias-node ::= '*' ns-anchor-name). Until now the builder stored any
 * bytes here, and three classes of them built a document yeptris itself
 * could not read back:
 *
 *   - bytes that spell no character, or a code point outside c-printable
 *     [1] (a raw C0 control, DEL, a C1 control, U+FFFE/U+FFFF): the
 *     re-parse died at the encoding status. Unlike a scalar value (#1882)
 *     there is no style to escape those into — §5.7: an escape sequence
 *     exists in double-quoted scalars only — so the encoding half of this
 *     gate is the INPUT charset, yep_printable_validate: the parser
 *     front-end's own validator — the family yep_utf8_validate belongs to,
 *     with the charset face on. Not a second validator and not a second
 *     table; it is the rule the parse of the document would have enforced;
 *   - a byte the name scan stops at — a blank, a break, a flow indicator
 *     (§5.3 [23]: ',' '[' ']' '{' '}'), a '#': ns-anchor-char [102] ::=
 *     ns-char - c-flow-indicator, with ns-char [34] ::= nb-char - s-white
 *     and nb-char [27] ::= c-printable - b-char - c-byte-order-mark. Such a
 *     name built a document that failed to re-parse;
 *   - and a BLANK inside the name did not even fail: "&a b" reads back as
 *     the anchor "a" with "b" as the content — a name that silently
 *     changed the tree.
 *
 * ONE charset with the scanner. Two predicates own the truth and nothing
 * here re-declares a byte: yep_ascii_printable / yep_cp_printable (encoding/'s
 * halves of c-printable [1]) and yep_scan_prop_char (scan/'s ns-anchor-char
 * byte), with the multibyte breaks ending a name too. A name the builder
 * accepts is a name the parser reads WHOLE.
 *
 * The short ASCII name — "x12", the shape every real document uses — never
 * reaches those walks: one pass vouches for its bytes (printable ASCII, a
 * one-byte code point, AND an ns-anchor-char) and the name is accepted on
 * the spot. That is not a second charset and it cannot drift: a name the
 * pass accepts is, byte for byte, one both whole-span calls accept (no
 * multibyte break can begin under 0x80); any other name — a high byte, or a
 * byte one of the two predicates declines — is decided AND reported by the
 * exact whole-span route, unchanged. The pass only drops two call-bearing
 * walks from a path the dump face takes once per anchor — and that is the
 * whole cost of the gate: +7 ns per ASCII name over the ungated call (+19 ns
 * for a multibyte name, which takes the exact route), against +13 ns for
 * the two whole-span calls alone (r437's anchor micro-lane: 20,000 anchored
 * entries with an alias each, interleaved; the anchor-heavy corpus lane —
 * parse and emit, which never reach this gate — is unchanged at 0.99x).
 *
 * An empty name is not in either class, and the two entry points differ on
 * it: yeptris_node_set_anchor(n, "", 0) is the no-anchor state (nothing is
 * written and the node reads back with no anchor — it clears the property)
 * and stays accepted; yeptris_node_new_alias needs its name, because "*"
 * alone is not a node ([104]; [103] ns-anchor-name ::= ns-anchor-char +).
 *
 * The reason lands on the error channel with the offending byte, the same
 * shape the parse route writes for the same document: the encoding code for
 * the first class, the parser's "unexpected" code for the second. */

/* The two reasons, each with the offending byte. */
static void name_not_spellable(const unsigned char* p, size_t len, size_t at, const char* what) {
    /* the reject route alone pays the second call: it names the class */
    const char* why =
        yep_utf8_validate(p, len, NULL) ? "a code point outside c-printable" : "ill-formed UTF-8";
    yep_error_set(yep_error_tls(), YEP_ERR_ENCODING, 0, 0, at,
                  "%s at byte %zu in an %s name handed to the builder: a name has no escape "
                  "syntax",
                  why, at, what);
}

static void name_ends_early(const unsigned char* p, size_t at, const char* what) {
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, at,
                  "an %s name handed to the builder ends at byte %zu (0x%02X): an anchor name "
                  "carries no blank, break, flow indicator, ',' or '#'",
                  what, at, (unsigned)p[at]);
}

/* One byte the fast pass can vouch for: printable ASCII and an
 * ns-anchor-char — both predicates are the owners' own, neither is restated. */
static inline int build_name_byte_ok(unsigned char c) {
    return c < 0x80u && yep_ascii_printable(c) && yep_scan_prop_char(c);
}

/* Returns 1 when [p, p+len) is a name the parser reads whole. */
static int build_name_ok(const unsigned char* p, size_t len, const char* what) {
    size_t i = 0;
    while (i < len && build_name_byte_ok(p[i])) {
        i++;
    }
    if (i == len) {
        return 1; /* every byte vouched for: the whole-span route would agree */
    }
    /* the exact route: a high byte, or a byte one of them declines */
    size_t at = 0;
    if (!yep_printable_validate(p, len, &at)) {
        name_not_spellable(p, len, at, what);
        return 0;
    }
    const size_t end = yep_scan_prop_end((const char*)p, len, 0);
    if (end != len) {
        name_ends_early(p, end, what);
        return 0;
    }
    return 1;
}

YEPTRIS_API YeptrisDocument yeptris_document_new(void) {
    const yep_allocator* sys = yep_system_allocator();
    yep_dom* dom = yep_dom_create(sys);
    if (dom == NULL) {
        return NULL;
    }
    yeptris_document* doc = yep_alloc(sys, sizeof(yeptris_document));
    if (doc == NULL) {
        yep_dom_destroy(dom);
        return NULL;
    }
    yep_lazy_mutex_init(&doc->lazy_mu);
    memset(doc, 0, sizeof(*doc));
    doc->dom = dom;
    doc->sys = sys;
    return (YeptrisDocument)doc;
}

/* An empty document whose plain scalars type through the given
 * schema's resolver (yeptris_document_new rides the core-12 default).
 * The CBOR/dump faces create compat-11 documents so a host String the
 * tree builder kept plain ("1e0" — Psych's dot-required float law)
 * stays a text string instead of resolving as a float (#293's shape). */
YEPTRIS_API YeptrisDocument yeptris_document_new_schema(YeptrisSchema schema) {
    YeptrisDocument doc = yeptris_document_new();
    if (doc != NULL) {
        yeptris_document* d = (yeptris_document*)doc;
        d->dom->resolver =
            schema == YEPTRIS_SCHEMA_11_COMPAT ? yep_resolver_compat11() : yep_resolver_core12();
    }
    return doc;
}

YEPTRIS_API int yeptris_document_set_root(YeptrisDocument handle, YeptrisNode root) {
    yeptris_document* doc = doc_of(handle);
    yeptris_node* n = node_of(root);
    if (doc == NULL || n == NULL || n->doc != doc) {
        return YEPTRIS_ERROR_PARSE;
    }
    yep_dom* dom = edit_dom(doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    int rc = yep_mut_add_root(dom, n->id);
    return rc == 0 ? YEPTRIS_OK
                   : (rc == -1 ? YEPTRIS_ERROR_MEMORY
                               : (rc == -3 ? YEPTRIS_ERROR_DEPTH : YEPTRIS_ERROR_ARG));
}

YEPTRIS_API YeptrisNode yeptris_node_new_mapping(YeptrisDocument handle) {
    yeptris_document* doc = doc_of(handle);
    yep_dom* dom = edit_dom(doc);
    if (dom == NULL) {
        return NULL;
    }
    uint32_t id = yep_mut_map(dom, 0);
    return id == UINT32_MAX ? NULL : (YeptrisNode)yep_handle_new(doc, id);
}

YEPTRIS_API YeptrisNode yeptris_node_new_sequence(YeptrisDocument handle) {
    yeptris_document* doc = doc_of(handle);
    yep_dom* dom = edit_dom(doc);
    if (dom == NULL) {
        return NULL;
    }
    uint32_t id = yep_mut_seq(dom, 0);
    return id == UINT32_MAX ? NULL : (YeptrisNode)yep_handle_new(doc, id);
}

/* Memory: the value is copied into the document (nothing is borrowed
 * from the caller). Plain style types the copy through the resolver,
 * quoted styles force string — identical to parse-time typing.
 *
 * Returns NULL when the handle is NULL, the style is out of range, or
 * (#1882) the value is not well-formed UTF-8 — whatever style was
 * requested, because no style can spell bytes that are not characters.
 * The error channel carries the offending byte. */
YEPTRIS_API YeptrisNode yeptris_node_new_scalar(YeptrisDocument handle, const char* value,
                                                size_t len, YeptrisScalarStyle style) {
    yeptris_document* doc = doc_of(handle);
    if (doc == NULL || (value == NULL && len > 0)) {
        return NULL;
    }
    /* the encoding gate runs BEFORE the style check: an ill-formed value
     * is refused whatever style was asked for (the check is one pass over
     * the caller's span, ahead of the copy — a rejected value is never
     * copied) */
    if (!build_utf8_ok((const unsigned char*)value, len, 0)) {
        return NULL;
    }
    if (style < YEPTRIS_STYLE_PLAIN || style > YEPTRIS_STYLE_FOLDED) {
        return NULL;
    }
    yep_dom* dom = edit_dom(doc);
    if (dom == NULL) {
        return NULL;
    }
    uint32_t id = yep_mut_scalar(dom, value, len, (uint8_t)style);
    return id == UINT32_MAX ? NULL : (YeptrisNode)yep_handle_new(doc, id);
}

static int mut_status(int rc) {
    switch (rc) {
    case 0:
    case 1: /* map_set replaced — success for the caller */
        return YEPTRIS_OK;
    case -1:
        return YEPTRIS_ERROR_MEMORY;
    case -3:
        return YEPTRIS_ERROR_DEPTH;
    default: /* -2 duplicate key, -4 double-attach */
        return YEPTRIS_ERROR_PARSE;
    }
}

static int same_doc(YeptrisNode parent, YeptrisNode child) {
    yeptris_node* p = node_of(parent);
    yeptris_node* c = node_of(child);
    return p != NULL && c != NULL && p->doc != NULL && p->doc == c->doc;
}

YEPTRIS_API int yeptris_node_map_add(YeptrisNode handle, const char* key, size_t key_len,
                                     YeptrisNode value) {
    yeptris_node* m = node_of(handle);
    if (m == NULL || key == NULL || !same_doc(handle, value)) {
        return YEPTRIS_ERROR_ARG;
    }
    /* #1882: a key is content the emitter must spell back — refuse the
     * bytes the parser would refuse, before anything is linked */
    if (!build_utf8_ok((const unsigned char*)key, key_len, 0)) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(m->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return mut_status(yep_mut_map_add(dom, m->id, key, key_len, node_of(value)->id));
}

/* Replace-or-add (json-c semantics): an existing key keeps its
 * position and swaps the value; a new key appends. */
YEPTRIS_API int yeptris_node_map_set(YeptrisNode handle, const char* key, size_t key_len,
                                     YeptrisNode value) {
    yeptris_node* m = node_of(handle);
    if (m == NULL || key == NULL || !same_doc(handle, value)) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!build_utf8_ok((const unsigned char*)key, key_len, 0)) {
        return YEPTRIS_ERROR_ARG; /* #1882: the same gate as map_add */
    }
    yep_dom* dom = edit_dom(m->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return mut_status(yep_mut_map_set(dom, m->id, key, key_len, node_of(value)->id));
}

YEPTRIS_API int yeptris_node_seq_add(YeptrisNode handle, YeptrisNode value) {
    yeptris_node* s = node_of(handle);
    if (s == NULL || !same_doc(handle, value)) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(s->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return mut_status(yep_mut_seq_add(dom, s->id, node_of(value)->id));
}

YEPTRIS_API int yeptris_node_seq_set(YeptrisNode handle, size_t index, YeptrisNode value) {
    yeptris_node* s = node_of(handle);
    if (s == NULL || !same_doc(handle, value)) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(s->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return mut_status(yep_mut_seq_set(dom, s->id, (uint32_t)index, node_of(value)->id));
}

YEPTRIS_API int yeptris_node_seq_del(YeptrisNode handle, size_t index) {
    yeptris_node* s = node_of(handle);
    if (s == NULL || s->doc == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(s->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return yep_mut_seq_del(dom, s->id, (uint32_t)index) == 0 ? YEPTRIS_OK : YEPTRIS_ERROR_PARSE;
}

/* #1888: the name is gated BEFORE the copy — a rejected name returns
 * YEPTRIS_ERROR_ARG with the reason and the offending byte on
 * yeptris_last_error(), and the node's anchor is exactly as it was. */
YEPTRIS_API int yeptris_node_set_anchor(YeptrisNode handle, const char* name, size_t len) {
    yeptris_node* n = node_of(handle);
    /* the document's string table is 32-bit wide: a longer name could not
     * be stored whole (the length would narrow) */
    if (n == NULL || name == NULL || len > UINT32_MAX) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!build_name_ok((const unsigned char*)name, len, "anchor")) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(n->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return yep_mut_set_anchor(dom, n->id, name, len) == 0 ? YEPTRIS_OK : YEPTRIS_ERROR_ARG;
}

YEPTRIS_API int yeptris_node_set_tag(YeptrisNode handle, const char* tag, size_t len) {
    yeptris_node* n = node_of(handle);
    if (n == NULL || n->doc == NULL || tag == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(n->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return yep_mut_set_tag(dom, n->id, tag, len) == 0 ? YEPTRIS_OK : YEPTRIS_ERROR_ARG;
}

/* #1888: the alias NAME is gated before the node exists — a rejected name
 * returns NULL with the reason on yeptris_last_error() and the document is
 * exactly as it was. An empty name is refused here (unlike the anchor's:
 * "*" alone is not a node). */
YEPTRIS_API YeptrisNode yeptris_node_new_alias(YeptrisDocument handle, YeptrisNode target,
                                               const char* name, size_t len) {
    yeptris_document* doc = doc_of(handle);
    yeptris_node* t = node_of(target);
    if (doc == NULL || t == NULL || t->doc != doc || name == NULL || len > UINT32_MAX) {
        return NULL;
    }
    if (len == 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "an alias name handed to the builder is empty: '*' alone is not a node "
                      "(YAML 1.2.2 [104] c-ns-alias-node ::= '*' ns-anchor-name)");
        return NULL;
    }
    if (!build_name_ok((const unsigned char*)name, len, "alias")) {
        return NULL;
    }
    yep_dom* dom = edit_dom(doc);
    if (dom == NULL) {
        return NULL;
    }
    uint32_t id = yep_mut_new_alias(dom, t->id, name, len);
    return id == UINT32_MAX ? NULL : (YeptrisNode)yep_handle_new(doc, id);
}

YEPTRIS_API int yeptris_node_map_add_node(YeptrisNode handle, YeptrisNode key, YeptrisNode value) {
    yeptris_node* m = node_of(handle);
    if (m == NULL || !same_doc(handle, key) || !same_doc(handle, value)) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(m->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return mut_status(yep_mut_map_add_node(dom, m->id, node_of(key)->id, node_of(value)->id));
}

YEPTRIS_API int yeptris_node_map_del(YeptrisNode handle, const char* key, size_t key_len) {
    yeptris_node* m = node_of(handle);
    if (m == NULL || m->doc == NULL || key == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(m->doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return yep_mut_map_del(dom, m->id, key, key_len) == 0 ? YEPTRIS_OK : YEPTRIS_ERROR_PARSE;
}

/* ---- bulk build --------------------------------------------------------
 *
 * One call, one tree: entries walk in document order (the same shape
 * as the event stream), pairing and linking ride the mutation
 * primitives unchanged — dup checks, depth caps, and per-link depth
 * fixups all come along for free (DRY with the public builder). */
YEPTRIS_API YeptrisStatus yeptris_document_build(YeptrisDocument handle,
                                                 const YeptrisBuildEntry* entries, size_t count,
                                                 const char* blob, size_t blob_len) {
    yeptris_document* doc = doc_of(handle);
    if (doc == NULL || (entries == NULL && count != 0) || (blob == NULL && blob_len != 0)) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(doc);
    if (dom == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    struct frame {
        uint32_t id;
        uint8_t is_map;
        uint8_t key_pending;
    };
    if (count > (SIZE_MAX / 2) / sizeof(struct frame)) {
        return YEPTRIS_ERROR_ARG;
    }
    struct frame* st = yep_alloc(dom->sys, (count + 1) * sizeof(*st));
    if (st == NULL) {
        return YEPTRIS_ERROR_MEMORY;
    }
    /* The blob-level fact of the encoding gate (#1882): a blob whose every
     * byte is gate-safe ASCII cannot hold an ill-formed slice — one kernel
     * pass answers for ALL of them, so the dump face's million-slice shapes
     * pay a predictable branch per entry instead of a sweep (json-users:
     * 1,000,005 entries over a 3.9 MB all-ASCII blob). A blob that does
     * carry a high byte keeps the per-slice gate, which is the precise
     * answer — this only short-circuits a case that cannot be wrong. */
    const int blob_clean = blob_len > 0 && yep_text_active()->gate_scan(blob, blob_len) == 0;
    int depth = 0;
    uint32_t root = UINT32_MAX;
    uint32_t root_closed = 0;
    uint32_t root_tagged = 0;          /* one trailing TAG on the closed root (#168) */
    uint32_t pending_key = UINT32_MAX; /* map frame's buffered key */
    uint32_t last_id = UINT32_MAX;     /* TAG applies here (#300) */
    YeptrisStatus rc = YEPTRIS_OK;
    for (size_t i = 0; i < count && rc == YEPTRIS_OK; i++) {
        const YeptrisBuildEntry* e = &entries[i];
        /* A closed SCALAR root admits exactly one trailing TAG —
         * psych's binary root is `--- !binary |-` (#168); everything
         * after (more ops, a second tag) still rejects */
        if (root_closed && !(e->op == YEPTRIS_BUILD_TAG && !root_tagged && last_id == root)) {
            rc = YEPTRIS_ERROR_PARSE; /* the document ended; more entries */
            break;
        }
        if (e->off > blob_len || e->len > blob_len - e->off) {
            rc = YEPTRIS_ERROR_PARSE; /* slice out of range */
            break;
        }
        uint32_t id = UINT32_MAX; /* set by every arm that reaches the place; MSVC wants the init */
        switch (e->op) {
        case YEPTRIS_BUILD_SCALAR: {
            /* #1882: the slice is content the emitter must spell back —
             * the encoding gate runs before the copy, so a rejected build
             * never places the node (and the root still links only on
             * success: the document is exactly as it was) */
            if (!blob_clean &&
                !build_utf8_ok((const unsigned char*)blob + e->off, e->len, e->off)) {
                rc = YEPTRIS_ERROR_ENCODING;
                break;
            }
            id = yep_mut_scalar(dom, blob + e->off, e->len, e->style);
            if (id == UINT32_MAX) {
                rc = YEPTRIS_ERROR_MEMORY;
                break;
            }
            break;
        }
        case YEPTRIS_BUILD_SEQ:
            id = yep_mut_seq(dom, 0);
            if (id == UINT32_MAX) {
                rc = YEPTRIS_ERROR_MEMORY;
                break;
            }
            break;
        case YEPTRIS_BUILD_MAP:
            id = yep_mut_map(dom, 0);
            if (id == UINT32_MAX) {
                rc = YEPTRIS_ERROR_MEMORY;
                break;
            }
            break;
        case YEPTRIS_BUILD_END:
            if (depth == 0) {
                rc = YEPTRIS_ERROR_PARSE; /* END with nothing open */
                break;
            }
            depth--;
            if (depth == 0) {
                root_closed = 1; /* the root just completed */
            }
            if (st[depth].is_map && st[depth].key_pending) {
                st[depth].key_pending = 0; /* a closed container was the value */
            }
            continue;
        case YEPTRIS_BUILD_TAG:
            /* #300: apply an explicit tag to the last-placed node —
             * the bulk ABI otherwise cannot express tags. Placed
             * immediately after the entry it tags. */
            if (last_id == UINT32_MAX) {
                rc = YEPTRIS_ERROR_PARSE; /* TAG with nothing placed */
                break;
            }
            if (yep_mut_set_tag(dom, last_id, blob + e->off, e->len) != 0) {
                rc = YEPTRIS_ERROR_MEMORY;
                break;
            }
            root_tagged = root_closed;
            continue;
        default:
            rc = YEPTRIS_ERROR_PARSE; /* unknown op */
            break;
        }
        if (rc != YEPTRIS_OK) {
            break;
        }
        last_id = id; /* TAG entries target this (#300) */
        /* place the fresh node */
        if (depth == 0) {
            if (root != UINT32_MAX) {
                rc = YEPTRIS_ERROR_PARSE; /* two roots */
                break;
            }
            root = id; /* a single scalar root needs no END */
            root_closed = (e->op != YEPTRIS_BUILD_SEQ && e->op != YEPTRIS_BUILD_MAP) ? 1 : 0;
            if (!root_closed) {
                st[depth].id = id;
                st[depth].is_map = (e->op == YEPTRIS_BUILD_MAP);
                st[depth].key_pending = 0;
                depth = 1;
            }
            continue;
        }
        struct frame* top = &st[depth - 1];
        if (top->is_map) {
            if (!top->key_pending) {
                top->key_pending = 1;
                pending_key = id;
                continue;
            }
            /* the check-free pairing twin: document-order entries
             * from a host mapping cannot duplicate, and map_add's
             * linear dup scan is O(n^2) on wide maps */
            int mrc = yep_mut_map_append(dom, top->id, pending_key, id);
            if (mrc == 0) {
                top->key_pending = 0;
                pending_key = UINT32_MAX;
            } else {
                rc = (mrc == -3) ? YEPTRIS_ERROR_DEPTH
                                 : (mrc == -1 ? YEPTRIS_ERROR_ARG : YEPTRIS_ERROR_MEMORY);
            }
        } else {
            int src_ = yep_mut_seq_add(dom, top->id, id);
            if (src_ != 0) {
                rc = (src_ == -3) ? YEPTRIS_ERROR_DEPTH
                                  : (src_ == -1 ? YEPTRIS_ERROR_ARG : YEPTRIS_ERROR_MEMORY);
            }
        }
        if (rc == YEPTRIS_OK && (e->op == YEPTRIS_BUILD_SEQ || e->op == YEPTRIS_BUILD_MAP)) {
            if ((size_t)depth >= (size_t)YEP_DOM_MAX_DEPTH) {
                rc = YEPTRIS_ERROR_DEPTH;
                break;
            }
            st[depth].id = id;
            st[depth].is_map = (e->op == YEPTRIS_BUILD_MAP);
            st[depth].key_pending = 0;
            depth++;
        }
    }
    if (rc == YEPTRIS_OK) {
        if (depth > 1 || (depth == 1)) {
            rc = YEPTRIS_ERROR_PARSE; /* an unclosed container */
        } else if (root == UINT32_MAX) {
            rc = YEPTRIS_ERROR_PARSE; /* no root */
        } else if (pending_key != UINT32_MAX) {
            rc = YEPTRIS_ERROR_PARSE; /* a key without its value */
        } else {
            int arc = yep_mut_add_root(dom, root);
            if (arc == 0) {
                rc = YEPTRIS_OK;
            } else if (arc == -4) {
                rc = YEPTRIS_ERROR_PARSE;
            } else if (arc == -3) {
                rc = YEPTRIS_ERROR_DEPTH;
            } else if (arc == -1) {
                rc = YEPTRIS_ERROR_MEMORY;
            } else {
                rc = YEPTRIS_ERROR_ARG;
            }
        }
    }
    yep_free(dom->sys, st);
    return rc;
}

/* ---- #1952: in-place editing (materialize-on-edit) ------------------
 *
 * The construction primitives above already mutate a document's tree;
 * these four entries complete the editing matrix for a PARSED document
 * (whose tree may still sit on the lazy record tape — edit_dom
 * materializes it first, so the document behaves exactly like a built
 * one) and for a built one alike. Ownership is unchanged: every value
 * is copied into the document arena and nothing is ever individually
 * freed (yeptris_document_free reclaims it all). */

/* Replace a scalar node's content and style in place. The node keeps
 * its id and position, so anchors and aliases pointing at it stay
 * valid and follow the new value. Memory: the value is copied (the
 * document owns it; the old bytes stay in the arena). The value gate
 * is yeptris_node_new_scalar's (#1882): ill-formed UTF-8 is refused in
 * every style, with the reason and the byte on yeptris_last_error();
 * the node is untouched then. Plain style types the copy through the
 * document's schema resolver; quoted/block styles force string.
 * Returns YEPTRIS_OK; YEPTRIS_ERROR_ARG for a NULL handle, a non-scalar
 * node (collection or alias), an out-of-range style or ill-formed bytes;
 * YEPTRIS_ERROR_MEMORY when the arena write failed (node untouched). */
YEPTRIS_API int yeptris_node_set_scalar(YeptrisNode handle, const char* value, size_t len,
                                        YeptrisScalarStyle style) {
    yeptris_node* n = node_of(handle);
    if (n == NULL || n->doc == NULL || (value == NULL && len > 0) || len > UINT32_MAX) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!build_utf8_ok((const unsigned char*)value, len, 0)) {
        return YEPTRIS_ERROR_ARG;
    }
    if (style < YEPTRIS_STYLE_PLAIN || style > YEPTRIS_STYLE_FOLDED) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(n->doc);
    const yep_dnode* dn = dom != NULL ? yep_dom_node(dom, n->id) : NULL;
    if (dn == NULL || dn->kind != YEP_DOM_SCALAR) {
        return YEPTRIS_ERROR_ARG; /* collections and aliases are not scalars */
    }
    int rc = yep_mut_set_scalar(dom, n->id, value, len, (uint8_t)style);
    if (rc == 0) {
        return YEPTRIS_OK;
    }
    /* the prechecks above removed every argument error: the remaining
     * refusal is the arena write (the node is untouched) */
    return YEPTRIS_ERROR_MEMORY;
}

/* Insert `value` into sequence `seq` BEFORE entry `index` (RFC 6902's
 * array add): the entries at and after index shift one slot right;
 * index == count appends. Statuses as yeptris_node_seq_add: OK,
 * ERROR_ARG (NULL handle, wrong kind, index out of range, cross-document
 * value), ERROR_PARSE (a value already attached to a parent), ERROR_DEPTH
 * (the link would exceed the nesting cap), ERROR_MEMORY. */
YEPTRIS_API int yeptris_node_seq_insert(YeptrisNode handle, size_t index, YeptrisNode value) {
    yeptris_node* s = node_of(handle);
    if (s == NULL || s->doc == NULL || !same_doc(handle, value)) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(s->doc);
    const yep_dnode* sn = dom != NULL ? yep_dom_node(dom, s->id) : NULL;
    if (sn == NULL || sn->kind != YEP_DOM_SEQUENCE || index > (size_t)sn->count) {
        return YEPTRIS_ERROR_ARG;
    }
    return mut_status(yep_mut_seq_insert(dom, s->id, (uint32_t)index, node_of(value)->id));
}

/* Remove the entry at `index` from sequence `seq`. The removed node is
 * unlinked (its subtree is untouched and every handle stays valid until
 * yeptris_document_free — the deletion law). Returns YEPTRIS_OK; or
 * YEPTRIS_ERROR_ARG for a NULL handle, a non-sequence node or an
 * out-of-range index. (yeptris_node_seq_del is the earlier spelling:
 * same unlink, its out-of-range status is YEPTRIS_ERROR_PARSE.) */
YEPTRIS_API int yeptris_node_seq_remove(YeptrisNode handle, size_t index) {
    yeptris_node* s = node_of(handle);
    if (s == NULL || s->doc == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(s->doc);
    const yep_dnode* sn = dom != NULL ? yep_dom_node(dom, s->id) : NULL;
    if (sn == NULL || sn->kind != YEP_DOM_SEQUENCE || index >= (size_t)sn->count) {
        return YEPTRIS_ERROR_ARG;
    }
    return yep_mut_seq_del(dom, s->id, (uint32_t)index) == 0 ? YEPTRIS_OK : YEPTRIS_ERROR_ARG;
}

/* Detach `node` from its parent so it can be attached elsewhere (a
 * parsed or built node alike). A sequence entry unlinks alone; a
 * mapping member (key OR value) detaches its whole pair — a mapping's
 * children always alternate key/value, so a side can never leave alone.
 * A document root has no parent and is refused. Detached nodes are
 * simply unattached: map_add/map_set/seq_add/seq_insert/set_root accept
 * them again; they are never freed before yeptris_document_free.
 * Returns YEPTRIS_OK, or YEPTRIS_ERROR_ARG for a NULL handle, a root,
 * or a node that is not attached to any parent. */
YEPTRIS_API int yeptris_node_detach(YeptrisNode handle) {
    yeptris_node* n = node_of(handle);
    if (n == NULL || n->doc == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    yep_dom* dom = edit_dom(n->doc);
    if (dom == NULL || yep_dom_node(dom, n->id) == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    return yep_mut_detach(dom, n->id) == 0 ? YEPTRIS_OK : YEPTRIS_ERROR_ARG;
}
