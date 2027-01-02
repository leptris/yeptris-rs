/* emit.c — public serialization API (TODO.impl/13).
 *
 * Two passes of the ONE writer: dry (exact size), wet (linear writes
 * into the caller's buffer — zero reallocations by construction). */

#include <limits.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "../../include/yeptris/docstream.h"
#include "../../include/yeptris/emit.h"
#include "../doc.h"
#include "../dom/ytape.h"
#include "../encoding/encoding.h"
#include "writer.h"
#include "ytape_emit.h"

/* Every field reads behind ITS OWN offsetof gate — never the whole
 * struct's sizeof. The #909/#903 append grew sizeof(*opts) to 24, and
 * a `size >= sizeof(*opts)` gate silently orphaned the ORIGINAL
 * fields for callers compiled against the 16-byte struct (the Ruby
 * binding): best_width fell back to 80 and canonical fell off. The
 * versioning contract is per field: declared-present or default. */
static int opts_canonical(const yeptris_emit_options* opts) {
    return opts != NULL &&
           opts->size >= (uint32_t)(offsetof(yeptris_emit_options, canonical) + sizeof(int)) &&
           opts->canonical;
}

static int opts_indent(const yeptris_emit_options* opts) {
    /* size-versioned (#903); out of range rides the default (libyaml
     * clamps 2..9 the same way) */
    int ind = 2;
    if (opts != NULL &&
        opts->size >= (uint32_t)(offsetof(yeptris_emit_options, best_indent) + sizeof(int))) {
        ind = opts->best_indent;
    }
    if (ind < 2 || ind > 9) {
        ind = 2;
    }
    return ind;
}

static int opts_width(const yeptris_emit_options* opts) {
    /* libyaml's emitter-init clamp, spelled per the caller's declared
     * width (#1257): `best_width < 0` means NEVER fold — Psych's
     * `line_width: -1` unwrap, applied to the flow wrap and the block
     * fold alike; `0 <= best_width <= best_indent*2` snaps to 80
     * (libyaml's too-narrow clamp); absent or 0 rides the default 80. */
    if (opts != NULL &&
        opts->size >= (uint32_t)(offsetof(yeptris_emit_options, best_width) + sizeof(int)) &&
        opts->best_width < 0) {
        return INT_MAX;
    }
    int ind = opts_indent(opts);
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, best_width) + sizeof(int)) ||
        opts->best_width == 0) {
        return 80; /* libyaml best_width parity */
    }
    if (opts->best_width <= ind * 2) {
        return 80; /* the too-narrow clamp (libyaml: w <= best_indent*2) */
    }
    return opts->best_width;
}

static int opts_doc_marker(const yeptris_emit_options* opts) {
    /* size-versioned: callers compiled against the older struct keep
     * the implicit single-document behavior */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, explicit_doc_start) + sizeof(int))) {
        return 0;
    }
    return opts->explicit_doc_start != 0;
}

static int opts_block_fold(const yeptris_emit_options* opts) {
    /* size-versioned (#903, the #1257 flip): DEFAULT ON — block output
     * folds at best_width like Psych/libyaml, so a host flipping
     * engines never changes stored bytes by accident. An explicit
     * block_fold = 0 (a caller passing the full struct) still
     * unwraps, as does best_width < 0 (the width clamp). */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, block_fold) + sizeof(int))) {
        return 1;
    }
    return opts->block_fold != 0;
}

static int opts_prefer_single_quotes(const yeptris_emit_options* opts) {
    /* size-versioned (#203): OFF by default — the default routing keeps
     * its double-quoted spelling for a simple scalar; a caller passing
     * the appended field set asks for Psych's single-quoted form. */
    if (opts == NULL ||
        opts->size <
            (uint32_t)(offsetof(yeptris_emit_options, prefer_single_quotes) + sizeof(int))) {
        return 0;
    }
    return opts->prefer_single_quotes != 0;
}

static int opts_preserve_comments(const yeptris_emit_options* opts) {
    /* size-versioned (#1948): appended after encoding; OFF by default so
     * every older caller keeps today's bytes exactly. */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, preserve_comments) + sizeof(int))) {
        return 0;
    }
    return opts->preserve_comments != 0;
}

static int opts_explicit_doc_end(const yeptris_emit_options* opts) {
    /* size-versioned (#2032): the LAST appended field — a caller compiled
     * against the older struct keeps today's bytes exactly (no "..."). */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, explicit_doc_end) + sizeof(int))) {
        return 0;
    }
    return opts->explicit_doc_end != 0;
}

static int opts_yaml_version(const yeptris_emit_options* opts) {
    /* size-versioned: 0 = no directive; only 11 / 12 spell one */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, yaml_version) + sizeof(int))) {
        return 0;
    }
    return (opts->yaml_version == 11 || opts->yaml_version == 12) ? opts->yaml_version : 0;
}

static int opts_psych_yaml(const yeptris_emit_options* opts) {
    /* size-versioned: OFF by default — every older caller keeps the
     * engine's default scalar routing byte-for-byte */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, psych_yaml) + sizeof(int))) {
        return 0;
    }
    return opts->psych_yaml != 0;
}

static int opts_psych_line_width(const yeptris_emit_options* opts) {
    /* size-versioned: below -1 = line_width not given (the default
     * libyaml behavior: no folded style selection) */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, psych_line_width) + sizeof(int))) {
        return -2;
    }
    return opts->psych_line_width;
}

static yep_encoding opts_encoding(const yeptris_emit_options* opts) {
    /* size-versioned (#1951): the encoding field is the LAST appended
     * one — a caller compiled against the smaller struct keeps UTF-8,
     * and a value outside the enum rides the default with it. */
    if (opts == NULL ||
        opts->size < (uint32_t)(offsetof(yeptris_emit_options, encoding) + sizeof(int))) {
        return YEP_ENC_UTF8;
    }
    switch (opts->encoding) {
    case YEPTRIS_EMIT_ENCODING_UTF16LE:
        return YEP_ENC_UTF16LE;
    case YEPTRIS_EMIT_ENCODING_UTF16BE:
        return YEP_ENC_UTF16BE;
    default:
        return YEP_ENC_UTF8;
    }
}

/* The emitter's SCRATCH rides the document's allocator (#904 item 3):
 * sc_dec and the streaming window are emitter-internal (never leak
 * into caller hands), so the fail-injection harness — a counting
 * allocator passed at the document's build — now reaches them. The
 * CALLER-RETURNED output buffers stay system-malloc on purpose: their
 * release contract is free() (emit.h "malloc'd buffer, caller frees"),
 * and a failing allocator's pointer cannot be freed by the host. */
static const yep_allocator* emit_sys(const yeptris_document* doc) {
    return doc->sys != NULL ? doc->sys : yep_system_allocator();
}

/* The growing routes' FIRST estimate (#352 slice 2): the input length —
 * plus the margin a block re-emission adds. The default emission's own
 * growth over its input is the fold continuation (a break and the indent
 * where a space stood: a folded line gains `indent` bytes), so a document
 * lands a hair ABOVE its input or below it, never far past it. Without the
 * margin the hair-above case took the growth path for its last lines: the
 * doubling realloc copied the whole document into a fresh block, and the
 * shrink-to-fit then handed the allocator a block whose pages it discards
 * — the next route's writes re-faulted every page (13% of that lane's
 * thread CPU on macOS; the copy and its syscalls on glibc). The margin is
 * never touched below the output's end (a scratch pays nothing for it) and
 * the malloc route returns it as the allocation's slack: at most 1/64 of
 * the input plus 256 bytes. A document past the margin grows exactly as
 * before. */
