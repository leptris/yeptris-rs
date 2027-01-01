/* json_events.h — the strict-JSON streaming event face (#1960).
 *
 * events.h's pull model applied to RFC 8259 JSON: StAX-style cursor,
 * zero C->host dispatch, no DOM built. One JSON document per puller
 * (RFC 8259's grammar has no multi-document stream, so there is no
 * iterparse twin; a JSON recorder drain is not part of this face).
 *
 * Grammar: the SAME strictness as yeptris_parse_json (json.h) —
 * scan/json.c is the one truth. No comments, no trailing commas, no
 * single quotes, no NaN/Infinity, RFC 8259 numbers, strings validated
 * as the strict path validates them (UTF-8, the JSON escapes incl.
 * surrogate pairs), optional surrounding whitespace, one value.
 *
 * Event model (the YAML pull's shape; YeptrisEvent / YeptrisEventType
 * are reused unchanged — no JSON-only enum value exists or is needed):
 *
 *   STREAM_START   zero-span at the first byte (line 1, col 1)
 *   DOCUMENT_START zero-span at the root value's first byte
 *   ... the root value's events ...
 *   DOCUMENT_END   zero-span at the end of the input
 *   STREAM_END     zero-span at the end of the input
 *
 *   '['  -> SEQUENCE_START, ']' -> SEQUENCE_END
 *   '{'  -> MAPPING_START,  '}' -> MAPPING_END
 *           collection starts carry flow = 1 (the engine's own
 *           convention: the END events carry flow = 0); a start's
 *           span is its indicator (col .. col + 1), an end's is its
 *           closer.
 *   a string -> SCALAR, style YEPTRIS_STYLE_DOUBLE_QUOTED, implicit 0,
 *           value = the DECODED content (escapes resolved, UTF-8)
 *   a number / true / false / null -> SCALAR, style YEPTRIS_STYLE_PLAIN,
 *           implicit 1, value = the token's exact input text
 *   an object member's key IS a SCALAR event (the string), followed
 *           by its value's events — the YAML model: keys are
 *           distinguished by context (after MAPPING_START, and after
 *           each value, the next scalar is a key; a consumer tracks
 *           the mapping depth). A distinct KEY kind is deliberately
 *           NOT introduced: the streams stay the same shape the
 *           events.h consumers already know.
 *   anchor / tag are always NULL / 0; explicit_marker is always 0.
 *
 * line/col are 1-based; end_line/end_col sit one past the token's
 * last byte (libyaml's end_mark convention, the events.h rule).
 *
 * Verdicts (the route law): yeptris_json_pull_new runs the SAME
 * validation sequence as yeptris_parse_json — the grammar walk
 * (yep_json_document), then the UTF-8 validator when the encoding
 * gate trips — plus the engine's simple-key budget (a member key
 * whose token spans more than 1024 characters rejects, exactly as
 * yeptris_parse_json does through the YAML engine). An input is
 * accepted or rejected with the same YeptrisStatus as
 * yeptris_parse_json's; a rejection yields NO events (next answers
 * NULL at once) and its position rides yeptris_json_pull_status as
 * 1-based line/column (0, 0 = the failure carries no position, i.e.
 * ERROR_ARG / ERROR_MEMORY). The reason text rides yeptris_last_error
 * like the parse entry's. Known route wobble, NOT reproduced: on a
 * clean-ASCII document nested exactly 256 containers deep
 * yeptris_parse_json's tape route accepts where the strict grammar
 * (and this face) rejects — the grammar's cap is the contract here.
 *
 * Memory:
 *  - the puller BORROWS buf (zero-copy): the caller keeps the bytes
 *    alive and unmodified until yeptris_json_pull_free;
 *  - a plain token's value, and a string without escapes, points
 *    INTO buf; a string with escapes is decoded into the puller's own
 *    scratch arena;
 *  - the returned event and every pointer in it are valid until the
 *    NEXT pull call (yeptris_json_pull_next / _next_batch) or free —
 *    the events.h validity window; next_batch's events share one
 *    scratch reset, so the whole batch stays readable until the next
 *    call;
 *  - yeptris_json_pull_free releases the puller and its scratch (one
 *    call; NULL is accepted).
 */
#ifndef YEPTRIS_JSON_EVENTS_H
#define YEPTRIS_JSON_EVENTS_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>  /* YeptrisStatus */
#include <yeptris/events.h> /* YeptrisEvent, YeptrisEventType */
#include <yeptris/json.h>   /* YeptrisJsonParseOptions (#2032) */
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Creates a puller over one strict-JSON document. Validates the whole
 * input up front (see the header). Memory: returns a puller the caller
 * frees with yeptris_json_pull_free, or NULL when buf is NULL with a
 * nonzero len, or on allocation failure (ERROR_MEMORY rides the
 * last-error channel). A grammar/encoding rejection still returns a
 * puller — read yeptris_json_pull_status for the verdict. */
