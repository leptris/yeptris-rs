/* stream_iter.c — tolerant per-document stream iteration (#921).
 *
 * The load_stream contract parses the whole stream and returns nothing
 * when any document fails; consumers that must keep the valid
 * documents of a stream cannot use the engine for recovery. This
 * iterator frames documents ENGINE-SIDE (the abort-at-DOCUMENT_END
 * run iterparse uses — scanner-accurate: a quoted scalar spanning a
 * line that looks like a marker never splits) and reports failures
 * per document: on a parse-class error the iterator records that
 * document's verdict (the engine's line/col, which ARE the failed
 * document's own — each run starts at the frame) and resyncs to the
 * next line-start marker, so the host keeps the valid documents.
 *
 * The resync after a FAILURE is a raw marker scan: the failed
 * document's tail is ill-formed by definition, so the scanner-grade
 * framing above no longer has a well-defined subject; the raw scan is
 * the libyaml-familiar best effort and only ever runs on the recovery
 * path (valid documents never hit it).
 *
 * Cost note: each document parses twice (the boundary run + the slice
 * parse). The tolerance contract is the point; a single-pass upgrade
 * rides on the same sink seam when a workload demands it.
 *
 * The encoding gate and the boundary run are shared with the strict
 * multi-document reader (#2032) through parse/stream_frame.h — one
 * framer, one gate (MECE). */

#include <stdlib.h>
#include <string.h>

#include "../../include/yeptris/dom.h"
#include "../../include/yeptris/parse.h"
#include "../common/error.h"
#include "../memory/allocator.h"
#include "doc.h"
#include "stream_frame.h"

struct yeptris_stream_iter {
    yep_stream_gate gate; /* encoding front-end (the gate law:
                           * after it, cursor and engine pos
                           * live in the same buffer space) */
    size_t cursor;
    int done;
    const YeptrisParseOptions* opts; /* borrowed */
    size_t index;                    /* 0-based stream document index (errors consume
                                      * one too — the host's yield order is the stream's) */
    YeptrisStatus last_status;       /* the LAST next()'s per-document verdict */
    uint32_t last_line;
    uint32_t last_col;
    size_t last_off; /* the last SUCCESSFUL document's slice
                      * in the (post-gate) buffer space */
    size_t last_len;
};

yeptris_stream_iter* yeptris_stream_iter_new(const char* buf, size_t len,
                                             const YeptrisParseOptions* opts) {
    if (buf == NULL && len != 0) {
        return NULL;
    }
    struct yeptris_stream_iter* it = calloc(1, sizeof(*it));
    if (it == NULL) {
        return NULL;
    }
    yep_stream_gate_init(&it->gate, buf, len);
    it->opts = opts;
    return it;
}

static void it_fail(struct yeptris_stream_iter* it, YeptrisStatus st, uint32_t line, uint32_t col) {
    it->last_status = st;
    it->last_line = line;
    it->last_col = col;
    it->last_len = 0; /* the slice accessor must not serve a stale frame
                       * (the success path sets off/len right after) */
}