static size_t emit_est_first(size_t input_len) {
    return input_len + input_len / 64u + 256u;
}

YEPTRIS_API size_t yeptris_serialize_into_ex(YeptrisDocument handle,
                                             const yeptris_emit_options* opts, char* buf,
                                             size_t cap) {
    if (handle == NULL) {
        return 0;
    }
    yep_emitter em;
    em.w.sc_dec = NULL;
    em.w.sc_i = 0;
    em.w.cap = 0;
    em.w.grow = 0;
    em.w.oom = 0;
    em.w.bounded = 0;
    em.doc = (const yeptris_document*)handle;
    if (yep_doc_dom((yeptris_document*)handle) == NULL) { /* #342 lazy */
        return 0;
    }
    em.w.p = NULL;
    em.w.last = 0;
    em.w.force_flow = 0;
    em.w.in_flow = 0;
    em.w.flow_item = 0;
    em.w.unserializable = 0;
    em.w.canonical = opts_canonical(opts);
    em.w.explicit_doc_start = opts_doc_marker(opts);
    em.w.json = 0;
    em.w.json_compact = 0;
    em.w.json_pretty = 0;
    em.w.pretty_depth = 0;
    em.w.best_width = opts_width(opts);
    em.w.indent = opts_indent(opts);
    em.w.block_fold = opts_block_fold(opts);
    em.w.prefer_single_quotes = opts_prefer_single_quotes(opts);
    em.w.preserve_comments = opts_preserve_comments(opts);
    em.w.explicit_doc_end = opts_explicit_doc_end(opts);
    em.w.yaml_version = opts_yaml_version(opts);
    em.w.psych_yaml = opts_psych_yaml(opts);
    em.w.psych_line_width = opts_psych_line_width(opts);
    em.w.col = 0;
    em.w.sv_input = handle ? ((const yeptris_document*)handle)->dom->input_base : NULL;
    em.w.sv_arena = handle ? ((const yeptris_document*)handle)->dom->str : NULL;
    em.w.doc_ascii = -1; /* #1490: derived once in yep_emit_run */
    em.w.scr_sys = NULL; /* the raw-realloc law (the caller-buffer route names its owner) */
    em.w.resolver = handle ? ((const yeptris_document*)handle)->dom->resolver : NULL;
    em.w.sink = NULL;
    em.w.watermark = 0;
    em.w.sink_aborted = 0;
    em.w.flushed = 0;
    memset(&em.canon_names, 0, sizeof(em.canon_names));
    if (em.w.canonical && !yep_nametab_init(&em.canon_names, emit_sys(em.doc))) {
        return 0;
    }
    yep_encoding enc = opts_encoding(opts);
    if (buf == NULL && enc == YEP_ENC_UTF8) {
        /* the size query: the dry pass counts, and with no wet pass to
         * feed there is no memo to record — no allocation at all (the
         * canonical name table, when the options asked for it, still
         * owns its own). A UTF-16 size query cannot count without the
         * code points, so it takes the staged pass below (#1951). */
        size_t need = yep_emit_run(&em, 1);
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return need;
    }
    /* ONE wet pass (#352 slice 2's law, brought to the caller buffer):
     * the dry exact-sizing pass cost as much as the write itself — the
     * walk is dispatch-bound, not byte-bound — and this route read about
     * half the malloc route everywhere (into-buffer 0.21-0.49x ryml). So
     * the bytes go once into a scratch the document's allocator owns
     * (#904 item 3: emitter-internal, never returned — the fail-injection
     * harness reaches it), and cross to the caller's buffer only when it
     * holds them. The contract holds by construction: a buffer too small
     * for the document is never touched, and the exact size falls out of
     * the same pass. Routes derive per scalar (no memo): the malloc
     * route's bytes, through the malloc route's engine. */
    size_t est = emit_est_first(em.doc->dom->input_len);
    if (est < 256) {
        est = 256;
    }
    char* scr = (char*)yep_alloc(emit_sys(em.doc), est);
    if (scr == NULL) {
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return 0;
    }
    em.w.p = scr;
    em.w.cap = est;
    em.w.grow = 1;
    em.w.scr_sys = emit_sys(em.doc);
    size_t wrote = yep_emit_run(&em, 0);
    em.w.grow = 0;
    scr = em.w.p; /* a growth moved the scratch — the local is stale */
    if (em.w.oom) {
        yep_free(emit_sys(em.doc), scr);
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return 0;
    }
    scr[wrote] = '\0';
    size_t ret = wrote;
    if (enc != YEP_ENC_UTF8) {
        /* #1951: the flush transcode. A UTF-16 document is 2x its ASCII
         * source, so it never expands in place: the staged UTF-8 crosses
         * into a document-owned block here (BOM first — libyaml's rule).
         * The block's slack carries the terminator. */
        unsigned char* enc_out = NULL;
        size_t enc_len = 0;
        if (yep_utf8_to_utf16(emit_sys(em.doc), enc == YEP_ENC_UTF16BE, (const unsigned char*)scr,
                              wrote, &enc_out, &enc_len) != 0) {
            yep_free(emit_sys(em.doc), scr);
            if (em.canon_names.sys != NULL) {
                yep_nametab_free(&em.canon_names);
            }
            return 0;
        }
        yep_free(emit_sys(em.doc), scr);
        scr = (char*)enc_out;
        ret = enc_len;
        scr[ret] = '\0';
    }
    if (buf != NULL && cap >= ret + 1) {
        memcpy(buf, scr, ret + 1); /* the document and its terminator */
    }
    yep_free(emit_sys(em.doc), scr);
    if (em.canon_names.sys != NULL) {
        yep_nametab_free(&em.canon_names);
    }
    return ret;
}

/* #1951: the trusted route's encoded flush. The one-pass, no-allocation
 * law above is the UTF-8 DEFAULT's — a UTF-16 document cannot expand in
 * place, so the encoded form stages through the caller-buffer route
 * (the exact size, then one fill) and hands the caller what fits: the
 * whole document with its terminator when it fits, a real byte prefix
 * when it does not, and the exact encoded size either way (the retry
 * with cap >= ret + 1 writes identical bytes). */
static size_t yep_serialize_into_trusted_enc(YeptrisDocument handle,
                                             const yeptris_emit_options* opts, char* buf,
                                             size_t cap) {
    size_t need = yeptris_serialize_into_ex(handle, opts, NULL, 0);
    if (need == 0) {
        return 0;
    }
    const yep_allocator* sys = emit_sys((const yeptris_document*)handle);
    unsigned char* staged = (unsigned char*)yep_alloc(sys, need + 1);
    if (staged == NULL) {
        return 0;
    }
    size_t got = yeptris_serialize_into_ex(handle, opts, (char*)staged, need + 1);
    if (got != need) { /* the walk is deterministic; a mismatch is a bug */
        yep_free(sys, staged);
        return 0;
    }
    size_t copy = need < cap ? need : cap - 1;
    if (copy > 0) {
        memcpy(buf, staged, copy);
    }
    if (need < cap) {
        buf[need] = '\0';
    }
    yep_free(sys, staged);
    return need;
}

