/* tape.c — the compact JSON tape (TODO.restructure/85, v2 records).
 *
 * The strict fused walk drives: one THREE-column record per token
 * (kind byte, off, len) — bools encode in the kind, container links
 * ride the off column, numbers record spans only (the lean shape scan
 * validates; yeptris_tape_convert materializes). Strings stay
 * zero-copy spans. The record budget derives from the input length —
 * every token consumes at least one input byte — so len+2 slots
 * suffice with no pre-pass.
 *
 * Route shape mirrors yeptris_parse_json: a gate-clean container root
 * fuses validation into the walk; everything else validates through
 * yep_json_document first (the error precedence json-suite-strict
 * pins), then builds. The walk's DONE delivers the root close as a
 * token; the root OPEN is synthesized here (walk_init consumes the
 * opener without emitting it). */

#include <stdlib.h>
#include <string.h>

#include <yeptris/tape.h>

#if defined(__GNUC__)
#define YEP_UNUSED_FN __attribute__((unused))
#else
#define YEP_UNUSED_FN
#endif

#ifndef YEP_TOKEN_CONTRACT_ROUTE
#define YEP_TOKEN_CONTRACT_ROUTE 0
#endif

#include "common/error.h"
#include "common/port.h"
#include "common/simd_text.h"
#include "encoding/encoding.h"
#include "memory/allocator.h"
#include "memory/carve.h"
#include "parse/keydup.h"
#include "parse/scalars.h"
#include "scan/json.h"
#include "tape_in.h"

typedef struct {
    yeptris_json_tape* t;
    size_t cap;
    uint32_t open[YEP_JSON_WALK_DEPTH]; /* record indices */
    int depth;
    int oom;
} tape_ctx;

static int rec_put(tape_ctx* c, uint8_t kind, uint32_t off, uint32_t len) {
    if (c->t->count >= c->cap) {
        c->oom = 1;
        return 0;
    }
    size_t i = c->t->count++;
    c->t->kinds[i] = kind;
    c->t->offs[i] = off;
    c->t->lens[i] = len;
    return 1;
}

size_t yep_json_tape_block_bytes(size_t len) {
    /* the record carve's payload: (len + 2) records (every token consumes
     * at least one input byte). 0 when the product would overflow. */
    if (len > SIZE_MAX - 2) {
        return 0;
    }
    size_t cap = len + 2;
    if (cap > SIZE_MAX / sizeof(yeptris_tape_rec)) {
        return 0;
    }
    return cap * sizeof(yeptris_tape_rec);
}

static YeptrisStatus tape_carve(yeptris_json_tape* t, size_t len, int with_recs) {
    size_t cap = len + 2;
    size_t off_o = (cap + 15) & ~(size_t)15;
    /* with_recs=0 (every column-built route): the interleaved record
     * region is not allocated at all — the strict route never touches
     * it, and carrying it made the block 17 bytes per input byte (the
     * #474 profile's madvise lane rode the free of the unused 8).
     * recs == NULL is the documented column-primary shape (tape.h).
     *
     * with_recs=1 (the record-primary routes: the lenient walk and the
     * DOM route's lazy tape): the carve reserves the RECORDS ALONE (8
     * bytes per input byte). The columns are the tape's lazy auxiliary
     * (yep_carve_aux, carved by yeptris_tape_columns on first touch):
     * reserving them together made the reservation 17 B/byte, past
     * libmalloc's large-cache budget under churn, so every parse
     * re-faulted the pages it touches (the carve's first-touch finding,
     * PERF-LEDGER 2026-12-14) and no consumer that never reads the
     * columns paid for them. */
    /* the hostile-size guard (the arena's law): on an ILP32 host a
     * length near the pointer space must FAIL the carve, not wrap the
     * reservation into a small block the walk then writes past */
    size_t pay;
    if (with_recs) {
        pay = yep_json_tape_block_bytes(len);
        if (pay == 0) {
            return YEPTRIS_ERROR_MEMORY;
        }
    } else {
        if (cap > (SIZE_MAX - off_o) / (2 * sizeof(uint32_t))) {
            return YEPTRIS_ERROR_MEMORY;
        }
        pay = off_o + 2 * cap * sizeof(uint32_t);
    }
    yep_carve* c;
    if (with_recs && t->_block != NULL && yep_carve_is_inline((const yep_carve*)t->_block)) {
        /* the caller pre-carved an inline record block in its own slab
         * (the small-JSON single-slab document route, #2016): bind the
         * storage it sized instead of allocating */
        c = (yep_carve*)t->_block;
        if (yep_carve_size(c) < pay) {
            return YEPTRIS_ERROR_MEMORY;
        }
    } else {
        c = yep_carve_reserve(pay);
        if (c == NULL) {
            return YEPTRIS_ERROR_MEMORY;
        }
    }
    char* block = (char*)yep_carve_ptr(c);
    t->_block = c;
    if (with_recs) {
        t->kinds = NULL;
        t->offs = NULL;
        t->lens = NULL;
        t->recs = (yeptris_tape_rec*)(void*)block;
    } else {
        t->kinds = (uint8_t*)block;
        t->offs = (uint32_t*)(void*)(block + off_o);
        t->lens = t->offs + cap;
        t->recs = NULL;
    }
    t->count = 0;
    t->int_min = 0;
    t->_rec_primary = 0;
    t->_cols_ready = 0;
    t->_long_key_known = 0;
    t->_long_key = 0;
    return YEPTRIS_OK;
}

/* The lazy column materialization (TODO.max-perf/07): records are the
 * primary storage on the lenient route; the column ABI materializes
 * from them on first touch. The column region is the tape's lazy
 * auxiliary carve (8+1 B/byte reserved only once a consumer asks for
 * the columns); the layout is derived from the RECORD carve's own size
 * (`cap`), so a reused scratch block keeps agreeing with the pointers
 * a prior materialization left behind. */
YEPTRIS_API int yeptris_tape_columns(yeptris_json_tape* t) {
    if (t == NULL || !t->_rec_primary || t->recs == NULL || t->_cols_ready) {
        return 0; /* column-primary (the strict route) or ready */
    }
    size_t cap = yep_carve_size(t->_block) / sizeof(yeptris_tape_rec);
    size_t off_o = (cap + 15) & ~(size_t)15;
    char* cols;
    if (t->kinds != NULL) {
        cols = (char*)t->kinds; /* a reused scratch tape: the aux is carved */
    } else {
        cols = (char*)yep_carve_aux(t->_block, off_o + 2 * cap * sizeof(uint32_t));
        if (cols == NULL) {
            return 1; /* allocation failure: the columns stay unmaterialized */
        }
    }
    t->kinds = (uint8_t*)cols;
    t->offs = (uint32_t*)(void*)(cols + off_o);
    t->lens = t->offs + cap;
    for (size_t i = 0; i < t->count; i++) {
        yeptris_tape_rec r = t->recs[i];
        t->lens[i] = (uint32_t)((r >> 8) & 0xFFFFFFu);
        t->offs[i] = (uint32_t)(r >> 32);
        t->kinds[i] = (uint8_t)(r & 0xFFu);
    }
    t->_cols_ready = 1;
    return 0;
}

/* Scalar roots: the walk needs an opener, so a bare root value
 * converts through the same kernels. */
static int tape_put_root_scalar(tape_ctx* c, const char* p, size_t len, size_t at) {
    char ch = p[at];
    if (ch == '"') {
        size_t i = at;
        size_t close = 0;
        int esc = 0;
        if (!yep_json_string(p, len, &i, &close, &esc)) {
            return 0;
        }
        return rec_put(c, YEP_T_STR, (uint32_t)(at + 1), (uint32_t)(close - at - 1));
    }
    if (ch == 't' || ch == 'f' || ch == 'n') {
        const char* word = ch == 't' ? "true" : (ch == 'f' ? "false" : "null");
        size_t i = at;
        if (!yep_json_literal(p, len, &i, word)) {
            return 0;
        }
        uint8_t kind = ch == 'n' ? YEP_T_NULL : (ch == 't' ? YEP_T_TRUE : YEP_T_FALSE);
        return rec_put(c, kind, (uint32_t)at, (uint32_t)(i - at));
    }
    size_t i = 0;
    int flt = 0;
    if (yep_json_number_shape(p + at, len - at, &i, &flt) == 0) {
        return 0;
    }
    return rec_put(c, flt ? YEP_T_FLOAT : YEP_T_INT, (uint32_t)at, (uint32_t)i);
}

/* One strict walk over p[open] -> records. Returns OK, MEMORY
 * (tape zeroed), or PARSE (walk rejected; tape zeroed).
 * check_tail: the fast route has no document validation, so it
 * rejects trailing garbage here.
 *
 * FUSED specialization of yep_json_walk_next: same states, same
 * rejects, byte for byte — but the token never crosses a call
 * boundary or a tok struct. Cursor, record count, and the
 * top-of-stack (kind/expect/open_at) ride in locals; the depth
 * arrays are only touched on push/pop. Columns write directly
 * (capacity is structurally sound: every record consumes at least
 * one input byte, and the carve holds len+2). yep_json_walk stays
 * the reference machine for DOM/push/pull; tape-diff (corpus + the
 * 2M fuzz parity) pins the equivalence. */
/* The punctuation inline (the simdjson tape-builder lesson): after a
 * value or a key, the next token is a comma/colon or the close —
 * consume it inline instead of paying a full loop iteration for a
 * one-byte state flip. Anything else (close, garbage) falls through
 * with the cursor parked for the main loop to judge. Whitespace here
 * is RFC 8259's set — tab included. */
static inline uint8_t tape_inline_punct(const char* p, size_t len, size_t* i, uint8_t want) {
    size_t j = *i;
    while (j < len && (p[j] == ' ' || p[j] == '\t' || p[j] == '\n' || p[j] == '\r')) {
        j++;
    }
    if (j < len && (uint8_t)p[j] == want) {
        *i = j + 1;
        return 1;
    }
    *i = j;
    return 0;
}

static YeptrisStatus tape_walk(const char* p, size_t len, size_t open, yeptris_json_tape* t,
                               int check_tail) {
    if (tape_carve(t, len, 0) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    uint8_t* kinds = t->kinds;
    uint32_t* offs = t->offs;
    uint32_t* lens = t->lens;
    size_t cap = len + 2;
    uint32_t open_at[YEP_JSON_WALK_DEPTH];
    uint8_t kind[YEP_JSON_WALK_DEPTH];

    size_t count = 0;
    kinds[0] = YEP_T_DOC;
    offs[0] = 0;
    lens[0] = 0;
    count = 1;

    uint8_t top_kind = p[open] == '[' ? 0 : 1;
    kinds[1] = top_kind ? YEP_T_MAP_OPEN : YEP_T_SEQ_OPEN;
    offs[1] = 0; /* the CLOSE arm writes the link */
    lens[1] = 0;
    uint32_t top_open = 1;
    count = 2;
    uint8_t top_expect = top_kind ? JW_KEY_OR_CLOSE : JW_VALUE_OR_CLOSE;
    int depth = 1;
    open_at[0] = top_open;
    kind[0] = top_kind;

    size_t i = open + 1;
    for (;;) {
        while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) {
            i++;
        }
        if (i >= len) {
            goto reject;
        }
        size_t at = i;
        char c = p[i];

        /* walker order: punctuation states first so a value arm cannot
         * fire in JW_COMMA_OR_CLOSE / JW_COLON ("[1 2]" is a reject).
         * Close is legal in COMMA_OR_CLOSE, so it falls through. */
        if (top_expect == JW_COLON) {
            if (c != ':') {
                goto reject;
            }
            top_expect = JW_VALUE;
            i = at + 1;
            continue;
        }
        if (top_expect == JW_COMMA_OR_CLOSE) {
            if (c == ',') {
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                i = at + 1;
                continue;
            }
            if (c != ']' && c != '}') {
                goto reject;
            }
            /* close falls through */
        }

        int key_slot = top_kind == 1 && (top_expect == JW_KEY_OR_CLOSE || top_expect == JW_KEY);

        if ((unsigned)(c - '0') <= 9u || c == '-') {
            if (key_slot) {
                goto reject;
            }
            int flt = 0;
            if (!yep_json_number_shape(p, len, &i, &flt)) {
                goto reject;
            }
            kinds[count] = flt ? YEP_T_FLOAT : YEP_T_INT;
            offs[count] = (uint32_t)at;
            lens[count] = (uint32_t)(i - at);
            count++;
            if (tape_inline_punct(p, len, &i, ',')) {
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                key_slot = top_kind ? 1 : 0;
            } else {
                top_expect = JW_COMMA_OR_CLOSE;
            }
            continue;
        }
        if (c == '"') {
            size_t close = 0;
            int esc = 0;
            if (!yep_json_string(p, len, &i, &close, &esc)) {
                goto reject;
            }
            kinds[count] = YEP_T_STR;
            offs[count] = (uint32_t)(at + 1);
            lens[count] = (uint32_t)(close - at - 1);
            count++;
            if (key_slot) { /* the key's colon, inline */
                if (tape_inline_punct(p, len, &i, ':')) {
                    top_expect = JW_VALUE;
                    key_slot = 0;
                } else {
                    top_expect = JW_COLON;
                }
            } else if (tape_inline_punct(p, len, &i, ',')) {
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                key_slot = top_kind ? 1 : 0;
            } else {
                top_expect = JW_COMMA_OR_CLOSE;
            }
            continue;
        }
        if (c == ']' || c == '}') {
            int want = c == ']' ? 0 : 1;
            if (top_kind != want ||
                (top_expect != JW_VALUE_OR_CLOSE && top_expect != JW_KEY_OR_CLOSE &&
                 top_expect != JW_COMMA_OR_CLOSE)) {
                goto reject;
            }
            kinds[count] = YEP_T_CLOSE;
            offs[count] = top_open; /* link to the OPEN */
            lens[count] = 0;
            offs[top_open] = (uint32_t)count; /* the OPEN's link back */
            count++;
            depth--;
            i = at + 1;
            if (depth == 0) {
                break;
            }
            top_kind = kind[depth - 1];
            top_expect = JW_COMMA_OR_CLOSE;
            top_open = open_at[depth - 1];
            key_slot = 0; /* never read before the comma resets it —
                             set anyway so the flag has one owner */
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth >= YEP_JSON_WALK_DEPTH) {
                goto reject;
            }
            if (key_slot) {
                goto reject;
            }
            /* spill current top, then push */
            kind[depth - 1] = top_kind;
            open_at[depth - 1] = top_open;
            top_kind = c == '[' ? 0 : 1;
            kinds[count] = c == '[' ? YEP_T_SEQ_OPEN : YEP_T_MAP_OPEN;
            offs[count] = 0; /* the matching CLOSE writes the link */
            lens[count] = 0;
            top_open = (uint32_t)count;
            count++;
            top_expect = top_kind ? JW_KEY_OR_CLOSE : JW_VALUE_OR_CLOSE;
            kind[depth] = top_kind;
            open_at[depth] = top_open;
            depth++;
            i = at + 1;
            continue;
        }
        if (c == 't' || c == 'f' || c == 'n') {
            /* packed literal compare: bounds-checked span first, then
             * one u32 load (false adds its 5th byte) */
            size_t wl = c == 'f' ? 5 : 4;
            if (at + wl > len) {
                goto reject;
            }
            uint32_t got4 = yep_load_le32(p + at);
            if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                         : c == 'n' ? 0x6C6C756Eu /* "null" */
                                    : 0x736C6166u /* "fals" */) ||
                (c == 'f' && p[at + 4] != 'e')) {
                goto reject;
            }
            if (at + wl < len) {
                char z = p[at + wl];
                if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                    z != '}' && z != ':') {
                    goto reject;
                }
            }
            kinds[count] = c == 'n' ? YEP_T_NULL : (c == 't' ? YEP_T_TRUE : YEP_T_FALSE);
            offs[count] = (uint32_t)at;
            lens[count] = (uint32_t)wl;
            count++;
            i = at + wl;
            if (tape_inline_punct(p, len, &i, ',')) {
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                key_slot = top_kind ? 1 : 0;
            } else {
                top_expect = JW_COMMA_OR_CLOSE;
            }
            continue;
        }
        goto reject;
    }
    if (check_tail) {
        size_t tail = i;
        while (tail < len &&
               (p[tail] == ' ' || p[tail] == '\t' || p[tail] == '\n' || p[tail] == '\r')) {
            tail++;
        }
        if (tail != len) {
            goto reject;
        }
    }
    if (count > cap) {
        goto mem;
    }
    t->count = count;
    t->_src = p;
    t->_srclen = len;
    return YEPTRIS_OK;

