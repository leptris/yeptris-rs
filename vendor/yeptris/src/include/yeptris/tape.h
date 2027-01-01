/* tape.h — the compact JSON tape (issue #238's consumer shape,
 * TODO.restructure/85: the simdjson-class materialization).
 *
 * One fused strict walk appends ONE record per token — no DOM nodes,
 * no links, no views. Records are THREE parallel columns (kind byte,
 * off, len) carved from one block: bools encode in the kind, container
 * links ride the off column, and NUMBERS RECORD SPANS ONLY — parse
 * validates the grammar (the lean shape scan) and materialize converts
 * (yeptris_tape_convert; the C-API materializer converts inline).
 * Strings stay zero-copy spans into the caller's buffer; a consumer
 * wanting the DECODED content borrows it with yeptris_tape_string_view
 * (no copy when the span carries no escapes; a heap decode, owned by
 * the view, when it does) — the zero-copy string face of the tape,
 * columns and plan routes (#2022).
 *
 * The record-primary routes (the lenient walk, and the DOM route's
 * lazy tape behind yeptris_parse_json) carve the 8-byte interleaved
 * records ALONE — 8 bytes per input byte — and the three columns are a
 * lazy auxiliary carved by yeptris_tape_columns on first touch (a
 * consumer that never reads the columns never pays for them; the DOM
 * build reads the records directly). The strict route keeps the three
 * columns (9 bytes per input byte) and no record region.
 *
 * The tape is a document-level result (never per value across FFI);
 * the buffer the spans borrow must outlive it.
 */
#ifndef YEPTRIS_TAPE_H
#define YEPTRIS_TAPE_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Record kinds (the kinds column). */
enum {
    YEP_T_DOC = 0, /* document boundary (records start after it) */
    YEP_T_NULL,
    YEP_T_TRUE,     /* the kind IS the value */
    YEP_T_FALSE,    /* the kind IS the value */
    YEP_T_INT,      /* off/len: signed digit span; convert at materialize */
    YEP_T_FLOAT,    /* off/len: float text span; convert at materialize */
    YEP_T_STR,      /* off/len: raw span (escapes untouched; the
                        qbc kernel found them) */
    YEP_T_SEQ_OPEN, /* off: index of the matching CLOSE */
    YEP_T_MAP_OPEN, /* off: index of the matching CLOSE; keys are
                        the STR records at even positions inside */
    YEP_T_CLOSE,    /* off: index of the matching OPEN */
    YEP_T_NUM,      /* lenient route only: off/len number span with
                        the grammar UNVALIDATED at parse —
                        yeptris_tape_convert is the authority (it
                        classifies int/float and rejects malformed
                        spans; simdjson's deferred contract) */
};

/* The interleaved record (TODO.max-perf/07): one 8-byte store per
 * token instead of three column stores. Layout: off:u32 | len:u24 |
 * kind:u8. The columns stay the compatibility ABI:
 * yeptris_tape_columns materializes them lazily from the records on
 * first touch. */
/* The record route's span ceiling (issue #1819): the len field is 24
 * bits, so a token whose span is at or past 0x1000000 (16 MiB) cannot
 * ride a record. The record walk REFUSES it — never a masked length —
 * and the 32-bit span rides the columns route instead: the strict
 * face's own columns walk, which the lenient face hands off to exactly
 * as it does for non-ASCII input; yeptris_parse_json falls to its
 * eager DOM build. Every record a tape carries therefore fits its
 * field by construction. YEP_T_CONT (the extension record the format
 * reserved for long spans) is reserved and NEVER produced — wiring it
 * is a record-format change across every record consumer. */
#define YEP_T_CONT 8 /* record-length extension (not a token kind) */
typedef uint64_t yeptris_tape_rec;

