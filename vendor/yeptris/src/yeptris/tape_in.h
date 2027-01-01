/* tape_in.h — the tape module's internal seams (not public ABI).
 *
 * parse.c's #342 slice-2 lazy route drives the fused lenient walk
 * directly: the gate and opener checks it already ran must not be
 * repeated (the lenient public entry re-gates). The walk's contract
 * is the public entry's: gate-clean buffer, p[open] is '[' or '{',
 * tail must be whitespace-only. */
#ifndef YEP_TAPE_IN_H
#define YEP_TAPE_IN_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/parse.h>
#include <yeptris/tape.h>

#include "parse/keydup.h"
#include "scan/json.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The JSON faces' input cap (#1953): a tape record carries a uint32
 * span and a 24-bit length field, so a document past 4 GiB - 16 refuses
 * BEFORE any byte is read — YEPTRIS_ERROR_ARG with the message below.
 * The public tape entries enforce it at their head; yeptris_parse_json
 * enforces the same cap so an over-cap buffer gets ONE verdict on every
 * JSON face (the eager-DOM fallback below the cap is byte-identical
 * either way). */
#define YEP_JSON_LEN_MAX 0xFFFFFFF0u
#define YEP_JSON_LEN_REFUSED_MSG "tape spans are uint32; document exceeds 4 GiB"

/* tape.c (was tape_walk_lnt_fused) */
int yep_tape_long_simple_key(const yeptris_json_tape* t);

/* The record carve's payload bytes for an input of `len` (#2016): the
 * size the small-document single-slab route reserves before the inline
 * carve (yep_carve_init_inline). 0 when the product would overflow. */
size_t yep_json_tape_block_bytes(size_t len);

/* ---- duplicate-key detection inside the fused walk (#2032) ----
 *
 * The strict-JSON options face rejects duplicate object keys by default.
 * The fused walk (the default parse_json_ex route) carries an optional
 * dup context. Small maps (up to YEP_DUP_LINEAR keys) first use a per-map
 * decoded-length state (2 bits per length 0..15): a length never seen in
 * this map cannot be a duplicate and skips hashing entirely (its Bloom
 * bits are seeded lazily from the remembered key record when the next key
 * of that length arrives). Later keys hash (length + the first 4 decoded
 * bytes) into a 128-bit per-map Bloom filter (one bit in each 64-bit
 * half); only a filter hit (a real duplicate or a rare collision) runs the
 * exact decoded compare against the map's previous key records — recovered
 * from the tape itself, the container links make skipping a value O(1).
 * Escaped keys decode their content first (so "\u0061" and "a" hash
 * alike) and always verify exactly. Once a map crosses YEP_DUP_LINEAR keys
 * it moves to an open-addressing hash table keyed by an O(1) hash of the
 * decoded key (first/middle/last 4-byte words + length; the initial 64
 * slots live in the context; only wider maps allocate).
 *
 * Any duplicate (or OOM) simply rejects the walk: the caller falls back to
 * the general strict-JSON walker (parse/strict_json.c), which owns the
 * structured error detail (spans, path, line/col) and re-finds the same
 * first duplicate in document order — the fast route never reports errors
 * itself, so the two routes cannot drift.
 *
 * The context is too large for a probe-free stack frame on Apple arm64
 * (___chkstk_darwin past 4 KiB) and the repo's concurrency contract is one
 * document per thread, so the caller keeps it in thread-local storage; the
 * per-map state is reset as maps open. */
#define YEP_DUP_LINEAR 24   /* keys per map on the Bloom filter */
#define YEP_DUP_HDEFAULT 64 /* initial hash-table slots (power of two) */

/* One hash-table slot. map_rec = record index of the owning MAP_OPEN
 * record (unique per map instance); UINT32_MAX = empty slot. */
typedef struct yep_dup_slot {
    uint32_t hash; /* decoded-key hash (bucket + equality filter) */
    uint32_t map_rec;
    uint32_t rec; /* key record index (exact compare on a hash match) */
} yep_dup_slot;

