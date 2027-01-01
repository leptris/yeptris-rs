/* writer.h — internal emitter engine (TODO.impl/13). */
#ifndef YEP_EMIT_WRITER_H
#define YEP_EMIT_WRITER_H

#include <stdint.h>
#include <string.h>

#include "../common/nametab.h"
#include "../doc.h"
#include "../dom/dom.h"

/* Streaming high-water mark: the writer flushes when len crosses it
 * (append-only output makes any point safe; 13C). */
#define YEP_EMIT_WATERMARK (1u << 16)

typedef int (*yep_emit_flush)(void* ctx, const char* bytes, size_t len);

typedef struct yep_writer {
    char* p;             /* output (wet) */
    size_t len;          /* bytes written (or counted, dry) */
    int dry;             /* 1: size only */
    char last;           /* last byte written ('\0' at start) — dry-safe */
    int force_flow;      /* complex-key emission: collections render flow */
    yep_emit_flush sink; /* 13C: streaming flush (NULL = buffered) */
    void* sink_ctx;
    size_t watermark;
    size_t flushed;   /* total bytes handed to the sink */
    int sink_aborted; /* a sink returned nonzero: stop, report 0 */
    int canonical;
    int explicit_doc_start;
    /* every document carries the --- marker */ /* 13B: fixed canonical form — flow collections,
                                                 * quoted strings, typed words, shortest floats
                                                 */
    int json;                                   /* 21: JSON output — canonical minus YAML words:
                                                 * null (not ~), no document markers, JSON escapes */
    int json_compact;                           /* json-c to_json_string: no padding spaces */
    int json_pretty;                            /* json-c PRETTY: 2-space indent, per-entry lines */
    int pretty_depth;                           /* json_pretty nesting level (indent = 2*depth) */
    const char* json_indent;                    /* json_pretty indent unit; NULL = 2 spaces */
    int json_indent_len;                        /* json_pretty unit byte length */
    int best_width;                             /* 13B: 0 = default 80; flow lines wrap after a
                                                 * value past this width; with block_fold it is
                                                 * also the block scalar fold column (#903) */
    int indent;                                 /* #903: block indent per level (2..9, default
                                                 * 2): nested map content and seq item columns */
    int block_fold;                             /* #903: plain/quoted block scalars fold at
                                                 * best_width (libyaml's plain-fold walk) */
    int col;                                    /* current output column (wr_* maintains) */
    int skip_col;                               /* #739: the column is the YAML fold machinery's
                                                   input — the non-pretty JSON lanes never read it,
                                                   so wr_byte/wr_put skip the maintenance (wr_put's
                                                   per-span '\n' scan was 25% of the json write
                                                   lane's samples). Set per run in yep_emit_run
                                                   (json && !json_pretty); 0 everywhere else. */
    const char* sv_input;                       /* compact-view decode bases (dom regions) */
    const char* sv_arena;
    /* #352: per-scalar route decisions, derived once in the dry
     * sizing pass and consumed by the wet write pass (one byte per
     * scalar, indexed by consumption order; NULL = derive per pass) */
    uint8_t* sc_dec;
    uint32_t sc_i;
    /* #352 slice 2: the growable single-pass route — the exact-sizing
     * dry pass measured 0.54-0.73x of the one-pass stream route on
     * CI-fresh runners, so serialize_ex writes wet into a buffer that
     * doubles on demand (cap/grow), like the streaming window. The
     * fixed-buffer routes keep grow=0 and today's trust-the-count
     * behavior. oom marks a failed growth: writes stop touching memory
     * but the byte count keeps running so callers can fail cleanly. */
    size_t cap;
    int grow;
    int oom;
    int bounded; /* #352: caller-owned fixed buffer — an oversized write
                    sets oom and keeps counting (the needed size falls
                    out of the same pass); wr_grow is never called.
                    * #1876: the law holds in EVERY write primitive — the
                    * fused spans carry their own copy of the same test
                    * (they bypass wr_reserve), and the terminator never
                    * lands at or past p + cap */
    /* #739 lane 1: writable bytes guaranteed at w->p + w->len. The
     * grow/flush checks run once per refill instead of once per byte;
     * 0 at run entry and whenever the guarantee lapses. The bounded
     * route holds one too (#1876): cap - len - 1, the room the law
     * actually allows, so the bound is priced per refill, not per write. */
    size_t reserve;
    int in_flow;                         /* scalars inside flow collections: plain must drop
                                            ',', '[', ']', '{', '}' — flow terminators */
    int flow_item;                       /* the NEXT scalar is a flow-SEQ item: a null must
                                            emit '~' (a bare nothing reads as "[, x]").
                                            Dropped at every collection descent
                                            (emit_flow_n, issue #1904): it is a fact about
                                            ONE position, never inherited by the empty
                                            scalars inside a collection item */
    int unserializable;                  /* an anchor name that cannot ride raw in flow
                                            context: the document has no safe spelling —
                                            serialize fails rather than corrupt */
    const struct yep_resolver* resolver; /* the document's implicit-typing
        family (NULL = core12): the INT arm's decode needs the family's
        own forms (leading-0 is octal in compat, decimal in core) */
    int doc_ascii;                       /* #1490's span-purity gate, hoisted to the document.
                                            LAST FIELD ON PURPOSE: the hot fields above keep
                                            main's exact offsets and cache-line layout. 1 =
                                            every byte of both DOM regions (input + arena) is
                                            ASCII, so columns are byte counts everywhere and
                                            every column site keeps the original arithmetic;
                                            0 = the document carried a high byte, so each site
                                            gates per span (wr_span_ascii); -1 = not yet
                                            computed (yep_emit_run derives it once, shared
                                            dry/wet) */
    /* The flow segment assembler (writer.c): a line segment of flow output
     * gathered on yep_emit_run's stack and handed to wr_put in ONE put —
     * the flow walks' per-token writes (quote, key, ": ", value) were
     * 60-70% dispatch and primitive-call overhead. NULL = inactive (the
     * marshal reader's writers never enter the YAML walk). Appended
     * AFTER doc_ascii on purpose: the hot fields above keep main's exact
     * offsets and cache-line layout. */
    char* seg;
    uint32_t seg_len;
    /* The owner of a route's SCRATCH output buffer (#904 item 3): when
     * set, wr_grow allocates the bigger block through this allocator and
     * copies — no realloc may touch a block the allocator owns. Only the
     * caller-buffer route (yeptris_serialize_into) sets it: its buffer is
     * emitter-internal, never returned, so the document's allocator owns
     * it and the fail-injection harness reaches it. NULL everywhere else:
     * the raw-realloc law (returned buffers, the caller's own bytes). */
    const yep_allocator* scr_sys;
    /* #203: the emit-option single-quoted preference (yeptris_emit_options.
     * prefer_single_quotes). Appended after the hot fields: a scalar the
     * default routing double-quotes rides single-quoted where libyaml's
     * single_quoted_allowed law permits (sc_route's style-1 arm law). */
    int prefer_single_quotes;
    /* #1948: yeptris_emit_options.preserve_comments — re-emit the DOM's
     * recorded comment spans at their recorded places. Appended after the
     * hot fields; 0 = today's bytes exactly (the comment table is never
     * read, and the fused fast paths stay on). */
    int preserve_comments;
    /* #2032: yeptris_emit_options.explicit_doc_end — close every YAML
     * document with an explicit "...\n" line (libyaml's implicit=false
     * document-end parity). Appended after the hot fields; 0 = today's
     * bytes exactly. Ignored by the JSON lanes (their branch returns
     * before the YAML document loop). */
    int explicit_doc_end;
    /* yeptris_emit_options.yaml_version: 0 = no directive; 11 / 12 =
     * open every YAML document with "%YAML 1.1" / "%YAML 1.2" and its
     * explicit "---" marker. Appended after explicit_doc_end, same
     * off-by-default law; ignored by the JSON lanes. */
    int yaml_version;
    /* yeptris_emit_options.psych_yaml: Psych YAMLTree scalar-style
     * selection parity for string scalars (sc_route's psych arm) and
     * the folded block form. Appended; 0 = today's bytes exactly. */
    int psych_yaml;
    /* yeptris_emit_options.psych_line_width: the implicit Psych
     * line_width (< -1 = not given, -1 = unlimited, >= 0 = explicit).
     * Appended; -2 = off. */
    int psych_line_width;
} yep_writer;