typedef struct yeptris_json_tape {
    size_t count;
    uint8_t* kinds;         /* compat columns — materialized lazily (see
                               yeptris_tape_columns) when the interleaved
                               records are the primary storage */
    uint32_t* offs;         /* span starts (STR/INT/FLOAT); container links */
    uint32_t* lens;         /* span lengths (STR/INT/FLOAT) */
    yeptris_tape_rec* recs; /* primary storage (may be NULL on legacy
                               column-built tapes: the strict route) */
    int _cols_ready;        /* columns materialized from recs already */
    int _rec_primary;       /* the lenient route: recs carry the data and
                               the columns are lazy */
    int64_t int_min;        /* set by yeptris_tape_convert when an INT span
                               exceeds int64 (materialize-time discovery) */
    const void* _src;       /* the parsed buffer (spans borrow it; it must
                               outlive the tape — same contract as the spans) */
    size_t _srclen;
    void* _block; /* the carved allocation base */
    /* the >1024 simple-key verdict, settled DURING the lenient walk
     * (one compare per map key) — the post-scan re-walk of the whole
     * tape cost 16% of json-users parse (#739 profile, 2026-10-28) */
    unsigned char _long_key_known;
    unsigned char _long_key;
} yeptris_json_tape;

/* Parses strict JSON into the tape. Accepts scalar roots (a single
 * record). Returns YEPTRIS_OK, YEPTRIS_ERROR_PARSE (details via
 * yeptris_last_error), YEPTRIS_ERROR_MEMORY, YEPTRIS_ERROR_ARG. */
YEPTRIS_API YeptrisStatus yeptris_parse_json_tape(const char* source, size_t len,
                                                  yeptris_json_tape* tape);

/* The lenient route (simdjson's deferred contract, opt-in): every
 * STRUCTURAL check stays at parse (bracket matching, alternation,
 * comma/colon placement, literals, string closes/escapes) while
 * NUMBER grammar defers to yeptris_tape_convert — a number records
 * as a YEP_T_NUM charset run (so "1.2.3" is accepted here and
 * rejected at convert, exactly where simdjson's number parse would
 * fail; a run with non-number bytes like "12ab" still rejects
 * structurally at parse). Accepts a superset of the strict route's
 * inputs (tab whitespace becomes legal, RFC 8259); on everything
 * the strict route accepts, the tapes are structurally identical
 * (spans and containers equal; NUM records carry the same bytes the
 * strict INT/FLOAT records carry). Non-ASCII inputs take the strict
 * route unchanged — and so does a token at or past the record's
 * 24-bit len field (16 MiB): the record walk refuses it and the
 * strict face's columns route carries the span (issue #1819). */
YEPTRIS_API YeptrisStatus yeptris_parse_json_tape_lenient(const char* source, size_t len,
                                                          yeptris_json_tape* tape);

YEPTRIS_API void yeptris_tape_free(yeptris_json_tape* tape);

/* Converts the INT/FLOAT records in [from, to): ivals/dvals are
 * parallel to the RECORD indices (slots for other kinds are left
 * untouched; either pointer may be NULL). Returns the number of
 * number records converted, or SIZE_MAX if a span does not re-scan
 * as a number (impossible for a tape this library produced).
 * Sets t->int_min when an INT span exceeds int64. */
/* Materializes the kinds/offs/lens columns from the interleaved
 * records (no-op when the tape was built column-primary or the
 * columns are already materialized). Consumers reading the column
 * pointers directly (the FFI binding) must call this once first.
 *
 * The columns are the tape's LAZY auxiliary: on the record-primary
 * routes (the lenient walk, the lazy tape behind yeptris_parse_json)
 * the parse reserves the records alone and this call carves the
 * 9-bytes-per-input-byte column region on first touch as the tape's
 * auxiliary block — a consumer that never reads the columns never pays
 * for it. Returns 0 on success; nonzero means the column carve failed
 * (an allocation failure — the column pointers stay NULL and a later
 * call retries). Callers that read the columns off it (dom_from_tape,
 * yeptris_tape_plan_walk, yeptris_tape_convert) branch on a nonzero as
 * MEMORY and never walk a NULL column. The column-primary strict route
 * and NULL are no-ops that answer 0. */