YEPTRIS_API size_t yeptris_serialize_into_trusted(YeptrisDocument handle,
                                                  const yeptris_emit_options* opts, char* buf,
                                                  size_t cap) {
    if (handle == NULL || buf == NULL || cap == 0) {
        return 0;
    }
    if (opts_encoding(opts) != YEP_ENC_UTF8) {
        return yep_serialize_into_trusted_enc(handle, opts, buf, cap);
    }
    yep_emitter em;
    em.w.sc_dec = NULL;
    em.w.sc_i = 0;
    em.w.cap = 0;
    em.w.grow = 0;
    em.w.oom = 0;
    em.w.bounded = 0;
    em.doc = (const yeptris_document*)handle;
    if (yep_doc_dom((yeptris_document*)handle) == NULL) { /* #342 lazy */
        return 0;
    }
    em.w.p = buf;
    em.w.last = 0;
    em.w.force_flow = 0;
    em.w.in_flow = 0;
    em.w.flow_item = 0;
    em.w.unserializable = 0;
    em.w.canonical = opts_canonical(opts);
    em.w.explicit_doc_start = opts_doc_marker(opts);
    em.w.json = 0;
    em.w.json_compact = 0;
    em.w.json_pretty = 0;
    em.w.pretty_depth = 0;
    em.w.best_width = opts_width(opts);
    em.w.indent = opts_indent(opts);
    em.w.block_fold = opts_block_fold(opts);
    em.w.prefer_single_quotes = opts_prefer_single_quotes(opts);
    em.w.preserve_comments = opts_preserve_comments(opts);
    em.w.explicit_doc_end = opts_explicit_doc_end(opts);
    em.w.yaml_version = opts_yaml_version(opts);
    em.w.psych_yaml = opts_psych_yaml(opts);
    em.w.psych_line_width = opts_psych_line_width(opts);
    em.w.col = 0;
    em.w.sv_input = ((const yeptris_document*)handle)->dom->input_base;
    em.w.sv_arena = ((const yeptris_document*)handle)->dom->str;
    em.w.doc_ascii = -1; /* #1490: derived once in yep_emit_run */
    em.w.scr_sys = NULL; /* the raw-realloc law (the caller-buffer route names its owner) */
    em.w.resolver = ((const yeptris_document*)handle)->dom->resolver;
    em.w.sink = NULL;
    em.w.watermark = 0;
    em.w.sink_aborted = 0;
    em.w.flushed = 0;
    memset(&em.canon_names, 0, sizeof(em.canon_names));
    if (em.w.canonical && !yep_nametab_init(&em.canon_names, emit_sys(em.doc))) {
        return 0;
    }
    /* #352: ONE bounded wet pass — no memo, no dry run (the emit-split
     * table's 2p/1p column priced the dry pass at ~0.55x). Routes derive
     * on demand (the streaming route's bytes); an oversized write sets
     * oom and the pass keeps counting, so the exact size falls out of
     * the same walk and the retry writes identical bytes. */
    em.w.cap = cap;
    em.w.grow = 1;
    em.w.bounded = 1;
    size_t wrote = yep_emit_run(&em, 0);
    em.w.bounded = 0;
    int fit = !em.w.oom && !em.w.unserializable;
    size_t ret = fit ? wrote : em.w.len;
    if (em.canon_names.sys != NULL) {
        yep_nametab_free(&em.canon_names);
    }
    if (!fit) {
        return ret; /* ret >= cap: buf holds a partial document */
    }
    buf[wrote] = '\0';
    return ret; /* ret < cap: the document is complete */
}

YEPTRIS_API void yeptris_free(void* p) {
    free(p);
}

/* #2017: the ytape direct YAML route (the #1815 cut-1 twin for the YAML
 * generation lane). Two no-DOM tiers under the lazy lock:
 *   1. the direct record walk (yep_ytape_yaml_direct): the block shapes
 *      the serialbench fixtures are made of, written straight from the
 *      records with the writer's own byte/column laws — nothing built;
 *   2. the lightweight tree builder (yep_ytree_build) + the writer's
 *      DOM walk: every record shape the builder owns (quotes, anchors,
 *      aliases, multi-document, unicode, odd keys...), byte-identical
 *      to the DOM route by construction.
 * A declined shape, a non-default option set or an already-materialized
 * document declines (0) and leaves the materializing path below
 * untouched. Returns 1 when answered (*out is the result, NULL on
 * memory failure / unserializable). */
static int yep_yaml_ytape_route(yeptris_document* doc, const yeptris_emit_options* opts,
                                size_t* len, char** out) {
    *out = NULL;
    /* the route spells the writer's default configuration only: every
     * option the emitter reads must read as its default here, or the
     * bytes are not the DOM walk's */
    if (opts_canonical(opts) || opts_doc_marker(opts) || opts_width(opts) != 80 ||
        opts_indent(opts) != 2 || !opts_block_fold(opts) || opts_prefer_single_quotes(opts) ||
        opts_preserve_comments(opts) || opts_encoding(opts) != YEP_ENC_UTF8 ||
        opts_explicit_doc_end(opts) || opts_yaml_version(opts) || opts_psych_yaml(opts)) {
        return 0;
    }
    int answered = 0;
    yep_lazy_mutex_lock(&doc->lazy_mu);
    if (doc->dom == NULL && doc->lazy_tape != NULL && doc->lazy_kind == 1) {
        const yep_ytape* t = (const yep_ytape*)doc->lazy_tape;
        /* the malloc route's ONE growable wet pass (yeptris_serialize_ex's
         * own estimate); the two tiers share the buffer */
        size_t est = emit_est_first(t->input_len);
        if (est < 256) {
            est = 256;
        }
        char* buf = (char*)malloc(est);
        if (buf == NULL) {
            yep_lazy_mutex_unlock(&doc->lazy_mu);
            return 1; /* answered: memory failure (*out stays NULL) */
        }
        yeptris_document fdoc;
        memset(&fdoc, 0, sizeof(fdoc));
        fdoc.sys = doc->sys;
        yep_emitter em;
        em.w.sc_dec = NULL;
        em.w.sc_i = 0;
        em.w.cap = est;
        em.w.grow = 1;
        em.w.oom = 0;
        em.w.bounded = 0;
        em.doc = &fdoc;
        em.w.p = buf;
        em.w.len = 0;
        em.w.last = 0;
        em.w.force_flow = 0;
        em.w.in_flow = 0;
        em.w.flow_item = 0;
        em.w.unserializable = 0;
        em.w.canonical = 0;
        em.w.explicit_doc_start = 0;
        em.w.json = 0;
        em.w.json_compact = 0;
        em.w.json_pretty = 0;
        em.w.pretty_depth = 0;
        em.w.best_width = 80;
        em.w.indent = 2;
        em.w.block_fold = 1;
        em.w.prefer_single_quotes = 0;
        em.w.preserve_comments = 0;
        em.w.explicit_doc_end = 0;
        em.w.yaml_version = 0;
        em.w.psych_yaml = 0;
        em.w.psych_line_width = -2;
        em.w.col = 0;
        em.w.sv_input = t->input;
        em.w.sv_arena = NULL;
        em.w.doc_ascii = -1;
        em.w.scr_sys = NULL;
        em.w.resolver = NULL;
        em.w.sink = NULL;
        em.w.watermark = 0;
        em.w.sink_aborted = 0;
        em.w.flushed = 0;
        em.w.reserve = 0;
        em.w.dry = 0;
        memset(&em.canon_names, 0, sizeof(em.canon_names));
        int rc = yep_ytape_yaml_direct(&em.w, t, doc);
        buf = em.w.p; /* the walk may have grown (realloc'd) the buffer */
        est = em.w.cap;
        size_t wrote = 0;
        if (rc == 1) {
            wrote = em.w.len;
            answered = 1;
        } else if (rc == 2) {
            free(buf);
            yep_lazy_mutex_unlock(&doc->lazy_mu);
            return 1; /* memory failure */
        } else {
            yep_ytree tr;
            if (yep_ytree_build(&tr, t, doc, YEP_YTREE_YAML)) {
                fdoc.dom = &tr.dom;
                em.w.p = buf;
                em.w.cap = est;
                em.w.grow = 1;
                em.w.len = 0;
                em.w.last = 0;
                em.w.col = 0;
                em.w.reserve = 0;
                em.w.oom = 0;
                em.w.dry = 0;
                em.w.unserializable = 0;
                em.w.force_flow = 0;
                em.w.in_flow = 0;
                em.w.flow_item = 0;
                em.w.flushed = 0;
                em.w.sink_aborted = 0;
                em.w.sv_input = tr.dom.input_base;
                em.w.sv_arena = tr.dom.str;
                em.w.doc_ascii = -1; /* derived once in yep_emit_run */
                em.w.resolver = tr.dom.resolver;
                wrote = yep_emit_run(&em, 0);
                em.w.grow = 0;
                buf = em.w.p;
                yep_ytree_free(&tr);
                answered = 1;
            }
        }
        if (answered) {
            if (em.w.oom || em.w.unserializable) {
                free(buf);
                *out = NULL;
            } else {
                /* no shrink-to-fit: the estimate is input-derived
                 * (emit_est_first's fold margin) and the buffer is the
                 * caller's free() — the tight-realloc round-trip was
                 * ~50-80 ns of the small-doc lane for a few hundred
                 * bytes of slack (the DOM route keeps its own) */
                buf[wrote] = '\0';
                if (len != NULL) {
                    *len = wrote;
                }
                *out = buf;
            }
        } else {
            free(buf); /* declined: the tree route below owns its buffers */
        }
    }
    yep_lazy_mutex_unlock(&doc->lazy_mu);
    return answered;
}