typedef struct yep_emitter {
    const yeptris_document* doc;
    yep_writer w;
    yep_nametab canon_names; /* canonical anchor renaming: view -> index */
} yep_emitter;

/* One pass over the document set. dry=1 counts exactly. */
size_t yep_emit_run(yep_emitter* em, int dry);

/* #2032: emits document `index` of em->doc as the next document of a
 * multi-document stream through the SAME YAML walk: the marker is forced
 * (an explicit '---' line opens every stream document) and
 * explicit_doc_end closes it with "...\n" when set. The per-run writer
 * state is reset exactly as yep_emit_run does (sink/options/window are
 * preserved). Returns w->flushed + w->len (the ydoc writer flushes the
 * tail window itself). */
size_t yep_emit_run_doc(yep_emitter* em, uint32_t index);

/* The write primitives, shared with the marshal reader
 * (marshal/to_json.c — the move keeps ONE writer engine; #904 item 5).
 * Internal: never in a public header. */
void wr_col_update(yep_writer* w, const char* p, uint32_t n);
void wr_reserve(yep_writer* w, size_t need);
void wr_grow(yep_writer* w, size_t need);
void wr_put(yep_writer* w, const char* p, uint32_t n);
void wr_byte(yep_writer* w, char c);
void emit_dq_json(yep_writer* w, const char* p, uint32_t n);

