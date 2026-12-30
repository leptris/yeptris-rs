/* toml.h — the TOML 1.0.0 parse face (#1950).
 *
 * TOML is the config-format third beside YAML and JSON: parse builds
 * the same DOM yeptris_parse_json builds, so every query, emit, and
 * binding API applies unchanged. Parse only — TOML emit is lossy by
 * design and stays unshipped. The surface compiles only when the
 * library was built with YEPTRIS_WITH_TOML (the default).
 *
 * Representation ledger (pinned by test/unit/test_toml.cpp):
 * - strings decode to tag-STR scalars (basic and multiline basic:
 *   YEPTRIS_STYLE_DOUBLE_QUOTED; literal and multiline literal:
 *   YEPTRIS_STYLE_SINGLE_QUOTED); escapes are processed, CRLF newlines in
 *   multiline strings normalize to LF, the first newline after an
 *   opening fence is trimmed; mapping keys are tag-STR scalars in the
 *   double-quoted style
 * - integers are INT scalars normalized to canonical decimal text
 *   (underscores stripped, hex/octal/binary converted, -0/+0 -> "0",
 *   64-bit signed range enforced); floats are FLOAT scalars normalized
 *   to the shortest round-trip text ("Infinity"/"-Infinity"/"NaN" for
 *   the special values; binary64 overflow and underflow follow the
 *   number kernel's strtod answer — Infinity and 0.0); booleans are
 *   BOOL scalars
 * - the four TOML date/time kinds are tag-STR scalars carrying the
 *   source text verbatim, tag_id YEPTRIS_TAG_TIMESTAMP, and tag text
 *   "toml:offset-datetime" / "toml:local-datetime" /
 *   "toml:local-date" / "toml:local-time"
 * - tables are mappings, arrays are sequences, arrays of tables are
 *   sequences of mappings; the document root is a mapping. Containers
 *   carry tag_id 0 and an empty tag text, exactly like the JSON/YAML
 *   parse faces (the node kind carries the type). Inline tables are
 *   mappings that cannot be extended after their closing brace (TOML
 *   1.0.0's table/dotted-key redefinition rules are enforced: implicit
 *   super-tables may be defined once, dotted-key tables and
 *   header-defined tables cannot be reopened)
 * - the input must be valid UTF-8 (YEPTRIS_ERROR_ENCODING otherwise)
 *
 * opts is reserved and must be 0 (YEPTRIS_ERROR_ARG otherwise).
 *
 * On failure returns NULL; *status (may be NULL) receives the code
 * (YEPTRIS_ERROR_PARSE malformed TOML, YEPTRIS_ERROR_ENCODING,
 * YEPTRIS_ERROR_DEPTH nesting, YEPTRIS_ERROR_MEMORY) and
 * yeptris_last_error() carries the message with a 1-based line:col; a
 * scalar token's diagnostic points at the token's first byte.
 *
 * Memory: the caller owns the document; yeptris_document_free releases
 * everything in one call. */
#ifndef YEPTRIS_TOML_H
#define YEPTRIS_TOML_H

#include <stddef.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

YEPTRIS_API YeptrisDocument yeptris_toml_parse(const void* buf, size_t len, uint32_t opts,
                                               YeptrisStatus* status);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_TOML_H */