YEPTRIS_API char* yeptris_serialize_ex(YeptrisDocument handle, const yeptris_emit_options* opts,
                                       size_t* len) {
    if (handle == NULL) {
        return NULL;
    }
    {
        /* #2017: an un-materialized YAML document serializes straight
         * from its record tape (the tree is never built); the route
         * declines (0) to the materializing path below */
        yeptris_document* doc0 = (yeptris_document*)handle;
        if (doc0->dom == NULL) {
            char* out = NULL;
            if (yep_yaml_ytape_route(doc0, opts, len, &out)) {
                return out;
            }
        }
    }
    yep_emitter em;
    em.w.sc_dec = NULL;
    em.w.sc_i = 0;
    em.w.cap = 0;
    em.w.grow = 0;
    em.w.oom = 0;
    em.w.bounded = 0;
    em.doc = (const yeptris_document*)handle;
    if (yep_doc_dom((yeptris_document*)handle) == NULL) { /* #342 lazy */
        return NULL;
    }
    em.w.p = NULL;
    em.w.last = 0;
    em.w.force_flow = 0;
    em.w.in_flow = 0;
    em.w.flow_item = 0;
    em.w.unserializable = 0;
    em.w.canonical = opts_canonical(opts);
    em.w.explicit_doc_start = opts_doc_marker(opts);
    em.w.json = 0;
    em.w.json_compact = 0;
    em.w.json_pretty = 0;
    em.w.pretty_depth = 0;
    em.w.best_width = opts_width(opts);
    em.w.indent = opts_indent(opts);
    em.w.block_fold = opts_block_fold(opts);
    em.w.prefer_single_quotes = opts_prefer_single_quotes(opts);
    em.w.preserve_comments = opts_preserve_comments(opts);
    em.w.explicit_doc_end = opts_explicit_doc_end(opts);
    em.w.yaml_version = opts_yaml_version(opts);
    em.w.psych_yaml = opts_psych_yaml(opts);
    em.w.psych_line_width = opts_psych_line_width(opts);
    em.w.col = 0;
    em.w.sv_input = handle ? ((const yeptris_document*)handle)->dom->input_base : NULL;
    em.w.sv_arena = handle ? ((const yeptris_document*)handle)->dom->str : NULL;
    em.w.doc_ascii = -1; /* #1490: derived once in yep_emit_run */
    em.w.scr_sys = NULL; /* the raw-realloc law (the caller-buffer route names its owner) */
    em.w.resolver = handle ? ((const yeptris_document*)handle)->dom->resolver : NULL;
    em.w.sink = NULL;
    em.w.watermark = 0;
    em.w.sink_aborted = 0;
    em.w.flushed = 0;
    memset(&em.canon_names, 0, sizeof(em.canon_names));
    if (em.w.canonical && !yep_nametab_init(&em.canon_names, emit_sys(em.doc))) {
        return NULL;
    }
    /* #352 slice 2: ONE wet pass into a growable buffer — the dry
     * exact-sizing pass measured 0.54-0.73x of this route on CI-fresh
     * runners (the emit-split table's 2p/1p column). The estimate starts
     * at the input size plus its fold margin (emit_est_first) and doubles
     * on demand; a final shrink-to-fit keeps the returned allocation
     * tight. No dry pass, so no decisions table. */
    /* raw malloc ON PURPOSE (#904 item 3): this buffer is RETURNED —
     * the release contract is the host's free() (emit.h), so it must
     * come from the system allocator, not the document's */
    size_t est = emit_est_first(em.doc->dom->input_len);
    if (est < 256) {
        est = 256;
    }
    char* out = (char*)malloc(est);
    if (out == NULL) {
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return NULL;
    }
    em.w.p = out;
    em.w.cap = est;
    em.w.grow = 1;
    size_t wrote = yep_emit_run(&em, 0);
    em.w.grow = 0;
    /* wr_grow reallocs through w->p — the local `out` is stale after
     * any growth; every post-run touch goes through the writer's
     * pointer (the first round's abort was exactly this aliasing) */
    out = em.w.p;
    if (em.w.oom || em.w.unserializable) {
        free(out);
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return NULL;
    }
    yep_encoding enc = opts_encoding(opts);
    if (enc != YEP_ENC_UTF8) {
        /* #1951: the flush transcode. The staged UTF-8 is the malloc'd
         * route's own buffer; the encoded replacement comes from the
         * SYSTEM allocator ON PURPOSE (#904 item 3) — this buffer is
         * RETURNED, so the host's free() must own it. The block's slack
         * (room = 2n + 8) carries the terminator. */
        unsigned char* enc_out = NULL;
        size_t enc_len = 0;
        if (yep_utf8_to_utf16(yep_system_allocator(), enc == YEP_ENC_UTF16BE,
                              (const unsigned char*)out, wrote, &enc_out, &enc_len) != 0) {
            free(out);
            if (em.canon_names.sys != NULL) {
                yep_nametab_free(&em.canon_names);
            }
            return NULL;
        }
        free(out);
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        enc_out[enc_len] = '\0';
        if (len != NULL) {
            *len = enc_len;
        }
        return (char*)enc_out;
    }
    if (em.w.cap - (wrote + 1) > em.w.cap / 8) {
        char* tight = (char*)realloc(out, wrote + 1);
        if (tight != NULL) {
            out = tight;
        }
    }
    if (em.canon_names.sys != NULL) {
        yep_nametab_free(&em.canon_names);
    }
    out[wrote] = '\0';
    if (len != NULL) {
        *len = wrote;
    }
    return out;
}