mem:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_MEMORY;
reject:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_PARSE;
}

/* The token-contract walk: consumes stage 1's positions — whitespace
 * is never scanned (a one-byte-typical gap check proves the residue
 * since the last token is whitespace), string interiors never appear
 * (yep_json_string stays the authority on closes, escapes, and raw
 * C0), numbers are span records via the shape scan. Same states and
 * rejects as the fused walk; tape-diff pins the equivalence. */
static YEP_UNUSED_FN YeptrisStatus tape_walk_idx(const char* p, size_t len, size_t open,
                                                 const uint32_t* idx, size_t nidx,
                                                 yeptris_json_tape* t) {
    if (tape_carve(t, len, 0) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    uint8_t* kinds = t->kinds;
    uint32_t* offs = t->offs;
    uint32_t* lens = t->lens;
    uint32_t open_at[YEP_JSON_WALK_DEPTH];
    uint8_t kind[YEP_JSON_WALK_DEPTH];

    size_t count = 0;
    kinds[0] = YEP_T_DOC;
    offs[0] = 0;
    lens[0] = 0;
    count = 1;

    uint8_t top_kind = p[open] == '[' ? 0 : 1;
    kinds[1] = top_kind ? YEP_T_MAP_OPEN : YEP_T_SEQ_OPEN;
    offs[1] = 0;
    lens[1] = 0;
    uint32_t top_open = 1;
    count = 2;
    uint8_t top_expect = top_kind ? JW_KEY_OR_CLOSE : JW_VALUE_OR_CLOSE;
    /* key_slot as a maintained flag: transitions update it, the loop
     * never recomputes (two compares per token saved) */
    int key_slot = top_kind ? 1 : 0;
    int depth = 1;
    open_at[0] = top_open;
    kind[0] = top_kind;

    size_t si = 0;
    while (si < nidx && idx[si] <= open) {
        si++; /* the root opener (and anything before it) is consumed */
    }
    size_t prev_end = open + 1;
    for (;;) {
        if (si >= nidx) {
            goto reject; /* EOF mid-structure */
        }
        size_t at = idx[si++];
        if (at >= len) {
            goto reject;
        }
        char c = p[at];
        /* no gap check: every byte class that could hide between
         * tokens is itself a token (dropped scalars are scalar-run
         * starts, raw C0 is a scalar — the state machine rejects
         * them); legal ws is simply invisible. Tabs are ws-class and
         * fall to the document path, exactly like the fused walk. */
        prev_end = at + 1;

        if (top_expect == JW_COLON) {
            if (c != ':') {
                goto reject;
            }
            top_expect = JW_VALUE;
            key_slot = 0; /* a value follows the colon */
            continue;
        }
        if (top_expect == JW_COMMA_OR_CLOSE) {
            if (c == ',') {
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                key_slot = top_kind ? 1 : 0;
                continue;
            }
            if (c != ']' && c != '}') {
                goto reject;
            }
        } else if (key_slot) {
            /* KEY position: a string or the container's close — the
             * value arms are unreachable, the chain short-circuits */
            if (c != '"' && c != ']' && c != '}') {
                goto reject;
            }
        }

        if ((unsigned)(c - '0') <= 9u || c == '-') {
            size_t i = at;
            int flt = 0;
            if (!yep_json_number_shape(p, len, &i, &flt)) {
                goto reject;
            }
            kinds[count] = flt ? YEP_T_FLOAT : YEP_T_INT;
            offs[count] = (uint32_t)at;
            lens[count] = (uint32_t)(i - at);
            count++;
            prev_end = i;
            top_expect = JW_COMMA_OR_CLOSE;
            continue;
        }
        if (c == '"') {
            size_t i = at;
            size_t close = 0;
            int esc = 0;
            if (!yep_json_string(p, len, &i, &close, &esc)) {
                goto reject;
            }
            kinds[count] = YEP_T_STR;
            offs[count] = (uint32_t)(at + 1);
            lens[count] = (uint32_t)(close - at - 1);
            count++;
            prev_end = i;
            top_expect = key_slot ? JW_COLON : JW_COMMA_OR_CLOSE;
            /* key_slot stays 1 through COLON — the value arm clears it */
            continue;
        }
        if (c == ']' || c == '}') {
            int want = c == ']' ? 0 : 1;
            if (top_kind != want ||
                (top_expect != JW_VALUE_OR_CLOSE && top_expect != JW_KEY_OR_CLOSE &&
                 top_expect != JW_COMMA_OR_CLOSE)) {
                goto reject;
            }
            kinds[count] = YEP_T_CLOSE;
            offs[count] = top_open;
            lens[count] = 0;
            offs[top_open] = (uint32_t)count;
            count++;
            depth--;
            if (depth == 0) {
                break;
            }
            top_kind = kind[depth - 1];
            top_expect = JW_COMMA_OR_CLOSE;
            top_open = open_at[depth - 1];
            key_slot = 0; /* never read before the comma resets it —
                             set anyway so the flag has one owner */
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth >= YEP_JSON_WALK_DEPTH) {
                goto reject;
            }
            kind[depth - 1] = top_kind;
            open_at[depth - 1] = top_open;
            top_kind = c == '[' ? 0 : 1;
            kinds[count] = c == '[' ? YEP_T_SEQ_OPEN : YEP_T_MAP_OPEN;
            offs[count] = 0;
            lens[count] = 0;
            top_open = (uint32_t)count;
            count++;
            top_expect = top_kind ? JW_KEY_OR_CLOSE : JW_VALUE_OR_CLOSE;
            key_slot = top_kind ? 1 : 0;
            kind[depth] = top_kind;
            open_at[depth] = top_open;
            depth++;
            continue;
        }
        if (c == 't' || c == 'f' || c == 'n') {
            size_t wl = c == 'f' ? 5 : 4;
            if (at + wl > len) {
                goto reject;
            }
            uint32_t got4 = yep_load_le32(p + at);
            if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                         : c == 'n' ? 0x6C6C756Eu /* "null" */
                                    : 0x736C6166u /* "fals" */) ||
                (c == 'f' && p[at + 4] != 'e')) {
                goto reject;
            }
            if (at + wl < len) {
                char z = p[at + wl];
                if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                    z != '}' && z != ':') {
                    goto reject;
                }
            }
            kinds[count] = c == 'n' ? YEP_T_NULL : (c == 't' ? YEP_T_TRUE : YEP_T_FALSE);
            offs[count] = (uint32_t)at;
            lens[count] = (uint32_t)wl;
            count++;
            prev_end = at + wl;
            top_expect = JW_COMMA_OR_CLOSE;
            key_slot = 0;
            continue;
        }
        goto reject;
    }
    /* trailing whitespace only */
    while (prev_end < len && (p[prev_end] == ' ' || p[prev_end] == '\t' || p[prev_end] == '\n' ||
                              p[prev_end] == '\r')) {
        prev_end++;
    }
    if (prev_end != len) {
        goto reject;
    }
    if (count > len + 2) {
        goto mem;
    }
    t->count = count;
    t->_src = p;
    t->_srclen = len;
    return YEPTRIS_OK;

mem:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_MEMORY;
reject:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_PARSE;
}

/* The LENIENT token walk (the simdjson deferred contract): stage-1
 * positions consumed with the grammar arms removed. Structural
 * alternation mirrors tape_walk_idx state for state — bracket
 * matching, key/value placement, literals (packed compares), and
 * string closes/escapes (yep_json_string) all stay parse-time
 * checks; NUMBER grammar does not — the arm records the scalar-run
 * span (start to the next token's position, trailing ws trimmed)
 * as YEP_T_NUM and yeptris_tape_convert owns validation and the
 * int/float split. A malformed number ("12ab") therefore rejects at
 * drain, not parse. */
/* The fused LENIENT walk: the strict walk's byte loop with the number
 * grammar deferred — the arm records the run to its natural delimiter
 * (the classify scan carries no accept/reject structure) and
 * yeptris_tape_convert owns validation. Everything else matches
 * tape_walk state for state. */
/* LNUM_RUN — the initial digit run of a number span: SWAR words, eight
 * bytes per pass, with the byte loop below as tail and classifier.
 * digit iff 0x30-0x39: a lane flags when (c+0x46) carries into bit7
 * (c > '9'), when ((c|0x80)-0xB0) goes negative (c < '0'), or when the
 * byte is non-ASCII — and since the all-digit prefix never borrows
 * across lanes, the flags are exact up to the first non-digit, where
 * the scan stops and the byte loop classifies what follows (the
 * consumed-only digits_only law is untouched: the run sets saw_digit,
 * nothing else). */
#define LNUM_RUN                                                                                   \
    do {                                                                                           \
        size_t ks_ = k;                                                                            \
        while (k + 8 <= len) {                                                                     \
            uint64_t w_ = yep_load_le64(p + k);                                                    \
            uint64_t nd_ =                                                                         \
                ((w_ + 0x4646464646464646ull) & 0x8080808080808080ull) |                           \
                (((w_ | 0x8080808080808080ull) - 0xB0B0B0B0B0B0B0B0ull) & 0x8080808080808080ull) | \
                (w_ & 0x8080808080808080ull);                                                      \
            if (nd_ != 0) {                                                                        \
                k += (size_t)yep_ctz64(nd_) >> 3;                                                  \
                break;                                                                             \
            }                                                                                      \
            k += 8;                                                                                \
        }                                                                                          \
        if (k > ks_) {                                                                             \
            saw_digit = 1;                                                                         \
        }                                                                                          \
    } while (0)

/* The strict RFC 8259 number check over one number-ish run — the
 * in-walk float/exp validator (the out-of-line number_shape call +
 * rescan was 13% of json-doc; the digits-only case never gets here).
 * One pass, no state machine words: sign, digits (leading-zero rule),
 * optional .digits, optional e[+-]digits, consume exactly len.
 * always_inline: the spans are 3-8 bytes and the out-of-line call was
 * the cost (the rescan itself is nothing). */
#if defined(__GNUC__)
#define TAPE_NUM_OK_INLINE __attribute__((always_inline)) inline
#else
#define TAPE_NUM_OK_INLINE
#endif
static TAPE_NUM_OK_INLINE int tape_num_ok(const char* p, size_t len) {
    size_t k = 0;
    if (k < len && p[k] == '-') {
        k++;
    }
    size_t int_start = k;
    while (k < len && (unsigned)(unsigned char)p[k] - '0' <= 9u) {
        k++;
    }
    if (k == int_start) {
        return 0; /* no integer part */
    }
    if (k - int_start > 1 && p[int_start] == '0') {
        return 0; /* leading zero */
    }
    if (k < len && p[k] == '.') {
        k++;
        size_t frac = k;
        while (k < len && (unsigned)(unsigned char)p[k] - '0' <= 9u) {
            k++;
        }
        if (k == frac) {
            return 0;
        }
    }
    if (k < len && (p[k] == 'e' || p[k] == 'E')) {
        k++;
        if (k < len && (p[k] == '+' || p[k] == '-')) {
            k++;
        }
        size_t exp = k;
        while (k < len && (unsigned)(unsigned char)p[k] - '0' <= 9u) {
            k++;
        }
        if (k == exp) {
            return 0;
        }
    }
    return k == len;
}

/* The >1024 simple-key law for the LENIENT walk's tape — the same
 * verdict yt_flow_scan reads for the record walk: a STR at a map's
 * key slot with a raw span past the limit (the law counts the RAW
 * token, so a quoted key's two quotes add back). The DOM route must
 * reject it BEFORE wrapping (strict JSON itself has no limit — the
 * tape API keeps accepting; only the YAML serialization cannot carry
 * a long simple key, so the fast parse defers to the engine's clean
 * error — the nightly's run 38143486175). */
int yep_tape_long_simple_key(const yeptris_json_tape* s) {
    if (s->_long_key_known) {
        return s->_long_key; /* settled during the lenient walk */
    }
    /* the columns are the one representation valid on every route: the
     * record-primary tapes materialize them here (a no-op when built
     * column-primary — the lenient face's >= 16 MiB hand-off to the
     * strict face lands exactly there, and the law must not depend on
     * which edition carried the spans, #1819) */
    (void)yeptris_tape_columns((yeptris_json_tape*)s);
    if (s->kinds == NULL) {
        return 1; /* no columns: over by definition, the engine's law decides */
    }
    struct {
        uint8_t map;
        uint8_t key_next;
    } st[257];
    int d = 0;
    st[0].map = 0;
    st[0].key_next = 0;
    for (uint32_t i = 1; i < s->count; i++) { /* recs[0] is the DOC */
        uint8_t kind = s->kinds[i];
        if (kind == YEP_T_MAP_OPEN || kind == YEP_T_SEQ_OPEN) {
            if (d >= 256) {
                return 1; /* deeper than the scratch stack: over by
                           * definition, the engine's depth law decides */
            }
            /* the container consumes the parent frame's pending slot;
             * after it closes the OTHER slot is next (yt_flow_scan's
             * round-108 lesson: a pinned key_next hid every key that
             * followed a container value) */
            if (d > 0 && st[d].map) {
                st[d].key_next = (uint8_t)!st[d].key_next;
            }
            d++;
            st[d].map = (uint8_t)(kind == YEP_T_MAP_OPEN);
            st[d].key_next = 0;
            continue;
        }
        if (kind == YEP_T_CLOSE) {
            if (d > 0) {
                d--;
            }
            continue;
        }
        if (st[d].map && st[d].key_next == 0) {
            uint32_t mlen = s->lens[i];
            if (kind == YEP_T_STR && mlen + 2u > 1024u &&
                yep_simple_key_chars((const char*)s->_src + s->offs[i], mlen) + 2 > 1024) {
                /* the budget counts characters, not bytes (the round-108
                 * shrink: a 2-byte code point at byte delta 1025 is
                 * legal); _src rides the walk that produced the tape */
                return 1;
            }
            st[d].key_next = 1;
        } else if (st[d].map) {
            st[d].key_next = 0;
        }
    }
    return 0;
}

/* ---- duplicate-key detection inside the fused walk (#2032) ----
 * See tape_in.h for the contract: the fast route only decides "a
 * duplicate exists" (or bails on OOM) by rejecting the walk; the caller
 * then falls back to the general strict-JSON walker, which re-finds the
 * same first duplicate in document order and owns the structured detail. */

