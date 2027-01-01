/* ydoc_reader.c — the strict YAML multi-document stream reader (#2032).
 *
 * The frame finder is the shared boundary run (parse/stream_frame.h):
 * the same engine abort-at-DOCUMENT_END scanner the tolerant iterator
 * uses, so the split points are identical; this reader is STRICT (the
 * first failing document stops the stream) and reports each document's
 * exact frame span, line range and marker flags.
 *
 * Frame rule (docstream.h carries the public contract):
 *   start = first byte of the frame's first line (directive line, else
 *           the '---' line, else the first content line);
 *   end   = last byte of the frame's last line (a closing '...' line
 *           when explicit, else the last line belonging to the
 *           document), excluding that line's terminator.
 * Blank/comment-only lines between documents are gaps and belong to no
 * frame; lines inside the last scalar's scanned extent (block scalar
 * trailing lines, multi-line quoted scalars) still belong. */

#include <stdlib.h>
#include <string.h>

#include <yeptris/docstream.h>

#include "../../include/yeptris/dom.h"
#include "../../include/yeptris/parse.h"
#include "../common/error.h"
#include "../memory/allocator.h"
#include "../scan/scan.h"
#include "doc.h"
#include "stream_frame.h"

struct yeptris_ydoc_reader {
    yep_stream_gate gate;
    const YeptrisParseOptions* parse; /* borrowed */
    int max_documents;                /* 0 = unlimited */
    size_t cursor;                    /* next scan position in the active buffer */
    uint32_t cursor_line;             /* 1-based line number at cursor */
    size_t index;                     /* 0-based document index of the next read */
    int done;                         /* stream ended or failed: every next is OK+NULL */
    YeptrisStatus last_status;
    uint32_t last_line, last_col;
    int gate_fatal; /* the gate's transcode refused: first next reports it */
};

/* Offset of the first byte of 1-based run line `line` in q[0..n). Past
 * the last line (the EOF line after a trailing break included) returns
 * n. */
static size_t run_line_start(const char* q, size_t n, uint32_t line) {
    if (line <= 1) {
        return 0;
    }
    uint32_t cur = 1;
    size_t i = 0;
    size_t ls = 0;
    while (i < n && cur < line) {
        size_t br = yep_scan_break_len(q, n, i);
        if (br > 0) {
            i += br;
            cur++;
            ls = i;
        } else {
            i++;
        }
    }
    return cur < line ? n : ls;
}

/* A blank or comment-only line (the inter-document gap class). The
 * content [p, p+len) carries no line terminator. */
static int line_is_gap(const char* p, size_t len) {
    size_t i = 0;
    while (i < len && (p[i] == ' ' || p[i] == '\t')) {
        i++;
    }
    return i == len || p[i] == '#';
}

/* Number of YAML line breaks in q[from..to). */
static uint32_t count_breaks(const char* q, size_t from, size_t to) {
    uint32_t n = 0;
    size_t i = from;
    while (i < to) {
        size_t br = yep_scan_break_len(q, to, i);
        if (br > 0) {
            n++;
            i += br;
        } else {
            i++;
        }
    }
    return n;
}

static void tls_error(yep_err_code code, uint32_t line, uint32_t col, const char* msg) {
    yep_error_set(yep_error_tls(), code, line, col, 0, "%s",
                  (msg != NULL && msg[0] != '\0') ? msg : yep_error_string(code));
}

static void reader_stop(struct yeptris_ydoc_reader* r, YeptrisStatus st, uint32_t line,
                        uint32_t col) {
    r->done = 1;
    r->last_status = st;
    r->last_line = line;
    r->last_col = col;
}

