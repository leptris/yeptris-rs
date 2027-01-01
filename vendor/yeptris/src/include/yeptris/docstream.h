/* docstream.h — the YAML multi-document stream face (#2032).
 *
 * An incremental per-document reader and writer over a YAML document
 * stream. The reader frames documents with the ONE scanner-accurate
 * framer (the yeptris_stream_iter boundary run — see parse.h) and reports
 * each document with its frame span, line range and marker flags; the
 * writer emits one document per call through the ONE emitter (emit.h's
 * writer engine), so a stream written document by document is
 * byte-identical to the combined multi-document serialization.
 *
 * This face is STRICT: a malformed document stops the reader (the
 * tolerant per-document recovery iterator is yeptris_stream_iter in
 * parse.h). It is the YAML counterpart of the strict-JSON and JSON Lines
 * faces the same issue covers.
 */
#ifndef YEPTRIS_DOCSTREAM_H
#define YEPTRIS_DOCSTREAM_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/emit.h>
#include <yeptris/error.h>
#include <yeptris/parse.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- YAML multi-document stream reader (#2032) ------------------------- */

/* Reader options. Versioned by size (the yeptris_emit_options law):
 * initialize with {sizeof(YeptrisYdocOptions), ...}; every field after
 * `size` is read ONLY when the caller's struct is large enough for that
 * field (offsetof + sizeof gate), never a whole-struct sizeof test. */
typedef struct YeptrisYdocOptions {
    uint32_t size;                    /* sizeof(YeptrisYdocOptions) */
    const YeptrisParseOptions* parse; /* per-document parse options
                                       * (borrowed; NULL = the
                                       * yeptris_parse_ex defaults:
                                       * schema 12_CORE, default depth).
                                       * Nesting depth uses the parse
                                       * options' max_depth. */
    int max_documents;                /* 0 = unlimited. When the stream
                                       * holds more documents than this,
                                       * the reader fails with
                                       * YEPTRIS_ERROR_LIMIT (line/col at
                                       * the start of the first over-limit
                                       * document). Negative values are
                                       * rejected by reader_new (NULL). */
    uint32_t reserved;                /* must be 0 (ABI headroom; a
                                       * nonzero value makes reader_new
                                       * return NULL) */
} YeptrisYdocOptions;

/* Per-document marker flags (YeptrisDocSpan.markers). */
typedef enum YeptrisDocMarkerFlags {
    YEPTRIS_DOC_MARKER_START = 1u << 0,     /* an explicit '---' start marker was present */
    YEPTRIS_DOC_MARKER_END = 1u << 1,       /* an explicit '...' end marker was present */
    YEPTRIS_DOC_MARKER_DIRECTIVE = 1u << 2, /* the document was preceded by directive
                                             * lines (%YAML / %TAG) */
} YeptrisDocMarkerFlags;

/* One document's frame in the reader's ACTIVE buffer
 * (yeptris_ydoc_reader_buffer). The frame rule, pinned in tests:
 *
 *   - The frame starts at the first byte of the document's first line:
 *     the first directive line when the document has any, else the
 *     '---' line when an explicit start marker is present, else the
 *     document's first content line (the line's first byte, including
 *     any indentation).
 *   - The frame ends at the last byte of the document's last line: the
 *     '...' line when an explicit end marker closes the document, else
 *     the last line belonging to the document. The line terminator of
 *     the final frame line is NOT part of the frame.
 *   - Blank and comment-only lines between documents belong to no
 *     frame. A trailing blank/comment line consumed inside a block
 *     scalar's extent still belongs to the document.
 *   - An empty document ('---' alone, '---' followed by the next '---',
 *     '---' ... '...') is still a document and consumes an index; its
 *     frame is the marker line(s).
 *   - For the same document, the frame covers the same bytes the
 *     tolerant iterator's slice covers (parse.h) minus the trailing
 *     line terminator and any inter-document blank/comment gap; the
 *     tolerant slice includes both and attaches a '...' marker to the
 *     FOLLOWING slice, while a ydoc frame includes a trailing '...'
 *     marker line in the document it closes.
 *
 * first_line and last_line are 1-based inclusive line numbers of the
 * frame in that buffer (the active buffer's line numbering: a line ends
 * at a YAML break — LF, CR, CRLF, NEL, LS, PS — after the gate's
 * normalization). index is 0-based over the stream's documents (a
 * limited stream's over-limit document is never returned). */