void yep_dup_ctx_free(yep_dup_ctx* c) {
    if (c == NULL) {
        return;
    }
    if (c->ht_heap && c->ht != NULL) {
        yep_free(yep_system_allocator(), c->ht);
    }
    yep_key_scratch_free(&c->scratch);
    c->ht = NULL;
    c->ht_cap = 0;
    c->ht_n = 0;
    c->ht_heap = 0;
}

/* The first up-to-4 key content bytes as a LE 32-bit word (zero-padded
 * for shorter keys); reads only content bytes. */
static inline uint32_t yep_dup_w4(const char* p, uint32_t off, uint32_t len) {
    uint32_t w = 0;
    uint32_t m = len < 4 ? len : 4;
    if (m == 4) {
        memcpy(&w, p + off, 4);
        return yep_le32(w);
    }
    for (uint32_t i = 0; i < m; i++) {
        w |= (uint32_t)(unsigned char)p[off + i] << (8 * i);
    }
    return w;
}

/* A 4-byte content word at byte offset `at` (caller guarantees at + 4 <=
 * the key content length when len > 8; for shorter keys the spans overlap
 * inside the content). */
static inline uint32_t yep_dup_w4at(const char* p, uint32_t at) {
    uint32_t w = 0;
    memcpy(&w, p + at, 4);
    return yep_le32(w);
}

/* The small-map Bloom hash: the first 4 content bytes + the saturated
 * length, one 64-bit golden-ratio multiply (the high half mixes every
 * input byte). Two bit positions in the 64-bit per-map filter come from
 * that high half — a decoded-equal key always produces the same bits, so
 * a clear filter proves distinctness. */
static inline uint32_t yep_dup_h4(uint32_t w, uint32_t len) {
    uint32_t x = w ^ (w >> 9) ^ ((uint32_t)(len < 255 ? len : 255) << 7) ^ (uint32_t)len;
    uint32_t h = x * 0x9E37u; /* 16-bit constant: one movz */
    return h ^ (h >> 15);
}

/* The wide-map hash: first, middle and last 4-byte content words + the
 * length, three parallel multiplies — O(1) in the key length and the same
 * value for the same decoded key. */
static inline uint32_t yep_dup_hwide(const char* p, uint32_t off, uint32_t len) {
    uint32_t a = yep_dup_w4(p, off, len);
    uint32_t b = 0;
    uint32_t c = 0;
    if (len > 4) {
        c = yep_dup_w4at(p, off + len - 4);
    }
    if (len > 8) {
        b = yep_dup_w4at(p, off + (len - 4) / 2);
    }
    uint64_t h = (uint64_t)a * 0x9E3779B97F4A7C15ull;
    h ^= (uint64_t)c * 0xC2B2AE3D27D4EB4Full;
    h ^= (uint64_t)b * 0x165667B19E3779F9ull;
    h ^= (uint64_t)(len < 255 ? len : 255) * 0x27D4EB2F165667C5ull;
    h ^= h >> 29;
    return (uint32_t)(h ^ (h >> 32));
}

/* Small-map hash of a key: raw content for unescaped keys, the DECODED
 * content for escaped keys; out_len receives the decoded length.
 * 1 ok, 0 OOM. */
static YEP_NOINLINE int yep_dup_small_hash(const char* p, uint32_t off, uint32_t len, int esc,
                                           yep_key_scratch* s, uint32_t* out, uint32_t* out_len) {
    if (!esc) {
        *out = yep_dup_h4(yep_dup_w4(p, off, len), len);
        *out_len = len;
        return 1;
    }
    if (!yep_key_scratch_reserve(s, (size_t)len + 1)) {
        return 0;
    }
    size_t dl = yep_json_key_decode(p, off, len, s->buf);
    *out = yep_dup_h4(yep_dup_w4(s->buf, 0, (uint32_t)dl), (uint32_t)dl);
    *out_len = (uint32_t)dl;
    return 1;
}

/* Wide-map hash of a key: decoded content (decoded for escaped keys). */
static YEP_NOINLINE int yep_dup_wide_hash(const char* p, uint32_t off, uint32_t len, int esc,
                                          yep_key_scratch* s, uint32_t* out) {
    if (!esc) {
        *out = yep_dup_hwide(p, off, len);
        return 1;
    }
    if (!yep_key_scratch_reserve(s, (size_t)len + 1)) {
        return 0;
    }
    size_t dl = yep_json_key_decode(p, off, len, s->buf);
    *out = yep_dup_hwide(s->buf, 0, (uint32_t)dl);
    return 1;
}

/* Exact decoded equality of two key records (the rare arm: a filter hit).
 * 1 equal, 0 different, -1 OOM. */
static YEP_NOINLINE int yep_dup_exact(const char* p, uint32_t krec, uint32_t orec,
                                      const yeptris_tape_rec* recs, const uint8_t* esc_bits,
                                      yep_key_scratch* scratch) {
    uint64_t a = recs[krec];
    uint64_t b = recs[orec];
    uint32_t ao = (uint32_t)(a >> 32);
    uint32_t al = (uint32_t)(a >> 8) & 0xFFFFFFu;
    uint32_t bo = (uint32_t)(b >> 32);
    uint32_t bl = (uint32_t)(b >> 8) & 0xFFFFFFu;
    int ae = (esc_bits[krec >> 3] >> (krec & 7)) & 1;
    int be = (esc_bits[orec >> 3] >> (orec & 7)) & 1;
    if (!ae && !be) {
        return yep_key_raw_eq(p, ao, al, bo, bl);
    }
    return yep_json_key_equal(p, ao, al, ae, bo, bl, be, scratch);
}

/* Skips one value record at recs[i] (a scalar or a whole closed container
 * via the open record's matching-close link) and returns the next record
 * index. Containers whose close precedes the scan end are always patched. */
static inline size_t yep_dup_skip_value(size_t i, const yeptris_tape_rec* recs) {
    uint8_t vk = (uint8_t)(recs[i] & 0xFFu);
    if (vk == YEP_T_MAP_OPEN || vk == YEP_T_SEQ_OPEN) {
        return (size_t)(uint32_t)(recs[i] >> 32) + 1;
    }
    return i + 1;
}

/* Exact comparison of the new key (krec) against every previous key of the
 * map (records [open_rec+1, end), one key then one skipped value).
 * Returns 1 duplicate, 0 none, -1 OOM. */
static YEP_NOINLINE int yep_dup_verify(yep_dup_ctx* c, uint32_t open_rec, uint32_t end,
                                       uint32_t krec, const char* p, const yeptris_tape_rec* recs,
                                       const uint8_t* esc_bits) {
    uint64_t kn = recs[krec];
    uint32_t klen = (uint32_t)(kn >> 8) & 0xFFFFFFu;
    uint32_t koff = (uint32_t)(kn >> 32);
    int kesc = (esc_bits[krec >> 3] >> (krec & 7)) & 1;
    size_t i = (size_t)open_rec + 1;
    while (i < (size_t)end) {
        uint64_t kr = recs[i];
        if ((uint8_t)(kr & 0xFFu) == YEP_T_STR) {
            uint32_t plen = (uint32_t)(kr >> 8) & 0xFFFFFFu;
            int pesc = (esc_bits[i >> 3] >> (i & 7)) & 1;
            if (!kesc && !pesc) {
                /* unescaped keys: the raw length is the decoded length, so a
                 * different length cannot be equal */
                if (plen == klen && yep_key_raw_eq(p, koff, klen, (uint32_t)(kr >> 32), plen)) {
                    return 1;
                }
            } else {
                int eq = yep_dup_exact(p, krec, (uint32_t)i, recs, esc_bits, &c->scratch);
                if (eq < 0) {
                    return -1;
                }
                if (eq) {
                    return 1;
                }
            }
        }
        i++;
        if (i >= (size_t)end) {
            break;
        }
        i = yep_dup_skip_value(i, recs);
    }
    return 0;
}

/* The two Bloom bit positions (one in each 64-bit half) of a key hash. */
static inline uint64_t yep_dup_bit_lo(uint32_t h) {
    return (uint64_t)1 << (h & 63);
}

static inline uint64_t yep_dup_bit_hi(uint32_t h) {
    return (uint64_t)1 << ((h >> 16) & 63);
}

static YEP_NOINLINE void yep_dup_seed(yep_dup_ctx* c, int slot, uint32_t open_rec, uint32_t end,
                                      uint32_t len, const char* p, const yeptris_tape_rec* recs,
                                      const uint8_t* esc_bits);

/* Escaped key on the small-map path: verify exactly (its decoded form may
 * equal any previous key whatever its spelling) and set the Bloom bits
 * from the DECODED content so a later equal unescaped key hits them.
 * Returns 1 distinct, 0 duplicate, -1 OOM. */
static YEP_NOINLINE int yep_dup_esc_key(yep_dup_ctx* c, int slot, uint32_t open_rec, uint32_t krec,
                                        uint32_t koff, uint32_t klen, const char* p,
                                        const yeptris_tape_rec* recs, const uint8_t* esc_bits) {
    uint8_t n = c->n[slot];
    int eq = yep_dup_verify(c, open_rec, krec, krec, p, recs, esc_bits);
    if (eq < 0) {
        return -1;
    }
    if (eq == 1) {
        return 0;
    }
    uint32_t h = 0;
    uint32_t dl = 0;
    if (!yep_dup_small_hash(p, koff, klen, 1, &c->scratch, &h, &dl)) {
        return -1;
    }
    if (dl < 16) {
        uint32_t sh = 2 * dl;
        uint32_t st = (c->lstate[slot] >> sh) & 3u;
        if (st == 1) {
            /* an unescaped length-first key was recorded without Bloom bits:
             * seed it before marking this length seeded */
            if (c->lnew_len[slot] == dl) {
                uint64_t fr = recs[c->lnew_rec[slot]];
                uint32_t fh =
                    yep_dup_h4(yep_dup_w4(p, (uint32_t)(fr >> 32), (uint32_t)(fr >> 8) & 0xFFFFFFu),
                               (uint32_t)(fr >> 8) & 0xFFFFFFu);
                c->bloom_lo[slot] |= yep_dup_bit_lo(fh);
                c->bloom_hi[slot] |= yep_dup_bit_hi(fh);
            } else {
                yep_dup_seed(c, slot, open_rec, krec, dl, p, recs, esc_bits);
            }
        }
        c->lstate[slot] |= 3u << sh;
    }
    c->bloom_lo[slot] |= yep_dup_bit_lo(h);
    c->bloom_hi[slot] |= yep_dup_bit_hi(h);
    c->n[slot] = (uint8_t)(n + 1);
    return 1;
}

/* The first key of decoded length L was recorded without hashing (its
 * length alone proved it distinct). When the next key of length L
 * arrives, seed the Bloom filter with that first key's bits by walking
 * the map's records: the first unescaped key of raw length L is it.
 * Returns 1 ok, -1 OOM. */
static YEP_NOINLINE void yep_dup_seed(yep_dup_ctx* c, int slot, uint32_t open_rec, uint32_t end,
                                      uint32_t len, const char* p, const yeptris_tape_rec* recs,
                                      const uint8_t* esc_bits) {
    size_t i = (size_t)open_rec + 1;
    while (i < (size_t)end) {
        uint64_t kr = recs[i];
        if ((uint8_t)(kr & 0xFFu) == YEP_T_STR) {
            uint32_t off = (uint32_t)(kr >> 32);
            uint32_t kl = (uint32_t)(kr >> 8) & 0xFFFFFFu;
            int esc = (esc_bits[i >> 3] >> (i & 7)) & 1;
            if (!esc && kl == len) {
                uint32_t h = yep_dup_h4(yep_dup_w4(p, off, kl), kl);
                c->bloom_lo[slot] |= yep_dup_bit_lo(h);
                c->bloom_hi[slot] |= yep_dup_bit_hi(h);
                return;
            }
        }
        i++;
        if (i >= (size_t)end) {
            break;
        }
        i = yep_dup_skip_value(i, recs);
    }
}

/* The bucket: a mix of the key hash. */
static inline uint32_t yep_dup_bucket(uint32_t hash) {
    uint32_t h = hash * 0x9E3779B1u;
    return h ^ (h >> 16);
}

/* Lazily initializes the in-context hash table (the first YEP_DUP_HDEFAULT
 * slots) — only maps past YEP_DUP_LINEAR keys ever reach here. */
static void yep_dup_ht_init(yep_dup_ctx* c) {
    for (uint32_t i = 0; i < YEP_DUP_HDEFAULT; i++) {
        c->inline_ht[i].map_rec = UINT32_MAX;
    }
    c->ht = c->inline_ht;
    c->ht_cap = YEP_DUP_HDEFAULT;
    c->ht_heap = 0;
}

/* Grows/rehashes the map-key hash table (power-of-two open addressing, the
 * stored hash is the probe filter). 1 ok, 0 OOM. */
static YEP_NOINLINE int yep_dup_ht_grow(yep_dup_ctx* c) {
    uint32_t ncap = c->ht_cap * 2;
    yep_dup_slot* nh = (yep_dup_slot*)yep_alloc(yep_system_allocator(), (size_t)ncap * sizeof(*nh));
    if (nh == NULL) {
        return 0;
    }
    for (uint32_t i = 0; i < ncap; i++) {
        nh[i].map_rec = UINT32_MAX;
    }
    uint32_t nmask = ncap - 1;
    for (uint32_t i = 0; i < c->ht_cap; i++) {
        yep_dup_slot* e = &c->ht[i];
        if (e->map_rec == UINT32_MAX) {
            continue;
        }
        uint32_t j = yep_dup_bucket(e->hash) & nmask;
        while (nh[j].map_rec != UINT32_MAX) {
            j = (j + 1) & nmask;
        }
        nh[j] = *e;
    }
    if (c->ht_heap) {
        yep_free(yep_system_allocator(), c->ht);
    }
    c->ht = nh;
    c->ht_cap = ncap;
    c->ht_heap = 1;
    return 1;
}

static void yep_dup_ht_insert(yep_dup_ctx* c, uint32_t map_rec, uint32_t rec, uint32_t hash) {
    uint32_t mask = c->ht_cap - 1;
    uint32_t j = yep_dup_bucket(hash) & mask;
    while (c->ht[j].map_rec != UINT32_MAX) {
        j = (j + 1) & mask;
    }
    c->ht[j].hash = hash;
    c->ht[j].map_rec = map_rec;
    c->ht[j].rec = rec;
    c->ht_n++;
}

/* The map crosses YEP_DUP_LINEAR keys: insert its existing key records
 * (walked off the tape: the container links skip values in O(1)) into the
 * hash table and mark the frame hashed. Returns 1 ok, -1 OOM. */
static YEP_NOINLINE int yep_dup_hash_transition(yep_dup_ctx* c, int slot, uint32_t open_rec,
                                                uint32_t end, const char* p,
                                                const yeptris_tape_rec* recs,
                                                const uint8_t* esc_bits) {
    if (c->ht == NULL) {
        yep_dup_ht_init(c);
    }
    while ((uint64_t)(c->ht_n + YEP_DUP_LINEAR + 1) * 10 > (uint64_t)c->ht_cap * 7) {
        if (!yep_dup_ht_grow(c)) {
            return -1;
        }
    }
    size_t i = (size_t)open_rec + 1;
    while (i < (size_t)end) {
        uint64_t kr = recs[i];
        if ((uint8_t)(kr & 0xFFu) == YEP_T_STR) {
            uint32_t off = (uint32_t)(kr >> 32);
            uint32_t len = (uint32_t)(kr >> 8) & 0xFFFFFFu;
            int esc = (esc_bits[i >> 3] >> (i & 7)) & 1;
            uint32_t h;
            if (!esc) {
                h = yep_dup_hwide(p, off, len);
            } else if (!yep_dup_wide_hash(p, off, len, 1, &c->scratch, &h)) {
                return -1;
            }
            yep_dup_ht_insert(c, open_rec, (uint32_t)i, h);
        }
        i++;
        if (i >= (size_t)end) {
            break;
        }
        i = yep_dup_skip_value(i, recs);
    }
    c->n[slot] = 0xFF; /* hashed */
    return 1;
}

