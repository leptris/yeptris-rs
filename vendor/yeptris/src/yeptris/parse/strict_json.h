/* strict_json.h — the strict-JSON options face's shared core (#2032).
 *
 * One home for: the normalized options, the thread-local structured
 * error detail channel (yeptris_json_last_error), the path/duplicate
 * tracking, and the single-walk validator/builder that BOTH
 * yeptris_parse_json_ex's general path and yeptris_json_pull_new_ex's
 * verdict ride — so the parse face and the pull face cannot diverge.
 * The grammar itself is scan/json.c's (the one truth).
 */
#ifndef YEP_STRICT_JSON_H
#define YEP_STRICT_JSON_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/error.h>
#include <yeptris/json.h>

#include "dom/dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The strict grammar's container-nesting cap: 255 nested containers
 * (yep_json_document's JX_MAX_DEPTH minus its virtual root frame).
 * yeptris_parse_json_ex's default max_depth; explicit values clamp here. */
#define YEP_JSON_MAX_DEPTH 255

/* Normalized parse options (zeroed = defaults). */
typedef struct yep_sjson_opts {
    uint32_t flags;      /* YEPTRIS_JSON_F_* */
    int max_depth;       /* effective cap: 1..YEP_JSON_MAX_DEPTH */
    size_t max_bytes;    /* effective byte limit: caller value or YEP_JSON_LEN_MAX */
    uint32_t bom_policy; /* YeptrisJsonBomPolicy */
} yep_sjson_opts;

/* Reads the caller's size-versioned options, every field behind its own
 * offsetof + sizeof gate. Returns YEPTRIS_OK, or YEPTRIS_ERROR_ARG for
 * unknown flag bits, a non-zero reserved field, an out-of-range
 * bom_policy or a negative max_depth. */
YeptrisStatus yep_sjson_opts_read(const YeptrisJsonParseOptions* src, yep_sjson_opts* out);

/* ---- the thread-local structured error detail channel ---- */
void yep_sjson_err_clear(void);
void yep_sjson_err_set(const YeptrisJsonError* e);
/* Records a bare detail (code + offset; line/col derived from base when
 * non-NULL; path ""). Used by the legacy parse_json face and the BOM /
 * limit / transcode failures. */
void yep_sjson_err_simple(YeptrisJsonErrorCode code, const char* base, size_t off);

/* Sets the thread-local error message (message + line/col + offset) from a
 * detail WITHOUT recording it in the strict-JSON detail channel; returns
 * the matching YeptrisStatus. The JSON Lines reader calls this with its
 * reader-translated (absolute) detail so yeptris_last_error carries the
 * reader's coordinates while yeptris_json_last_error keeps the
 * record-relative source. */
YeptrisStatus yep_sjson_tls_error(const YeptrisJsonError* e);

/* 1-based line/column of byte off in base[0..off) (CRLF one break, lone
 * CR / LF breaks; byte columns — the pull face's own law). */
void yep_sjson_pos_of(const char* base, size_t off, uint32_t* line, uint32_t* col);

/* Runs one strict-JSON document over base[start..len):
 *  - grammar (scan/json.c's shared walker: tabs are RFC 8259 whitespace,
 *    non-finite words per the flag),
 *  - duplicate keys (decoded equality; structured detail with both raw
 *    spans and the containing object's JSON Pointer),
 *  - depth (max_depth),
 *  - then UTF-8 well-formedness (when gated) and the 1024-char simple-key
 *    budget (the legacy JSON faces' verdict order: grammar > encoding >
 *    key budget),
 * and, when dom != NULL, builds the eager DOM tree in the same walk
 * (styles/tags/values matching the legacy strict-JSON DOM; raw-token
 * spans recorded when YEPTRIS_JSON_F_RAW_TOKENS is set).
 * Clears the detail channel at entry; on failure records the detail and
 * the tls error message and returns the status. */
YeptrisStatus yep_sjson_run(const char* base, size_t len, size_t start, int gated,
                            const yep_sjson_opts* o, yep_dom* dom);

#ifdef __cplusplus
}
#endif

#endif /* YEP_STRICT_JSON_H */
