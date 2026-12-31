/* tape_json.c — the flat-tape JSON write (yeptris#1815 cut 1).
 *
 * The lazy JSON route (#342) hands the document a TAPE, not a tree:
 * parse records one 8-B token per JSON value and the tree materializes
 * on the first access. The JSON serializers WERE that first access —
 * every serialize_json on a fresh parse paid dom_from_tape (the #1815
 * profile: 69% of the serialbench generation lane — the node array's
 * doublings, three fact scans per scalar, the 48-B node template
 * copies) only to walk the nodes back out as bytes. yyjson never pays
 * it: its DOM IS the tape.
 *
 * This walk writes the same bytes straight from the records: one linear
 * pass, a per-level flag stack (no recursion frames), the separators
 * and typed spellings the dnode walk uses, through the same writer
 * primitives (one reservation per token, the growable buffer's
 * doubling). An un-materialized document serializes without building a
 * single node.
 *
 * Byte contract — identical to emit_json_node_p over the DOM
 * dom_from_tape builds from the same tape, by construction:
 *   - typed tokens spell from their record kind (the #1935 law: the
 *     record kind IS the spelling for null/true/false and for an INT
 *     span the walk validated at record time), a FLOAT rides
 *     json_typed_token (the #739 resolver both walks share: same
 *     predicates, same printer); a declined token quotes its span through
 *     the escape loop, exactly like the json_clean=0 node the
 *     materializer would record for it;
 *   - strings take the raw quote+memcpy+quote write when the record's
 *     escape bit is clear (the producer's clean proof, see
 *     tq_rec_dirty), the escape loop otherwise; an escaped source
 *     span decodes first (the materializer's arena arm, here a scratch);
 *   - a collection root closes with the run-end newline.
 *
 * Declines (the caller materializes and takes the dnode walk — the
 * materializer owns every spelling this grammar cannot produce): a
 * column-primary/legacy tape (no records), a record outside the walk's
 * token set (tq_rec_ok), a container or a non-string at a map's key
 * position, a map's odd child, a scalar root with records after it, an
 * unbalanced tape, a depth past the walk's own bound. Pretty output
 * never reaches this route (its depth/indent bookkeeping is the
 * generic path's).
 *
 * The #1935 remainder (the tape write's own loop was 44% of this lane's
 * samples, 25% the resolver and 15% the token writer — four out-of-line
 * calls and a 64-byte token struct per map member):
 *   - a scalar's spelling has a FAST arm answered in registers (the
 *     literals, an INT span, a clean STR) and a SLOW arm out of line
 *     (FLOAT through json_typed_token, a span that needs the escape
 *     loop). The fast arm is force-inlined (TQ_ALWAYS) — small now that
 *     the slow arms and the SSOT scan are out of it; the earlier
 *     forced-inline dead end carried the whole resolver, probe and all,
 *     at every scalar site (the generation lanes paid 5-10% of frame
 *     growth for it);
 *   - the token struct is 16 bytes (was 64: the float scratch moved to
 *     the walk's own frame), and the write goes through the cursor
 *     directly (tq_put) instead of a second out-of-line call;
 *   - the level flags live in a register and touch the stack only on a
 *     push (the per-pair `lvl[depth]` load/store was a store-forwarding
 *     chain on every map member);
 *   - the walk's cursor holds len/cap/last/reserve in registers between
 *     tokens: one pointer compare is the room test, and the writer's own
 *     door (tq_room -> wr_grow, the escape loop's wr_put/wr_byte) is
 *     entered only to grow or to spell an escaped span — the same
 *     reservation law and the same byte primitives, one engine.
 *
 * The #1935 remainder 2 (the write was still 1.5x a stripped walk's
 * floor after the cut above):
 *   - the per-string clean probe is GONE: the producer records a
 *     per-record escape bit in the bitset it appends to the lazy tape
 *     (parse.c), so the fast arm trusts a clear bit. The probe (even the
 *     window-shaped form) was 1.34x of the medium write and 1.31x of
 *     the large; a tape without the bitset declines to the tree walk;
 *   - the span copy is a branchless 16-byte over-copy for short wide
 *     spans (a 16-byte store past the span lands in the cursor's
 *     TQ_SLACK), two in-span 16-byte copies for 17..32 bytes (no call),
 *     wr_copy beyond — the old length ladder branched 2..5 ways per
 *     span; the literals live in 16-byte padded arrays for the same
 *     reason;
 *   - the separator and colon write their two-byte form by one store and
 *     advance by the compact length; the compact byte sits in the slack
 *     and the next write overwrites it;
 *   - the scalar-root check moved from the loop head to the scalar arm
 *     (the head test priced every record).
 */

