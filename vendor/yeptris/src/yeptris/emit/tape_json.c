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
 *   - typed tokens ride json_typed_token (the #739 resolver both walks
 *     share: same predicates, same printer); a declined token quotes its
 *     span through the escape loop, exactly like the json_clean=0 node
 *     the materializer would record for it;
 *   - strings take the raw quote+memcpy+quote write when
 *     yep_scan_json_clean proves the span (the fact the materializer
 *     records per node), the escape loop otherwise; an escaped source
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
 * scratch that lives to the walk's end. */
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
} yep_tq;

/* A resolved JSON token: [quotes] tp[0..tl) [quotes] through one
 * reservation, or esc = the span rides emit_dq_json's escape loop.
 * numbuf is the token's OWN storage for a re-spelled number (48 bytes,
 * json_typed_token's scratch contract: the 39-byte strtod copy + NUL,
 * then the spelling): the float arm prints into the caller's buffer and
 * points tp at it, and the write happens in the CALLER's frame, after
 * tq_resolve has returned — a buffer local to tq_resolve died there
 * (stack-use-after-return: garbage digits on the Linux Debug builds;
 * found by the #1829 byte-equality pin). tp points into numbuf, at
 * the source span, or at a static word — whichever outlives the token. */
typedef struct yep_tq_tok {
    const char* tp;
    uint32_t tl;
    int quoted;
    int esc;
    char numbuf[48];
} yep_tq_tok;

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

/* The reservation stays honest after a direct write (the #739 lane-1
 * law): the escape loop's wr_put consults w->reserve between tokens. */
static void tq_commit(yep_writer* w, size_t total, char last) {
    w->reserve = total <= w->reserve ? w->reserve - total : 0;
    w->len += total;
    w->last = last;
}

/* The separator / colon writers: one or two bytes by store (the lengths
 * stay in the reservation arithmetic as sep_len / colon_len). */
static inline char* tq_sep(char* q, int compact) {
    *q++ = ',';
    if (!compact) {
        *q++ = ' ';
    }
    return q;
}

