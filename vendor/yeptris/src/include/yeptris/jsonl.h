/* jsonl.h — the JSON Lines (NDJSON) reader face (#2032).
 *
 * RFC 8259 values, one per line, '\n'-delimited: a trailing '\r' before
 * the '\n' is part of the terminator (CRLF), and the final record may
 * lack a terminator. Each record is parsed with the strict-JSON options
 * face (yeptris_parse_json_ex, json.h): the verdict and the structured
 * error detail of a record equal yeptris_parse_json_ex on the same record
 * bytes with the same YeptrisJsonParseOptions. The reader is line framing
 * + per-record strict parse + spans/limits — there is no second JSON
 * grammar (scan/json.c remains the one truth).
 *
 * Framing rules:
 *  - Lines are split on '\n'. The line's content is the bytes before the
 *    '\n', with one trailing '\r' removed when the line is '\n'-terminated
 *    (the CRLF terminator). An unterminated final line keeps any trailing
 *    '\r' in its line content (the record trim still drops it).
 *  - The record value is the line content trimmed of RFC 8259 whitespace
 *    (space, tab, CR) at both ends. If nothing remains the line is blank:
 *    by default a blank line is a parse error at that line; with
 *    YEPTRIS_JSONL_SKIP_BLANK it is skipped and consumes no record index.
 *  - The record bytes [rec_off, rec_off + rec_len) are passed whole to
 *    yeptris_parse_json_ex, so a line holding more than one value ("1 2",
 *    "{}{}") or a value that does not close on its line ("{\"a\":", a
 *    pretty-printed multi-line object) fails there — JSON Lines has no
 *    multi-line values. A trailing '\n' at EOF does not create an extra
 *    blank line; consecutive '\n's are blank lines.
 *  - A BOM is not whitespace: by default a leading BOM fails the first
 *    record with detail code YEPTRIS_JSON_ERR_BOM at absolute offset 0
 *    (JSON Lines has no BOM; RFC 8259 / jsonlines.org). If opts->json sets
 *    a BOM policy it applies per record through yeptris_parse_json_ex.
 *
 * Fail-stop: JSON Lines has no resync, so the FIRST failing line is
 * terminal. yeptris_jsonl_next returns the failure status with *out ==
 * NULL, records the position (1-based line/col in the reader's buffer),
 * and every later call answers YEPTRIS_OK with *out == NULL.
 *
 * Structured detail: the strict face records its detail record-relative in
 * the thread-local channel read by yeptris_json_last_error (json.h). The
 * reader keeps an ADJUSTED copy — offsets ABSOLUTE into the reader's
 * buffer, line/col translated into the reader's line numbering — read by
 * yeptris_jsonl_last_error. Translation: offset += rec_off; for
 * YEPTRIS_JSON_ERR_DUPLICATE_KEY first_off/dup_off += rec_off (lengths and
 * path unchanged); line = record line + detail.line - 1; col = detail.col
 * + (rec_off - line_off) on the detail's first line, unchanged after a
 * detail line break; when the strict detail carries no position (line/col
 * 0, e.g. the max_bytes YEPTRIS_JSON_ERR_LIMIT) the reader stamps the
 * record's first byte. The reader's own framing limits (max_line_bytes,
 * max_documents) record a YEPTRIS_JSON_ERR_LIMIT detail at the offending
 * line. A blank line carries no structured detail (yeptris_jsonl_last_error
 * answers YEPTRIS_ERROR_NOT_FOUND) while yeptris_last_error carries the
 * message and its line/col.
 *
 * Options struct versioning (the size-versioned options law): every field
 * after `size` is read ONLY when the caller's struct is large enough for
 * that field (its own offsetof + sizeof gate); a shorter struct keeps the
 * defaults for every field it does not cover. A NULL opts or a
 * zero-initialized struct selects the defaults. Unknown flag bits, or
 * invalid nested strict-JSON options, fail with YEPTRIS_ERROR_ARG at
 * yeptris_jsonl_new (NULL + the last-error channel).
 */
#ifndef YEPTRIS_JSONL_H
#define YEPTRIS_JSONL_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/json.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    YEPTRIS_JSONL_SKIP_BLANK = 1u << 0, /* blank lines (empty or only spaces/tabs/CR after the
                                         * terminator strip) are skipped; default: a blank line
                                         * is a parse error */
};

/* Size-versioned reader options: initialize with
 * {sizeof(YeptrisJsonlOptions)}; NULL or all-zero = the defaults. */
typedef struct YeptrisJsonlOptions {
    uint32_t size;                       /* sizeof(YeptrisJsonlOptions) */
    uint32_t flags;                      /* YEPTRIS_JSONL_*; unknown bits -> YEPTRIS_ERROR_ARG */
    const YeptrisJsonParseOptions* json; /* per-record strict-JSON options (borrowed; NULL =
                                          * the strict defaults: duplicate keys rejected) */
    size_t max_line_bytes;               /* 0 = library default (16 MiB = 16777216); a line
                                          * whose content exceeds this -> YEPTRIS_ERROR_LIMIT */
    size_t max_documents;                /* 0 = unlimited; reading past this many records ->
                                          * YEPTRIS_ERROR_LIMIT */
} YeptrisJsonlOptions;