/* Copies a span with no call for the short strings that dominate real
 * documents: two overlapping 8-B moves cover up to 16 B, two 4-B moves up
 * to 8, the rest byte stores; longer spans ride memcpy. Source and
 * destination never overlap (the output buffer vs the parsed input, the
 * arena or a decode scratch), and every read stays inside [p, p + n).
 * Shared by the JSON tape walk (#1815 cut 3: the hot write's memcpy
 * calls were 21%) and the YAML block member's fused write (cut 4). */
static inline void wr_copy(char* q, const char* p, uint32_t n) {
    if (n > 16) {
        memcpy(q, p, n);
    } else if (n >= 8) {
        memcpy(q, p, 8);
        memcpy(q + n - 8, p + n - 8, 8);
    } else if (n >= 4) {
        memcpy(q, p, 4);
        memcpy(q + n - 4, p + n - 4, 4);
    } else if (n == 3) {
        q[0] = p[0];
        q[1] = p[1];
        q[2] = p[2];
    } else if (n == 2) {
        q[0] = p[0];
        q[1] = p[1];
    } else if (n == 1) {
        q[0] = p[0];
    }
}
void emit_dq_json_raw(yep_writer* w, const char* p, uint32_t n);

/* The clean-run length of a double-quoted span (writer.c): the count of
 * leading bytes that need no escape (no C0 control, '"', '\\', DEL or a
 * high-byte lead of the normalize class). `n` means the whole span
 * spells raw between quotes — the fast loop's DQ class and the direct
 * ytape YAML emit (#2017) both read this one predicate. */
uint32_t wr_dq_clean_run(const char* p, uint32_t n);

/* The typed-token resolver the JSON write lanes share (#739 cut 4's
 * resolve-before-write contract): the spelling a (tag, span) pair takes
 * in JSON — null/true/false, a JSON-number int's source text, a float
 * through the SAME strtod truncation bound and d2s the general arm uses
 * (quoted when the float word is inf/nan). Returns 1 with the token
 * (*tp, *tl, *quoted), 0 = decline (the caller quotes the span through
 * the general arm). The dnode walk and the flat-tape walk (#1815) both
 * route through here, so the bytes cannot drift between them. */
int json_typed_token(yep_writer* w, uint8_t tag, const char* p, uint32_t len, char* numbuf,
                     const char** tp, uint32_t* tl, int* quoted);

/* The flat-tape JSON write (tape_json.c, #1815): one linear pass over
 * an un-materialized document's records — the lazy route's tree is
 * never built. Byte-identical to the dnode walk over the DOM
 * dom_from_tape would build. `esc_bits` is the lazy tape's per-record
 * escape bitset (yep_lazy_esc_bits, parse.c's appended region): a
 * clear bit proves the record's STR span needs no escape. Returns the
 * byte count (the writer's oom flag reports failure); *declined = 1
 * when the tape is not this route's shape (a column-primary/legacy
 * tape, a tape without the bitset, a CONT record, a depth past the
 * stack) and the caller must materialize and take the dnode walk. */
size_t yep_emit_json_tape(yep_emitter* em, const yeptris_json_tape* t, const uint8_t* esc_bits,
                          int* declined);

/* Compact single-line JSON (internal entries for the json-c compat
 * layer's to_json_string forms). pretty selects json-c's
 * JSON_C_TO_STRING_PRETTY layout: newline + 2-space indent per
 * nesting level, one entry per line. */
char* yep_serialize_json_compact(const yeptris_document* doc, size_t* len);
char* yep_serialize_json_pretty(const yeptris_document* doc, size_t* len);
char* yep_serialize_json_pretty_ex(const yeptris_document* doc, size_t* len, const char* indent,
                                   size_t indent_len);

#endif /* YEP_EMIT_WRITER_H */
