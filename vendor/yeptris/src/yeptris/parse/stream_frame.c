/* stream_frame.c — the shared document-stream gate and boundary probe
 * (#921, #2032). See stream_frame.h. */

#include <stdio.h>
#include <string.h>

#include "../../include/yeptris/dom.h"
#include "../../include/yeptris/parse.h"
#include "../common/error.h"
#include "../common/simd_text.h"
#include "../encoding/encoding.h"
#include "../memory/allocator.h"
#include "../resolve/resolver.h"
#include "doc.h"
#include "engine.h"
#include "stream_frame.h"

void yep_stream_gate_init(yep_stream_gate* g, const char* buf, size_t len) {
    memset(g, 0, sizeof(*g));
    g->buf = buf;
    g->len = len;
}

int yep_stream_gate_run(yep_stream_gate* g) {
    if (g->gated) {
        return g->fatal ? -1 : 0;
    }
    g->gated = 1;
    const yep_allocator* sys = yep_system_allocator();
    yep_encoding enc = YEP_ENC_UNKNOWN;
    size_t bom = yep_bom_sniff((const unsigned char*)g->buf, g->len, &enc);
    if (enc == YEP_ENC_UTF16LE || enc == YEP_ENC_UTF16BE || enc == YEP_ENC_UTF32LE ||
        enc == YEP_ENC_UTF32BE) {
        size_t tlen = 0;
        size_t terr = 0;
        unsigned char* owned = NULL;
        int rc = yep_transcode_to_utf8(sys, enc, (const unsigned char*)g->buf + bom, g->len - bom,
                                       &owned, &tlen, &terr);
        if (rc != 0) {
            g->fatal = 1;
            g->fatal_line = 1;
            g->fatal_col = 1;
            return -1;
        }
        g->owned = owned;
        g->buf = (const char*)owned;
        g->len = tlen;
        g->start = 0;
        g->owns_buf = 1; /* a BOM-only source transcodes to nothing:
                          * buf is NULL from here on and the runs ride a
                          * non-NULL base (NULL+0 is UB) */
    } else {
        g->start = bom;
    }
    size_t nlen = 0;
    int kept_raw = 0;
    const char* nsrc = g->buf != NULL ? g->buf : ""; /* NULL+0 is UB */
    char* norm =
        yep_engine_normalize_breaks(sys, nsrc + g->start, g->len - g->start, &nlen, &kept_raw);
    if (norm != NULL) {
        g->norm = norm;
        g->buf = norm;
        g->len = nlen;
        g->start = 0;
        g->owns_buf = 1;
    }
    return 0;
}

void yep_stream_gate_free(yep_stream_gate* g) {
    if (g == NULL) {
        return;
    }
    const yep_allocator* sys = yep_system_allocator();
    yep_free(sys, g->owned);
    yep_free(sys, g->norm);
    g->owned = NULL;
    g->norm = NULL;
}

void yep_stream_engine_opts(yep_engine* eng, const YeptrisParseOptions* opts) {
    /* the typing SSOT: one switch (parse.c owns it) */
    YeptrisSchema schema = opts != NULL ? opts->schema : YEPTRIS_SCHEMA_12_CORE;
    yep_engine_set_resolver(eng, resolver_for_schema(schema));
    if (opts != NULL && opts->schema == YEPTRIS_SCHEMA_11_COMPAT) {
        /* the compat grammar is the psych/libyaml surface (parse_impl's
         * law) */
        yep_engine_set_compat_grammar(eng, 1);
    }
    if (opts != NULL && opts->max_depth > 0) {
        yep_engine_set_max_depth(eng, opts->max_depth);
    }
}

size_t yep_stream_next_marker(const char* p, size_t len, size_t from) {
    size_t i = from;
    while (i < len && p[i] != '\n' && p[i] != '\r') {
        i++;
    }
    if (i < len) {
        i++;
    }
    int line_start = 1;
    while (i < len) {
        char ch = p[i];
        if (ch == '\n' || ch == '\r') {
            line_start = 1;
            i++;
            continue;
        }
        if (line_start && ch == '-' && i + 2 < len && p[i + 1] == '-' && p[i + 2] == '-' &&
            (i + 3 == len || p[i + 3] == ' ' || p[i + 3] == '\n' || p[i + 3] == '\r' ||
             p[i + 3] == '\t')) {
            return i;
        }
        if (line_start && ch == '.' && i + 2 < len && p[i + 1] == '.' && p[i + 2] == '.' &&
            (i + 3 == len || p[i + 3] == ' ' || p[i + 3] == '\n' || p[i + 3] == '\r' ||
             p[i + 3] == '\t')) {
            return i;
        }
        line_start = 0;
        i++;
    }
    return len; /* no marker: the tail is unrecoverable */
}