YEPTRIS_API int yeptris_tape_columns(yeptris_json_tape* t);

YEPTRIS_API size_t yeptris_tape_convert(yeptris_json_tape* t, size_t from, size_t to,
                                        int64_t* ivals, double* dvals);

/* ---- zero-copy decoded string views (#2022) ---------------------------- */

/* A decoded byte view (issue #2022). The tape and plan routes store
 * JSON string spans RAW (escape sequences intact); this view is the
 * DECODED content — the bytes every other face already answers (the
 * DOM scalar, the JSON pull value, the pointer view).
 *
 * Lifetime:
 *   - owned == 0: p BORROWS the tape's source buffer (or the document
 *     for the DOM plan leg). It is valid until that buffer dies (the
 *     tape/document lifetime — the caller keeps the source alive, the
 *     same contract as every other borrowed span).
 *   - owned == 1: p is a heap allocation owned by the view (the span
 *     carried escapes and had to be decoded). Release it with
 *     yeptris_string_view_free before the view goes out of scope.
 *
 * p is NULL only when len == 0 (the empty string). The bytes are the
 * decoded content: escapes resolved (`\n`, `\t`, `\"`, `\\`, `\uXXXX`
 * including surrogate pairs), UTF-8 as the parser validated it; an
 * embedded NUL is content and is counted in len.
 *
 * Layout: the leading bytes are pinned (test_abi.cpp). reserved is
 * zero and must not be read. */
typedef struct yeptris_string_view {
    const char* p;       /* decoded bytes; NULL when len == 0 */
    size_t len;          /* decoded byte length */
    uint8_t owned;       /* 1: p is a heap allocation — free with the helper */
    uint8_t reserved[7]; /* 0 — never read */
} YeptrisStringView;
#if defined(__cplusplus)
static_assert(offsetof(YeptrisStringView, len) == sizeof(const char*),
              "string view layout pinned: len follows p with no gap");
static_assert(offsetof(YeptrisStringView, owned) == sizeof(const char*) + sizeof(size_t),
              "string view layout pinned: owned follows len with no gap");
#else
YEPTRIS_CT_ASSERT(offsetof(YeptrisStringView, len) == sizeof(const char*));
YEPTRIS_CT_ASSERT(offsetof(YeptrisStringView, owned) == sizeof(const char*) + sizeof(size_t));
#endif

/* Releases the view's owned buffer (owned == 1) and zeroes the view.
 * A no-op on a borrowing view (owned == 0), on a zeroed view, and on
 * NULL; every view is safe to pass. */
YEPTRIS_API void yeptris_string_view_free(YeptrisStringView* view);

/* The DECODED content of the tape record `rec` (a YEP_T_STR record —
 * the record the parse emitted for a JSON string; keys included).
 *
 * Zero-copy: when the string carries no escape sequence, the view
 * points INTO the tape's source buffer (`owned == 0`, no allocation,
 * no copy) — the common case. A string with escapes is decoded into
 * a heap buffer the view owns (`owned == 1`; release with
 * yeptris_string_view_free). Decoding does not materialize anything
 * else: the view reads the interleaved record or the columns directly
 * (whichever storage the tape carries) and never calls
 * yeptris_tape_columns, so a record-primary tape pays no column carve.
 *
 * Statuses:
 *   YEPTRIS_OK — *out filled.
 *   YEPTRIS_ERROR_ARG — NULL tape/out, `rec` out of range, or the
 *     record is not a YEP_T_STR record. *out is zeroed.
 *   YEPTRIS_ERROR_MEMORY — the escaped decode allocation failed.
 *     *out is zeroed.
 *
 * The tape's strict and lenient routes answer the same bytes (their
 * STR records carry the same spans). `rec` indexes the record array
 * (0 is the DOC record), the same index the columns use. */
YEPTRIS_API YeptrisStatus yeptris_tape_string_view(const yeptris_json_tape* tape, size_t rec,
                                                   YeptrisStringView* out);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_TAPE_H */