/* Out-of-line hashed path (a map past YEP_DUP_LINEAR keys): probes/inserts
 * by the wide key hash; a hash match runs the exact decoded compare.
 * Returns 1 distinct (inserted), 0 duplicate, -1 OOM. */
static YEP_NOINLINE int yep_dup_hash_key(yep_dup_ctx* c, int slot, uint32_t open_rec, uint32_t krec,
                                         const char* p, const yeptris_tape_rec* recs,
                                         const uint8_t* esc_bits) {
    if (c->n[slot] != 0xFF) {
        int tr = yep_dup_hash_transition(c, slot, open_rec, krec, p, recs, esc_bits);
        if (tr < 0) {
            return -1;
        }
    }
    uint64_t kr = recs[krec];
    uint32_t koff = (uint32_t)(kr >> 32);
    uint32_t klen = (uint32_t)(kr >> 8) & 0xFFFFFFu;
    int kesc = (esc_bits[krec >> 3] >> (krec & 7)) & 1;
    uint32_t h;
    if (!kesc) {
        h = yep_dup_hwide(p, koff, klen);
    } else if (!yep_dup_wide_hash(p, koff, klen, 1, &c->scratch, &h)) {
        return -1;
    }
    while ((uint64_t)(c->ht_n + 1) * 10 > (uint64_t)c->ht_cap * 7) {
        if (!yep_dup_ht_grow(c)) {
            return -1;
        }
    }
    uint32_t mask = c->ht_cap - 1;
    uint32_t j = yep_dup_bucket(h) & mask;
    for (;;) {
        yep_dup_slot* e = &c->ht[j];
        if (e->map_rec == UINT32_MAX) {
            break;
        }
        if (e->map_rec == open_rec && e->hash == h) {
            int eq = yep_dup_exact(p, krec, e->rec, recs, esc_bits, &c->scratch);
            if (eq < 0) {
                return -1;
            }
            if (eq) {
                return 0;
            }
        }
        j = (j + 1) & mask;
    }
    c->ht[j].hash = h;
    c->ht[j].map_rec = open_rec;
    c->ht[j].rec = krec;
    c->ht_n++;
    return 1;
}

/* The per-key duplicate check, inlined into the fused walk's key arm:
 * 1 = distinct, 0 = duplicate, -1 = bail (OOM). koff/klen are the key
 * record's content span (already in registers at the walk's key site). */
static inline int yep_dup_key_check(yep_dup_ctx* c, int slot, uint32_t open_rec, uint32_t krec,
                                    const char* p, const yeptris_tape_rec* recs,
                                    const uint8_t* esc_bits, uint32_t koff, uint32_t klen) {
    uint8_t n = c->n[slot];
    if (n >= YEP_DUP_LINEAR) {
        return yep_dup_hash_key(c, slot, open_rec, krec, p, recs, esc_bits);
    }
    if ((esc_bits[krec >> 3] >> (krec & 7)) & 1) {
        return yep_dup_esc_key(c, slot, open_rec, krec, koff, klen, p, recs, esc_bits);
    }
    /* the length state: a decoded length never seen in this map cannot be
     * a duplicate — record only the length and skip the hash (its Bloom
     * bits are seeded lazily when the next key of that length arrives) */
    if (klen < 16) {
        uint32_t sh = 2 * klen;
        uint32_t st = (c->lstate[slot] >> sh) & 3u;
        if (st == 0) {
            c->lstate[slot] |= 1u << sh;
            c->lnew_rec[slot] = krec;
            c->lnew_len[slot] = (uint8_t)klen;
            c->n[slot] = (uint8_t)(n + 1);
            return 1;
        }
        uint32_t h = yep_dup_h4(yep_dup_w4(p, koff, klen), klen);
        uint64_t lo = yep_dup_bit_lo(h);
        uint64_t hi = yep_dup_bit_hi(h);
        if (st == 1) {
            /* seed the length-first key's Bloom bits: usually it is the
             * latest length-first key itself (no scan needed) */
            if (c->lnew_len[slot] == klen) {
                uint64_t fr = recs[c->lnew_rec[slot]];
                uint32_t fh =
                    yep_dup_h4(yep_dup_w4(p, (uint32_t)(fr >> 32), (uint32_t)(fr >> 8) & 0xFFFFFFu),
                               (uint32_t)(fr >> 8) & 0xFFFFFFu);
                c->bloom_lo[slot] |= yep_dup_bit_lo(fh);
                c->bloom_hi[slot] |= yep_dup_bit_hi(fh);
            } else {
                yep_dup_seed(c, slot, open_rec, krec, klen, p, recs, esc_bits);
            }
            c->lstate[slot] |= 2u << sh;
        }
        if ((c->bloom_lo[slot] & lo) != 0 && (c->bloom_hi[slot] & hi) != 0) {
            int eq = yep_dup_verify(c, open_rec, krec, krec, p, recs, esc_bits);
            if (eq < 0) {
                return -1;
            }
            if (eq == 1) {
                return 0;
            }
        }
        c->bloom_lo[slot] |= lo;
        c->bloom_hi[slot] |= hi;
        c->n[slot] = (uint8_t)(n + 1);
        return 1;
    }
    uint32_t h = yep_dup_h4(yep_dup_w4(p, koff, klen), klen);
    uint64_t lo = yep_dup_bit_lo(h);
    uint64_t hi = yep_dup_bit_hi(h);
    if ((c->bloom_lo[slot] & lo) != 0 && (c->bloom_hi[slot] & hi) != 0) {
        int eq = yep_dup_verify(c, open_rec, krec, krec, p, recs, esc_bits);
        if (eq < 0) {
            return -1;
        }
        if (eq == 1) {
            return 0;
        }
    }
    c->bloom_lo[slot] |= lo;
    c->bloom_hi[slot] |= hi;
    c->n[slot] = (uint8_t)(n + 1);
    return 1;
}