YEPTRIS_API yeptris_ydoc_reader* yeptris_ydoc_reader_new(const char* buf, size_t len,
                                                         const YeptrisYdocOptions* opts) {
    if (buf == NULL && len != 0) {
        return NULL;
    }
    const YeptrisParseOptions* parse = NULL;
    int max_documents = 0;
    if (opts != NULL) {
        if (opts->size >= (uint32_t)(offsetof(YeptrisYdocOptions, parse) + sizeof(opts->parse))) {
            parse = opts->parse;
        }
        if (opts->size >=
            (uint32_t)(offsetof(YeptrisYdocOptions, max_documents) + sizeof(opts->max_documents))) {
            max_documents = opts->max_documents;
            if (max_documents < 0) {
                return NULL;
            }
        }
        if (opts->size >=
                (uint32_t)(offsetof(YeptrisYdocOptions, reserved) + sizeof(opts->reserved)) &&
            opts->reserved != 0) {
            return NULL;
        }
    }
    struct yeptris_ydoc_reader* r = calloc(1, sizeof(*r));
    if (r == NULL) {
        return NULL;
    }
    yep_stream_gate_init(&r->gate, buf, len);
    r->parse = parse;
    r->max_documents = max_documents;
    r->cursor_line = 1;
    r->last_status = YEPTRIS_OK;
    if (yep_stream_gate_run(&r->gate) != 0) {
        /* report on the first next() (new has no status return) */
        r->gate_fatal = 1;
    } else {
        r->cursor = r->gate.start;
    }
    return r;
}