#include "writer.h"

#include "../parse/scalars.h" /* yep_finish_double_into: the JSON string unescape */
#include "../scan/json.h"     /* YEP_JSON_WALK_DEPTH: the tape's own depth bound */
#include "../scan/scan.h"     /* yep_scan_json_clean (the fact SSOT) */

#include <stdlib.h>
#include <string.h>

#include "../../include/yeptris/resolve.h"
#include "resolve/resolver.h"

/* Per-level flags: the container kind, whether a member completed (the
 * separator decision), and whether a map key was written and its value
 * is pending. */
#define TQ_MAP 1u
#define TQ_HAS 2u
#define TQ_KEY 4u

#define TQ_KIND(r) ((uint8_t)((r) & 0xFFu))
#define TQ_LEN(r) ((uint32_t)(((r) >> 8) & 0xFFFFFFu))
#define TQ_OFF(r) ((uint32_t)((r) >> 32))

/* The walk's token set: the six scalar kinds plus the three structural
 * records. Anything else — DOC past the head, NUM (the lenient public
 * entry's deferred contract), a kind past the enum, the 0xFFFFFF len
 * (the CONT marker: a >= 16 MiB token's extension record) — belongs to
 * another route. ONE predicate for the loop head AND the fused pair's
 * lookahead: the pair consumes its value record without revisiting the
 * head, so a value that is not a scalar must not fuse (it declines on
 * the next head instead — the decline-parity unit test's DOC-shaped
 * value caught the bypass). */
static int tq_scalar_kind(uint8_t kind) {
    return kind == YEP_T_NULL || kind == YEP_T_TRUE || kind == YEP_T_FALSE || kind == YEP_T_INT ||
           kind == YEP_T_FLOAT || kind == YEP_T_STR;
}

static int tq_rec_ok(uint8_t kind, uint32_t len) {
    return tq_scalar_kind(kind) && len != 0xFFFFFFu;
}

/* The escaped-string scratch: one slot for the token in hand and one
 * for the fused pair's value. The pair resolves BOTH spans before it
 * writes the key (one reservation), so a shared buffer would have the
 * value's decoded bytes overwrite the key's before they are written
 * (the parity sweep's `{"dé":"eé"}`: the key came out "eé").
 * Short strings decode on the stack; a longer span takes a doc-allocator
 * scratch that lives to the walk's end. The float re-spelling scratch
 * rides here too (it outlives the token that pointed at it — the
 * #1829 byte-equality pin: a buffer inside the token died with its
 * frame). */
/* The #1935 remainder: the two hot helpers below are small enough to want
 * inlining (the probe's long tail moved out of line for exactly this), and
 * LTO's cost model still left them as calls — the forced-inline dead end
 * was an earlier, much larger resolver (the whole SSOT scan inlined into
 * it); this cut keeps the bodies at a few instructions' worth of work. */
#if defined(_MSC_VER) && !defined(__clang__)
#define TQ_ALWAYS __forceinline
#elif defined(__GNUC__)
#define TQ_ALWAYS __attribute__((always_inline)) inline
#else
#define TQ_ALWAYS inline
#endif

#define TQ_SLOTS 2
#define TQ_SLOT_TOKEN 0
#define TQ_SLOT_PAIR 1

typedef struct yep_tq {
    yep_writer* w;
    const char* src;
    const char* src_end; /* the tape's source window end: the bounded word loads */
    const yep_allocator* sys;
    char* heap[TQ_SLOTS]; /* the heap scratch per slot (len > sbuf) */
    uint32_t heap_cap[TQ_SLOTS];
    char sbuf[TQ_SLOTS][1024]; /* short escaped strings decode on the stack */
    char numbuf[TQ_SLOTS][48]; /* FLOAT: the 39-byte strtod copy + NUL, then the spelling */
} yep_tq;