typedef struct YeptrisDocSpan {
    size_t index;                   /* 0-based document index in the stream */
    size_t off, len;                /* byte slice of this document's frame in the
                                     * reader's ACTIVE buffer
                                     * (yeptris_ydoc_reader_buffer) */
    uint32_t first_line, last_line; /* 1-based inclusive line numbers of the frame
                                     * in that buffer */
    uint32_t markers;               /* YeptrisDocMarkerFlags bits */
} YeptrisDocSpan;

typedef struct yeptris_ydoc_reader yeptris_ydoc_reader;

/* Creates a strict multi-document reader over buf[0..len).
 *
 * The reader borrows `buf` until yeptris_ydoc_reader_free; `opts` is
 * borrowed (may be NULL: defaults). The encoding gate (BOM strip,
 * UTF-16/32 transcode, NEL/LS/PS normalization) runs here, so the
 * ACTIVE buffer (yeptris_ydoc_reader_buffer) is settled before the
 * first next() — an encoding refusal surfaces from the first
 * yeptris_ydoc_reader_next as YEPTRIS_ERROR_ENCODING (the reader is
 * still created: NULL is returned only for argument/option/allocation
 * failure — buf == NULL with len != 0, an out-of-contract option
 * (`reserved != 0`, `max_documents < 0`), or allocation failure).
 *
 * Memory: the caller owns the reader; free it with
 * yeptris_ydoc_reader_free. */
YEPTRIS_API yeptris_ydoc_reader* yeptris_ydoc_reader_new(const char* buf, size_t len,
                                                         const YeptrisYdocOptions* opts);

/* Reads the next document of the stream (incremental: one document per
 * call; memory is bounded by the document — the boundary run and the
 * slice parse, exactly the scanner-accurate framing the tolerant
 * iterator uses).
 *
 *   - YEPTRIS_OK + *out = document: *span (when non-NULL) is filled;
 *     the caller frees the document with yeptris_document_free.
 *   - YEPTRIS_OK + *out == NULL: the stream is over (also returned by
 *     every call after a failure, and after the stream end).
 *   - A parse/DEPTH-class document failure returns that status with
 *     *out == NULL and the error channel (yeptris_last_error) carrying
 *     the failing document's line/col, 1-based in the ACTIVE buffer.
 *     The strict reader stops after a failure: every later call returns
 *     YEPTRIS_OK + *out == NULL.
 *   - ENCODING/MEMORY are stream-fatal on the same stopping rule.
 *   - YEPTRIS_ERROR_LIMIT when max_documents would be exceeded (line/col
 *     at the START of the over-limit document: its first_line, column 1);
 *     the reader stops on the same rule.
 *   - YEPTRIS_ERROR_ARG on a NULL reader or out pointer (nothing read).
 *
 * Each returned document equals a yeptris_parse of that same document
 * of the stream (same values, tags, anchors, aliases and merge-key
 * representation). On the caller's own-buffer route (no BOM-strip copy,
 * no transcode, no normalization) the document borrows `buf` zero-copy
 * exactly as yeptris_parse does — the caller keeps `buf` alive. When
 * the gate copied the input (UTF-16/32, NEL/LS/PS normalization) the
 * document carries its OWN copy of its frame, so documents outlive the
 * reader (the yeptris_stream_iter rule).
 *
 * Memory: the caller owns each non-NULL *out (yeptris_document_free). */
YEPTRIS_API YeptrisStatus yeptris_ydoc_reader_next(yeptris_ydoc_reader* r, YeptrisDocument* out,
                                                   YeptrisDocSpan* span);

/* The LAST step's status and its 1-based line/col in the active buffer
 * (0/0 when the last step was a success or the stream end). Mirrors
 * yeptris_ydoc_reader_next's return value and error channel position.
 * NULL r: YEPTRIS_ERROR_ARG.
 *
 * Memory: none — the status and position are copied into the caller's
 * out-params. */
YEPTRIS_API YeptrisStatus yeptris_ydoc_reader_status(const yeptris_ydoc_reader* r, uint32_t* line,
                                                     uint32_t* col);

/* The reader's ACTIVE buffer: the caller's bytes, or the reader-owned
 * post-gate copy after a BOM strip / UTF-16-32 transcode / NEL-LS-PS
 * normalization (the yeptris_stream_iter rule; the active buffer is
 * the post-gate space). YeptrisDocSpan.off/len and every document's
 * borrowed values index THIS buffer (on the owned routes each returned
 * document holds its own copy of its frame bytes, so values point into
 * the document, not into this buffer).
 *
 * Memory: borrowed — valid until yeptris_ydoc_reader_free. NULL r or
 * out-params: YEPTRIS_ERROR_ARG. */
