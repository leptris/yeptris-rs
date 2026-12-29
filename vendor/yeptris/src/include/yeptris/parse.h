/* parse.h — the parse entry points (TODO.impl/07/11 public surface). */

#ifndef YEPTRIS_PARSE_H
#define YEPTRIS_PARSE_H

#include <stddef.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/resolve.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Parses a YAML document set. buf must remain valid for the lifetime of
 * the returned document (scalar values are borrowed zero-copy views).
 * On failure returns NULL; *status (may be NULL) receives the code and
 * yeptris_last_error() carries the message with line/column.
 *
 * Memory: the caller owns the document; free it with
 * yeptris_document_free — one call releases everything. */
YEPTRIS_API YeptrisDocument yeptris_parse(const char* buf, size_t len, YeptrisStatus* status);

/* Per-parse options (TODO.impl/10): schema selects the implicit-typing
 * resolver (default YEPTRIS_SCHEMA_12_CORE), max_depth caps nesting
 * (0: the library default), strict/tab_policy/recover are reserved
 * pins of the option shape (the strict grammar is the default today;
 * lenient modes land with the recover work). Zero-initialized = the
 * yeptris_parse defaults. */
typedef struct YeptrisParseOptions {
    YeptrisSchema schema;
    int max_depth;
    int strict;
    int tab_policy;
    int recover;
} YeptrisParseOptions;

YEPTRIS_API YeptrisDocument yeptris_parse_ex(const char* buf, size_t len,
                                             const YeptrisParseOptions* opts,
                                             YeptrisStatus* status);

/* ---- Batch load (TODO.ffi-batch): N separate inputs, one call. ---- */

/* Per-item outcome. A failed item carries NULL document + its code and
 * never aborts the rest of the batch; a NULL document with status
 * YEPTRIS_OK is a valid EMPTY stream (no documents) — exactly the
 * yeptris_parse contract.
 * Memory: document follows the yeptris_parse contract — the caller owns
 * it (yeptris_document_free), and it borrows bufs[i] zero-copy. */
typedef struct YeptrisBatchResult {
    YeptrisDocument document;
    YeptrisStatus status;
} YeptrisBatchResult;

/* Batch options. Versioned by size (the yeptris_emit_options law):
 * initialize with {sizeof(yeptris_batch_options), ...}; every field
 * after `size` is only read when the caller's struct is large enough
 * (offsetof + sizeof gate). NULL selects the defaults (parse options
 * default, core-count workers). */
typedef struct yeptris_batch_options {
    uint32_t size;                    /* sizeof(yeptris_batch_options) */
    const YeptrisParseOptions* parse; /* shared per-item parse options
                                       * (NULL = the yeptris_parse_ex
                                       * defaults). The item-level dialect
                                       * switch: schema 12_JSON routes
                                       * items through the strict-JSON
                                       * reader. */
    int threads;                      /* worker count; <= 0 = the
                                       * core-count default; clamped to
                                       * [1, n] — never more workers than
                                       * items. Only read when the
                                       * caller's struct is large
                                       * enough. */
} yeptris_batch_options;

/* Parses n separate inputs. Per-item results land in the CALLER's
 * results[i] slots (i < n written exactly once each); per-item errors
 * never abort the batch. Returns YEPTRIS_OK when the batch ran, or
 * YEPTRIS_ERROR_ARG — with results untouched — when n > 0 and any of
 * bufs/lens/results is NULL; n == 0 with NULL arrays is YEPTRIS_OK.
 *
 * Error detail: the parse error channel is thread-local, so an item
 * parsed by a worker thread leaves its message on that worker's
 * channel, not the caller's. results[i].status carries the code; a
 * caller wanting the message/line:col re-parses that item with
 * yeptris_parse_ex on the calling thread. On the single-threaded
 * fallback path the caller's channel holds the last failing item's
 * message.
 *
 * Threading: the batch may run items concurrently on a fixed worker
 * set (one document per worker at a time — the repo's concurrency
 * contract; no documents are shared). A batch call may be issued from
 * any thread; concurrent batch calls are safe.
 *
 * Memory: the caller owns every non-NULL results[i].document — free
 * each with yeptris_document_free, or release them all at once with
 * yeptris_batch_free. Documents may be created on worker threads;
 * freeing them on the calling thread is safe. */
YEPTRIS_API YeptrisStatus yeptris_parse_batch(const char* const* bufs, const size_t* lens, size_t n,
                                              const yeptris_batch_options* opts,
                                              YeptrisBatchResult* results);

/* Frees every remaining non-NULL document in the results array and
 * NULLs the slots — idempotent (entries already freed individually with
 * yeptris_document_free are skipped). NULL results or n == 0: no-op. */