YeptrisStatus yeptris_stream_iter_next(struct yeptris_stream_iter* it, YeptrisDocument* out,
                                       size_t* index) {
    if (it == NULL || out == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;
    if (index != NULL) {
        *index = it->index;
    }
    for (;;) {
        /* the encoding front-end, ONCE (iterparse's gate law: BOM
         * strip, UTF-16/32 transcode, NEL/LS/PS normalization — cursor
         * and engine pos must live in one buffer space or the resume
         * arithmetic corrupts slices) */
        if (!it->gate.gated) {
            if (yep_stream_gate_run(&it->gate) != 0) {
                it->done = 1;
                it_fail(it, YEPTRIS_ERROR_ENCODING, it->gate.fatal_line, it->gate.fatal_col);
                return YEPTRIS_ERROR_ENCODING;
            }
            it->cursor = it->gate.start;
        }
        /* the runs' base: never NULL+0 (UBSan's pointer-overflow — the
         * parse front-end's own law); an empty stream has no bytes */
        const char* base = it->gate.buf != NULL ? it->gate.buf : "";
        size_t blen = it->gate.len;
        if (it->done) {
            it_fail(it, YEPTRIS_OK, 0, 0);
            return YEPTRIS_OK; /* *out stays NULL: the stream is over */
        }

        /* one boundary run: abort at DOCUMENT_END, learn the extent */
        yep_frame_probe pr;
        yep_stream_boundary_run(base, blen, it->cursor, it->opts, &pr);
        size_t pos = pr.pos;
        yep_err_code err_code = pr.err_code;
        uint32_t err_line = pr.err_line;
        uint32_t err_col = pr.err_col;

        if (pr.rc == -1 && (err_code == YEP_ERR_MEMORY || err_code == YEP_ERR_ENCODING)) {
            /* the stream-fatal classes: the arena state is unknown
             * (memory) or the front-end's space is broken (encoding —
             * it gated once, so this cannot be a per-document miss) */
            it->done = 1;
            it_fail(it, err_code == YEP_ERR_MEMORY ? YEPTRIS_ERROR_MEMORY : YEPTRIS_ERROR_ENCODING,
                    err_line, err_col);
            return it->last_status;
        }
        if (pr.rc == -1 || (pr.rc != 0 && pr.doc_ends == 0)) {
            /* THIS document failed (parse-class or the run died before
             * any document completed): report the per-document verdict
             * — the run started at the frame, so the engine's line/col
             * ARE the failed document's own — then resync to the next
             * marker and keep going */
            it_fail(it, err_code == YEP_ERR_DEPTH ? YEPTRIS_ERROR_DEPTH : YEPTRIS_ERROR_PARSE,
                    err_line, err_col);
            size_t at = yep_stream_next_marker(base, blen, it->cursor);
            if (at >= blen) {
                it->done = 1; /* the tail is unrecoverable */
            } else {
                it->cursor = at;
            }
            it->index++;
            if (index != NULL) {
                *index = it->index - 1;
            }
            return it->last_status; /* *out stays NULL: the failed slot */
        }
        if (pr.doc_ends == 0) {
            /* natural end or a blank tail: the stream is over */
            it->done = 1;
            it_fail(it, YEPTRIS_OK, 0, 0);
            return YEPTRIS_OK;
        }

        /* the frame is [cursor, cursor+pos): parse it as ONE document
         * (the slice's own marker or bare content rides parse_ex's
         * contract; the default tape route is what load uses).
         *
         * When the iterator OWNS the active buffer (the transcode or
         * NEL-normalize copy above), the document gets its own copy of
         * the slice: a document is the caller's to keep past this
         * iterator, and every document view borrows its parse input (the
         * DOM's input_base, the tape's spans). Without the copy,
         * yeptris_stream_iter_free freed the bytes under every returned
         * document — an ASan heap-use-after-free on the first read
         * (serialize). The document owns the copy through `transcoded`
         * (parse_impl's own law for the front-end's copy: the document
         * frees it, the views offset against it). The caller's own-buffer
         * route stays zero-copy — the caller already owns those bytes. */
        YeptrisStatus st = YEPTRIS_OK;
        unsigned char* copy = NULL;
        const char* slice = base + it->cursor;
        if (it->gate.owns_buf && pos > 0) {
            copy = (unsigned char*)yep_alloc(yep_system_allocator(), pos);
            if (copy == NULL) {
                it->done = 1;
                it_fail(it, YEPTRIS_ERROR_MEMORY, 0, 0);
                return YEPTRIS_ERROR_MEMORY;
            }
            memcpy(copy, slice, pos);
            slice = (const char*)copy;
        }
        YeptrisDocument doc = yeptris_parse_ex(slice, pos, it->opts, &st);
        if (doc == NULL || st != YEPTRIS_OK) {
            /* the boundary run accepted what the slice parse refused:
             * report as a failed document and resync the same way */
            it_fail(it, st == YEPTRIS_OK ? YEPTRIS_ERROR_PARSE : st, 0, 0);
            yeptris_document_free(doc);
            yep_free(yep_system_allocator(), copy); /* NULL-safe; the doc owns it below */
            size_t at = yep_stream_next_marker(base, blen, it->cursor);
            if (at >= blen) {
                it->done = 1;
            } else {
                it->cursor = at;
            }
            it->index++;
            if (index != NULL) {
                *index = it->index - 1;
            }
            return it->last_status;
        }
        if (copy != NULL) {
            yeptris_document* d = (yeptris_document*)doc;
            if (d->transcoded == NULL) {
                d->transcoded = copy; /* the document owns (and frees) the slice */
                d->transcoded_len = pos;
            } else {
                /* unreachable by construction (the slice is post-gate), but
                 * if the parse made its own copy the views borrow THAT one */
                yep_free(yep_system_allocator(), copy);
            }
        }
        it_fail(it, YEPTRIS_OK, 0, 0);
        it->last_off = it->cursor;
        it->last_len = pos;
        it->cursor += pos;
        it->index++;
        if (index != NULL) {
            *index = it->index - 1;
        }
        *out = doc;
        return YEPTRIS_OK;
    }
}

YeptrisStatus yeptris_stream_iter_status(const struct yeptris_stream_iter* it, uint32_t* line,
                                         uint32_t* col) {
    if (it == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (line != NULL) {
        *line = it->last_line;
    }
    if (col != NULL) {
        *col = it->last_col;
    }
    return it->last_status;
}

/* The last successful document's slice (parse.h): the host's value
 * route re-parses exactly these bytes — one typing SSOT. */
YeptrisStatus yeptris_stream_iter_slice(const struct yeptris_stream_iter* it, size_t* off,
                                        size_t* len) {
    if (it == NULL || off == NULL || len == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (it->last_status != YEPTRIS_OK || it->last_len == 0) {
        return YEPTRIS_ERROR_ARG; /* a failure or the stream end was the last step */
    }
    *off = it->last_off;
    *len = it->last_len;
    return YEPTRIS_OK;
}

YeptrisStatus yeptris_stream_iter_buffer(const struct yeptris_stream_iter* it, const char** buf,
                                         size_t* len) {
    if (it == NULL || buf == NULL || len == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    *buf = it->gate.buf;
    *len = it->gate.len;
    return YEPTRIS_OK;
}

void yeptris_stream_iter_free(struct yeptris_stream_iter* it) {
    if (it == NULL) {
        return;
    }
    yep_stream_gate_free(&it->gate);
    free(it);
}