YeptrisStatus yep_tape_walk_lenient_fused(const char* p, size_t len, size_t open,
                                          yeptris_json_tape* t, int strict_nums, int clean_only,
                                          int reuse_block, int* span_overflow, uint8_t* esc_bits,
                                          int max_depth, yep_dup_ctx* dup) {
    if (span_overflow != NULL) {
        *span_overflow = 0;
    }
    /* esc_bits (#1935 remainder 2): an optional, zero-initialized
     * ((len + 16) / 8 + 1)-byte table the caller owns; bit r is set for
     * the STR record whose span carries a backslash (the escape arm —
     * the SWAR arms close on the first unescaped quote and cannot carry
     * one). The lazy JSON route hands its tape writer this fact so the
     * serialize skips its per-string clean probe: the probe measured
     * 1.34x on the medium write and 1.31x on the large. NULL for every
     * other caller: nothing is written. */
    /* reuse_block: the caller owns the struct and zeroed it (the flow
     * recorder's scratch) — a prior walk's block may be reused through
     * the _srclen watermark. Consumer structs carry untrustworthy
     * fields and always carve fresh. */
    if (reuse_block && t->_block != NULL && t->recs != NULL && t->_rec_primary &&
        t->_srclen >= len + 2) {
        t->_cols_ready = 0;
        t->_rec_primary = 1;
        t->_long_key_known = 0;
        t->_long_key = 0;
    } else if (tape_carve(t, len, 1) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    t->_rec_primary = 1;
    /* the interleaved records are the primary storage (item 07); the
     * columns materialize lazily via yeptris_tape_columns */
    t->_rec_primary = 1;
    yeptris_tape_rec* recs = t->recs;
    uint32_t open_at[YEP_JSON_WALK_DEPTH];
    uint8_t kind[YEP_JSON_WALK_DEPTH];

    recs[0] = ((uint64_t)0 << 32) | ((uint64_t)0 << 8) | YEP_T_DOC;

    /* the open-container cap: the caller's max_depth (strict-JSON options
     * face) or the walker's default YEP_JSON_WALK_DEPTH (#2032) */
    int depth_limit =
        (max_depth > 0 && max_depth < YEP_JSON_WALK_DEPTH) ? max_depth : YEP_JSON_WALK_DEPTH;

    uint8_t top_kind = p[open] == '[' ? 0 : 1;
    recs[1] =
        ((uint64_t)0 << 32) | ((uint64_t)0 << 8) | (top_kind ? YEP_T_MAP_OPEN : YEP_T_SEQ_OPEN);
    size_t count = 2;
    int depth = 1;
    open_at[0] = 1;
    kind[0] = top_kind;
    if (dup != NULL && top_kind) {
        dup->n[0] = 0; /* the root map's key state starts empty */
        dup->bloom_lo[0] = 0;
        dup->bloom_hi[0] = 0;
        dup->lstate[0] = 0;
        dup->lnew_len[0] = 0xFF;
    }

    size_t i = open + 1;
    /* clean_only (parse_json's route): tabs and non-ASCII bytes REJECT
     * — the caller falls to the strict sequence, which owns the pinned
     * error precedences those inputs carry (the tab reject, the UTF-8
     * gate). This replaces the entry's full-input gate_scan +
     * tab-memchr pre-passes: same routing by construction, zero scans
     * before the walk. */
    int cl = clean_only;
    if (top_kind) {
        goto lmap1;
    }
    goto lseq1;

    /* strict_nums: the parse_json route's contract is RFC 8259 AT
     * parse time, so its number arms validate the run in-place (the
     * settle pass disappears — the span is cache-warm here); the
     * standalone lenient entry keeps its deferred contract (0: the
     * run records unvalidated, yeptris_tape_convert owns it). */

    /* The specialized member loops (the #342 dispatch-chain cut): once
     * inside a container the grammar is a 2-state cycle — member or
     * separator — so the general chain's expect/key_slot machine and
     * its per-token re-dispatch are replaced by direct loops per kind.
     * Acceptance is IDENTICAL to the chain (the pinning suites hold:
     * Tape suite, LenientMatchesStrict, ErrorParity, the json corpora).
     *
     * lmap / lseq: positioned at a member (or the container's closer).
     * lvalue: scans one value (string/number/literal/container).
     * lafter: positioned after a complete value — ',' or the closer.
     * A close pops the frame; depth 0 ends the walk. */

#define LWS()                                                                                      \
    do {                                                                                           \
        while (i < len &&                                                                          \
               (p[i] == ' ' || p[i] == '\n' || p[i] == '\r' || (p[i] == '\t' && !cl))) {           \
            i++;                                                                                   \
        }                                                                                          \
        if (i >= len) {                                                                            \
            goto lreject;                                                                          \
        }                                                                                          \
    } while (0)

#define LPUSH(k)                                                                                   \
    do {                                                                                           \
        if (depth >= depth_limit) {                                                                \
            goto lreject;                                                                          \
        }                                                                                          \
        if (dup != NULL && (k)) {                                                                  \
            dup->n[depth] = 0; /* a nested map's key state starts empty (#2032) */                 \
            dup->bloom_lo[depth] = 0;                                                              \
            dup->bloom_hi[depth] = 0;                                                              \
            dup->lstate[depth] = 0;                                                                \
            dup->lnew_len[depth] = 0xFF;                                                           \
        }                                                                                          \
        recs[count] = ((uint64_t)0 << 32) | ((uint64_t)0 << 8) |                                   \
                      (uint64_t)((k) ? YEP_T_MAP_OPEN : YEP_T_SEQ_OPEN);                           \
        kind[depth] = (k);                                                                         \
        open_at[depth] = (uint32_t)count;                                                          \
        count++;                                                                                   \
        depth++;                                                                                   \
        i++;                                                                                       \
    } while (0)

#define LCLOSE()                                                                                   \
    do {                                                                                           \
        uint32_t lo_ = open_at[depth - 1];                                                         \
        recs[count] = ((uint64_t)lo_ << 32) | ((uint64_t)0 << 8) | YEP_T_CLOSE;                    \
        recs[lo_] =                                                                                \
            (recs[lo_] & ~(uint64_t)0xFFFFFFFF00000000u) | ((uint64_t)(uint32_t)count << 32);      \
        count++;                                                                                   \
        i++;                                                                                       \
        depth--;                                                                                   \
        if (depth == 0) {                                                                          \
            goto ldone;                                                                            \
        }                                                                                          \
        if (kind[depth - 1]) {                                                                     \
            goto lmapafter;                                                                        \
        }                                                                                          \
        goto lseqafter;                                                                            \
    } while (0)

/* LSTR_SCAN(after) — the fused string arm, positioned at p[i] == '"'.
 * The inline SWAR rounds settle every span up to 32 bytes; spans past
 * them (or carrying an escape/C0/high in the window) settle in the
 * SIMD stop kernel json_str_find (#2016: one vector pass for close,
 * backslash, C0 and — under clean_only — high bytes, replacing the
 * quote_scan + c0 sweep pair). yep_json_string (the escape grammar
 * authority) runs only when the kernel declines. `after` names the
 * post-member label.
 *
 * The kernel is NOT a win on the short (<= 20-byte) spans these
 * fixtures carry — measured: a called kernel costs ~2.4 ns vs ~0.4 ns
 * for the inlined SWAR rounds (PERF-LEDGER 2026-12-31), so it serves
 * only what the rounds decline, where it measures ~2x the old scan. */
/* The record's len field is 24 bits (tape.h): a span at or past
 * 0x1000000 cannot be packed, and the old `len << 8` packed it anyway
 * — the high bits spilled into off and the reader saw len & 0xFFFFFF
 * (a 16 MiB string came back as "", status OK; issue #1819). The walk
 * REFUSES such a span (loverflow — never a masked length); every caller
 * owns a correct fallback: parse_json's eager DOM build, the lenient
 * face's columns route, the flow classifier's general kernel. */
#define YEP_REC_SPAN_MAX 0x1000000u

#define LSTR_SCAN(after)                                                                           \
    do {                                                                                           \
        size_t j_ = i + 1;                                                                         \
        if (j_ + 8 <= len) {                                                                       \
            uint64_t w_ = yep_load_le64(p + j_);                                                   \
            uint64_t qm_ = (w_ ^ 0x2222222222222222ull);                                           \
            uint64_t bm_ = (w_ ^ 0x5C5C5C5C5C5C5C5Cull);                                           \
            qm_ = (qm_ - 0x0101010101010101ull) & ~qm_ & 0x8080808080808080ull;                    \
            bm_ = (bm_ - 0x0101010101010101ull) & ~bm_ & 0x8080808080808080ull;                    \
            uint64_t c0_ = (w_ - 0x2020202020202020ull) & ~w_ & 0x8080808080808080ull;             \
            uint64_t hi_ = cl ? (w_ & 0x8080808080808080ull) : 0;                                  \
            if (qm_ != 0 && ((bm_ | c0_ | hi_) & (qm_ - 1)) == 0) {                                \
                size_t cl_ = j_ + (size_t)yep_ctz64(qm_) / 8;                                      \
                recs[count] = ((uint64_t)((uint32_t)j_) << 32) |                                   \
                              ((uint64_t)((uint32_t)(cl_ - j_)) << 8) | (uint64_t)(YEP_T_STR);     \
                count++;                                                                           \
                i = cl_ + 1;                                                                       \
                goto after;                                                                        \
            }                                                                                      \
            /* rounds 2-4 (up to 32 bytes inline): the email-class strings                         \
             * close here without the kernel scan and its redundant content                        \
             * re-sweep; reached only when round 1 had no close, so the                            \
             * short-string case pays nothing. Spans past 32 bytes — and                         \
             * any escape/C0/high in the window — settle in the kernel block                     \
             * below (#2016: the per-ISA json_str_find scan in place of the                        \
             * quote_scan + c0 sweep pair; the SIMD kernel measured slower                         \
             * than these inline rounds for <= 20-byte spans, so it serves                         \
             * only the spans this loop declines) */                                               \
            if ((qm_ | bm_ | c0_ | hi_) == 0) {                                                    \
                size_t nr_ = (len - j_) >> 3;                                                      \
                if (nr_ > 4) {                                                                     \
                    nr_ = 4;                                                                       \
                }                                                                                  \
                for (size_t r_ = 1; r_ < nr_; r_++) {                                              \
                    size_t b2_ = j_ + (r_ << 3);                                                   \
                    w_ = yep_load_le64(p + b2_);                                                   \
                    qm_ = (w_ ^ 0x2222222222222222ull);                                            \
                    bm_ = (w_ ^ 0x5C5C5C5C5C5C5C5Cull);                                            \
                    qm_ = (qm_ - 0x0101010101010101ull) & ~qm_ & 0x8080808080808080ull;            \
                    bm_ = (bm_ - 0x0101010101010101ull) & ~bm_ & 0x8080808080808080ull;            \
                    c0_ = (w_ - 0x2020202020202020ull) & ~w_ & 0x8080808080808080ull;              \
                    hi_ = cl ? (w_ & 0x8080808080808080ull) : 0;                                   \
                    if (qm_ != 0 && ((bm_ | c0_ | hi_) & (qm_ - 1)) == 0) {                        \
                        size_t cl_ = b2_ + (size_t)yep_ctz64(qm_) / 8;                             \
                        recs[count] = ((uint64_t)((uint32_t)j_) << 32) |                           \
                                      ((uint64_t)((uint32_t)(cl_ - j_)) << 8) |                    \
                                      (uint64_t)(YEP_T_STR);                                       \
                        count++;                                                                   \
                        i = cl_ + 1;                                                               \
                        goto after;                                                                \
                    }                                                                              \
                    if ((qm_ | bm_ | c0_ | hi_) != 0) {                                            \
                        break; /* escape, c0 or hi: kernel authority */                            \
                    }                                                                              \
                }                                                                                  \
            }                                                                                      \
        }                                                                                          \
        {                                                                                          \
            const yep_text_kernels* kk_ = yep_text_active();                                       \
            ptrdiff_t r_ = kk_->json_str_find(p + j_, len - j_, cl);                               \
            if (r_ >= 0 && p[j_ + (size_t)r_] == '"') {                                            \
                /* the span is clean and closes at the first stop: no escape, no                   \
                 * C0 (and no high byte under clean_only) precedes the quote                       \
                 * — the kernel found all three in one vector pass (#2016) */                    \
                size_t cl_ = j_ + (size_t)r_;                                                      \
                if ((size_t)(cl_ - j_) >= YEP_REC_SPAN_MAX) {                                      \
                    goto loverflow; /* the record's len field is 24 bits */                        \
                }                                                                                  \
                recs[count] = ((uint64_t)((uint32_t)j_) << 32) |                                   \
                              ((uint64_t)((uint32_t)(cl_ - j_)) << 8) | (uint64_t)(YEP_T_STR);     \
                count++;                                                                           \
                i = cl_ + 1;                                                                       \
                goto after;                                                                        \
            }                                                                                      \
        }                                                                                          \
        {                                                                                          \
            size_t at_ = i;                                                                        \
            size_t cl_ = 0;                                                                        \
            int esc_ = 0;                                                                          \
            if (!yep_json_string(p, len, &i, &cl_, &esc_)) {                                       \
                goto lreject;                                                                      \
            }                                                                                      \
            if (cl) { /* escaped strings skip the sweeps above: the                                \
                       * clean route still owes the strict sequence's                              \
                       * byte guarantees over the content */                                       \
                for (size_t b_ = at_ + 1; b_ < cl_; b_++) {                                        \
                    unsigned char uc_ = (unsigned char)p[b_];                                      \
                    if (uc_ < 0x20 || uc_ >= 0x80) {                                               \
                        goto lreject;                                                              \
                    }                                                                              \
                }                                                                                  \
            }                                                                                      \
            if ((size_t)(cl_ - at_ - 1) >= YEP_REC_SPAN_MAX) {                                     \
                goto loverflow;                                                                    \
            }                                                                                      \
            if (esc_bits != NULL && esc_ != 0 && count < len + 16) {                               \
                esc_bits[count >> 3] |= (uint8_t)(1u << (count & 7));                              \
            }                                                                                      \
            recs[count] = ((uint64_t)((uint32_t)(at_ + 1)) << 32) |                                \
                          ((uint64_t)((uint32_t)(cl_ - at_ - 1)) << 8) | (uint64_t)(YEP_T_STR);    \
            count++;                                                                               \
            i = cl_ + 1;                                                                           \
        }                                                                                          \
        goto after;                                                                                \
    } while (0)

/* The map member cycle — ONE contiguous region (the json-doc lesson:
 * a goto web across value/key/after regions scattered the hot path and
 * cost 2.7x on the flat-map shape). Values scan inline; only nested
 * containers, literals, and the kernel string fallback leave the
 * cycle. Acceptance is the chain's: no trailing commas, string keys
 * only, `:` required, closers only in first-member position. */
lmap1: /* {} closes here */
    LWS();
    if (p[i] == '}') {
        LCLOSE();
    }
    if (p[i] != '"') {
        goto lreject;
    }
    goto lmapkey;

lmap: /* a member MUST follow (after ','): JW_KEY — a closer rejects */
    /* compact fast path: the byte is the key's quote already — LWS's
     * loop would examine it once and exit */
    if (i < len && p[i] == '"') {
        goto lmapkey;
    }
    LWS();
    if (p[i] != '"') {
        goto lreject;
    }
lmapkey: { LSTR_SCAN(lmapcolon); }
lmapcolon: { /* the key verdict rides the walk: the just-emitted record IS the
              * key — a >1024-byte candidate pays the char-budget check once
              * instead of a post-parse full-tape re-walk (#739) */
    uint64_t kr_ = recs[count - 1];
    uint32_t kl_ = (uint32_t)(kr_ >> 8) & 0xFFFFFFu;
    if (dup != NULL && yep_dup_key_check(dup, depth - 1, open_at[depth - 1], (uint32_t)(count - 1),
                                         p, recs, esc_bits, (uint32_t)(kr_ >> 32), kl_) != 1) {
        goto lreject; /* a duplicate (or OOM): the general strict walker owns the detail */
    }
    if (kl_ + 2u > 1024u && !t->_long_key_known) {
        t->_long_key_known = 1;
        t->_long_key =
            (unsigned char)(yep_simple_key_chars(p + (size_t)(uint32_t)(kr_ >> 32), kl_) + 2 >
                            1024);
    }
}
    if (i < len && p[i] == ':') {
        i++;
        /* compact fast path: the value byte follows the colon with no
         * whitespace — one load dispatches it (the ws test below is
         * what LWS would run anyway) */
        if (i < len) {
            char v = p[i];
            if (v != ' ' && v != '\n' && v != '\r' && (cl || v != '\t')) {
                goto lmapval;
            }
        }
        LWS();
        goto lmapval;
    }
    LWS();
    if (p[i] != ':') {
        goto lreject;
    }
    i++;
    LWS();
lmapval: {
    char c = p[i];
    if (c == '"') {
        LSTR_SCAN(lmapafter);
    }
    if ((unsigned)(c - '0') <= 9u || c == '-') {
        size_t k = i + 1;
        /* the digits-only tracking makes the pure-integer case a
         * 3-cycle leading-zero check — number_shape (a call + a
         * rescan, 13% of json-doc) runs only for dot/exp spans */
        int digits_only = 1, saw_digit = (c != '-');
        LNUM_RUN;
        while (k < len) {
            char d = p[k];
            if ((unsigned)(d - '0') <= 9u) {
                k++;
                saw_digit = 1;
                continue;
            }
            /* the flag clears only on a CONSUMED byte: the run's
             * terminator (',', '}', ']', whitespace) must leave
             * digits_only intact, or every plain integer followed
             * by a delimiter falls into the full validator */
            if (d == '-' || d == '+' || d == '.' || d == 'e' || d == 'E') {
                digits_only = 0;
                k++;
                continue;
            }
            break;
        }
        if (strict_nums) {
            int ok;
            if (digits_only && saw_digit) {
                size_t d0 = (c == '-') ? i + 1 : i;
                ok = (k - d0 == 1) || p[d0] != '0';
            } else {
                ok = tape_num_ok(p + i, (size_t)(k - i));
            }
            if (!ok) {
                goto lreject;
            }
        }
        if ((size_t)(k - i) >= YEP_REC_SPAN_MAX) {
            goto loverflow; /* a 16 MiB digit run is a valid number's grammar */
        }
        recs[count] =
            ((uint64_t)((uint32_t)i) << 32) | ((uint64_t)((uint32_t)(k - i)) << 8) |
            (uint64_t)(strict_nums ? ((digits_only && saw_digit) ? YEP_T_INT : YEP_T_FLOAT)
                                   : (uint64_t)(YEP_T_NUM));
        count++;
        i = k;
        goto lmapafter;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        size_t wl = c == 'f' ? 5 : 4;
        if (i + wl > len) {
            goto lreject;
        }
        uint32_t got4 = yep_load_le32(p + i);
        if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                     : c == 'n' ? 0x6C6C756Eu /* "null" */
                                : 0x736C6166u /* "fals" */) ||
            (c == 'f' && p[i + 4] != 'e')) {
            goto lreject;
        }
        if (i + wl < len) {
            char z = p[i + wl];
            if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                z != '}' && z != ':') {
                goto lreject;
            }
        }
        recs[count] = ((uint64_t)((uint32_t)i) << 32) | ((uint64_t)((uint32_t)wl) << 8) |
                      (uint64_t)(c == 'n' ? YEP_T_NULL : (c == 't' ? YEP_T_TRUE : YEP_T_FALSE));
        count++;
        i += wl;
        goto lmapafter;
    }
    if (c == '{') {
        LPUSH(1);
        goto lmap1;
    }
    if (c == '[') {
        LPUSH(0);
        goto lseq1;
    }
    goto lreject;
}

lmapafter:
    /* compact fast path: value ',' key directly — the two LWS hops the
     * general form runs both exit on byte one here */
    if (i < len && p[i] == ',') {
        i++;
        if (i < len && p[i] == '"') {
            goto lmapkey;
        }
        goto lmap;
    }
    LWS();
    if (p[i] == ',') {
        i++;
        goto lmap;
    }
    if (p[i] == '}') {
        LCLOSE();
    }
    goto lreject;

/* The sequence member cycle — the same single-region shape. */
lseq1: /* [] closes here */
    LWS();
    if (p[i] == ']') {
        LCLOSE();
    }
    goto lseqval;

lseq: /* a member MUST follow (after ','): JW_VALUE */
    LWS();
lseqval: {
    char c = p[i];
    if (c == '"') {
        LSTR_SCAN(lseqafter);
    }
    if ((unsigned)(c - '0') <= 9u || c == '-') {
        size_t k = i + 1;
        int digits_only = 1, saw_digit = (c != '-');
        LNUM_RUN;
        while (k < len) {
            char d = p[k];
            if ((unsigned)(d - '0') <= 9u) {
                k++;
                saw_digit = 1;
                continue;
            }
            /* consumed-only clearing: see the map arm's comment */
            if (d == '-' || d == '+' || d == '.' || d == 'e' || d == 'E') {
                digits_only = 0;
                k++;
                continue;
            }
            break;
        }
        if (strict_nums) {
            int ok;
            if (digits_only && saw_digit) {
                size_t d0 = (c == '-') ? i + 1 : i;
                ok = (k - d0 == 1) || p[d0] != '0';
            } else {
                ok = tape_num_ok(p + i, (size_t)(k - i));
            }
            if (!ok) {
                goto lreject;
            }
        }
        if ((size_t)(k - i) >= YEP_REC_SPAN_MAX) {
            goto loverflow; /* see the map arm */
        }
        recs[count] =
            ((uint64_t)((uint32_t)i) << 32) | ((uint64_t)((uint32_t)(k - i)) << 8) |
            (uint64_t)(strict_nums ? ((digits_only && saw_digit) ? YEP_T_INT : YEP_T_FLOAT)
                                   : (uint64_t)(YEP_T_NUM));
        count++;
        i = k;
        goto lseqafter;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        size_t wl = c == 'f' ? 5 : 4;
        if (i + wl > len) {
            goto lreject;
        }
        uint32_t got4 = yep_load_le32(p + i);
        if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                     : c == 'n' ? 0x6C6C756Eu /* "null" */
                                : 0x736C6166u /* "fals" */) ||
            (c == 'f' && p[i + 4] != 'e')) {
            goto lreject;
        }
        if (i + wl < len) {
            char z = p[i + wl];
            if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                z != '}' && z != ':') {
                goto lreject;
            }
        }
        recs[count] = ((uint64_t)((uint32_t)i) << 32) | ((uint64_t)((uint32_t)wl) << 8) |
                      (uint64_t)(c == 'n' ? YEP_T_NULL : (c == 't' ? YEP_T_TRUE : YEP_T_FALSE));
        count++;
        i += wl;
        goto lseqafter;
    }
    if (c == '{') {
        LPUSH(1);
        goto lmap1;
    }
    if (c == '[') {
        LPUSH(0);
        goto lseq1;
    }
    goto lreject;
}

lseqafter:
    /* compact fast path: value ',' value directly — both LWS hops exit
     * on byte one here */
    if (i < len && p[i] == ',') {
        i++;
        if (i < len) {
            char v = p[i];
            if (v != ' ' && v != '\n' && v != '\r' && (cl || v != '\t')) {
                goto lseqval;
            }
        }
        goto lseq;
    }
    LWS();
    if (p[i] == ',') {
        i++;
        goto lseq;
    }
    if (p[i] == ']') {
        LCLOSE();
    }
    goto lreject;

ldone:
#undef LWS
#undef LNUM_RUN
#undef LPUSH
#undef LCLOSE
#undef LSTR_SCAN
#undef YEP_REC_SPAN_MAX