/* #739: the ONE-pass JSON route — one wet pass into a growable
 * buffer; the dry exact-sizing pass priced the compact lane ~2x
 * (the #352 slice-2 pattern). The estimate starts at the input size
 * (+64) and doubles on demand; shrink-to-fit at the end. Owns the
 * emitter's canon_names cleanup. `tape` selects the flat-tape walk
 * (#1815: an un-materialized lazy document — est_len is then the tape's
 * source length); NULL runs the dnode walk. */
static char* yep_json_run_growable(yep_emitter* em, size_t* len, size_t est_len,
                                   const yeptris_json_tape* tape, const uint8_t* esc_bits,
                                   int* declined) {
    *declined = 0;
    /* raw malloc ON PURPOSE (#904 item 3): the buffer is RETURNED —
     * the host's free() owns it (emit.h), system allocator only */
    size_t est = est_len + 64;
    if (est < 256) {
        est = 256;
    }
    char* out = (char*)malloc(est);
    if (out == NULL) {
        if (em->canon_names.sys != NULL) {
            yep_nametab_free(&em->canon_names);
        }
        return NULL;
    }
    em->w.p = out;
    em->w.cap = est;
    em->w.grow = 1;
    size_t wrote;
    if (tape != NULL) {
        wrote = yep_emit_json_tape(em, tape, esc_bits, declined);
        em->w.grow = 0;
        if (*declined) {
            /* not this route's tape shape: the bytes so far are this
             * route's own buffer — drop it; the caller materializes */
            free(em->w.p);
            em->w.p = NULL;
            em->w.len = 0;
            return NULL;
        }
    } else {
        wrote = yep_emit_run(em, 0);
        em->w.grow = 0;
    }
    /* wr_grow reallocs through w->p — the local is stale */
    out = em->w.p;
    if (em->w.oom || em->w.unserializable) {
        free(out);
        if (em->canon_names.sys != NULL) {
            yep_nametab_free(&em->canon_names);
        }
        return NULL;
    }
    {
        /* Small documents keep the initial block's slack: a ~160-byte
         * output sits in the 256-byte estimate block, and the shrink
         * realloc costs more than the slack it returns (the same trade
         * the YAML route's emit_est_first comment records — the malloc
         * route returns the estimate slack as the allocation's slack).
         * Only a small block that is MOSTLY slack shrinks; larger outputs
         * keep the 1/8 rule (the large lane measured 0.8x without it). */
        size_t waste = em->w.cap - (wrote + 1);
        int shrink = em->w.cap > 4096 ? (waste > em->w.cap / 8) : (waste > em->w.cap / 2);
        if (shrink) {
            char* tight = (char*)realloc(out, wrote + 1);
            if (tight != NULL) {
                out = tight;
            }
        }
    }
    if (em->canon_names.sys != NULL) {
        yep_nametab_free(&em->canon_names);
    }
    out[wrote] = '\0';
    if (len != NULL) {
        *len = wrote;
    }
    return out;
}

/* The non-pretty JSON lanes' writer init (serialize_json, serialize_json_ex
 * and the json-c compact form share every field but json_compact): one
 * site, so the zero-every-field law has one place to hold. The three
 * fields the dnode walk reads from the materialized tree (sv_input,
 * sv_arena, resolver) are set by yep_json_emitter_bind once the DOM
 * exists — the flat-tape route never reads them. */
static void yep_json_emitter_init(yep_emitter* em, const yeptris_document* doc, int compact) {
    em->doc = doc;
    em->w.sc_dec = NULL;
    em->w.sc_i = 0;
    em->w.cap = 0;
    em->w.grow = 0;
    em->w.oom = 0;
    em->w.bounded = 0;
    em->w.p = NULL;
    em->w.last = 0;
    em->w.force_flow = 0;
    em->w.in_flow = 0;
    em->w.flow_item = 0;
    em->w.unserializable = 0;
    em->w.canonical = 0;
    em->w.explicit_doc_start = 0; /* JSON output carries no --- */
    em->w.json = 1;
    em->w.json_compact = compact ? 1 : 0;
    em->w.json_pretty = 0;
    em->w.pretty_depth = 0;
    em->w.best_width = 0; /* JSON: no folding (single-line output) */
    em->w.indent = 2;
    em->w.block_fold = 0;
    em->w.prefer_single_quotes = 0;
    em->w.preserve_comments = 0;
    em->w.explicit_doc_end = 0; /* #2032: JSON serializers ignore the option */
    em->w.yaml_version = 0;     /* JSON carries no YAML directive */
    em->w.psych_yaml = 0;
    em->w.psych_line_width = -2;
    em->w.col = 0;
    em->w.sv_input = NULL;
    em->w.sv_arena = NULL;
    em->w.doc_ascii = -1; /* #1490: derived once in yep_emit_run */
    em->w.scr_sys = NULL; /* the raw-realloc law */
    em->w.resolver = NULL;
    em->w.sink = NULL;
    em->w.watermark = 0;
    em->w.sink_aborted = 0;
    em->w.flushed = 0;
    memset(&em->canon_names, 0, sizeof(em->canon_names));
}

static void yep_json_emitter_bind(yep_emitter* em, const yep_dom* dom) {
    em->w.sv_input = dom->input_base;
    em->w.sv_arena = dom->str;
    em->w.resolver = dom->resolver;
}

/* #1815: the un-materialized lazy JSON document takes the flat-tape
 * write — the tree is never built for a serialize. The decision rides
 * the document's lazy_mu: a concurrent first tree access frees the tape
 * under yep_doc_dom, so the tape read must own the lock (the walk leaves
 * the tape intact for a later materialization). Returns 1 when the route
 * answered (*out is the result, NULL on memory failure); 0 when it
 * declined — the caller materializes and takes the dnode walk, as every
 * tree consumer does.
 *
 * #2017: the YAML record tape (lazy_kind 1) takes the same shape — the
 * lightweight tree builder turns the records into the writer's node
 * array (no DOM create, no pool, no replay), declined shapes fall to
 * the materializing route untouched. */