/* A resolved JSON token: [quotes] tp[0..tl) [quotes] through one
 * reservation, or esc = the span rides emit_dq_json's escape loop.
 * 16 bytes: the fast arm answers it in registers (the #1935 cut), and
 * the slow arm fills the same shape. `wide` is the over-copy fact: tp
 * has 16 readable bytes (a literal's padded array, or a source span
 * whose window holds 16 bytes), and the walk's q_end reserves the 16
 * bytes of slack a 16-byte store past a shorter span may touch. */
typedef struct yep_tq_tok {
    const char* tp;
    uint32_t tl;
    uint8_t quoted;
    uint8_t esc;
    uint8_t wide;
} yep_tq_tok;

/* The 16-byte slack the cursor's q_end holds back (#1935 remainder 2):
 * a short span's over-copy writes a whole 16-byte store and advances by
 * its real length, the separator/colon writes its two-byte form and
 * advances by the compact length — the spill lands in this slack and
 * the next token overwrites it. Every token's room check still holds
 * `total` bytes against q_end only, so no write lands past q_end + 15
 * (below the writer's own cap - 1 terminator slot). */
#define TQ_SLACK 16u

/* The 16-byte padded literal spellings: a `wide` token over-copies 16
 * bytes from tp, so the arrays must have 16 readable bytes (a bare
 * 4-byte string literal at a section end would over-read). */
static const char tq_null[16] = "null";
static const char tq_true[16] = "true";
static const char tq_false[16] = "false";

/* Room for `total` more bytes. The growable route only (grow=1, no
 * sink, no fixed window): one check per token, the doubling is
 * wr_grow's; oom stops the writes and the caller fails the serialize. */
static inline int tq_room(yep_writer* w, size_t total) {
    if (w->len + total + 1 > w->cap) {
        wr_grow(w, total);
        if (w->oom) {
            return 0;
        }
    }
    return 1;
}

/* The separator / colon writers: the two-byte form by one store, the
 * cursor advancing by its compact length (1) or full length (2). The
 * compact byte the store leaves behind sits in the slack and the next
 * write overwrites it — no data-dependent branch on the mode. */
static TQ_ALWAYS char* tq_sep(char* q, uint32_t sep_len) {
    memcpy(q, ", ", 2);
    return q + sep_len;
}

static TQ_ALWAYS char* tq_colon(char* q, uint32_t colon_len) {
    q[0] = ':';
    q[1] = ' ';
    return q + colon_len;
}

static char* tq_scratch(yep_tq* c, int slot, uint32_t len) {
    if (len <= sizeof(c->sbuf[slot])) {
        return c->sbuf[slot];
    }
    if (len > c->heap_cap[slot]) {
        char* h = (char*)yep_alloc(c->sys, len);
        if (h == NULL) {
            return NULL;
        }
        if (c->heap[slot] != NULL) {
            yep_free(c->sys, c->heap[slot]);
        }
        c->heap[slot] = h;
        c->heap_cap[slot] = len;
    }
    return c->heap[slot];
}

/* Frees both slots' heap scratch (the run's every exit). */
static void tq_scratch_release(yep_tq* c) {
    for (int s = 0; s < TQ_SLOTS; s++) {
        if (c->heap[s] != NULL) {
            yep_free(c->sys, c->heap[s]);
            c->heap[s] = NULL;
        }
    }
}

/* The clean fact for a record's span — this walk's shape of it (#1935).
 * The tapes this route reads have ONE producer: parse_json's lazy route,
 * the fused walk at parse.c with clean_only=1. Its STR records cannot
 * carry a quote (the scan closed the string on the first unescaped one),
 * cannot carry a C0 control (raw controls reject, and clean_only rejects
 * every high byte), so such a span is JSON-clean — the yep_scan_json_clean
 * fact the materializer records per node — EXACTLY when it carries no
 * backslash (TapeJsonRoute.CleanSpansAreBackslashFree pins the invariant
 * against the producer). The producer records that fact per record in
 * the escape bitset it appends to the tape (#1935 remainder 2): the
 * walk's SWAR arms close on the first unescaped quote and only its
 * escape arm sets the bit, so a clear bit is the proof and the serialize
 * runs no probe — the per-string probe measured 1.34x of the medium
 * write (the window test still loaded every span, and its constants sat
 * in a register-starved loop). A set bit rides tq_spell_slow, whose
 * decode + SSOT verdict is the materialized walk's. A tape without the
 * bitset (no other constructor appends one) declines to the tree walk. */
