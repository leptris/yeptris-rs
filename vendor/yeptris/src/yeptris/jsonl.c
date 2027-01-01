/* jsonl.c — the JSON Lines (NDJSON) reader face (#2032).
 *
 * Line framing over the caller's buffer: memchr finds the '\n', the
 * terminator's optional '\r' is stripped, the line content is trimmed of
 * space/tab/CR and passed whole to yeptris_parse_json_ex (the strict-JSON
 * options face — scan/json.c remains the one grammar; no JSON tokenizer
 * lives here). On a record failure the reader reads the strict detail
 * channel (record-relative), translates it into buffer-absolute
 * coordinates in its own copy, and restates the thread-local error message
 * with the reader's line/col through the strict face's own message builder
 * (yep_sjson_tls_error) — so yeptris_last_error and yeptris_jsonl_status
 * agree, while yeptris_json_last_error stays the record-relative source.
 *
 * Hot-path shape (the perf gate, benchmarks/PERF-LEDGER.md): the per-record
 * path keeps the reader's hot fields in the first cache line, caches the
 * local state in registers across the strict-face call, and routes every
 * failure through a YEP_NOINLINE helper so the success path carries no
 * error-detail stack frame (the #1818/#1490 out-of-line-cool-arm lesson).
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <yeptris/jsonl.h>

#include "common/error.h"
#include "common/port.h"
#include "memory/allocator.h"
#include "parse/strict_json.h"

/* The library default max_line_bytes: 16 MiB of line content. */
#define YEP_JSONL_DEFAULT_MAX_LINE ((size_t)16u * 1024u * 1024u)

/* Normalized reader options (zeroed = defaults). */
typedef struct yep_jsonl_opts {
    uint32_t flags;                      /* YEPTRIS_JSONL_* */
    const YeptrisJsonParseOptions* json; /* borrowed; NULL = strict defaults */
    size_t max_line_bytes;               /* effective limit */
    size_t max_documents;                /* 0 = unlimited */
} yep_jsonl_opts;

struct yeptris_jsonl_reader {
    /* hot fields: the per-record path touches these (first cache line) */
    const char* buf;
    size_t len;
    size_t pos;   /* next byte offset to scan */
    size_t index; /* next record index (0-based) */
    size_t max_line_bytes;
    size_t max_documents;                /* 0 = unlimited */
    const YeptrisJsonParseOptions* json; /* borrowed */
    uint32_t line_no;                    /* 1-based line number of the line starting at pos */
    uint32_t flags;                      /* YEPTRIS_JSONL_* */
    /* terminal-failure state (cold; only the YEP_NOINLINE helpers touch it) */
    int failed; /* fail-stop: the first failing line ended the stream */
    int has_detail;
    YeptrisStatus status;
    uint32_t err_line, err_col;
    YeptrisJsonError detail; /* absolute into buf when has_detail */
};

/* The size-versioned options gate: every field behind its own offsetof +
 * sizeof gate. Returns 1 when the options are valid, 0 -> ERROR_ARG. */
static int jsonl_opts_read(const YeptrisJsonlOptions* src, yep_jsonl_opts* out) {
    uint32_t flags = 0;
    const YeptrisJsonParseOptions* json = NULL;
    size_t max_line_bytes = 0;
    size_t max_documents = 0;
    if (src != NULL) {
        uint32_t sz = src->size;
        if (sz >= (uint32_t)(offsetof(YeptrisJsonlOptions, flags) + sizeof(uint32_t))) {
            flags = src->flags;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonlOptions, json) +
                             sizeof(const YeptrisJsonParseOptions*))) {
            json = src->json;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonlOptions, max_line_bytes) + sizeof(size_t))) {
            max_line_bytes = src->max_line_bytes;
        }
        if (sz >= (uint32_t)(offsetof(YeptrisJsonlOptions, max_documents) + sizeof(size_t))) {
            max_documents = src->max_documents;
        }
    }
    if ((flags & ~(uint32_t)YEPTRIS_JSONL_SKIP_BLANK) != 0) {
        return 0;
    }
    /* The nested strict-JSON options are validated up front with the strict
     * face's own gate, so an invalid struct fails at new() rather than
     * surfacing on the first record. */
    {
        yep_sjson_opts jo;
        if (yep_sjson_opts_read(json, &jo) != YEPTRIS_OK) {
            return 0;
        }
    }
    if (max_line_bytes == 0) {
        max_line_bytes = YEP_JSONL_DEFAULT_MAX_LINE;
    }
    out->flags = flags;
    out->json = json;
    out->max_line_bytes = max_line_bytes;
    out->max_documents = max_documents;
    return 1;
}

/* The line-content trim set: RFC 8259 whitespace that can appear inside a
 * line (space, tab, CR; LF is the line delimiter). */
static int jsonl_ws(char c) {
    return c == ' ' || c == '\t' || c == '\r';
}

/* Records the terminal failure (fail-stop): reader state + status. The
 * thread-local error message has already been set by the caller. */