{
    size_t tail = i;
    while (tail < len &&
           (p[tail] == ' ' || p[tail] == '\n' || p[tail] == '\r' || (p[tail] == '\t' && !cl))) {
        tail++;
    }
    if (tail != len) {
        goto lreject;
    }
}
    /* a col-0 tab-led continuation line inside the span is the suite's
     * Y79Y#4 error: defer to the engine, whose e_flow_ws owns the law
     * -- the walk's whitespace loops treat the tab as separation, which
     * accepted exactly the span the marshal drain's engine rejected,
     * splitting parseable from marshalable (the nightly's round 120).
     * clean_only skips the scan: its byte guarantees already rejected
     * every tab in the span (LWS stops on one, the string c0 sweeps
     * and the tail reject it), so the pair cannot exist there. The
     * lenient lane rides memchr — a '\n'-hit vector pass instead of a
     * two-compare byte loop over the whole span (13% of json-doc). */
    if (!cl) {
        size_t k = open + 1;
        while (k < len) {
            const char* nl = (const char*)memchr(p + k, '\n', len - k);
            if (nl == NULL) {
                break;
            }
            k = (size_t)(nl - p) + 1;
            if (k < len && p[k] == '\t') {
                yeptris_tape_free(t);
                return YEPTRIS_ERROR_PARSE;
            }
        }
        /* the same law behind a lone CR: the round-120 scan rode
         * memchr('\n') alone, and a tab-led line whose break was a bare
         * CR ("...\":\r\t\"\"}" inside a >256-byte span) rode the walk's
         * ws loops as separation — parse accepted, the marshal drain's
         * engine rejected (issue #1913's nightly). CRLF pairs need no
         * arm of their own: the tab after the LF the pair ends with is
         * the first scan's catch. */
        k = open + 1;
        while (k < len) {
            const char* cr = (const char*)memchr(p + k, '\r', len - k);
            if (cr == NULL) {
                break;
            }
            k = (size_t)(cr - p) + 1;
            if (k < len && p[k] == '\t') {
                yeptris_tape_free(t);
                return YEPTRIS_ERROR_PARSE;
            }
        }
    }
    /* the >1024 simple-key verdict settles HERE when no key crossed the
     * raw cap in lmapcolon: chars <= bytes closes the char budget too,
     * so no key can violate the law — without this, every clean
     * document paid yep_tape_long_simple_key's full-tape re-walk (16%
     * of json-doc parse, the #739 residual) */
    t->_long_key_known = 1;
    t->count = count;
    t->_src = p;
    t->_srclen = len;
    return YEPTRIS_OK;

lreject:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_PARSE;

loverflow:
    /* a span the record cannot carry (#1819): the same verdict as a
     * reject for every caller that only branches on OK, with the cause
     * reported through *span_overflow for the lenient face's columns
     * fallback. No error message: each caller's fallback owns its own. */
    yeptris_tape_free(t);
    if (span_overflow != NULL) {
        *span_overflow = 1;
    }
    return YEPTRIS_ERROR_PARSE;
}

#define LNUM_RUN                                                                                   \
    do {                                                                                           \
        size_t ks_ = k;                                                                            \
        while (k + 8 <= len) {                                                                     \
            uint64_t w_ = yep_load_le64(p + k);                                                    \
            uint64_t nd_ =                                                                         \
                ((w_ + 0x4646464646464646ull) & 0x8080808080808080ull) |                           \
                (((w_ | 0x8080808080808080ull) - 0xB0B0B0B0B0B0B0B0ull) & 0x8080808080808080ull) | \
                (w_ & 0x8080808080808080ull);                                                      \
            if (nd_ != 0) {                                                                        \
                k += (size_t)yep_ctz64(nd_) >> 3;                                                  \
                break;                                                                             \
            }                                                                                      \
            k += 8;                                                                                \
        }                                                                                          \
        if (k > ks_) {                                                                             \
            saw_digit = 1;                                                                         \
        }                                                                                          \
    } while (0)

static YeptrisStatus yep_tape_walk_columns_fused(const char* p, size_t len, size_t open,
                                                 yeptris_json_tape* t, int strict_nums,
                                                 int clean_only) {
    /* The columns-primary edition of the record walk below: the same
     * arms (specialized member cycles, LSTR_SCAN, the digits law)
     * emitting the three columns directly — one pass, no records, no
     * materialization pass. The strict route's columns-eager contract
     * at the lenient lane's memory traffic. The record walk stays
     * byte-identical beside it; the differential suites pin the
     * equivalence. */
    if (tape_carve(t, len, 0) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    uint8_t* kinds = t->kinds;
    uint32_t* offs = t->offs;
    uint32_t* lens = t->lens;
    uint32_t open_at[YEP_JSON_WALK_DEPTH];
    uint8_t kind[YEP_JSON_WALK_DEPTH];

    kinds[0] = (uint8_t)YEP_T_DOC;
    offs[0] = 0;
    lens[0] = 0;

    uint8_t top_kind = p[open] == '[' ? 0 : 1;
    kinds[1] = top_kind ? (uint8_t)YEP_T_MAP_OPEN : (uint8_t)YEP_T_SEQ_OPEN;
    offs[1] = 0;
    lens[1] = 0;
    size_t count = 2;
    int depth = 1;
    open_at[0] = 1;
    kind[0] = top_kind;

    size_t i = open + 1;
    /* clean_only (parse_json's route): the walk enforces the clean-input
     * guarantees ITSELF, so no pre-pass runs — TABS REJECT (the caller
     * falls to the strict sequence, which owns the pinned error
     * precedences those inputs carry), replacing the entry's full-input
     * gate_scan + tab-memchr pre-passes: same routing by construction.
     *
     * Non-ASCII bytes are CONTENT, not a route (#1818): JSON's
     * structural characters are all ASCII, so a byte >= 0x80 can only
     * live inside a string (outside one it starts no token and the
     * value/after dispatches reject it — a grammar reject, as before).
     * The string arm VALIDATES those bytes in place (LSTR_SCAN: one
     * yep_utf8_validate_span over the content from its first high byte
     * — the encoding module's DFA, the charset SSOT) instead of
     * rejecting the whole document to the three-pass strict sequence.
     * An ill-formed string still REJECTS here and the strict sequence
     * re-derives the pinned verdict byte for byte (grammar first, then
     * the encoding error at yep_utf8_validate's byte) — only the fast
     * route's ACCEPTANCE grows; every error verdict is unchanged. The
     * records are the same (kind, content offset, raw length) whatever
     * the content bytes are, so the two routes agree by construction. */
    int cl = clean_only;
    if (top_kind) {
        goto lmap1;
    }
    goto lseq1;

    /* strict_nums: the parse_json route's contract is RFC 8259 AT
     * parse time, so its number arms validate the run in-place (the
     * settle pass disappears — the span is cache-warm here); the
     * standalone lenient entry keeps its deferred contract (0: the
     * run records unvalidated, yeptris_tape_convert owns it). */

    /* The specialized member loops (the #342 dispatch-chain cut): once
     * inside a container the grammar is a 2-state cycle — member or
     * separator — so the general chain's expect/key_slot machine and
     * its per-token re-dispatch are replaced by direct loops per kind.
     * Acceptance is IDENTICAL to the chain (the pinning suites hold:
     * Tape suite, LenientMatchesStrict, ErrorParity, the json corpora).
     *
     * lmap / lseq: positioned at a member (or the container's closer).
     * lvalue: scans one value (string/number/literal/container).
     * lafter: positioned after a complete value — ',' or the closer.
     * A close pops the frame; depth 0 ends the walk. */

#define LWS()                                                                                      \
    do {                                                                                           \
        while (i < len &&                                                                          \
               (p[i] == ' ' || p[i] == '\n' || p[i] == '\r' || (p[i] == '\t' && !cl))) {           \
            i++;                                                                                   \
        }                                                                                          \
        if (i >= len) {                                                                            \
            goto lreject;                                                                          \
        }                                                                                          \
    } while (0)

#define LPUSH(k)                                                                                   \
    do {                                                                                           \
        if (depth >= YEP_JSON_WALK_DEPTH) {                                                        \
            goto lreject;                                                                          \
        }                                                                                          \
        kinds[count] = (k) ? (uint8_t)YEP_T_MAP_OPEN : (uint8_t)YEP_T_SEQ_OPEN;                    \
        offs[count] = 0;                                                                           \
        lens[count] = 0;                                                                           \
        kind[depth] = (k);                                                                         \
        open_at[depth] = (uint32_t)count;                                                          \
        count++;                                                                                   \
        depth++;                                                                                   \
        i++;                                                                                       \
    } while (0)

#define LCLOSE()                                                                                   \
    do {                                                                                           \
        uint32_t lo_ = open_at[depth - 1];                                                         \
        kinds[count] = (uint8_t)YEP_T_CLOSE;                                                       \
        offs[count] = lo_;                                                                         \
        lens[count] = 0;                                                                           \
        offs[lo_] = (uint32_t)count;                                                               \
        count++;                                                                                   \
        i++;                                                                                       \
        depth--;                                                                                   \
        if (depth == 0) {                                                                          \
            goto ldone;                                                                            \
        }                                                                                          \
        if (kind[depth - 1]) {                                                                     \
            goto lmapafter;                                                                        \
        }                                                                                          \
        goto lseqafter;                                                                            \
    } while (0)

/* LSTR_SCAN(after) — the fused string arm, positioned at p[i] == '"'.
 * The inline SWAR rounds settle every span up to 32 bytes; spans past
 * them (or carrying an escape/C0/high in the window) settle in the
 * SIMD stop kernel json_str_find (#2016: one vector pass for close,
 * backslash, C0 and high bytes — the columns walk's reject_high is
 * always 1 so non-ASCII content declines to yep_json_string, whose
 * DFA validates it; the kernel replaces the quote_scan + c0 sweep
 * pair). yep_json_string (the escape grammar authority) runs only
 * when the kernel declines. `after` names the post-member label.
 *
 * #1818: the rounds are the ASCII fast path and keep their exact tests
 * (a high byte is still a reason for a round not to settle). What they
 * cannot settle — a span past their 32 bytes, an escape or C0 in the
 * window, or NON-ASCII content — settles in the kernel block below:
 * the stop scan and the DFA pass from the content's first high byte. */
#define LSTR_SCAN(after)                                                                           \
    do {                                                                                           \
        size_t j_ = i + 1;                                                                         \
        if (j_ + 8 <= len) {                                                                       \
            uint64_t w_ = yep_load_le64(p + j_);                                                   \
            uint64_t qm_ = (w_ ^ 0x2222222222222222ull);                                           \
            uint64_t bm_ = (w_ ^ 0x5C5C5C5C5C5C5C5Cull);                                           \
            qm_ = (qm_ - 0x0101010101010101ull) & ~qm_ & 0x8080808080808080ull;                    \
            bm_ = (bm_ - 0x0101010101010101ull) & ~bm_ & 0x8080808080808080ull;                    \
            uint64_t c0_ = (w_ - 0x2020202020202020ull) & ~w_ & 0x8080808080808080ull;             \
            uint64_t hi_ = cl ? (w_ & 0x8080808080808080ull) : 0;                                  \
            if (qm_ != 0 && ((bm_ | c0_ | hi_) & (qm_ - 1)) == 0) {                                \
                size_t cl_ = j_ + (size_t)yep_ctz64(qm_) / 8;                                      \
                kinds[count] = (uint8_t)YEP_T_STR;                                                 \
                offs[count] = (uint32_t)(j_);                                                      \
                lens[count] = (uint32_t)((cl_ - j_));                                              \
                count++;                                                                           \
                i = cl_ + 1;                                                                       \
                goto after;                                                                        \
            }                                                                                      \
            /* rounds 2-4 (up to 32 bytes inline): the email-class strings                         \
             * close here without the kernel scan and its redundant content                        \
             * re-sweep; reached only when round 1 had no close, so the                            \
             * short-string case pays nothing. Spans past 32 bytes — and                         \
             * any escape/C0/high in the window — settle in the kernel block                     \
             * below (#2016: the per-ISA json_str_find scan in place of the                        \
             * quote_scan + c0 sweep pair; the SIMD kernel measured slower                         \
             * than these inline rounds for <= 20-byte spans, so it serves                         \
             * only the spans this loop declines) */                                               \
            if ((qm_ | bm_ | c0_ | hi_) == 0) {                                                    \
                size_t nr_ = (len - j_) >> 3;                                                      \
                if (nr_ > 4) {                                                                     \
                    nr_ = 4;                                                                       \
                }                                                                                  \
                for (size_t r_ = 1; r_ < nr_; r_++) {                                              \
                    size_t b2_ = j_ + (r_ << 3);                                                   \
                    w_ = yep_load_le64(p + b2_);                                                   \
                    qm_ = (w_ ^ 0x2222222222222222ull);                                            \
                    bm_ = (w_ ^ 0x5C5C5C5C5C5C5C5Cull);                                            \
                    qm_ = (qm_ - 0x0101010101010101ull) & ~qm_ & 0x8080808080808080ull;            \
                    bm_ = (bm_ - 0x0101010101010101ull) & ~bm_ & 0x8080808080808080ull;            \
                    c0_ = (w_ - 0x2020202020202020ull) & ~w_ & 0x8080808080808080ull;              \
                    hi_ = cl ? (w_ & 0x8080808080808080ull) : 0;                                   \
                    if (qm_ != 0 && ((bm_ | c0_ | hi_) & (qm_ - 1)) == 0) {                        \
                        size_t cl_ = b2_ + (size_t)yep_ctz64(qm_) / 8;                             \
                        kinds[count] = (uint8_t)YEP_T_STR;                                         \
                        offs[count] = (uint32_t)(j_);                                              \
                        lens[count] = (uint32_t)((cl_ - j_));                                      \
                        count++;                                                                   \
                        i = cl_ + 1;                                                               \
                        goto after;                                                                \
                    }                                                                              \
                    if ((qm_ | bm_ | c0_ | hi_) != 0) {                                            \
                        break; /* escape, c0 or hi: the kernel block settles */                    \
                    }                                                                              \
                }                                                                                  \
            }                                                                                      \
        }                                                                                          \
        {                                                                                          \
            const yep_text_kernels* kk_ = yep_text_active();                                       \
            /* reject_high=1: a high byte declines to the general path below,                      \
             * where the DFA validates the UTF-8 span (#1818); the old                             \
             * quote_scan + sweep pair re-walked the whole content */                              \
            ptrdiff_t r_ = kk_->json_str_find(p + j_, len - j_, 1);                                \
            if (r_ >= 0 && p[j_ + (size_t)r_] == '"') {                                            \
                size_t cl_ = j_ + (size_t)r_;                                                      \
                kinds[count] = (uint8_t)YEP_T_STR;                                                 \
                offs[count] = (uint32_t)(j_);                                                      \
                lens[count] = (uint32_t)((cl_ - j_));                                              \
                count++;                                                                           \
                i = cl_ + 1;                                                                       \
                goto after;                                                                        \
            }                                                                                      \
        }                                                                                          \
        {                                                                                          \
            size_t at_ = i;                                                                        \
            size_t cl_ = 0;                                                                        \
            int esc_ = 0;                                                                          \
            if (!yep_json_string(p, len, &i, &cl_, &esc_)) {                                       \
                goto lreject;                                                                      \
            }                                                                                      \
            /* the kernel settled escapes and raw C0; the encoding fact over                       \
             * the raw content (escapes are ASCII bytes) validates from the                        \
             * content start — a sequence boundary */                                            \
            if (cl && !yep_utf8_validate_span((const unsigned char*)p + at_ + 1, cl_ - at_ - 1)) { \
                goto lreject;                                                                      \
            }                                                                                      \
            kinds[count] = (uint8_t)YEP_T_STR;                                                     \
            offs[count] = (uint32_t)((at_ + 1));                                                   \
            lens[count] = (uint32_t)((cl_ - at_ - 1));                                             \
            count++;                                                                               \
            i = cl_ + 1;                                                                           \
        }                                                                                          \
        goto after;                                                                                \
    } while (0)

/* The map member cycle — ONE contiguous region (the json-doc lesson:
 * a goto web across value/key/after regions scattered the hot path and
 * cost 2.7x on the flat-map shape). Values scan inline; only nested
 * containers, literals, and the kernel string fallback leave the
 * cycle. Acceptance is the chain's: no trailing commas, string keys
 * only, `:` required, closers only in first-member position. */
lmap1: /* {} closes here */
    LWS();
    if (p[i] == '}') {
        LCLOSE();
    }
    if (p[i] != '"') {
        goto lreject;
    }
    goto lmapkey;

lmap: /* a member MUST follow (after ','): JW_KEY — a closer rejects */
    /* compact fast path: the byte is the key's quote already — LWS's
     * loop would examine it once and exit */
    if (i < len && p[i] == '"') {
        goto lmapkey;
    }
    LWS();
    if (p[i] != '"') {
        goto lreject;
    }
lmapkey: { LSTR_SCAN(lmapcolon); }
lmapcolon:
    if (i < len && p[i] == ':') {
        i++;
        /* compact fast path: the value byte follows the colon with no
         * whitespace — one load dispatches it (the ws test below is
         * what LWS would run anyway) */
        if (i < len) {
            char v = p[i];
            if (v != ' ' && v != '\n' && v != '\r' && (cl || v != '\t')) {
                goto lmapval;
            }
        }
        LWS();
        goto lmapval;
    }
    LWS();
    if (p[i] != ':') {
        goto lreject;
    }
    i++;
    LWS();
lmapval: {
    char c = p[i];
    if (c == '"') {
        LSTR_SCAN(lmapafter);
    }
    if ((unsigned)(c - '0') <= 9u || c == '-') {
        size_t k = i + 1;
        /* the digits-only tracking makes the pure-integer case a
         * 3-cycle leading-zero check — number_shape (a call + a
         * rescan, 13% of json-doc) runs only for dot/exp spans */
        int digits_only = 1, saw_digit = (c != '-');
        LNUM_RUN;
        while (k < len) {
            char d = p[k];
            if ((unsigned)(d - '0') <= 9u) {
                k++;
                saw_digit = 1;
                continue;
            }
            /* the flag clears only on a CONSUMED byte: the run's
             * terminator (',', '}', ']', whitespace) must leave
             * digits_only intact, or every plain integer followed
             * by a delimiter falls into the full validator */
            if (d == '-' || d == '+' || d == '.' || d == 'e' || d == 'E') {
                digits_only = 0;
                k++;
                continue;
            }
            break;
        }
        if (strict_nums) {
            int ok;
            if (digits_only && saw_digit) {
                size_t d0 = (c == '-') ? i + 1 : i;
                ok = (k - d0 == 1) || p[d0] != '0';
            } else {
                ok = tape_num_ok(p + i, (size_t)(k - i));
            }
            if (!ok) {
                goto lreject;
            }
        }
        kinds[count] =
            strict_nums ? ((digits_only && saw_digit) ? (uint8_t)YEP_T_INT : (uint8_t)YEP_T_FLOAT)
                        : (uint8_t)YEP_T_NUM;
        offs[count] = (uint32_t)i;
        lens[count] = (uint32_t)(k - i);
        count++;
        i = k;
        goto lmapafter;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        size_t wl = c == 'f' ? 5 : 4;
        if (i + wl > len) {
            goto lreject;
        }
        uint32_t got4 = yep_load_le32(p + i);
        if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                     : c == 'n' ? 0x6C6C756Eu /* "null" */
                                : 0x736C6166u /* "fals" */) ||
            (c == 'f' && p[i + 4] != 'e')) {
            goto lreject;
        }
        if (i + wl < len) {
            char z = p[i + wl];
            if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                z != '}' && z != ':') {
                goto lreject;
            }
        }
        kinds[count] = c == 'n' ? (uint8_t)YEP_T_NULL
                                : (c == 't' ? (uint8_t)YEP_T_TRUE : (uint8_t)YEP_T_FALSE);
        offs[count] = (uint32_t)i;
        lens[count] = (uint32_t)wl;
        count++;
        i += wl;
        goto lmapafter;
    }
    if (c == '{') {
        LPUSH(1);
        goto lmap1;
    }
    if (c == '[') {
        LPUSH(0);
        goto lseq1;
    }
    goto lreject;
}