typedef struct yep_dup_ctx {
    uint32_t lstate[YEP_JSON_WALK_DEPTH];     /* per-map decoded-length state: 2 bits per length
                                               * 0..15 (bit 2L = seen, bit 2L+1 = its first key's
                                               * Bloom bits seeded); longer keys always hash */
    uint64_t bloom_lo[YEP_JSON_WALK_DEPTH];   /* per-map 128-bit Bloom filter (one bit in each */
    uint64_t bloom_hi[YEP_JSON_WALK_DEPTH];   /* 64-bit half per key) */
    uint8_t n[YEP_JSON_WALK_DEPTH];           /* keys seen per slot; 0xFF = hashed */
    uint32_t lnew_rec[YEP_JSON_WALK_DEPTH];   /* the latest length-first key's record */
    uint8_t lnew_len[YEP_JSON_WALK_DEPTH];    /* its length (0xFF = none) */
    yep_dup_slot inline_ht[YEP_DUP_HDEFAULT]; /* the first hash table (lazy) */
    yep_dup_slot* ht;
    uint32_t ht_cap, ht_n;
    int ht_heap;             /* ht points at heap storage (yep_dup_ctx_free must free it) */
    yep_key_scratch scratch; /* decoded escaped keys (the rare arm) */
} yep_dup_ctx;

/* Initializes a dup context (stack, static or thread-local storage). No
 * allocation; yep_dup_ctx_free releases anything the walk grew.
 * yep_dup_ctx_cleanup is the hot-path wrapper: only a heap-grown hash
 * table or a decoded-key scratch allocates, so the common parse pays one
 * branch instead of a call (the per-parse context is re-initialized
 * before every walk and its per-map state reset as maps open). */
void yep_dup_ctx_free(yep_dup_ctx* c);

static inline void yep_dup_ctx_init(yep_dup_ctx* c) {
    c->ht = NULL;
    c->ht_cap = 0;
    c->ht_n = 0;
    c->ht_heap = 0;
    c->scratch.buf = NULL;
    c->scratch.cap = 0;
}

static inline void yep_dup_ctx_cleanup(yep_dup_ctx* c) {
    if (c->ht_heap || c->scratch.buf != NULL) {
        yep_dup_ctx_free(c);
    }
}

/* span_overflow (may be NULL): set to 1 when the walk refused a token
 * whose span cannot ride the record's 24-bit len field (>= 16 MiB,
 * issue #1819 — never a masked length); the status is then PARSE like
 * any other refusal, and the caller's fallback carries the 32-bit span
 * (parse_json: the eager DOM; the lenient tape face: the columns route;
 * the flow classifier: the general kernel).
 *
 * max_depth: maximum open containers (0 = the walker's default cap,
 * YEP_JSON_WALK_DEPTH); the walk rejects an opener that would exceed it.
 * dup: optional duplicate-key detector (NULL = no duplicate checking);
 * esc_bits must be non-NULL when dup is non-NULL (the key escape facts). */
YeptrisStatus yep_tape_walk_lenient_fused(const char* p, size_t len, size_t open,
                                          yeptris_json_tape* t, int strict_nums, int clean_only,
                                          int reuse_block, int* span_overflow, uint8_t* esc_bits,
                                          int max_depth, yep_dup_ctx* dup);

/* parse.c (#378 slice 1): the YAML parse carrying the packed record
 * tape — the tree materializes on first access (yep_doc_dom). */
YeptrisDocument yeptris_parse_ytape_ex(const char* buf, size_t len, const YeptrisParseOptions* opts,
                                       YeptrisStatus* status);

/* the eager form (the A/B reference lane): the engine builds nodes at
 * parse, no tape */
YeptrisDocument yeptris_parse_eager_ex(const char* buf, size_t len, const YeptrisParseOptions* opts,
                                       YeptrisStatus* status);
#ifdef __cplusplus
}
#endif

#endif