YEPTRIS_API YeptrisStatus yeptris_ydoc_reader_next(yeptris_ydoc_reader* r, YeptrisDocument* out,
                                                   YeptrisDocSpan* span) {
    if (r == NULL || out == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;
    if (r->done) {
        r->last_status = YEPTRIS_OK;
        r->last_line = 0;
        r->last_col = 0;
        return YEPTRIS_OK;
    }
    if (r->gate_fatal) {
        tls_error(YEP_ERR_ENCODING, r->gate.fatal_line, r->gate.fatal_col,
                  "ill-formed input encoding");
        reader_stop(r, YEPTRIS_ERROR_ENCODING, r->gate.fatal_line, r->gate.fatal_col);
        return YEPTRIS_ERROR_ENCODING;
    }
    const char* base = r->gate.buf != NULL ? r->gate.buf : "";
    size_t blen = r->gate.len;
    if (r->cursor >= blen) {
        reader_stop(r, YEPTRIS_OK, 0, 0);
        return YEPTRIS_OK; /* *out stays NULL: the stream is over */
    }
    const char* q = base + r->cursor;
    size_t n = blen - r->cursor;

    yep_frame_probe pr;
    yep_stream_boundary_run(base, blen, r->cursor, r->parse, &pr);

    if (pr.rc == -1 && (pr.err_code == YEP_ERR_MEMORY || pr.err_code == YEP_ERR_ENCODING)) {
        /* stream-fatal classes (the arena/front-end state is unknown) */
        YeptrisStatus st =
            pr.err_code == YEP_ERR_MEMORY ? YEPTRIS_ERROR_MEMORY : YEPTRIS_ERROR_ENCODING;
        uint32_t line = pr.err_line > 0 ? r->cursor_line + pr.err_line - 1 : 0;
        uint32_t col = pr.err_col;
        tls_error(pr.err_code, line, col, pr.err_msg);
        reader_stop(r, st, line, col);
        return st;
    }
    if (pr.rc == -1 || (pr.rc != 0 && pr.doc_ends == 0)) {
        /* this document failed (parse-class or the run died before any
         * document completed): the strict reader stops here */
        YeptrisStatus st = pr.err_code == YEP_ERR_DEPTH ? YEPTRIS_ERROR_DEPTH : YEPTRIS_ERROR_PARSE;
        uint32_t line = pr.err_line > 0 ? r->cursor_line + pr.err_line - 1 : 0;
        uint32_t col = pr.err_col;
        tls_error(pr.err_code != YEP_ERR_NONE ? pr.err_code : YEP_ERR_UNEXPECTED, line, col,
                  pr.err_msg);
        reader_stop(r, st, line, col);
        return st;
    }
    if (pr.doc_ends == 0) {
        /* natural end / blank tail: the stream is over */
        reader_stop(r, YEPTRIS_OK, 0, 0);
        return YEPTRIS_OK;
    }

    /* The frame's first line: the DOCUMENT_START event's line (the first
     * directive line when directives are present, else the '---' line,
     * else the first content line). */
    uint32_t first_line_abs = r->cursor_line + (pr.start_line > 0 ? pr.start_line : 1) - 1;
    if (r->max_documents > 0 && r->index >= (size_t)r->max_documents) {
        tls_error(YEP_ERR_UNEXPECTED, first_line_abs, 1, "document count exceeds max_documents");
        reader_stop(r, YEPTRIS_ERROR_LIMIT, first_line_abs, 1);
        return YEPTRIS_ERROR_LIMIT;
    }

    size_t start_rel = run_line_start(q, n, pr.start_line > 0 ? pr.start_line : 1);
    size_t frame_end_rel = start_rel;
    uint32_t last_line_abs = first_line_abs;
    size_t next_cursor_abs = blen;
    uint32_t markers = 0;
    if (pr.start_style == 1) {
        markers |= (uint32_t)YEPTRIS_DOC_MARKER_START;
    }
    if (pr.start_end_line > pr.start_line) {
        markers |= (uint32_t)YEPTRIS_DOC_MARKER_DIRECTIVE;
    }
    if (pr.end_style == 1) {
        /* explicit '...' end marker: the frame includes its whole line
         * (excluding the line terminator) */
        markers |= (uint32_t)YEPTRIS_DOC_MARKER_END;
        size_t m = pr.end_line > 0 ? run_line_start(q, n, pr.end_line) : pr.pos;
        if (m > n) {
            m = n;
        }
        size_t p = m;
        while (p < n && yep_scan_break_len(q, n, p) == 0) {
            p++;
        }
        frame_end_rel = p;
        last_line_abs = r->cursor_line + (pr.end_line > 0 ? pr.end_line : 1) - 1;
        next_cursor_abs = r->cursor + p;
        if (p < n) {
            size_t br = yep_scan_break_len(q, n, p);
            next_cursor_abs = r->cursor + p + (br > 0 ? br : 1);
        }
    } else {
        /* implicit close (the next '---' line or EOF): walk the lines
         * from the frame start to the boundary; the last belonging line
         * ends the frame. Trailing blank/comment-only lines are gaps
         * unless the scanner's content extent covers them (a block
         * scalar's trailing lines). */
        size_t boundary_rel = pr.pos;
        if (boundary_rel > n) {
            boundary_rel = n;
        }
        size_t floor = 0;
        if (pr.content_end_line > 0) {
            size_t cl = run_line_start(q, n, pr.content_end_line);
            size_t c = pr.content_end_col > 0 ? (size_t)pr.content_end_col - 1 : 0;
            floor = cl + c;
            if (floor > n) {
                floor = n;
            }
        }
        size_t i = start_rel;
        uint32_t cur_line = first_line_abs;
        while (i < boundary_rel) {
            size_t le = i;
            while (le < boundary_rel && yep_scan_break_len(q, n, le) == 0) {
                le++;
            }
            size_t nxt = le;
            if (nxt < boundary_rel) {
                size_t br = yep_scan_break_len(q, n, nxt);
                nxt += br > 0 ? br : 1;
            }
            int gap = line_is_gap(q + i, le - i);
            if (!gap || i < floor) {
                frame_end_rel = le;
                last_line_abs = cur_line;
            }
            if (nxt <= i) {
                break;
            }
            i = nxt;
            cur_line++;
        }
        next_cursor_abs = r->cursor + boundary_rel;
    }

    const char* slice = q + start_rel;
    size_t frame_len = frame_end_rel >= start_rel ? frame_end_rel - start_rel : 0;

    /* On the owned routes (transcode / normalization) the document gets
     * its own copy of its frame bytes so it outlives the reader (the
     * yeptris_stream_iter law through parse_impl's `transcoded` slot). */
    unsigned char* copy = NULL;
    const char* src = slice;
    if (r->gate.owns_buf && frame_len > 0) {
        copy = (unsigned char*)yep_alloc(yep_system_allocator(), frame_len);
        if (copy == NULL) {
            tls_error(YEP_ERR_MEMORY, 0, 0, "out of memory");
            reader_stop(r, YEPTRIS_ERROR_MEMORY, 0, 0);
            return YEPTRIS_ERROR_MEMORY;
        }
        memcpy(copy, slice, frame_len);
        src = (const char*)copy;
    }
    YeptrisStatus st = YEPTRIS_OK;
    YeptrisDocument doc = yeptris_parse_ex(src, frame_len, r->parse, &st);
    if (doc == NULL || st != YEPTRIS_OK) {
        YeptrisStatus failst = st;
        uint32_t fl = first_line_abs;
        uint32_t fc = 1;
        if (st == YEPTRIS_ERROR_MEMORY || st == YEPTRIS_ERROR_ENCODING) {
            failst = st;
            yep_error saved = *yep_error_tls();
            if (saved.line > 0) {
                fl = first_line_abs + saved.line - 1;
            }
            fc = saved.col > 0 ? saved.col : 1;
            tls_error(saved.code != YEP_ERR_NONE
                          ? saved.code
                          : (st == YEPTRIS_ERROR_MEMORY ? YEP_ERR_MEMORY : YEP_ERR_ENCODING),
                      fl, fc, saved.msg);
        } else {
            failst = st == YEPTRIS_OK ? YEPTRIS_ERROR_PARSE : st;
            yep_error saved = *yep_error_tls();
            if (st != YEPTRIS_OK) {
                if (saved.line > 0) {
                    fl = first_line_abs + saved.line - 1;
                }
                fc = saved.col > 0 ? saved.col : 1;
            }
            tls_error(saved.code != YEP_ERR_NONE ? saved.code : YEP_ERR_UNEXPECTED, fl, fc,
                      st != YEPTRIS_OK ? saved.msg : "empty document frame");
        }
        yeptris_document_free(doc);
        yep_free(yep_system_allocator(), copy);
        reader_stop(r, failst, fl, fc);
        return failst;
    }
    if (copy != NULL) {
        yeptris_document* d = (yeptris_document*)doc;
        if (d->transcoded == NULL) {
            d->transcoded = copy;
            d->transcoded_len = frame_len;
        } else {
            yep_free(yep_system_allocator(), copy);
        }
    }

    if (span != NULL) {
        span->index = r->index;
        span->off = r->cursor + start_rel;
        span->len = frame_len;
        span->first_line = first_line_abs;
        span->last_line = last_line_abs;
        span->markers = markers;
    }
    {
        size_t old_cursor = r->cursor;
        uint32_t added = count_breaks(base, old_cursor, next_cursor_abs);
        r->cursor = next_cursor_abs;
        r->cursor_line += added;
    }
    r->index++;
    r->last_status = YEPTRIS_OK;
    r->last_line = 0;
    r->last_col = 0;
    *out = doc;
    return YEPTRIS_OK;
}

YEPTRIS_API YeptrisStatus yeptris_ydoc_reader_status(const yeptris_ydoc_reader* r, uint32_t* line,
                                                     uint32_t* col) {
    if (r == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (line != NULL) {
        *line = r->last_line;
    }
    if (col != NULL) {
        *col = r->last_col;
    }
    return r->last_status;
}

YEPTRIS_API YeptrisStatus yeptris_ydoc_reader_buffer(const yeptris_ydoc_reader* r, const char** buf,
                                                     size_t* len) {
    if (r == NULL || buf == NULL || len == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    *buf = r->gate.buf;
    *len = r->gate.len;
    return YEPTRIS_OK;
}

YEPTRIS_API void yeptris_ydoc_reader_free(yeptris_ydoc_reader* r) {
    if (r == NULL) {
        return;
    }
    yep_stream_gate_free(&r->gate);
    free(r);
}