static int yep_json_tape_route(yeptris_document* doc, yep_emitter* em, size_t* len, char** out) {
    int answered = 0;
    *out = NULL;
    yep_lazy_mutex_lock(&doc->lazy_mu);
    if (doc->dom == NULL && doc->lazy_tape != NULL) {
        if (doc->lazy_kind == 0) {
            const yeptris_json_tape* t = (const yeptris_json_tape*)doc->lazy_tape;
            int declined = 0;
            *out = yep_json_run_growable(em, len, t->_srclen, t, yep_lazy_esc_bits(t), &declined);
            answered = !declined;
        } else if (doc->lazy_kind == 1) {
            /* #2017: the YAML record tape, two no-DOM tiers — the direct
             * JSON record walk, then the lightweight tree builder + the
             * writer's own JSON walk (see the YAML route below) */
            const yep_ytape* t = (const yep_ytape*)doc->lazy_tape;
            size_t est = emit_est_first(t->input_len);
            if (est < 256) {
                est = 256;
            }
            char* buf = (char*)malloc(est);
            if (buf == NULL) {
                answered = 1; /* memory failure: *out stays NULL */
            } else {
                yep_writer* w = &em->w;
                w->p = buf;
                w->cap = est;
                w->grow = 1;
                w->len = 0;
                w->last = 0;
                w->col = 0;
                w->reserve = 0;
                w->oom = 0;
                w->dry = 0;
                w->unserializable = 0;
                w->doc_ascii = -1;
                w->skip_col = 1; /* the non-pretty JSON lanes never read col */
                w->flushed = 0;
                w->sink_aborted = 0;
                w->force_flow = 0;
                w->in_flow = 0;
                w->flow_item = 0;
                int rc = yep_ytape_json_direct(w, t, doc);
                buf = w->p;
                est = w->cap;
                int done = 0;
                size_t wrote = 0;
                if (rc == 1) {
                    wrote = w->len;
                    done = 1;
                } else if (rc == 2) {
                    free(buf);
                    answered = 1; /* memory failure */
                } else {
                    yep_ytree tr;
                    if (yep_ytree_build(&tr, t, doc, YEP_YTREE_JSON)) {
                        /* the writer reads em->doc->dom and em->doc->sys:
                         * a stack document header bound to the tree */
                        yeptris_document fdoc;
                        memset(&fdoc, 0, sizeof(fdoc));
                        fdoc.dom = &tr.dom;
                        fdoc.sys = doc->sys;
                        const yeptris_document* saved = em->doc;
                        em->doc = &fdoc;
                        yep_json_emitter_bind(em, &tr.dom);
                        w->p = buf;
                        w->cap = est;
                        w->grow = 1;
                        w->len = 0;
                        w->last = 0;
                        w->col = 0;
                        w->reserve = 0;
                        w->oom = 0;
                        w->dry = 0;
                        w->unserializable = 0;
                        w->doc_ascii = -1;
                        w->flushed = 0;
                        w->sink_aborted = 0;
                        wrote = yep_emit_run(em, 0);
                        w->grow = 0;
                        buf = w->p;
                        em->doc = saved;
                        yep_ytree_free(&tr);
                        done = 1;
                    }
                }
                if (done) {
                    if (w->oom || w->unserializable) {
                        free(buf);
                        *out = NULL;
                    } else {
                        buf[wrote] = '\0';
                        if (len != NULL) {
                            *len = wrote;
                        }
                        *out = buf;
                    }
                    answered = 1;
                } else {
                    free(buf);
                }
            }
        }
    }
    yep_lazy_mutex_unlock(&doc->lazy_mu);
    return answered;
}

/* The non-pretty JSON lanes' shared body: the tape route first (the
 * unlocked probe skips the mutex on the materialized path; the
 * lock-protected re-check inside is authoritative), then the materialized
 * dnode walk. */
static char* yep_serialize_json_lane(yeptris_document* doc, size_t* len, int compact) {
    yep_emitter em;
    yep_json_emitter_init(&em, doc, compact);
    if (doc->dom == NULL) {
        char* out;
        if (yep_json_tape_route(doc, &em, len, &out)) {
            return out;
        }
    }
    if (yep_doc_dom(doc) == NULL) { /* #342 lazy */
        return NULL;
    }
    yep_json_emitter_bind(&em, doc->dom);
    int declined = 0;
    return yep_json_run_growable(&em, len, doc->dom->input_len, NULL, NULL, &declined);
}

YEPTRIS_API char* yeptris_serialize_json(YeptrisDocument handle, size_t* len) {
    if (handle == NULL) {
        return NULL;
    }
    return yep_serialize_json_lane((yeptris_document*)handle, len, 0);
}

YEPTRIS_API char* yeptris_serialize_json_ex(YeptrisDocument handle, size_t* len, int compact) {
    if (handle == NULL) {
        return NULL;
    }
    if (handle == NULL) {
        return NULL;
    }
    return yep_serialize_json_lane((yeptris_document*)handle, len, compact);
}

YEPTRIS_API char* yeptris_serialize_json_pretty(YeptrisDocument handle, size_t* len,
                                                const char* indent, size_t indent_len) {
    if (handle == NULL) {
        return NULL;
    }
    return yep_serialize_json_pretty_ex((const yeptris_document*)handle, len, indent, indent_len);
}

char* yep_serialize_json_compact(const yeptris_document* doc, size_t* len) {
    if (doc == NULL) {
        return NULL;
    }
    /* the materialization lock is the document's own; the lazy route
     * leaves the document exactly as the caller handed it over (the
     * const view stays true outside the lock-protected probe) */
    return yep_serialize_json_lane((yeptris_document*)doc, len, 1);
}

char* yep_serialize_json_pretty(const yeptris_document* doc, size_t* len) {
    return yep_serialize_json_pretty_ex(doc, len, NULL, 2);
}

char* yep_serialize_json_pretty_ex(const yeptris_document* doc, size_t* len, const char* indent,
                                   size_t indent_len) {
    if (doc == NULL) {
        return NULL;
    }
    if (yep_doc_dom((yeptris_document*)doc) == NULL) { /* #342 lazy */
        return NULL;
    }
    yep_emitter em;
    em.w.sc_dec = NULL;
    em.w.sc_i = 0;
    em.w.cap = 0;
    em.w.grow = 0;
    em.w.oom = 0;
    em.w.bounded = 0;
    em.doc = doc;
    em.w.p = NULL;
    em.w.last = 0;
    em.w.force_flow = 0;
    em.w.in_flow = 0;
    em.w.flow_item = 0;
    em.w.unserializable = 0;
    em.w.canonical = 0;
    em.w.explicit_doc_start = 0; /* JSON output carries no --- */
    em.w.json = 1;
    em.w.json_compact = 0;
    em.w.json_pretty = 1;
    em.w.pretty_depth = 0;
    em.w.json_indent = indent;
    em.w.json_indent_len = indent == NULL ? 2 : (int)indent_len;
    em.w.best_width = 0;
    em.w.indent = 2;
    em.w.block_fold = 0;
    em.w.prefer_single_quotes = 0;
    em.w.preserve_comments = 0;
    em.w.explicit_doc_end = 0; /* #2032: JSON serializers ignore the option */
    em.w.yaml_version = 0;     /* JSON carries no YAML directive */
    em.w.psych_yaml = 0;
    em.w.psych_line_width = -2;
    em.w.col = 0;
    em.w.sv_input = doc->dom->input_base;
    em.w.sv_arena = doc->dom->str;
    em.w.doc_ascii = -1; /* #1490: derived once in yep_emit_run */
    em.w.scr_sys = NULL; /* the raw-realloc law (the caller-buffer route names its owner) */
    em.w.resolver = doc->dom->resolver;
    em.w.sink = NULL;
    em.w.watermark = 0;
    em.w.sink_aborted = 0;
    em.w.flushed = 0;
    memset(&em.canon_names, 0, sizeof(em.canon_names));
    if (em.w.canonical && !yep_nametab_init(&em.canon_names, emit_sys(doc))) {
        return NULL;
    }
    /* raw malloc ON PURPOSE (#904 item 3): the dry-wet pair's exact-
     * sized output is RETURNED — the host's free() owns it */
    size_t need = yep_emit_run(&em, 1);
    char* out = malloc(need + 1);
    if (out == NULL) {
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return NULL;
    }
    em.w.p = out;
    size_t wrote = yep_emit_run(&em, 0);
    if (em.canon_names.sys != NULL) {
        yep_nametab_free(&em.canon_names);
    }
    out[wrote] = '\0';
    if (len != NULL) {
        *len = wrote;
    }
    return out;
}

YEPTRIS_API size_t yeptris_serialize_into(YeptrisDocument handle, char* buf, size_t cap) {
    return yeptris_serialize_into_ex(handle, NULL, buf, cap);
}