static YeptrisStatus jsonl_fail(yeptris_jsonl_reader* r, YeptrisStatus st, uint32_t line,
                                uint32_t col, const YeptrisJsonError* detail) {
    r->failed = 1;
    r->status = st;
    r->err_line = line;
    r->err_col = col;
    r->has_detail = detail != NULL;
    if (detail != NULL) {
        r->detail = *detail;
    }
    return st;
}

/* ---- the cold failure arms (YEP_NOINLINE: no error frame on the hot path) ---- */

static YEP_NOINLINE YeptrisStatus jsonl_blank_fail(yeptris_jsonl_reader* r, uint32_t line_no,
                                                   size_t line_off) {
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, line_no, 1, line_off,
                  "blank line is not a JSON Lines record");
    return jsonl_fail(r, YEPTRIS_ERROR_PARSE, line_no, 1, NULL);
}

static YEP_NOINLINE YeptrisStatus jsonl_line_limit_fail(yeptris_jsonl_reader* r, uint32_t line_no,
                                                        size_t line_off) {
    YeptrisJsonError d;
    memset(&d, 0, sizeof(d));
    d.code = (uint32_t)YEPTRIS_JSON_ERR_LIMIT;
    d.offset = line_off;
    d.line = line_no;
    d.col = 1;
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, line_no, 1, line_off,
                  "JSON Lines line exceeds max_line_bytes (%zu)", r->max_line_bytes);
    return jsonl_fail(r, YEPTRIS_ERROR_LIMIT, line_no, 1, &d);
}

static YEP_NOINLINE YeptrisStatus jsonl_documents_limit_fail(yeptris_jsonl_reader* r,
                                                             uint32_t line_no, uint32_t col,
                                                             size_t rs) {
    YeptrisJsonError d;
    memset(&d, 0, sizeof(d));
    d.code = (uint32_t)YEPTRIS_JSON_ERR_LIMIT;
    d.offset = rs;
    d.line = line_no;
    d.col = col;
    yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, line_no, col, rs,
                  "JSON Lines record count exceeds max_documents (%zu)", r->max_documents);
    return jsonl_fail(r, YEPTRIS_ERROR_LIMIT, line_no, col, &d);
}

/* A per-record strict-face failure: reads the record-relative strict detail
 * and translates it into buffer-absolute coordinates (rec_off shift for the
 * offsets/spans, record line + detail.line - 1, col shift on the detail's
 * first line). When the strict detail carries no position (line/col 0, e.g.
 * max_bytes) the record's first byte is stamped. The thread-local message is
 * restated at the reader's coordinates through the strict face's own message
 * builder (yep_sjson_tls_error). */
static YEP_NOINLINE YeptrisStatus jsonl_record_fail(yeptris_jsonl_reader* r, YeptrisStatus st,
                                                    size_t rs, size_t line_off, uint32_t line_no) {
    if (st == YEPTRIS_OK) {
        st = YEPTRIS_ERROR_INTERNAL; /* unreachable: a NULL doc carries a status */
    }
    const uint32_t line_shift = (uint32_t)(rs - line_off);
    YeptrisJsonError d;
    int have = yeptris_json_last_error(&d) == YEPTRIS_OK;
    YeptrisJsonError abs;
    memset(&abs, 0, sizeof(abs));
    uint32_t eline = line_no;
    uint32_t ecol = line_shift + 1;
    if (have) {
        abs = d;
        abs.offset = d.offset + rs; /* absolute into the reader's buffer */
        if (d.code == (uint32_t)YEPTRIS_JSON_ERR_DUPLICATE_KEY) {
            abs.first_off = d.first_off + rs;
            abs.dup_off = d.dup_off + rs;
        }
        if (d.line != 0) {
            abs.line = line_no + d.line - 1;
            abs.col = d.line == 1 ? (uint32_t)(d.col + line_shift) : d.col;
        } else {
            /* the strict detail carries no position (e.g. max_bytes): stamp
             * the record's first byte in the reader's buffer */
            abs.line = line_no;
            abs.col = line_shift + 1;
        }
        eline = abs.line;
        ecol = abs.col;
        (void)yep_sjson_tls_error(&abs);
        return jsonl_fail(r, st, eline, ecol, &abs);
    }
    /* no detail (ERROR_MEMORY / ERROR_ARG): keep the strict message and
     * restate it at the reader's coordinates */
    {
        char keep[YEP_ERROR_MSG_MAX];
        const char* prev = yeptris_last_error(NULL, NULL);
        size_t plen = strlen(prev);
        if (plen >= sizeof(keep)) {
            plen = sizeof(keep) - 1;
        }
        memcpy(keep, prev, plen);
        keep[plen] = '\0';
        yep_error_set(yep_error_tls(),
                      st == YEPTRIS_ERROR_MEMORY ? YEP_ERR_MEMORY : YEP_ERR_UNEXPECTED, eline, ecol,
                      rs, "%s", keep);
    }
    return jsonl_fail(r, st, eline, ecol, NULL);
}