/* Byte spans of one record in the reader's buffer. */
typedef struct YeptrisJsonlSpan {
    size_t index;    /* 0-based record index (skipped blank lines do not consume one) */
    uint32_t line;   /* 1-based line number of the record's line */
    size_t line_off; /* byte offset of the line start in the reader's buffer */
    size_t line_len; /* bytes on the line excluding the terminator (\n and a preceding \r) */
    size_t rec_off;  /* byte offset of the record value's first byte (leading whitespace
                      * skipped) */
    size_t rec_len;  /* byte length of the record value (trailing whitespace excluded) */
} YeptrisJsonlSpan;

/* Opaque JSON Lines reader over the caller's buffer. */
typedef struct yeptris_jsonl_reader yeptris_jsonl_reader;

/* Creates a reader over `buf` (borrowed; must outlive the reader and every
 * document it returned). Returns NULL on arg/alloc failure (YEPTRIS_ERROR_MEMORY
 * / YEPTRIS_ERROR_ARG on the last-error channel): buf NULL with a nonzero
 * len, unknown flag bits in opts, or invalid nested YeptrisJsonParseOptions.
 * A NULL opts or a zero-initialized struct selects the defaults; buf NULL
 * with len 0 is the empty input. The reader starts at byte 0, line 1,
 * record index 0.
 * Memory: the reader is heap-allocated and released with yeptris_jsonl_free;
 * it copies the normalized option fields and BORROWS opts->json (keep that
 * struct alive until yeptris_jsonl_free). The buffer is borrowed, never
 * copied. */
YEPTRIS_API yeptris_jsonl_reader* yeptris_jsonl_new(const char* buf, size_t len,
                                                    const YeptrisJsonlOptions* opts);

/* The next record. YEPTRIS_OK + *out = document (caller frees with
 * yeptris_document_free; *span filled when non-NULL); YEPTRIS_OK + *out ==
 * NULL: end of input (also what every call after the first failure answers).
 *
 * Errors are fail-stop (JSON Lines has no resync): the first failing line
 * returns its status with *out == NULL; the position rides yeptris_last_error
 * (1-based line/col of the failure) and, for the strict-face detail classes
 * (duplicate key, non-finite, BOM, encoding, depth, limit) and the reader's
 * own LIMIT classes, the adjusted ABSOLUTE detail rides
 * yeptris_jsonl_last_error (see the header). Every later call returns
 * YEPTRIS_OK + *out == NULL.
 *
 *   - a blank line without YEPTRIS_JSONL_SKIP_BLANK: YEPTRIS_ERROR_PARSE at
 *     that line, col 1 (the message names the blank line)
 *   - more than one value on a line, or a value that does not close on its
 *     line (compound / split across lines): YEPTRIS_ERROR_PARSE from the
 *     strict face at the record's line
 *   - a line content longer than max_line_bytes: YEPTRIS_ERROR_LIMIT at the
 *     line (col 1), detail code YEPTRIS_JSON_ERR_LIMIT, offset = line_off
 *   - a record past max_documents: YEPTRIS_ERROR_LIMIT at the over-limit
 *     line (col = the record's first byte), detail code YEPTRIS_JSON_ERR_LIMIT,
 *     offset = rec_off
 *
 * `span` is written only when a record is returned (untouched at end of
 * input and on errors). r == NULL or out == NULL: YEPTRIS_ERROR_ARG (the
 * reader is left unchanged, not failed).
 * Memory: a returned document BORROWS the reader's buffer zero-copy (scalar
 * values and raw tokens are views into `buf`; under a per-record BOM
 * TRANSCODE the document owns its transcoded buffer as in
 * yeptris_parse_json_ex); per-record memory is bounded by the record. Free
 * each document with yeptris_document_free (before or after the reader). */
YEPTRIS_API YeptrisStatus yeptris_jsonl_next(yeptris_jsonl_reader* r, YeptrisDocument* out,
                                             YeptrisJsonlSpan* span);

/* The reader's verdict: YEPTRIS_ERROR_* of the last step — the failure
 * status with its 1-based line/col once a step failed (kept by the
 * fail-stop no-op calls), or YEPTRIS_OK with 0/0 after a successful record
 * and at end of input. For a strict-face failure the line/col equal the
 * adjusted detail's (translated into the reader's buffer); for a
 * blank-line failure, line is the blank line and col 1. r == NULL returns
 * YEPTRIS_ERROR_ARG (line/col untouched).
 * Memory: writes caller storage; allocates nothing. */
YEPTRIS_API YeptrisStatus yeptris_jsonl_status(const yeptris_jsonl_reader* r, uint32_t* line,
                                               uint32_t* col);

/* The adjusted structured detail of the reader's failure: offsets ABSOLUTE
 * into the reader's buffer — the record-relative detail read by
 * yeptris_json_last_error plus the rec_off / line-col translation — for
 * the strict-face detail classes and the reader's own LIMIT classes.
 * Returns YEPTRIS_OK and fills *out when the last failure carried a detail;
 * YEPTRIS_ERROR_NOT_FOUND (out untouched) when none did (no failure yet, or
 * a blank-line failure); YEPTRIS_ERROR_ARG for a NULL r or out.
 * yeptris_json_last_error remains the record-relative source the strict
 * face recorded. Memory: *out is caller storage; the detail is copied. */
YEPTRIS_API YeptrisStatus yeptris_jsonl_last_error(const yeptris_jsonl_reader* r,
                                                   YeptrisJsonError* out);

/* Releases the reader. Accepted on NULL. Does not free documents already
 * returned (they own their handles and borrow the caller's buffer).
 * Memory: frees the reader allocation; allocates nothing. */
YEPTRIS_API void yeptris_jsonl_free(yeptris_jsonl_reader* r);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_JSONL_H */