YEPTRIS_API char* yeptris_serialize(YeptrisDocument handle, size_t* len) {
    return yeptris_serialize_ex(handle, NULL, len);
}

/* #1951: the streaming route's encoded flush. The writer cuts its window
 * anywhere (wr_maybe_flush, the chunked put), so the encoder carries an
 * incomplete UTF-8 sequence across cuts and hands the sink WHOLE UTF-16
 * chunks; the BOM rides the first flush (libyaml's stream-start rule).
 * The window's encoded twin is 2x its size — the route's memory bound is
 * the same law, one constant larger. */
typedef struct {
    yeptris_emit_sink sink; /* the caller's sink */
    void* ctx;
    yep_utf16_writer enc;
    unsigned char* buf; /* the encoded chunk */
    size_t cap;
    size_t total; /* encoded bytes handed over */
} yep_enc_sink;

static int yep_enc_sink_flush(void* ctxx, const char* bytes, size_t len) {
    yep_enc_sink* s = (yep_enc_sink*)ctxx;
    size_t out_len = 0;
    if (yep_utf16_encode(&s->enc, (const unsigned char*)bytes, len, s->buf, s->cap, &out_len,
                         NULL) != 0) {
        return 1; /* abort: the emitter's own UTF-8 is well-formed by construction */
    }
    if (out_len == 0) {
        return 0; /* a cut inside a sequence: nothing complete to hand over yet */
    }
    if (s->sink(s->ctx, (const char*)s->buf, out_len) != 0) {
        return 1;
    }
    s->total += out_len;
    return 0;
}

/* Streaming writer (13C): the writer appends linearly (nothing is
 * back-patched), so flushing at a high-water mark is always safe —
 * memory stays bounded by the mark, never the document. */
YEPTRIS_API size_t yeptris_serialize_stream(YeptrisDocument handle,
                                            const yeptris_emit_options* opts,
                                            yeptris_emit_sink sink, void* ctx) {
    if (handle == NULL || sink == NULL) {
        return 0;
    }
    yep_emitter em;
    em.w.sc_dec = NULL;
    em.w.sc_i = 0;
    em.w.cap = 0;
    em.w.grow = 0;
    em.w.oom = 0;
    em.w.bounded = 0;
    em.doc = (const yeptris_document*)handle;
    if (yep_doc_dom((yeptris_document*)handle) == NULL) { /* #342 lazy */
        return 0;
    }
    em.w.p = NULL;
    em.w.last = 0;
    em.w.force_flow = 0;
    em.w.in_flow = 0;
    em.w.flow_item = 0;
    em.w.unserializable = 0;
    em.w.canonical = opts_canonical(opts);
    em.w.explicit_doc_start = opts_doc_marker(opts);
    em.w.json = 0;
    em.w.json_compact = 0;
    em.w.json_pretty = 0;
    em.w.pretty_depth = 0;
    em.w.best_width = opts_width(opts);
    em.w.indent = opts_indent(opts);
    em.w.block_fold = opts_block_fold(opts);
    em.w.prefer_single_quotes = opts_prefer_single_quotes(opts);
    em.w.preserve_comments = opts_preserve_comments(opts);
    em.w.explicit_doc_end = opts_explicit_doc_end(opts);
    em.w.yaml_version = opts_yaml_version(opts);
    em.w.psych_yaml = opts_psych_yaml(opts);
    em.w.psych_line_width = opts_psych_line_width(opts);
    em.w.col = 0;
    em.w.sv_input = handle ? ((const yeptris_document*)handle)->dom->input_base : NULL;
    em.w.sv_arena = handle ? ((const yeptris_document*)handle)->dom->str : NULL;
    em.w.doc_ascii = -1; /* #1490: derived once in yep_emit_run */
    em.w.scr_sys = NULL; /* the raw-realloc law (the caller-buffer route names its owner) */
    em.w.resolver = handle ? ((const yeptris_document*)handle)->dom->resolver : NULL;
    em.w.sink = sink;
    em.w.sink_ctx = ctx;
    em.w.watermark = YEP_EMIT_WATERMARK;
    memset(&em.canon_names, 0, sizeof(em.canon_names));
    if (em.w.canonical && !yep_nametab_init(&em.canon_names, emit_sys(em.doc))) {
        return 0;
    }
    /* one scratch window; the writer flushes it when it fills.
     * Document allocator (#904 item 3): emitter-internal scratch —
     * flushed out through the sink, never returned — so the
     * fail-injection harness reaches it. */
    char* window = yep_alloc(emit_sys(em.doc), YEP_EMIT_WATERMARK * 2);
    if (window == NULL) {
        if (em.canon_names.sys != NULL) {
            yep_nametab_free(&em.canon_names);
        }
        return 0;
    }
    em.w.p = window;
    /* the writer owns the window size now: wr_put's chunked path and
     * the fused member write bounds-check against it (a scalar larger
     * than the window used to memcpy straight past it) */
    em.w.cap = YEP_EMIT_WATERMARK * 2;
    em.w.sink_aborted = 0;
    /* #1951: the encoder sits between the writer and the caller's sink */
    yep_encoding enc = opts_encoding(opts);
    yep_enc_sink encs;
    memset(&encs, 0, sizeof(encs));
    if (enc != YEP_ENC_UTF8) {
        encs.sink = sink;
        encs.ctx = ctx;
        yep_utf16_writer_init(&encs.enc, enc == YEP_ENC_UTF16BE);
        encs.cap = yep_utf16_room(em.w.cap);
        encs.buf = (unsigned char*)yep_alloc(emit_sys(em.doc), encs.cap);
        if (encs.buf == NULL) {
            yep_free(emit_sys(em.doc), window);
            if (em.canon_names.sys != NULL) {
                yep_nametab_free(&em.canon_names);
            }
            return 0;
        }
        em.w.sink = yep_enc_sink_flush;
        em.w.sink_ctx = &encs;
    }
    size_t total = yep_emit_run(&em, 0);
    if (enc != YEP_ENC_UTF8) {
        /* the tail goes through the encoder too (an EMPTY stream still
         * writes its BOM); the writer's own count is in UTF-8 bytes, so
         * the route answers with the encoder's total */
        if (!em.w.sink_aborted && yep_enc_sink_flush(&encs, window, em.w.len) != 0) {
            em.w.sink_aborted = 1;
        }
        total = encs.total;
        yep_free(emit_sys(em.doc), encs.buf);
    } else if (em.w.len > 0 && !em.w.sink_aborted) {
        if (sink(ctx, window, em.w.len) != 0) {
            em.w.sink_aborted = 1;
        } else {
            /* total already counted by the flush hooks */
        }
    }
    yep_free(emit_sys(em.doc), window);
    if (em.canon_names.sys != NULL) {
        yep_nametab_free(&em.canon_names);
    }
    return em.w.sink_aborted ? 0 : total;
}

/* ---- #2032: the incremental multi-document stream writer ----------------
 *
 * Each document rides the ONE writer walk through yep_emit_run_doc
 * (emit/writer.c): the combined serializer's per-document body with the
 * explicit '---' marker forced. The writer keeps the streaming emitter
 * window and, for a non-UTF-8 stream, one persistent UTF-16 encoder, so
 * the stream gets one BOM and the concatenated bytes are exactly the
 * combined serialization's. */

/* The UTF-8 counting trampoline: hands bytes to the caller's sink and
 * counts the accepted bytes into the writer's stream total. */