lmapafter:
    /* compact fast path: value ',' key directly — the two LWS hops the
     * general form runs both exit on byte one here */
    if (i < len && p[i] == ',') {
        i++;
        if (i < len && p[i] == '"') {
            goto lmapkey;
        }
        goto lmap;
    }
    LWS();
    if (p[i] == ',') {
        i++;
        goto lmap;
    }
    if (p[i] == '}') {
        LCLOSE();
    }
    goto lreject;

/* The sequence member cycle — the same single-region shape. */
lseq1: /* [] closes here */
    LWS();
    if (p[i] == ']') {
        LCLOSE();
    }
    goto lseqval;

lseq: /* a member MUST follow (after ','): JW_VALUE */
    LWS();
lseqval: {
    char c = p[i];
    if (c == '"') {
        LSTR_SCAN(lseqafter);
    }
    if ((unsigned)(c - '0') <= 9u || c == '-') {
        size_t k = i + 1;
        int digits_only = 1, saw_digit = (c != '-');
        LNUM_RUN;
        while (k < len) {
            char d = p[k];
            if ((unsigned)(d - '0') <= 9u) {
                k++;
                saw_digit = 1;
                continue;
            }
            /* consumed-only clearing: see the map arm's comment */
            if (d == '-' || d == '+' || d == '.' || d == 'e' || d == 'E') {
                digits_only = 0;
                k++;
                continue;
            }
            break;
        }
        if (strict_nums) {
            int ok;
            if (digits_only && saw_digit) {
                size_t d0 = (c == '-') ? i + 1 : i;
                ok = (k - d0 == 1) || p[d0] != '0';
            } else {
                ok = tape_num_ok(p + i, (size_t)(k - i));
            }
            if (!ok) {
                goto lreject;
            }
        }
        kinds[count] =
            strict_nums ? ((digits_only && saw_digit) ? (uint8_t)YEP_T_INT : (uint8_t)YEP_T_FLOAT)
                        : (uint8_t)YEP_T_NUM;
        offs[count] = (uint32_t)i;
        lens[count] = (uint32_t)(k - i);
        count++;
        i = k;
        goto lseqafter;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        size_t wl = c == 'f' ? 5 : 4;
        if (i + wl > len) {
            goto lreject;
        }
        uint32_t got4 = yep_load_le32(p + i);
        if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                     : c == 'n' ? 0x6C6C756Eu /* "null" */
                                : 0x736C6166u /* "fals" */) ||
            (c == 'f' && p[i + 4] != 'e')) {
            goto lreject;
        }
        if (i + wl < len) {
            char z = p[i + wl];
            if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                z != '}' && z != ':') {
                goto lreject;
            }
        }
        kinds[count] = c == 'n' ? (uint8_t)YEP_T_NULL
                                : (c == 't' ? (uint8_t)YEP_T_TRUE : (uint8_t)YEP_T_FALSE);
        offs[count] = (uint32_t)i;
        lens[count] = (uint32_t)wl;
        count++;
        i += wl;
        goto lseqafter;
    }
    if (c == '{') {
        LPUSH(1);
        goto lmap1;
    }
    if (c == '[') {
        LPUSH(0);
        goto lseq1;
    }
    goto lreject;
}

lseqafter:
    /* compact fast path: value ',' value directly — both LWS hops exit
     * on byte one here */
    if (i < len && p[i] == ',') {
        i++;
        if (i < len) {
            char v = p[i];
            if (v != ' ' && v != '\n' && v != '\r' && (cl || v != '\t')) {
                goto lseqval;
            }
        }
        goto lseq;
    }
    LWS();
    if (p[i] == ',') {
        i++;
        goto lseq;
    }
    if (p[i] == ']') {
        LCLOSE();
    }
    goto lreject;

ldone:
#undef LWS
#undef LNUM_RUN
#undef LPUSH
#undef LCLOSE
#undef LSTR_SCAN

{
    size_t tail = i;
    while (tail < len &&
           (p[tail] == ' ' || p[tail] == '\n' || p[tail] == '\r' || (p[tail] == '\t' && !cl))) {
        tail++;
    }
    if (tail != len) {
        goto lreject;
    }
}
    t->count = count;
    t->_src = p;
    t->_srclen = len;
    t->_cols_ready = 1;
    return YEPTRIS_OK;

lreject:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_PARSE;
}

static YEP_UNUSED_FN YeptrisStatus tape_walk_lnt(const char* p, size_t len, size_t open,
                                                 const uint32_t* idx, size_t nidx,
                                                 yeptris_json_tape* t) {
    if (tape_carve(t, len, 0) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    uint8_t* kinds = t->kinds;
    uint32_t* offs = t->offs;
    uint32_t* lens = t->lens;
    uint32_t open_at[YEP_JSON_WALK_DEPTH];
    uint8_t kind[YEP_JSON_WALK_DEPTH];

    kinds[0] = YEP_T_DOC;
    offs[0] = 0;
    lens[0] = 0;

    uint8_t top_kind = p[open] == '[' ? 0 : 1;
    kinds[1] = top_kind ? YEP_T_MAP_OPEN : YEP_T_SEQ_OPEN;
    offs[1] = 0;
    lens[1] = 0;
    uint32_t top_open = 1;
    size_t count = 2;
    uint8_t top_expect = top_kind ? JW_KEY_OR_CLOSE : JW_VALUE_OR_CLOSE;
    int key_slot = top_kind ? 1 : 0;
    int depth = 1;
    open_at[0] = top_open;
    kind[0] = top_kind;

    size_t si = 0;
    while (si < nidx && idx[si] <= open) {
        si++; /* the root opener (and anything before it) is consumed */
    }
    for (;;) {
        if (si >= nidx) {
            goto reject; /* EOF mid-structure */
        }
        size_t at = idx[si++];
        if (at >= len) {
            goto reject;
        }
        char c = p[at];

        if (top_expect == JW_COLON) {
            if (c != ':') {
                goto reject;
            }
            top_expect = JW_VALUE;
            key_slot = 0;
            continue;
        }
        if (top_expect == JW_COMMA_OR_CLOSE) {
            if (c == ',') {
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                key_slot = top_kind ? 1 : 0;
                continue;
            }
            if (c != ']' && c != '}') {
                goto reject;
            }
        } else if (key_slot) {
            if (c != '"' && c != ']' && c != '}') {
                goto reject;
            }
        }

        if (c == '"') {
            size_t j = at + 1;
            size_t close = 0;
            int esc = 0;
            /* SWAR settle: one u64 window closes the corpus's 1-8
             * byte strings without the call; anything else (escape,
             * C0, longer) falls back to the kernel authority */
            if (j + 8 <= len) {
                uint64_t w = yep_load_le64(p + j);
                uint64_t qm = (w ^ 0x2222222222222222ull);
                uint64_t bm = (w ^ 0x5C5C5C5C5C5C5C5Cull);
                qm = (qm - 0x0101010101010101ull) & ~qm & 0x8080808080808080ull;
                bm = (bm - 0x0101010101010101ull) & ~bm & 0x8080808080808080ull;
                uint64_t c0 = (w - 0x2020202020202020ull) & ~w & 0x8080808080808080ull;
                if (qm != 0 && ((bm | c0) & (qm - 1)) == 0) {
                    close = j + (size_t)yep_ctz64(qm) / 8;
                    kinds[count] = YEP_T_STR;
                    offs[count] = (uint32_t)j;
                    lens[count] = (uint32_t)(close - j);
                    count++;
                    goto str_done;
                }
            }
            size_t i = at;
            if (!yep_json_string(p, len, &i, &close, &esc)) {
                goto reject;
            }
            kinds[count] = YEP_T_STR;
            offs[count] = (uint32_t)(at + 1);
            lens[count] = (uint32_t)(close - at - 1);
            count++;
        str_done:
            if (key_slot) {
                /* colon peek: consume it without a loop round */
                if (si < nidx && p[idx[si]] == ':') {
                    si++;
                    top_expect = JW_VALUE;
                    key_slot = 0;
                } else {
                    top_expect = JW_COLON;
                }
            } else {
                goto comma_peek;
            }
            continue;
        }
        if ((unsigned)(c - '0') <= 9u || c == '-') {
            /* the deferred arm: the span runs to the next token,
             * trailing ws trimmed — no grammar scan, no shape split */
            size_t end = (si < nidx) ? idx[si] : len;
            while (end > at && (p[end - 1] == ' ' || p[end - 1] == '\t' || p[end - 1] == '\n' ||
                                p[end - 1] == '\r')) {
                end--;
            }
            kinds[count] = YEP_T_NUM;
            offs[count] = (uint32_t)at;
            lens[count] = (uint32_t)(end - at);
            count++;
        comma_peek:
            /* comma peek: the value-or-key separator consumes without
             * a loop round (the corpus's dominant cycle) */
            if (si < nidx && p[idx[si]] == ',') {
                si++;
                top_expect = top_kind ? JW_KEY : JW_VALUE;
                key_slot = top_kind ? 1 : 0;
            } else {
                top_expect = JW_COMMA_OR_CLOSE;
            }
            continue;
        }
        if (c == ']' || c == '}') {
            int want = c == ']' ? 0 : 1;
            if (top_kind != want ||
                (top_expect != JW_VALUE_OR_CLOSE && top_expect != JW_KEY_OR_CLOSE &&
                 top_expect != JW_COMMA_OR_CLOSE)) {
                goto reject;
            }
            kinds[count] = YEP_T_CLOSE;
            offs[count] = top_open;
            lens[count] = 0;
            offs[top_open] = (uint32_t)count;
            count++;
            depth--;
            if (depth == 0) {
                break;
            }
            top_kind = kind[depth - 1];
            top_expect = JW_COMMA_OR_CLOSE;
            top_open = open_at[depth - 1];
            key_slot = 0;
            continue;
        }
        if (c == '{' || c == '[') {
            if (depth >= YEP_JSON_WALK_DEPTH) {
                goto reject;
            }
            kind[depth - 1] = top_kind;
            open_at[depth - 1] = top_open;
            top_kind = c == '[' ? 0 : 1;
            kinds[count] = c == '[' ? YEP_T_SEQ_OPEN : YEP_T_MAP_OPEN;
            offs[count] = 0;
            lens[count] = 0;
            top_open = (uint32_t)count;
            count++;
            top_expect = top_kind ? JW_KEY_OR_CLOSE : JW_VALUE_OR_CLOSE;
            key_slot = top_kind ? 1 : 0;
            kind[depth] = top_kind;
            open_at[depth] = top_open;
            depth++;
            continue;
        }
        if (c == 't' || c == 'f' || c == 'n') {
            size_t wl = c == 'f' ? 5 : 4;
            if (at + wl > len) {
                goto reject;
            }
            uint32_t got4 = yep_load_le32(p + at);
            if (got4 != (c == 't'   ? 0x65757274u /* "true" */
                         : c == 'n' ? 0x6C6C756Eu /* "null" */
                                    : 0x736C6166u /* "fals" */) ||
                (c == 'f' && p[at + 4] != 'e')) {
                goto reject;
            }
            if (at + wl < len) {
                char z = p[at + wl];
                if (z != ' ' && z != '\t' && z != '\n' && z != '\r' && z != ',' && z != ']' &&
                    z != '}' && z != ':') {
                    goto reject;
                }
            }
            kinds[count] = c == 'n' ? YEP_T_NULL : (c == 't' ? YEP_T_TRUE : YEP_T_FALSE);
            offs[count] = (uint32_t)at;
            lens[count] = (uint32_t)wl;
            count++;
            top_expect = JW_COMMA_OR_CLOSE;
            key_slot = 0;
            continue;
        }
        goto reject;
    }
    /* trailing residue: after the root close, any remaining token is
     * non-ws garbage (pure trailing ws emits no tokens) */
    if (si != nidx) {
        goto reject;
    }
    t->count = count;
    t->_src = p;
    t->_srclen = len;
    return YEPTRIS_OK;

reject:
    yeptris_tape_free(t);
    return YEPTRIS_ERROR_PARSE;
}

YEPTRIS_API YeptrisStatus yeptris_parse_json_tape_lenient(const char* source, size_t len,
                                                          yeptris_json_tape* tape) {
    if ((source == NULL && len != 0) || tape == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    memset(tape, 0, sizeof(*tape));
    if (len > YEP_JSON_LEN_MAX) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0, YEP_JSON_LEN_REFUSED_MSG);
        return YEPTRIS_ERROR_ARG;
    }

    /* lenient defers grammar only; strings borrow validated spans, so
     * the encoding gate keeps the strict fallback (non-ASCII rides
     * yeptris_parse_json_tape unchanged) */
    if (len > 0 && yep_text_active()->gate_scan(source, len)) {
        return yeptris_parse_json_tape(source, len, tape);
    }

    size_t at = 0;
    while (at < len &&
           (source[at] == ' ' || source[at] == '\t' || source[at] == '\n' || source[at] == '\r')) {
        at++;
    }
    if (at >= len) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, at,
                      "empty document (lenient tape)");
        return YEPTRIS_ERROR_PARSE;
    }

    if (source[at] == '[' || source[at] == '{') {
        /* the fused walk IS the lenient route: one pass beats the
         * stage-1 + span two-pass on every bench corpus (json-doc
         * 1.65x, json-users 2.2x — the ledger's #85 scoping), and
         * this exact call already carried the route's verdicts as the
         * escape/C0 fallback, so acceptance is unchanged. */
        int overflow = 0;
        int rc =
            yep_tape_walk_lenient_fused(source, len, at, tape, 0, 0, 0, &overflow, NULL, 0, NULL);
        if (overflow) {
            /* a token at or past the record's 24-bit len field (16 MiB):
             * the record route refused it rather than mask it (#1819) —
             * the strict face's columns route carries the 32-bit span,
             * the same hand-off the non-ASCII route above makes. A
             * tab-carrying document is then the strict face's to reject:
             * a refusal, never a short span. The simple-key law below
             * still reads the verdict off the columns. */
            rc = yeptris_parse_json_tape(source, len, tape);
        }
        if (rc != YEPTRIS_OK) {
            return rc;
        }
        /* the YAML simple-key law rides the fused route too: a key
         * whose raw span crosses 1024 defers to the engine's clean
         * error — the JSON-class walk has no YAML laws, and the other
         * routes (engine_run, the marshal drains) reject the same
         * span, so acceptance here broke whole/chunked marshal parity
         * (the nightly's round 108) */
        if (yep_tape_long_simple_key(tape)) {
            yep_error_set(yep_error_tls(), YEP_ERR_KEY_TOO_LONG, 1, (uint32_t)(at + 1), at, NULL);
            return YEPTRIS_ERROR_PARSE;
        }
        return YEPTRIS_OK;
    }

    /* scalar root: one record, same deferred split for numbers */
    if (tape_carve(tape, len, 0) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    tape->_src = source;
    tape->_srclen = len;
    tape_ctx c = {tape, len + 2, {0}, 0, 0};
    if (!rec_put(&c, YEP_T_DOC, 0, 0)) {
        goto lnt_root_mem;
    }
    if (source[at] == '"') {
        size_t i = at;
        size_t close = 0;
        int esc = 0;
        if (!yep_json_string(source, len, &i, &close, &esc) ||
            !rec_put(&c, YEP_T_STR, (uint32_t)(at + 1), (uint32_t)(close - at - 1))) {
            goto lnt_root_reject;
        }
        while (i < len &&
               (source[i] == ' ' || source[i] == '\t' || source[i] == '\n' || source[i] == '\r')) {
            i++;
        }
        if (i != len) {
            goto lnt_root_reject;
        }
        return YEPTRIS_OK;
    }
    if (source[at] == 't' || source[at] == 'f' || source[at] == 'n') {
        const char* word = source[at] == 't' ? "true" : (source[at] == 'f' ? "false" : "null");
        size_t i = at;
        if (!yep_json_literal(source, len, &i, word)) {
            goto lnt_root_reject;
        }
        while (i < len &&
               (source[i] == ' ' || source[i] == '\t' || source[i] == '\n' || source[i] == '\r')) {
            i++;
        }
        if (i != len) {
            goto lnt_root_reject;
        }
        uint8_t k = source[at] == 'n' ? YEP_T_NULL : (source[at] == 't' ? YEP_T_TRUE : YEP_T_FALSE);
        if (!rec_put(&c, k, (uint32_t)at, (uint32_t)(i - at))) {
            goto lnt_root_mem;
        }
        return YEPTRIS_OK;
    }
    {
        size_t end = len;
        while (end > at && (source[end - 1] == ' ' || source[end - 1] == '\t' ||
                            source[end - 1] == '\n' || source[end - 1] == '\r')) {
            end--;
        }
        if (!rec_put(&c, YEP_T_NUM, (uint32_t)at, (uint32_t)(end - at))) {
            goto lnt_root_mem;
        }
        return YEPTRIS_OK;
    }

lnt_root_mem:
    yeptris_tape_free(tape);
    return YEPTRIS_ERROR_MEMORY;
lnt_root_reject:
    yeptris_tape_free(tape);
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, at,
                  "not strict JSON at byte %zu (lenient tape)", at);
    return YEPTRIS_ERROR_PARSE;
}