YEPTRIS_API void yeptris_batch_free(YeptrisBatchResult* results, size_t n);

/* ---- tolerant per-document stream iteration (#921) ----------------------
 *
 * load_stream parses the whole stream and aborts on the first bad
 * document; this iterator frames documents engine-side (the abort-at-
 * DOCUMENT_END run — scanner-accurate: a quoted scalar spanning a
 * marker-looking line never splits) and reports failures PER DOCUMENT:
 * a parse-class error surfaces as the step's status with NULL *out, the
 * error channel carrying the failed document's own line/col (each run
 * starts at the frame), and the iterator resynced to the next line-
 * start marker — the host keeps calling and keeps the valid documents.
 *
 *   yeptris_stream_iter* it = yeptris_stream_iter_new(buf, len, &opts);
 *   YeptrisDocument doc;
 *   size_t index;
 *   YeptrisStatus st;
 *   while ((st = yeptris_stream_iter_next(it, &doc, &index)) == YEPTRIS_OK && doc != NULL) {
 *       // doc is document `index` of the stream; free it with
 *       // yeptris_document_free
 *   }
 *   // st == OK && doc == NULL: the stream is over; st != OK: document
 *   // `index` failed (per-document line/col via
 *   // yeptris_stream_iter_status), keep iterating.
 *
 * Memory: the caller owns each *out (yeptris_document_free). The
 * iterator borrows `buf` until free. A returned document never borrows
 * the ITERATOR's own bytes: when the gate copied the input (a UTF-16/32
 * transcode, a NEL/LS/PS normalization) each document carries its own
 * copy of its slice, so documents may outlive the iterator; on the
 * caller's own-buffer route they borrow `buf` exactly as yeptris_parse
 * would (keep it alive). Each document parses twice (the boundary run +
 * the slice parse) — the tolerance contract is the point; a single-pass
 * upgrade rides the same seam when needed.
 */
typedef struct yeptris_stream_iter yeptris_stream_iter;

/* The iterator borrows `buf` until free; `opts` is borrowed (may be
 * NULL: the 12_CORE defaults). NULL on arg/alloc failure. */
YEPTRIS_API yeptris_stream_iter* yeptris_stream_iter_new(const char* buf, size_t len,
                                                         const YeptrisParseOptions* opts);

/* The next document: OK + *out = the document (the caller frees it);
 * a parse/DEPTH-class DOCUMENT failure: that status + *out = NULL +
 * the error channel set for THAT document — the iterator has already
 * resynced, keep calling; OK + *out = NULL: the stream is over;
 * MEMORY/ENCODING: stream-fatal, the iterator is done. *index (may be
 * NULL) is the 0-based stream document index this step consumed
 * (failures consume an index too — the yield order is the stream's). */
YEPTRIS_API YeptrisStatus yeptris_stream_iter_next(yeptris_stream_iter* it, YeptrisDocument* out,
                                                   size_t* index);

/* The LAST step's per-document verdict and its 1-based line/col
 * (0/0 when the last step was a success or the stream end). */
YEPTRIS_API YeptrisStatus yeptris_stream_iter_status(const yeptris_stream_iter* it, uint32_t* line,
                                                     uint32_t* col);

/* The last successful step's document SLICE inside the iterator's
 * buffer space (post-gate: BOM/transcode/normalization may have moved
 * the buffer — the offsets are relative to the CURRENT buf the
 * iterator holds, which is the space `yeptris_stream_iter_next`'s
 * documents live in). Hosts that materialize through their own value
 * route (the Python/Rust/TS drains) re-parse exactly these bytes and
 * inherit the engine's framing without a DOM walk: one typing SSOT —
 * the drain — and scanner-accurate frames. ARG on NULL; ARG when the
 * last step was not a successful document. */
YEPTRIS_API YeptrisStatus yeptris_stream_iter_slice(const yeptris_stream_iter* it, size_t* off,
                                                    size_t* len);

/* The iterator's ACTIVE buffer (the caller's bytes, or the post-gate
 * owned copy after a BOM strip / UTF-16-32 transcode / NEL-LS-PS
 * normalization) and its length. `yeptris_stream_iter_slice`'s offsets
 * index THIS buffer — hosts copy their frame bytes out of here
 * (ctypes.string_at / Rust slice / TS Buffer) and re-parse them through
 * their own drain. Borrowed: valid until yeptris_stream_iter_free. */
YEPTRIS_API YeptrisStatus yeptris_stream_iter_buffer(const yeptris_stream_iter* it,
                                                     const char** buf, size_t* len);

YEPTRIS_API void yeptris_stream_iter_free(yeptris_stream_iter* it);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_PARSE_H */