typedef struct {
    yeptris_emit_sink sink;
    void* ctx;
    size_t* total;
} yep_yw_count_ctx;

static int yep_yw_count_sink(void* ctx, const char* bytes, size_t len) {
    yep_yw_count_ctx* c = (yep_yw_count_ctx*)ctx;
    if (c->sink(c->ctx, bytes, len) != 0) {
        return 1; /* abort: the caller's sink refused the chunk */
    }
    *c->total += len;
    return 0;
}

struct yeptris_ydoc_writer {
    const yeptris_emit_options* emit; /* borrowed */
    yeptris_emit_sink sink;
    void* ctx;
    yep_encoding enc; /* the emit options' output encoding */
    char* window;     /* the streaming emitter window */
    size_t window_cap;
    yep_enc_sink encs;      /* valid when enc != YEP_ENC_UTF8 */
    yep_yw_count_ctx count; /* valid when enc == YEP_ENC_UTF8 */
    size_t total;           /* bytes delivered to the caller's sink so far */
    YeptrisStatus failed;   /* sticky document() failure */
    int finished;
    YeptrisStatus finish_status;
};

YEPTRIS_API yeptris_ydoc_writer* yeptris_ydoc_writer_new(const YeptrisYdocWriteOptions* opts,
                                                         yeptris_emit_sink sink, void* ctx) {
    if (sink == NULL) {
        return NULL;
    }
    const yeptris_emit_options* e = NULL;
    if (opts != NULL &&
        opts->size >= (uint32_t)(offsetof(YeptrisYdocWriteOptions, emit) + sizeof(opts->emit))) {
        e = opts->emit;
    }
    struct yeptris_ydoc_writer* w = (struct yeptris_ydoc_writer*)calloc(1, sizeof(*w));
    if (w == NULL) {
        return NULL;
    }
    const yep_allocator* sys = yep_system_allocator();
    w->emit = e;
    w->sink = sink;
    w->ctx = ctx;
    w->enc = opts_encoding(e);
    w->window_cap = YEP_EMIT_WATERMARK * 2u;
    w->window = (char*)yep_alloc(sys, w->window_cap);
    if (w->window == NULL) {
        free(w);
        return NULL;
    }
    if (w->enc != YEP_ENC_UTF8) {
        w->encs.sink = sink;
        w->encs.ctx = ctx;
        yep_utf16_writer_init(&w->encs.enc, w->enc == YEP_ENC_UTF16BE);
        w->encs.cap = yep_utf16_room(w->window_cap);
        w->encs.buf = (unsigned char*)yep_alloc(sys, w->encs.cap);
        if (w->encs.buf == NULL) {
            yep_free(sys, w->window);
            free(w);
            return NULL;
        }
        w->encs.total = 0;
    } else {
        w->count.sink = sink;
        w->count.ctx = ctx;
        w->count.total = &w->total;
    }
    w->failed = YEPTRIS_OK;
    return w;
}

YEPTRIS_API YeptrisStatus yeptris_ydoc_writer_document(yeptris_ydoc_writer* w, YeptrisDocument doc,
                                                       size_t index) {
    if (w == NULL || doc == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (w->finished) {
        return YEPTRIS_ERROR_ARG;
    }
    if (w->failed != YEPTRIS_OK) {
        return w->failed;
    }
    yeptris_document* dh = (yeptris_document*)doc;
    yep_dom* dom = yep_doc_dom(dh);
    if (dom == NULL || index >= (size_t)dom->dcount) {
        return YEPTRIS_ERROR_ARG;
    }
    const yeptris_emit_options* e = w->emit;
    yep_emitter em;
    memset(&em, 0, sizeof(em));
    em.doc = dh;
    em.w.p = w->window;
    em.w.cap = w->window_cap;
    em.w.grow = 0;
    em.w.bounded = 0;
    em.w.oom = 0;
    em.w.canonical = opts_canonical(e);
    em.w.explicit_doc_start = opts_doc_marker(e);
    em.w.explicit_doc_end = opts_explicit_doc_end(e);
    em.w.yaml_version = opts_yaml_version(e);
    em.w.psych_yaml = opts_psych_yaml(e);
    em.w.psych_line_width = opts_psych_line_width(e);
    em.w.json = 0;
    em.w.json_compact = 0;
    em.w.json_pretty = 0;
    em.w.best_width = opts_width(e);
    em.w.indent = opts_indent(e);
    em.w.block_fold = opts_block_fold(e);
    em.w.prefer_single_quotes = opts_prefer_single_quotes(e);
    em.w.preserve_comments = opts_preserve_comments(e);
    em.w.sv_input = dom->input_base;
    em.w.sv_arena = dom->str;
    em.w.doc_ascii = -1; /* derived once in the run */
    em.w.resolver = dom->resolver;
    em.w.sink = (w->enc != YEP_ENC_UTF8) ? yep_enc_sink_flush : yep_yw_count_sink;
    em.w.sink_ctx = (w->enc != YEP_ENC_UTF8) ? (void*)&w->encs : (void*)&w->count;
    em.w.watermark = YEP_EMIT_WATERMARK;
    if (em.w.canonical && !yep_nametab_init(&em.canon_names, emit_sys(em.doc))) {
        return YEPTRIS_ERROR_MEMORY;
    }
    (void)yep_emit_run_doc(&em, (uint32_t)index);
    YeptrisStatus st = YEPTRIS_OK;
    if (em.w.sink_aborted) {
        st = YEPTRIS_ERROR_IO;
    } else if (em.w.oom) {
        st = YEPTRIS_ERROR_MEMORY;
    } else if (em.w.unserializable) {
        st = YEPTRIS_ERROR_PARSE;
    } else if (em.w.len > 0) {
        int rc;
        if (w->enc != YEP_ENC_UTF8) {
            rc = yep_enc_sink_flush(&w->encs, w->window, em.w.len);
        } else {
            rc = yep_yw_count_sink(&w->count, w->window, em.w.len);
        }
        if (rc != 0) {
            st = YEPTRIS_ERROR_IO;
        }
    }
    if (w->enc != YEP_ENC_UTF8) {
        w->total = w->encs.total;
    }
    if (em.canon_names.sys != NULL) {
        yep_nametab_free(&em.canon_names);
    }
    if (st != YEPTRIS_OK) {
        w->failed = st;
    }
    return st;
}

YEPTRIS_API YeptrisStatus yeptris_ydoc_writer_finish(yeptris_ydoc_writer* w, size_t* total) {
    if (w == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!w->finished) {
        YeptrisStatus st = w->failed;
        if (st == YEPTRIS_OK && w->enc != YEP_ENC_UTF8 && w->encs.enc.bom_pending) {
            /* the empty-stream BOM: libyaml opens every non-UTF-8 stream
             * with its BOM even when no document was written */
            if (yep_enc_sink_flush(&w->encs, "", 0) != 0) {
                st = YEPTRIS_ERROR_IO;
            }
            w->total = w->encs.total;
        }
        w->finish_status = st;
        w->finished = 1;
    }
    if (total != NULL) {
        *total = w->total;
    }
    return w->finish_status;
}

YEPTRIS_API void yeptris_ydoc_writer_free(yeptris_ydoc_writer* w) {
    if (w == NULL) {
        return;
    }
    const yep_allocator* sys = yep_system_allocator();
    yep_free(sys, w->window);
    if (w->enc != YEP_ENC_UTF8) {
        yep_free(sys, w->encs.buf);
    }
    free(w);
}