YEPTRIS_API YeptrisStatus yeptris_ydoc_reader_buffer(const yeptris_ydoc_reader* r, const char** buf,
                                                     size_t* len);

/* Frees the reader and its gate-owned copies. Documents returned on the
 * owned routes are self-contained and stay valid; documents on the
 * caller's own-buffer route borrow the caller's bytes. NULL: no-op.
 *
 * Memory: releases the reader handle and every gate-owned copy (the
 * transcoded/normalized active buffer). */
YEPTRIS_API void yeptris_ydoc_reader_free(yeptris_ydoc_reader* r);

/* ---- YAML multi-document stream writer (#2032) ------------------------- */

/* Writer options. Versioned by size (the yeptris_emit_options law):
 * every field after `size` is read only when the caller's struct is
 * large enough for that field. */
typedef struct YeptrisYdocWriteOptions {
    uint32_t size;                    /* sizeof(YeptrisYdocWriteOptions) */
    const yeptris_emit_options* emit; /* per-document emission options
                                       * (borrowed; NULL = the fidelity
                                       * defaults). The size-versioned
                                       * emit-options law applies to every
                                       * field of the emit options struct. */
} YeptrisYdocWriteOptions;

typedef struct yeptris_ydoc_writer yeptris_ydoc_writer;

/* Creates an incremental multi-document writer. Bytes go to `sink` (the
 * emit.h yeptris_emit_sink contract; a nonzero sink return aborts the
 * write and surfaces as YEPTRIS_ERROR_IO). `opts` is borrowed; NULL
 * selects the fidelity defaults (every stream document is still opened
 * with an explicit '---' line by contract — see
 * yeptris_ydoc_writer_document). NULL sink, or allocation failure:
 * NULL.
 *
 * Memory: the caller owns the writer; free it with
 * yeptris_ydoc_writer_free. Internal emission scratch is bounded by the
 * writer's watermark (the streaming emitter window), never the
 * document. */
YEPTRIS_API yeptris_ydoc_writer* yeptris_ydoc_writer_new(const YeptrisYdocWriteOptions* opts,
                                                         yeptris_emit_sink sink, void* ctx);

/* Emits document `index` of `doc` (a single-document doc passes 0) as
 * the next document of the stream: an explicit '---' line opens every
 * stream document (the multi-document set form), so writing every
 * document of a multi-document set one by one yields bytes identical to
 * yeptris_serialize of the combined set (the same emitter walk and
 * marker rules). When the effective emit options set explicit_doc_end,
 * a '...' line closes the document (after the content's trailing
 * newline). The emit options' output encoding (UTF-8/UTF-16LE/BE) is
 * applied across the whole stream: one BOM for the stream, exactly as
 * the combined serialization writes it.
 *
 * Returns YEPTRIS_OK, or a failure status: a nonzero sink return ->
 * YEPTRIS_ERROR_IO (the writer is then failed: later document calls
 * return the same status); index out of range (or a NULL writer/doc) ->
 * YEPTRIS_ERROR_ARG; an emission allocation failure -> YEPTRIS_ERROR_MEMORY;
 * an unserializable document (an anchor name with no safe spelling) ->
 * YEPTRIS_ERROR_PARSE. After yeptris_ydoc_writer_finish the writer
 * returns YEPTRIS_ERROR_ARG.
 *
 * Memory: `doc` stays the caller's; documents are not freed. */
YEPTRIS_API YeptrisStatus yeptris_ydoc_writer_document(yeptris_ydoc_writer* w, YeptrisDocument doc,
                                                       size_t index);

/* Finishes the stream (flushes; no trailing state). *total (may be
 * NULL) receives the total bytes delivered to the sink so far. For a
 * stream with no documents the flush still opens a non-UTF-8 stream
 * with its BOM (the combined serialization's empty-stream rule).
 * Idempotent: a second call returns the same status and *total. NULL
 * writer: YEPTRIS_ERROR_ARG.
 *
 * Memory: none — no ownership moves; the writer stays owned by the
 * caller until yeptris_ydoc_writer_free. */
YEPTRIS_API YeptrisStatus yeptris_ydoc_writer_finish(yeptris_ydoc_writer* w, size_t* total);

/* Frees the writer and its scratch buffers (a sink abort does not
 * invalidate ownership). NULL: no-op.
 *
 * Memory: releases the writer's internal emission window and encoder
 * scratch; the emitted bytes went to the caller's sink. */
YEPTRIS_API void yeptris_ydoc_writer_free(yeptris_ydoc_writer* w);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_DOCSTREAM_H */