YEPTRIS_API yeptris_jsonl_reader* yeptris_jsonl_new(const char* buf, size_t len,
                                                    const YeptrisJsonlOptions* opts) {
    if (buf == NULL && len != 0) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "invalid JSON Lines buffer (NULL with a nonzero length)");
        return NULL;
    }
    yep_jsonl_opts o;
    if (!jsonl_opts_read(opts, &o)) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0, "invalid JSON Lines options");
        return NULL;
    }
    const yep_allocator* sys = yep_system_allocator();
    yeptris_jsonl_reader* r = (yeptris_jsonl_reader*)yep_alloc(sys, sizeof(*r));
    if (r == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0, "%s",
                      yep_error_string(YEP_ERR_MEMORY));
        return NULL;
    }
    memset(r, 0, sizeof(*r));
    r->buf = buf != NULL ? buf : "";
    r->len = len;
    r->line_no = 1;
    r->flags = o.flags;
    r->json = o.json;
    r->max_line_bytes = o.max_line_bytes;
    r->max_documents = o.max_documents;
    r->status = YEPTRIS_OK;
    return r;
}

YEPTRIS_API YeptrisStatus yeptris_jsonl_next(yeptris_jsonl_reader* r, YeptrisDocument* out,
                                             YeptrisJsonlSpan* span) {
    if (r == NULL || out == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "invalid JSON Lines reader or output pointer");
        return YEPTRIS_ERROR_ARG;
    }
    *out = NULL;
    if (r->failed) {
        return YEPTRIS_OK; /* fail-stop: the first failing line already reported */
    }
    const char* buf = r->buf;
    const size_t len = r->len;
    const size_t max_line_bytes = r->max_line_bytes;
    const size_t max_documents = r->max_documents;
    const uint32_t flags = r->flags;
    const YeptrisJsonParseOptions* json_opts = r->json;
    size_t pos = r->pos;
    size_t index = r->index;
    uint32_t line_no = r->line_no;
    for (;;) {
        if (pos >= len) {
            r->pos = pos;
            r->line_no = line_no;
            return YEPTRIS_OK; /* end of input: *out stays NULL */
        }
        const size_t line_off = pos;
        const char* nl = (const char*)memchr(buf + line_off, '\n', len - line_off);
        size_t line_len;
        size_t next_pos;
        if (nl != NULL) {
            size_t nl_off = (size_t)(nl - buf);
            line_len = nl_off - line_off;
            if (line_len > 0 && buf[line_off + line_len - 1] == '\r') {
                line_len--; /* the CRLF terminator's CR */
            }
            next_pos = nl_off + 1;
        } else {
            line_len = len - line_off;
            next_pos = len;
        }
        if (line_len > max_line_bytes) {
            return jsonl_line_limit_fail(r, line_no, line_off);
        }
        size_t rs = line_off;
        size_t re = line_off + line_len;
        while (rs < re && jsonl_ws(buf[rs])) {
            rs++;
        }
        while (re > rs && jsonl_ws(buf[re - 1])) {
            re--;
        }
        if (rs == re) {
            if ((flags & (uint32_t)YEPTRIS_JSONL_SKIP_BLANK) != 0) {
                pos = next_pos;
                line_no++;
                continue; /* blank lines consume no record index */
            }
            return jsonl_blank_fail(r, line_no, line_off);
        }
        if (max_documents != 0 && index >= max_documents) {
            return jsonl_documents_limit_fail(r, line_no, (uint32_t)(rs - line_off) + 1, rs);
        }
        /* The one grammar truth: the record bytes through the strict-JSON
         * options face, same options the caller passed. */
        YeptrisStatus st = YEPTRIS_OK;
        YeptrisDocument doc = yeptris_parse_json_ex(buf + rs, re - rs, json_opts, &st);
        if (doc == NULL) {
            return jsonl_record_fail(r, st, rs, line_off, line_no);
        }
        if (span != NULL) {
            span->index = index;
            span->line = line_no;
            span->line_off = line_off;
            span->line_len = line_len;
            span->rec_off = rs;
            span->rec_len = re - rs;
        }
        r->index = index + 1;
        r->pos = next_pos;
        r->line_no = line_no + 1;
        *out = doc;
        return YEPTRIS_OK;
    }
}

YEPTRIS_API YeptrisStatus yeptris_jsonl_status(const yeptris_jsonl_reader* r, uint32_t* line,
                                               uint32_t* col) {
    if (r == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (r->failed) {
        if (line != NULL) {
            *line = r->err_line;
        }
        if (col != NULL) {
            *col = r->err_col;
        }
        return r->status;
    }
    if (line != NULL) {
        *line = 0;
    }
    if (col != NULL) {
        *col = 0;
    }
    return YEPTRIS_OK;
}

YEPTRIS_API YeptrisStatus yeptris_jsonl_last_error(const yeptris_jsonl_reader* r,
                                                   YeptrisJsonError* out) {
    if (r == NULL || out == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!r->has_detail) {
        return YEPTRIS_ERROR_NOT_FOUND; /* out untouched */
    }
    *out = r->detail;
    return YEPTRIS_OK;
}

YEPTRIS_API void yeptris_jsonl_free(yeptris_jsonl_reader* r) {
    if (r == NULL) {
        return;
    }
    yep_free(yep_system_allocator(), r);
}