static TQ_ALWAYS int tq_rec_dirty(const uint8_t* esc_bits, size_t i) {
    return ((esc_bits[i >> 3] >> (i & 7u)) & 1u) != 0;
}

/* The clean-STRING token: the key arm calls it directly (kind is known
 * STR there); tq_spell's STR arm shares it. `dirty` is the record's
 * escape bit: 1 sends the span to the slow arm. */
static TQ_ALWAYS int tq_spell_str(const char* p, uint32_t len, const char* end, int dirty,
                                  yep_tq_tok* t) {
    if (dirty) {
        return 0;
    }
    t->tp = p;
    t->tl = len;
    t->quoted = 1;
    t->esc = 0;
    t->wide = (size_t)(end - p) >= 16u;
    return 1;
}

/* The FAST spelling — the shapes every real document is made of, answered
 * without a call: the four literal classes the record kind IS (#1935: the
 * walk validated `true`/`false`/`null` byte for byte and an INT span's
 * JSON digit grammar at record time, so no byte is re-derived) and a
 * string whose record's escape bit is clear (the fact the materializer
 * records per node). Returns 0 for the slow arm: a FLOAT (its
 * shortest-round-trip spelling is the printer's, not the source's) and a
 * span whose record carries an escape (the SSOT rules there, never this
 * route's guess). */
static TQ_ALWAYS int tq_spell(uint8_t kind, const char* p, uint32_t len, const char* end,
                              const uint8_t* esc_bits, size_t idx, yep_tq_tok* t) {
    switch (kind) {
    case YEP_T_NULL:
        t->tp = tq_null;
        t->tl = 4;
        t->quoted = 0;
        t->esc = 0;
        t->wide = 1;
        return 1;
    case YEP_T_TRUE:
        t->tp = tq_true;
        t->tl = 4;
        t->quoted = 0;
        t->esc = 0;
        t->wide = 1;
        return 1;
    case YEP_T_FALSE:
        t->tp = tq_false;
        t->tl = 5;
        t->quoted = 0;
        t->esc = 0;
        t->wide = 1;
        return 1;
    case YEP_T_INT:
        t->tp = p;
        t->tl = len;
        t->quoted = 0;
        t->esc = 0;
        t->wide = (size_t)(end - p) >= 16u;
        return 1;
    case YEP_T_STR:
        return tq_spell_str(p, len, end, tq_rec_dirty(esc_bits, idx), t);
    default:
        return 0;
    }
}

/* The SLOW spelling, out of line on purpose (#1935: the whole resolver
 * inlined at every scalar site was the code-size dead end — the
 * generation lanes lost 5-10% to the frame growth). A FLOAT rides
 * json_typed_token; a string whose record carries an escape rides the fact SSOT:
 * clean (a dirty byte the walk's own grammar cannot produce) stays raw
 * quoted, a span with no backslash is the escape loop over the raw span, a
 * span with one decodes into its slot's scratch first (the DOM's arena
 * arm) and the fact decides raw or loop over the DECODED bytes. Returns 0
 * only on a scratch allocation failure (oom set). */
