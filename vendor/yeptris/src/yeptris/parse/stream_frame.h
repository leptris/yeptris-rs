/* stream_frame.h — the shared document-stream gate and boundary probe
 * (#921, #2032).
 *
 * Two stream consumers stand on one framing seam:
 *   - yeptris_stream_iter (parse.h, #921): the tolerant per-document
 *     iterator, which frames through the engine's abort-at-DOCUMENT_END
 *     boundary run and resyncs by raw marker scan after a failure;
 *   - yeptris_ydoc_reader (docstream.h, #2032): the strict per-document
 *     reader, which uses the same boundary run for scanner-accurate
 *     framing and stops on the first failure.
 *
 * The encoding front-end (BOM sniff, UTF-16/32 transcode, NEL/LS/PS
 * normalization) and the boundary run live here ONCE. MECE: neither
 * consumer re-implements the gate or the framer. */
#ifndef YEP_STREAM_FRAME_H
#define YEP_STREAM_FRAME_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/parse.h>

#include "../common/error.h"
#include "parse/engine.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The encoding gate (the yeptris_stream_iter rule): BOM sniff; borrow
 * UTF-8 (stripping a BOM via `start`), transcode UTF-16/32 into an
 * owned buffer; normalize NEL/LS/PS breaks into an owned copy when the
 * walk rewrote any. After yep_stream_gate_run:
 *   buf/len  — the ACTIVE buffer (the caller's bytes, or an owned copy)
 *   start    — the first document byte inside buf (post-BOM)
 *   owns_buf — 1 when buf is reader-owned (documents served from it
 *              must carry their own copy of their bytes). */
typedef struct yep_stream_gate {
    const char* buf;
    size_t len;
    size_t start;
    int gated;
    unsigned char* owned; /* UTF-16/32 transcode output */
    char* norm;           /* NEL/LS/PS-normalized copy */
    int owns_buf;
    int fatal;           /* the transcode refused */
    uint32_t fatal_line; /* 1 */
    uint32_t fatal_col;  /* 1 */
} yep_stream_gate;

void yep_stream_gate_init(yep_stream_gate* g, const char* buf, size_t len);

/* Runs the gate ONCE (idempotent). Returns 0 ok, -1 fatal (the first
 * next() reports YEPTRIS_ERROR_ENCODING at fatal_line:fatal_col). */
int yep_stream_gate_run(yep_stream_gate* g);

void yep_stream_gate_free(yep_stream_gate* g);

/* The tokenizer settings both stream consumers share (resolver, compat
 * grammar, max_depth) — the typing SSOT's selection. */
void yep_stream_engine_opts(yep_engine* eng, const YeptrisParseOptions* opts);

/* The raw resync: the next line-start marker (--- / ...) after the
 * first line at `from` — the tolerant iterator's recovery path only
 * (valid documents never reach it). Returns len when none. */
size_t yep_stream_next_marker(const char* p, size_t len, size_t from);

/* One boundary run's facts. Offsets are relative to the run buffer
 * (base+start); lines are 1-based WITHIN the run (run line 1 = the line
 * at base+start). The sink aborts at the first DOCUMENT_END, so the
 * fields describe the document that ended there. */
typedef struct yep_frame_probe {
    int rc;     /* yep_engine_run: 0, -1 (parse/error), -2 (sink abort) */
    size_t pos; /* yep_engine_pos at return (the boundary) */
    yep_err_code err_code;
    uint32_t err_line, err_col;
    char err_msg[YEP_ERROR_MSG_MAX];
    int doc_starts;
    uint32_t start_line, start_col, start_end_line, start_end_col;
    uint8_t start_style; /* 1 = explicit --- marker, 0 = implicit */
    int doc_ends;
    uint32_t end_line, end_col, end_end_line, end_end_col;
    uint8_t end_style; /* 1 = explicit ... marker, 0 = implicit close */
    /* The furthest source end mark across SCALAR/ALIAS events (0 = no
     * content event): the document's content extent floor, used to tell
     * trailing blank/comment gap lines from content. */
    uint32_t content_end_line, content_end_col;
} yep_frame_probe;

/* Runs one engine boundary run over base[start..len): the scanner-
 * accurate document framing both streams share (the sink aborts at the
 * first DOCUMENT_END — the marker line stays unconsumed and doubles as
 * the next document's start). */
void yep_stream_boundary_run(const char* base, size_t len, size_t start,
                             const YeptrisParseOptions* opts, yep_frame_probe* out);

#ifdef __cplusplus
}
#endif

#endif /* YEP_STREAM_FRAME_H */