YEPTRIS_API YeptrisStatus yeptris_parse_json_tape(const char* source, size_t len,
                                                  yeptris_json_tape* tape) {
    if ((source == NULL && len != 0) || tape == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    memset(tape, 0, sizeof(*tape));
    if (len > YEP_JSON_LEN_MAX) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0, YEP_JSON_LEN_REFUSED_MSG);
        return YEPTRIS_ERROR_ARG;
    }

    /* #474: the entry's full-input gate_scan pre-pass moves to the
     * reject path (the #342/#81 law on parse_json, now here): the
     * columns-primary fused walk runs with tabs REJECTED inline — so on
     * accepted documents the NEON gate scan (the profile's 5% lane)
     * never runs. #1818: non-ASCII string content no longer rejects —
     * the walk validates it in place (one DFA pass per non-ASCII
     * string; the records are charset-independent) — so a mostly-ASCII
     * document with a few wide runs stays on the one-pass walk instead
     * of paying the three-pass sequence below. A walk reject re-gates:
     * the record walk and the encoding-owed decision read `gated` only
     * when actually taken, and every error precedence below is
     * unchanged (the validating sequence consumes the same bit). */
    int gated;
    size_t off = 0;
    while (off < len && (source[off] == ' ' || source[off] == '\t' || source[off] == '\n' ||
                         source[off] == '\r')) {
        off++;
    }
    int container = off < len && (source[off] == '[' || source[off] == '{');
    if (container) {
        /* the columns-primary fused walk: one pass, columns eager
         * by construction, strict numbers classified at walk time */
        if (yep_tape_walk_columns_fused(source, len, off, tape, 1, 1) == YEPTRIS_OK) {
            return YEPTRIS_OK;
        }
    }
    gated = len > 0 && yep_text_active()->gate_scan(source, len);
    if (container && !gated) {
        /* the token-contract route: stage 1 (vector indexes) + the
         * lean walk. Measured BEHIND the fused walk on json-doc
         * (417-426 vs 526-533: stage 1 at 1408 MB/s + a walk whose
         * arms carry the same grammar cost) — gated OFF until the
         * sized cuts land (the op-table classifier trick, the
         * specialized map/seq loops, stage-1 string closes). The
         * fused walk is the shipped route; the law. */
#if YEP_TOKEN_CONTRACT_ROUTE
        uint32_t* idx = (uint32_t*)malloc((len + 2) * sizeof(uint32_t));
        if (idx == NULL) {
            return YEPTRIS_ERROR_MEMORY;
        }
        size_t nidx = 0;
        unsigned sflags = 0;
        if (yep_text_active()->json_stage1(source, len, idx, &nidx, &sflags)) {
            YeptrisStatus st = tape_walk_idx(source, len, off, idx, nidx, tape);
            free(idx);
            if (st != YEPTRIS_ERROR_PARSE) {
                return st; /* OK or MEMORY; a reject falls through */
            }
        } else {
            free(idx);
        }
#endif
        /* the record walk — the DOM route's exact call and flags
         * (strict numbers at record time). Gate-dirty documents stay
         * out of it (tabs, ill-formed UTF-8 — the #1818 walk validated
         * the well-formed ones itself): the gate above keeps today's
         * routing, where the validating sequence below owns them. */
        YeptrisStatus st = tape_walk(source, len, off, tape, 1);
        if (st != YEPTRIS_ERROR_PARSE) {
            return st; /* OK or MEMORY; a reject falls through */
        }
    }

    /* The validating sequence — parse_json's fallback, byte for byte
     * in precedence: grammar, then encoding when the gate tripped. */
    size_t verr = 0;
    if (!yep_json_document(source, len, &verr)) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, verr,
                      "not strict JSON at byte %zu", verr);
        return YEPTRIS_ERROR_PARSE;
    }
    if (gated) {
        size_t uerr = 0;
        if (!yep_utf8_validate((const unsigned char*)source, len, &uerr)) {
            yep_error_set(yep_error_tls(), YEP_ERR_ENCODING, 0, 0, uerr,
                          "ill-formed UTF-8 at byte %zu", uerr);
            return YEPTRIS_ERROR_ENCODING;
        }
    }

    size_t at = 0;
    while (at < len &&
           (source[at] == ' ' || source[at] == '\t' || source[at] == '\n' || source[at] == '\r')) {
        at++;
    }
    if (at < len && (source[at] == '[' || source[at] == '{')) {
        YeptrisStatus st = tape_walk(source, len, at, tape, 0);
        if (st == YEPTRIS_OK || st == YEPTRIS_ERROR_MEMORY) {
            return st;
        }
        yep_error_set(yep_error_tls(), YEP_ERR_INTERNAL, 0, 0, at,
                      "tape walk rejected a validated document at byte %zu", at);
        return YEPTRIS_ERROR_INTERNAL;
    }
    if (tape_carve(tape, len, 0) != YEPTRIS_OK) {
        return YEPTRIS_ERROR_MEMORY;
    }
    tape->_src = source;
    tape->_srclen = len;
    tape_ctx c = {tape, len + 2, {0}, 0, 0};
    if (!rec_put(&c, YEP_T_DOC, 0, 0) || !tape_put_root_scalar(&c, source, len, at)) {
        yep_error_set(yep_error_tls(), YEP_ERR_INTERNAL, 0, 0, at,
                      "tape scalar conversion rejected a validated root at byte %zu", at);
        yeptris_tape_free(tape);
        return YEPTRIS_ERROR_INTERNAL;
    }
    return YEPTRIS_OK;
}

YEPTRIS_API size_t yeptris_tape_convert(yeptris_json_tape* t, size_t from, size_t to,
                                        int64_t* ivals, double* dvals) {
    if (t == NULL) {
        return SIZE_MAX;
    }
    if (yeptris_tape_columns(t) != 0) {
        return SIZE_MAX; /* the columns could not be materialized */
    }
    if (t->_src == NULL || from > to || to > t->count) {
        return SIZE_MAX;
    }
    const char* p = (const char*)t->_src;
    size_t n = 0;
    for (size_t i = from; i < to; i++) {
        uint8_t k = t->kinds[i];
        if (k != YEP_T_INT && k != YEP_T_FLOAT && k != YEP_T_NUM) {
            continue;
        }
        size_t j = 0;
        int64_t iv = 0;
        double dv = 0;
        int shape = 0;
        if (!yep_json_number_scan(p + t->offs[i], t->lens[i], &j, &shape, &iv, &dv) ||
            j != t->lens[i]) {
            /* full-span consumption: strict spans always re-scan whole
             * (grammar-validated at parse); a lenient NUM run that
             * stops early carries non-number bytes — the drain-side
             * reject the deferred contract promises */
            return SIZE_MAX;
        }
        if (shape == 0) {
            if (ivals != NULL) {
                ivals[i] = iv;
            }
        } else {
            if (shape == 2) {
                t->int_min = 1;
            }
            if (dvals != NULL) {
                dvals[i] = dv;
            }
        }
        n++;
    }
    return n;
}

YEPTRIS_API void yeptris_string_view_free(YeptrisStringView* view) {
    if (view == NULL) {
        return;
    }
    if (view->owned && view->p != NULL) {
        free((void*)view->p);
    }
    memset(view, 0, sizeof(*view));
}

YEPTRIS_API YeptrisStatus yeptris_tape_string_view(const yeptris_json_tape* tape, size_t rec,
                                                   YeptrisStringView* out) {
    if (out == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    memset(out, 0, sizeof(*out));
    if (tape == NULL || rec >= tape->count) {
        return YEPTRIS_ERROR_ARG;
    }
    /* One record read, whichever storage carries it (the interleaved
     * record on the record-primary routes, the columns on the strict
     * route) — never materializes the lazy columns. */
    uint8_t k;
    uint32_t off, len;
    if (tape->recs != NULL && tape->_rec_primary) {
        yeptris_tape_rec v = tape->recs[rec];
        k = (uint8_t)(v & 0xFFu);
        len = (uint32_t)((v >> 8) & 0xFFFFFFu);
        off = (uint32_t)(v >> 32);
    } else {
        if (tape->kinds == NULL) {
            return YEPTRIS_ERROR_ARG; /* a column-primary tape without columns */
        }
        k = tape->kinds[rec];
        off = tape->offs[rec];
        len = tape->lens[rec];
    }
    if (k != YEP_T_STR) {
        return YEPTRIS_ERROR_ARG;
    }
    if (len == 0) {
        return YEPTRIS_OK; /* the empty string: p NULL, len 0, borrowed */
    }
    const char* src = (const char*)tape->_src;
    if (src == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    const char* p = src + off;
    if (memchr(p, '\\', len) == NULL) {
        /* no escape: the raw span IS the decoded string — borrowed
         * zero-copy into the source buffer */
        out->p = p;
        out->len = len;
        return YEPTRIS_OK;
    }
    /* an escaped span decodes into a heap buffer the view owns; the
     * decode only shrinks, so the raw span bounds the output */
    char* dst = (char*)malloc(len);
    if (dst == NULL) {
        return YEPTRIS_ERROR_MEMORY;
    }
    uint32_t n = yep_finish_double_into(src, off, off + len, dst, len);
    out->p = dst;
    out->len = n;
    out->owned = 1;
    return YEPTRIS_OK;
}

YEPTRIS_API void yeptris_tape_free(yeptris_json_tape* tape) {
    if (tape == NULL) {
        return;
    }
    yep_carve_release((yep_carve*)tape->_block);
    memset(tape, 0, sizeof(*tape));
}