static int tq_spell_slow(yep_tq* c, int slot, uint8_t kind, const char* p, uint32_t len,
                         yep_tq_tok* t) {
    t->esc = 0;
    t->wide = 0; /* the scratch/decoded/float spans never over-copy */
    if (kind == YEP_T_FLOAT) {
        const char* tp = NULL;
        uint32_t tl = 0;
        int quoted = 0;
        if (json_typed_token(c->w, YEPTRIS_TAG_FLOAT, p, len, c->numbuf[slot], &tp, &tl, &quoted)) {
            t->tp = tp;
            t->tl = tl;
            t->quoted = (uint8_t)quoted;
            return 1;
        }
        /* the resolver declined: the span rides quoted through the loop
         * (the materializer leaves json_clean 0 on typed nodes) */
        t->tp = p;
        t->tl = len;
        t->quoted = 0;
        t->esc = 1;
        return 1;
    }
    if (yep_scan_json_clean(p, len)) {
        t->tp = p;
        t->tl = len;
        t->quoted = 1;
        return 1;
    }
    if (memchr(p, '\\', len) == NULL) {
        t->tp = p;
        t->tl = len;
        t->quoted = 0;
        t->esc = 1; /* a non-escape dirty byte: the loop over the raw span */
        return 1;
    }
    {
        /* the escaped span: decode (the DOM's arena arm), then the fact
         * decides raw or loop over the DECODED bytes */
        uint32_t off = (uint32_t)(size_t)(p - c->src);
        char* dst = tq_scratch(c, slot, len);
        if (dst == NULL) {
            c->w->oom = 1;
            return 0;
        }
        uint32_t n = yep_finish_double_into(c->src, off, off + len, dst, len);
        t->tp = dst;
        t->tl = n;
        if (yep_scan_json_clean(dst, n)) {
            t->quoted = 1;
            t->esc = 0;
        } else {
            t->quoted = 0;
            t->esc = 1;
        }
        return 1;
    }
}

/* Writes a clean token at q ([quotes] + span) and returns the advanced
 * cursor. The caller holds the room (tq_room) for the token's bound.
 * The span copy is the branchless over-copy where the token proves 16
 * readable bytes (a short span reads a 16-byte window and writes it
 * whole, advancing by the span's length — the spill stays inside the
 * TQ_SLACK the cursor's q_end holds back); 17..32 bytes copy twice from
 * within the span itself (no slack needed, no call); longer spans and
 * the slow arm's scratch spans take wr_copy's exact copy. The old
 * length ladder branched 2..5 ways per span on a corpus whose string
 * lengths mix 4..21. */
static TQ_ALWAYS char* tq_put(char* q, const yep_tq_tok* t) {
    uint32_t n = t->tl;
    if (t->quoted) {
        *q++ = '"';
    }
    if (n != 0) {
        if (n < 16u && t->wide) {
            memcpy(q, t->tp, 16);
        } else if (n >= 16u && n <= 32u) {
            memcpy(q, t->tp, 16);
            if (n > 16u) {
                memcpy(q + n - 16u, t->tp + n - 16u, 16);
            }
        } else {
            wr_copy(q, t->tp, n);
        }
        q += n;
    }
    if (t->quoted) {
        *q++ = '"';
    }
    return q;
}

/* The token's last byte (the writer's one-byte history, dry-safe: every
 * caller here is wet). */
static inline char tq_last(const yep_tq_tok* t) {
    return (t->quoted || t->tl == 0) ? '"' : t->tp[t->tl - 1];
}

/* The cursor's grow door: syncs the writer's length, takes the writer's
 * own reservation (wr_grow may move the buffer), and rebases the cursor.
 * Returns 0 on oom with the writer's length synced. Out of line: the hot
 * path tests the cursor against q_end in one compare and never enters. */
static YEP_NOINLINE int tq_refit(yep_writer* w, size_t len, size_t total, char** qp, char** q,
                                 char** q_end) {
    w->len = len;
    /* total + TQ_SLACK: the rebased q_end holds the slack back, so the
     * grown buffer must carry the token's bound PLUS the over-copy
     * spill (the hot path's own room test already compares against the
     * slacked q_end; this door is the only place wr_grow answers) */
    if (!tq_room(w, total + TQ_SLACK)) {
        return 0;
    }
    *qp = w->p;
    *q = w->p + w->len;
    *q_end = w->p + w->cap - 1 - TQ_SLACK;
    return 1;
}

/* The escape loop's door: its writer primitives (wr_put / wr_byte, the
 * reservation door) own w->len, w->p and w->last while it runs, so the
 * cursor syncs out around it and the caller reloads. Returns 0 when the
 * writer's oom is set. */
static YEP_NOINLINE int tq_esc_write(yep_writer* w, size_t len, char last, const char* tp,
                                     uint32_t tl) {
    w->len = len;
    w->last = last;
    w->reserve = 0; /* the cursor's room is spent; the primitives refill */
    emit_dq_json(w, tp, tl);
    return !w->oom;
}