static inline char* tq_colon(char* q, int compact) {
    *q++ = ':';
    if (!compact) {
        *q++ = ' ';
    }
    return q;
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

/* Resolves one scalar record to its JSON spelling (the header's
 * contract). Returns 0 only on a scratch allocation failure (oom set). */
static int tq_resolve(yep_tq* c, int slot, uint8_t kind, const char* p, uint32_t len,
                      yep_tq_tok* t) {
    /* The record's kind IS the spelling for the four token classes the
     * walk validated at record time (#1935): tape.c's literal arm matched
     * `true`/`false`/`null` byte for byte and checked the boundary, and its
     * digits-only arm (strict_nums=1 — this route's only producer,
     * parse_json's clean walk) proved an INT record to be exactly JSON's
     * -?(0|[1-9][0-9]*). json_typed_token re-derived both — the bool's
     * 8-word case-insensitive scan and json_int_token's digit loop were
     * 11% of the medium generation lane — to answer what the kind already
     * says; the DOM walk it must match writes the same bytes (the
     * materializer's node carries the literal's own text, and its INT arm
     * keeps JSON-shaped source text raw). FLOAT still rides the resolver:
     * its shortest-round-trip spelling is the printer's, not the source's. */
    switch (kind) {
    case YEP_T_NULL:
        t->tp = "null";
        t->tl = 4;
        t->quoted = 0;
        t->esc = 0;
        return 1;
    case YEP_T_TRUE:
        t->tp = "true";
        t->tl = 4;
        t->quoted = 0;
        t->esc = 0;
        return 1;
    case YEP_T_FALSE:
        t->tp = "false";
        t->tl = 5;
        t->quoted = 0;
        t->esc = 0;
        return 1;
    case YEP_T_INT:
        t->tp = p;
        t->tl = len;
        t->quoted = 0;
        t->esc = 0;
        return 1;
    default:
        break;
    }
    if (kind == YEP_T_FLOAT) {
        const char* tp = NULL;
        uint32_t tl = 0;
        int quoted = 0;
        if (json_typed_token(c->w, YEPTRIS_TAG_FLOAT, p, len, t->numbuf, &tp, &tl, &quoted)) {
            t->tp = tp;
            t->tl = tl;
            t->quoted = quoted;
            t->esc = 0;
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
    if (yep_scan_json_clean_bounded(p, len, c->src_end)) {
        t->tp = p;
        t->tl = len;
        t->quoted = 1;
        t->esc = 0;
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

/* Writes `pre` (the separator + key + colon bytes already assembled at
 * w->p + w->len) plus the token through one reservation. pre_len = the
 * prefix length; the prefix bytes are the caller's (written before the
 * token through the same cursor). esc tokens commit the prefix and ride
 * the loop. */
static inline int tq_write_tok(yep_tq* c, char* q, uint32_t pre_len, const yep_tq_tok* t) {
    yep_writer* w = c->w;
    if (t->esc) {
        tq_commit(w, pre_len, pre_len > 0 ? q[-1] : w->last);
        emit_dq_json(w, t->tp, t->tl);
        return 1;
    }
    uint32_t total = pre_len + t->tl + (t->quoted ? 2u : 0u);
    /* the prefix bytes sit at q already (room was taken for them); the
     * token's bytes follow in the same reservation when the room covers
     * the whole — the caller reserved pre + the token's bound */
    if (t->quoted) {
        *q++ = '"';
    }
    if (t->tl > 0) {
        wr_copy(q, t->tp, t->tl);
        q += t->tl;
    }
    if (t->quoted) {
        *q++ = '"';
    }
    tq_commit(w, total, (t->quoted || t->tl == 0) ? '"' : t->tp[t->tl - 1]);
    return 1;
}

size_t yep_emit_json_tape(yep_emitter* em, const yeptris_json_tape* t, int* declined) {
    yep_writer* w = &em->w;
    *declined = 0;
    if (t == NULL || t->recs == NULL || t->_src == NULL || t->count < 2 || !w->json ||
        w->json_pretty) {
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
    const char* src = c.src;
    uint8_t lvl[YEP_JSON_WALK_DEPTH];
    int depth = -1;
    int root_scalar = 0;
    const uint32_t sep_len = w->json_compact ? 1u : 2u;
    const uint32_t colon_len = w->json_compact ? 1u : 2u;

    for (size_t i = 1; i < t->count; i++) {
        yeptris_tape_rec r = recs[i];
        uint8_t kind = TQ_KIND(r);
        uint32_t len = TQ_LEN(r);
        const char* p = src + TQ_OFF(r);
        char* q;
        /* the walk's token set only (tq_rec_ok): a DOC record past the
         * head, a NUM span (the lenient public entry's deferred
         * contract — never a document), a kind past the enum, the CONT
         * marker (a >= 16 MiB token) all belong to other routes; and a
         * scalar root is one record — anything after it is not this
         * document */
        if (!tq_rec_ok(kind, len) && kind != YEP_T_MAP_OPEN && kind != YEP_T_SEQ_OPEN &&
            kind != YEP_T_CLOSE) {
            *declined = 1;
            goto decline;
        }
        if (root_scalar && i > 1) {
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
            } else if (lvl[depth] & TQ_MAP) {
                if (!(lvl[depth] & TQ_KEY)) {
                    *declined = 1; /* a container at KEY position: the DOM's
                                    explicit "? key : " form is the generic walk's */
                    goto decline;
                }
                /* a map VALUE: the key took the separator */
            } else if (lvl[depth] & TQ_HAS) {
                pre = sep_len;
            }
            if ((size_t)depth + 1 >= sizeof(lvl)) {
                *declined = 1; /* deeper than the walk's bound: not our tape */
                goto decline;
            }
            if (!tq_room(w, (size_t)pre + 1u)) {
                goto oom;
            }
            q = w->p + w->len;
            if (pre > 0) {
                q = tq_sep(q, w->json_compact);
            }
            *q = (kind == YEP_T_MAP_OPEN) ? '{' : '[';
            tq_commit(w, (size_t)pre + 1u, *q);
            depth++;
            lvl[depth] = (kind == YEP_T_MAP_OPEN) ? TQ_MAP : 0u;
            break;
        }
        case YEP_T_CLOSE: {
            if (depth < 0) {
                *declined = 1;
                goto decline;
            }
            if (lvl[depth] & TQ_KEY) {
                /* a map's odd child (a key without its value): the
                 * materializer's MAP_END law owns that node's spelling
                 * (an empty implicit scalar, not a JSON null) — the
                 * tree walk decides, never a hand mirror here. No
                 * strict parse produces it. */
                *declined = 1;
                goto decline;
            }
            if (!tq_room(w, 1u)) {
                goto oom;
            }
            q = w->p + w->len;
            *q = (lvl[depth] & TQ_MAP) ? '}' : ']';
            tq_commit(w, 1u, *q);
            depth--;
            if (depth >= 0) {
                lvl[depth] = (uint8_t)((lvl[depth] | TQ_HAS) & ~TQ_KEY);
            }
            break;
        }
        default: {
            /* a scalar record: key, value, or item */
            int at_key = (depth >= 0 && (lvl[depth] & TQ_MAP) != 0 && (lvl[depth] & TQ_KEY) == 0);
            if (kind == YEP_T_STR && at_key) {
                yep_tq_tok k;
                if (!tq_resolve(&c, TQ_SLOT_TOKEN, kind, p, len, &k)) {
                    goto oom;
                }
                if (k.esc) {
                    /* the key's own escape loop: [sep] then the quoted key */
                    uint32_t pre = (lvl[depth] & TQ_HAS) ? sep_len : 0u;
                    if (!tq_room(w, pre)) {
                        goto oom;
                    }
                    q = w->p + w->len;
                    if (pre > 0) {
                        (void)tq_sep(q, w->json_compact);
                    }
                    tq_commit(w, pre, ',');
                    emit_dq_json(w, k.tp, k.tl);
                    if (!tq_room(w, colon_len)) {
                        goto oom;
                    }
                    q = w->p + w->len;
                    (void)tq_colon(q, w->json_compact);
                    tq_commit(w, colon_len, ':');
                    lvl[depth] |= TQ_KEY;
                    break;
                }
                /* the fused pair: a scalar value record follows — write
                 * [sep] "key": value as ONE token; a container value
                 * writes the prefix and the next record takes over.
                 * The token starts zeroed: it is read only under `fused`,
                 * which tq_resolve alone raises — a flow MSVC's C4701
                 * cannot follow (the windows CI leg builds /W4 /WX) */
                int fused = 0;
                yep_tq_tok v = {NULL, 0, 0, 0, {0}};
                if (i + 1 < t->count) {
                    yeptris_tape_rec rv = recs[i + 1];
                    uint8_t vkind = TQ_KIND(rv);
                    if (tq_rec_ok(vkind, TQ_LEN(rv))) {
                        /* a scalar value only (tq_rec_ok): a container
                         * writes its own opener, a close is the odd
                         * child, anything else declines at the next
                         * head. Its OWN scratch slot (see yep_tq) */
                        if (!tq_resolve(&c, TQ_SLOT_PAIR, vkind, src + TQ_OFF(rv), TQ_LEN(rv),
                                        &v)) {
                            goto oom;
                        }
                        fused = 1;
                    }
                }
                uint32_t pre = ((lvl[depth] & TQ_HAS) ? sep_len : 0u) + k.tl + 2u + colon_len;
                uint32_t total = pre + (fused ? v.tl + (v.quoted ? 2u : 0u) : 0u);
                if (!tq_room(w, total)) {
                    goto oom;
                }
                q = w->p + w->len;
                char* qs = q;
                if (lvl[depth] & TQ_HAS) {
                    q = tq_sep(q, w->json_compact);
                }
                *q++ = '"';
                if (k.tl > 0) {
                    wr_copy(q, k.tp, k.tl);
                    q += k.tl;
                }
                *q++ = '"';
                q = tq_colon(q, w->json_compact);
                if (fused && !v.esc) {
                    tq_write_tok(&c, q, (uint32_t)(q - qs), &v);
                    lvl[depth] = (uint8_t)((lvl[depth] | TQ_HAS) & ~TQ_KEY);
                    i++; /* the value record is consumed */
                    break;
                }
                tq_commit(w, (uint32_t)(q - qs), ':');
                if (fused) {
                    emit_dq_json(w, v.tp, v.tl);
                    lvl[depth] = (uint8_t)((lvl[depth] | TQ_HAS) & ~TQ_KEY);
                    i++;
                    break;
                }
                lvl[depth] |= TQ_KEY;
                break;
            }
            /* a value (its key wrote the separator) or an item */
            if (depth >= 0 && (lvl[depth] & TQ_MAP) && !(lvl[depth] & TQ_KEY)) {
                *declined = 1; /* a non-string key: the explicit "? key : "
                                form is the generic walk's (never this route) */
                goto decline;
            }
            yep_tq_tok v;
            if (!tq_resolve(&c, TQ_SLOT_TOKEN, kind, p, len, &v)) {
                goto oom;
            }
            uint32_t pre = 0;
            if (depth < 0) {
                root_scalar = 1;
            } else if (!(lvl[depth] & TQ_MAP) && (lvl[depth] & TQ_HAS)) {
                pre = sep_len;
            }
            if (!tq_room(w, (size_t)pre + v.tl + 2u)) {
                goto oom;
            }
            q = w->p + w->len;
            if (pre > 0) {
                q = tq_sep(q, w->json_compact);
            }
            tq_write_tok(&c, q, pre, &v);
            if (depth >= 0) {
                lvl[depth] = (uint8_t)((lvl[depth] | TQ_HAS) & ~TQ_KEY);
            }
            break;
        }
        }
        if (w->oom) {
            goto oom;
        }
    }
    if (depth >= 0) {
        *declined = 1; /* an unbalanced tape: not this route's document */
        goto decline;
    }
    /* the run-end law: a collection root closes with a newline */
    if (!root_scalar && w->last != '\n') {
        if (!tq_room(w, 1u)) {
            goto oom;
        }
        w->p[w->len++] = '\n';
        w->last = '\n';
        w->reserve = w->reserve > 0 ? w->reserve - 1 : 0;
    }
    tq_scratch_release(&c);
    return w->len;
decline:
    tq_scratch_release(&c);
    w->len = 0;
    return 0;
oom:
    tq_scratch_release(&c);
    w->oom = 1;
    return 0;
}