/* The boundary sink: records the document events' marks and aborts at
 * the first DOCUMENT_END (the marker line stays unconsumed). */
static int probe_on_event(void* ctx, const yep_event* ev) {
    yep_frame_probe* p = (yep_frame_probe*)ctx;
    switch (ev->type) {
    case YEP_EV_DOCUMENT_START:
        p->doc_starts++;
        p->start_line = ev->line;
        p->start_col = ev->col;
        p->start_end_line = ev->end_line;
        p->start_end_col = ev->end_col;
        p->start_style = ev->style;
        return 0;
    case YEP_EV_DOCUMENT_END:
        p->doc_ends++;
        p->end_line = ev->line;
        p->end_col = ev->col;
        p->end_end_line = ev->end_line;
        p->end_end_col = ev->end_col;
        p->end_style = ev->style;
        return 1; /* abort: the document is complete */
    case YEP_EV_SCALAR:
    case YEP_EV_ALIAS:
        /* The furthest source end mark: scalars/aliases carry exact
         * content ends (block END events are zero-span at the next
         * token and are deliberately excluded). */
        if (ev->end_line > 0 &&
            (ev->end_line > p->content_end_line ||
             (ev->end_line == p->content_end_line && ev->end_col > p->content_end_col))) {
            p->content_end_line = ev->end_line;
            p->content_end_col = ev->end_col;
        }
        return 0;
    default:
        return 0;
    }
}

void yep_stream_boundary_run(const char* base, size_t len, size_t start,
                             const YeptrisParseOptions* opts, yep_frame_probe* out) {
    memset(out, 0, sizeof(*out));
    const char* q = base + start;
    size_t n = len - start;
    yep_engine* eng = yep_engine_create(yep_system_allocator());
    if (eng == NULL) {
        out->rc = -1;
        out->err_code = YEP_ERR_MEMORY;
        return;
    }
    yep_stream_engine_opts(eng, opts);
    /* boundary probe: stop at the first DOCUMENT_END without gating the
     * whole remaining buffer's UTF-8 (a later ill-formed document, or a
     * chunked window ending mid multi-byte char, must not fail the
     * documents before it — the slice parse owns each document's
     * ENCODING verdict) */
    yep_engine_set_whole_charset_gate(eng, 0);
    yep_sink sink = {.on_event = probe_on_event,
                     .ctx = out,
                     .on_flow_build = NULL,
                     .on_flow_commit = NULL,
                     .on_flow_rollback = NULL,
                     .on_block_pair = NULL,
                     .on_block_open = NULL,
                     .on_block_item = NULL};
    yep_text_stats pst;
    yep_text_active()->scan_stats(q, n, &pst);
    yep_engine_prepare(eng, &pst);
    int rc = yep_engine_run(eng, q, n, &sink);
    out->rc = rc;
    out->pos = yep_engine_pos(eng);
    const yep_error* err = yep_engine_error(eng);
    if (err != NULL) {
        out->err_code = err->code;
        out->err_line = err->line;
        out->err_col = err->col;
        memcpy(out->err_msg, err->msg, sizeof(out->err_msg));
    } else {
        out->err_code = YEP_ERR_NONE;
    }
    if (out->rc == -1 && out->err_code != YEP_ERR_MEMORY && out->err_code != YEP_ERR_ENCODING) {
        /* the engine ran UNGATED (whole-buffer charset gate off): a
         * document that fails to parse may carry bytes outside the YAML
         * charset (NUL, DEL, ill-formed UTF-8). The charset verdict takes
         * precedence over the grammar verdict, as on every gated text
         * face (CharsetGateOnEveryTextFace); judge the failing frame's own
         * raw extent — to the next line-start marker, the iterator's
         * resync point — so a bad byte in a LATER document stays that
         * document's verdict. */
        size_t ext = yep_stream_next_marker(q, n, 0);
        size_t verr = 0;
        if (ext > 0 && yep_text_active()->gate_scan(q, ext) &&
            !yep_printable_validate((const unsigned char*)q, ext, &verr)) {
            out->err_code = YEP_ERR_ENCODING;
            out->err_line = 1;
            out->err_col = 1;
            snprintf(out->err_msg, sizeof out->err_msg,
                     "ill-formed or non-printable UTF-8 at byte %zu", verr);
        }
    }
    out->err_msg[sizeof(out->err_msg) - 1] = '\0';
    yep_engine_destroy(eng);
}