size_t yep_emit_json_tape(yep_emitter* em, const yeptris_json_tape* t, const uint8_t* esc_bits,
                          int* declined) {
    yep_writer* w = &em->w;
    *declined = 0;
    if (t == NULL || t->recs == NULL || t->_src == NULL || t->count < 2 || !w->json ||
        w->json_pretty || esc_bits == NULL) {
        *declined = 1; /* a column-primary/legacy tape, or not this lane */
        return 0;
    }
    /* the run init (yep_emit_run's JSON lane): one wet pass, the fold
     * machinery unarmed (skip_col), the clean_only walk's ASCII fact */
    w->dry = 0;
    w->len = 0;
    w->reserve = 0;
    w->last = 0;
    w->force_flow = 0;
    w->flushed = 0;
    w->sink_aborted = 0;
    w->col = 0;
    w->sc_i = 0;
    w->skip_col = 1;
    w->doc_ascii = 1;
    yep_nametab_clear(&em->canon_names);

    yep_tq c;
    c.w = w;
    c.src = (const char*)t->_src;
    c.src_end = c.src + t->_srclen; /* the bounded word loads' window */
    c.sys = em->doc->sys != NULL ? em->doc->sys : yep_system_allocator();
    memset(c.heap, 0, sizeof(c.heap));
    memset(c.heap_cap, 0, sizeof(c.heap_cap));

    const yeptris_tape_rec* recs = t->recs;
    const size_t count = t->count;
    const char* src = c.src;
    const char* src_end = c.src_end;
    const int compact = w->json_compact;
    uint8_t lvl[YEP_JSON_WALK_DEPTH]; /* the SAVED parent flags (a push writes one) */
    int depth = -1;
    uint8_t cur = 0; /* the current level's flags (== lvl[depth] while depth >= 0) */
    int root_scalar = 0;
    const uint32_t sep_len = compact ? 1u : 2u;
    const uint32_t colon_len = compact ? 1u : 2u;
    /* the walk's cursor (#1935): the writer's length, capacity, last byte
     * and reservation live in registers between tokens — they sync to the
     * writer at the grow door (tq_refit) and around the escape loop
     * (tq_esc_write), and once at the exit. The terminator's slot is the
     * bound: q_end = p + cap - 1 (wr_put_raw's own law). */
    char* qp = w->p;
    char* q = qp;
    char* q_end = qp + w->cap - 1 - TQ_SLACK;
    char last = 0;

    for (size_t i = 1; i < count; i++) {
        yeptris_tape_rec r = recs[i];
        uint8_t kind = TQ_KIND(r);
        uint32_t len = TQ_LEN(r);
        const char* p = src + TQ_OFF(r);
        /* the walk's token set only (tq_rec_ok): a DOC record past the
         * head, a NUM span (the lenient public entry's deferred
         * contract — never a document), a kind past the enum, the CONT
         * marker (a >= 16 MiB token) all belong to other routes */
        if (!tq_rec_ok(kind, len) && kind != YEP_T_MAP_OPEN && kind != YEP_T_SEQ_OPEN &&
            kind != YEP_T_CLOSE) {
            *declined = 1;
            goto decline;
        }
        switch (kind) {
        case YEP_T_MAP_OPEN:
        case YEP_T_SEQ_OPEN: {
            /* the value position in a map (its key wrote the separator)
             * or an item (the separator rides here) */
            uint32_t pre = 0;
            if (depth < 0) {
                /* the root */
            } else if (cur & TQ_MAP) {
                if (!(cur & TQ_KEY)) {
                    *declined = 1; /* a container at KEY position: the DOM's
                                    * explicit "? key : " form is the generic walk's */
                    goto decline;
                }
                /* a map VALUE: the key took the separator */
            } else if (cur & TQ_HAS) {
                pre = sep_len;
            }
            if ((size_t)depth + 1 >= sizeof(lvl)) {
                *declined = 1; /* deeper than the walk's bound: not our tape */
                goto decline;
            }
            size_t total = (size_t)pre + 1u;
            if ((size_t)(q_end - q) < total &&
                !tq_refit(w, (size_t)(q - qp), total, &qp, &q, &q_end)) {
                goto oom_only;
            }
            if (pre > 0) {
                q = tq_sep(q, sep_len);
            }
            *q = (kind == YEP_T_MAP_OPEN) ? '{' : '[';
            last = *q;
            q++;
            if (depth >= 0) {
                lvl[depth] = cur; /* the parent's flags: the close restores them */
            }
            depth++;
            cur = (kind == YEP_T_MAP_OPEN) ? TQ_MAP : 0u;
            break;
        }
        case YEP_T_CLOSE: {
            if (depth < 0) {
                *declined = 1;
                goto decline;
            }
            if (cur & TQ_KEY) {
                /* a map's odd child (a key without its value): the
                 * materializer's MAP_END law owns that node's spelling
                 * (an empty implicit scalar, not a JSON null) — the
                 * tree walk decides, never a hand mirror here. No
                 * strict parse produces it. */
                *declined = 1;
                goto decline;
            }
            if ((size_t)(q_end - q) < 1u && !tq_refit(w, (size_t)(q - qp), 1u, &qp, &q, &q_end)) {
                goto oom_only;
            }
            *q = (cur & TQ_MAP) ? '}' : ']';
            last = *q;
            q++;
            depth--;
            if (depth >= 0) {
                cur = (uint8_t)((lvl[depth] | TQ_HAS) & ~TQ_KEY);
            }
            break;
        }
        default: {
            /* a scalar record: key, value, or item */
            int at_key = (depth >= 0 && (cur & (TQ_MAP | TQ_KEY)) == TQ_MAP);
            if (kind == YEP_T_STR && at_key) {
                yep_tq_tok k = {NULL, 0, 0, 0, 0};
                if (!tq_spell_str(p, len, src_end, tq_rec_dirty(esc_bits, i), &k) &&
                    !tq_spell_slow(&c, TQ_SLOT_TOKEN, kind, p, len, &k)) {
                    goto oom;
                }
                if (k.esc) {
                    /* the key's own escape loop: [sep] then the quoted key */
                    uint32_t pre = (cur & TQ_HAS) ? sep_len : 0u;
                    if ((size_t)(q_end - q) < pre &&
                        !tq_refit(w, (size_t)(q - qp), pre, &qp, &q, &q_end)) {
                        goto oom_only;
                    }
                    if (pre > 0) {
                        q = tq_sep(q, sep_len);
                    }
                    if (!tq_esc_write(w, (size_t)(q - qp), pre > 0 ? q[-1] : last, k.tp, k.tl)) {
                        goto oom_only;
                    }
                    qp = w->p;
                    q = qp + w->len;
                    q_end = qp + w->cap - 1 - TQ_SLACK;
                    last = w->last;
                    if ((size_t)(q_end - q) < colon_len &&
                        !tq_refit(w, (size_t)(q - qp), colon_len, &qp, &q, &q_end)) {
                        goto oom_only;
                    }
                    q = tq_colon(q, colon_len);
                    last = ':';
                    cur |= TQ_KEY;
                    break;
                }
                /* the fused pair: a scalar value record follows — write
                 * [sep] "key": value as ONE token; a container value
                 * writes the prefix and the next record takes over.
                 * The token starts zeroed: it is read only under `fused`,
                 * which tq_spell alone raises — a flow MSVC's C4701
                 * cannot follow (the windows CI leg builds /W4 /WX) */
                int fused = 0;
                yep_tq_tok v = {NULL, 0, 0, 0, 0};
                if (i + 1 < count) {
                    yeptris_tape_rec rv = recs[i + 1];
                    uint8_t vkind = TQ_KIND(rv);
                    if (tq_rec_ok(vkind, TQ_LEN(rv))) {
                        /* a scalar value only (tq_rec_ok): a container
                         * writes its own opener, a close is the odd
                         * child, anything else declines at the next
                         * head. Its OWN scratch slot (see yep_tq) */
                        if (!tq_spell(vkind, src + TQ_OFF(rv), TQ_LEN(rv), src_end, esc_bits, i + 1,
                                      &v) &&
                            !tq_spell_slow(&c, TQ_SLOT_PAIR, vkind, src + TQ_OFF(rv), TQ_LEN(rv),
                                           &v)) {
                            goto oom;
                        }
                        fused = 1;
                    }
                }
                uint32_t pre = ((cur & TQ_HAS) ? sep_len : 0u) + k.tl + 2u + colon_len;
                uint32_t total = pre + (fused ? v.tl + (v.quoted ? 2u : 0u) : 0u);
                if ((size_t)(q_end - q) < total &&
                    !tq_refit(w, (size_t)(q - qp), total, &qp, &q, &q_end)) {
                    goto oom_only;
                }
                if (cur & TQ_HAS) {
                    q = tq_sep(q, sep_len);
                }
                q = tq_put(q, &k);
                q = tq_colon(q, colon_len);
                if (fused && !v.esc) {
                    q = tq_put(q, &v);
                    last = tq_last(&v);
                    cur = (uint8_t)((cur | TQ_HAS) & ~TQ_KEY);
                    i++; /* the value record is consumed */
                    break;
                }
                last = ':';
                if (fused) {
                    if (!tq_esc_write(w, (size_t)(q - qp), last, v.tp, v.tl)) {
                        goto oom_only;
                    }
                    qp = w->p;
                    q = qp + w->len;
                    q_end = qp + w->cap - 1 - TQ_SLACK;
                    last = w->last;
                    cur = (uint8_t)((cur | TQ_HAS) & ~TQ_KEY);
                    i++;
                    break;
                }
                cur |= TQ_KEY;
                break;
            }
            /* a value (its key wrote the separator) or an item */
            if (depth >= 0 && (cur & TQ_MAP) && !(cur & TQ_KEY)) {
                *declined = 1; /* a non-string key: the explicit "? key : "
                                form is the generic walk's (never this route) */
                goto decline;
            }
            yep_tq_tok v = {NULL, 0, 0, 0, 0};
            if (!tq_spell(kind, p, len, src_end, esc_bits, i, &v) &&
                !tq_spell_slow(&c, TQ_SLOT_TOKEN, kind, p, len, &v)) {
                goto oom;
            }
            uint32_t pre = 0;
            if (depth < 0) {
                /* a scalar root is one record: anything after it is not
                 * this document (the check rides the arm, not the loop
                 * head — the head test priced every record) */
                root_scalar = 1;
                if (i + 1 < count) {
                    *declined = 1;
                    goto decline;
                }
            } else if (!(cur & TQ_MAP) && (cur & TQ_HAS)) {
                pre = sep_len;
            }
            size_t total = (size_t)pre + v.tl + 2u;
            if ((size_t)(q_end - q) < total &&
                !tq_refit(w, (size_t)(q - qp), total, &qp, &q, &q_end)) {
                goto oom_only;
            }
            if (pre > 0) {
                q = tq_sep(q, sep_len);
            }
            if (v.esc) {
                if (!tq_esc_write(w, (size_t)(q - qp), pre > 0 ? q[-1] : last, v.tp, v.tl)) {
                    goto oom_only;
                }
                qp = w->p;
                q = qp + w->len;
                q_end = qp + w->cap - 1 - TQ_SLACK;
                last = w->last;
            } else {
                q = tq_put(q, &v);
                last = tq_last(&v);
            }
            if (depth >= 0) {
                cur = (uint8_t)((cur | TQ_HAS) & ~TQ_KEY);
            }
            break;
        }
        }
    }
    if (depth >= 0) {
        *declined = 1; /* an unbalanced tape: not this route's document */
        goto decline;
    }
    /* the run-end law: a collection root closes with a newline */
    if (!root_scalar && last != '\n') {
        if ((size_t)(q_end - q) < 1u && !tq_refit(w, (size_t)(q - qp), 1u, &qp, &q, &q_end)) {
            goto oom_only;
        }
        *q++ = '\n';
        last = '\n';
    }
    w->len = (size_t)(q - qp);
    w->last = last;
    w->reserve = (size_t)(q_end - q);
    tq_scratch_release(&c);
    return w->len;
decline:
    tq_scratch_release(&c);
    w->len = 0;
    return 0;
oom:
    w->len = (size_t)(q - qp);
    w->last = last;
oom_only:
    /* the writer's one door (wr_oom's law, writer.c): oom means "count
     * on, touch nothing", and the primitives consult w->reserve BEFORE
     * w->oom — so a reservation left standing behind a refused write is a
     * write past the buffer. The cursor's room is spent here. */
    w->reserve = 0;
    tq_scratch_release(&c);
    w->oom = 1;
    return 0;
}