YEPTRIS_API YeptrisJsonPullParser yeptris_json_pull_new(const char* buf, size_t len);

/* Same as yeptris_json_pull_new with strict-JSON options (json.h); the
 * input verdict must match yeptris_parse_json_ex with the same opts (the
 * route law): the same status, the same structured detail via
 * yeptris_json_last_error (duplicate-key spans and path included), and a
 * rejection yields no events. Defaults (NULL/zeroed opts): duplicate keys
 * rejected, non-finite literals rejected, BOM rejected.
 *
 * Options beyond the verdict: YEPTRIS_JSON_F_ALLOW_NONFINITE accepts
 * NaN/Infinity/-Infinity/+Infinity at value positions and emits them as
 * SCALAR events (plain, implicit, value = the literal word as in the
 * input); YEPTRIS_JSON_F_ALLOW_DUPLICATE_KEYS keeps duplicate pairs in
 * event order; YEPTRIS_JSON_F_RAW_TOKENS is accepted (raw spans are always
 * available through yeptris_json_pull_raw). BOM policy: REJECT fails with
 * detail code YEPTRIS_JSON_ERR_BOM (offset 0); SKIP_UTF8 skips one leading
 * UTF-8 BOM; TRANSCODE sniffs/transcodes UTF-16/32 into a puller-owned
 * UTF-8 buffer (events' value pointers and yeptris_json_pull_raw offsets
 * then index THAT buffer; freed by yeptris_json_pull_free). With a BOM
 * skipped/stripped, offsets index the parsed buffer (the caller's buf + 3
 * for a skipped UTF-8 BOM). max_bytes / max_depth behave as in
 * yeptris_parse_json_ex (ERROR_LIMIT / ERROR_DEPTH verdicts on the puller).
 * Invalid options (unknown flags, reserved != 0, out-of-range bom_policy):
 * returns NULL with YEPTRIS_ERROR_ARG on the last-error channel.
 *
 * Memory: a BOM-less UTF-8 puller borrows buf exactly like
 * yeptris_json_pull_new; under BOM TRANSCODE the puller owns the UTF-8
 * copy until yeptris_json_pull_free. */
YEPTRIS_API YeptrisJsonPullParser yeptris_json_pull_new_ex(const char* buf, size_t len,
                                                           const YeptrisJsonParseOptions* opts);

/* Raw source token span of the event most recently returned by
 * yeptris_json_pull_next / _next_batch: for a SCALAR event, the exact
 * token bytes in the input (strings include quotes and escapes; numbers /
 * literals / non-finite words their lexeme). Returns 1 and sets off/len
 * when available, 0 otherwise (non-scalar events, rejected input, or no
 * event yet). For a puller created with BOM TRANSCODE the offsets index
 * the puller-owned transcoded UTF-8 buffer (valid until
 * yeptris_json_pull_free); otherwise they index the parsed input buffer
 * (the caller's buf, + 3 when a UTF-8 BOM was skipped). off/len may be
 * NULL individually. */
YEPTRIS_API int yeptris_json_pull_raw(const YeptrisJsonPullParser pull, size_t* off, size_t* len);

/* The next event (owned by the puller, valid until the next call), or
 * NULL once the stream is exhausted or when the input was rejected —
 * distinguish with yeptris_json_pull_status. */
YEPTRIS_API const YeptrisEvent* yeptris_json_pull_next(YeptrisJsonPullParser pull);

/* Bulk cursor (the FFI shape): up to max events per call, every
 * string valid until the next pull call. Returns the count written. */
YEPTRIS_API size_t yeptris_json_pull_next_batch(YeptrisJsonPullParser pull, YeptrisEvent* out,
                                                size_t max);

/* The input's verdict: YEPTRIS_OK, or the parse/encoding failure with
 * its 1-based line/column (line/col may be NULL). The verdict is fixed
 * at creation — the event walk never changes it, except that an
 * allocation failure while decoding an escaped string turns it to
 * YEPTRIS_ERROR_MEMORY (line/col 0). */
YEPTRIS_API YeptrisStatus yeptris_json_pull_status(const YeptrisJsonPullParser pull, uint32_t* line,
                                                   uint32_t* col);

YEPTRIS_API void yeptris_json_pull_free(YeptrisJsonPullParser pull);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_JSON_EVENTS_H */
