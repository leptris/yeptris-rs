/* toml.h — the TOML 1.0.0 surface (#1950 parse, #1997 emit).
 *
 * TOML is the config-format third beside YAML and JSON: parse builds
 * the same DOM yeptris_parse_json builds, so every query, emit, and
 * binding API applies unchanged. The emit face writes a DOM back out
 * as TOML 1.0.0 text. The surface compiles only when the library was
 * built with YEPTRIS_WITH_TOML (the default).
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

/* Emits the document's FIRST root as TOML 1.0.0 text (#1997). The root
 * must be a mapping (a TOML document is a table); anything else is
 * YEPTRIS_ERROR_UNSUPPORTED. The buffer is malloc'd and NUL-terminated
 * (caller frees with free()); *out_len (may be NULL) receives the byte
 * count. On failure *out is NULL, *out_len is 0, the status is returned
 * and yeptris_last_error() carries the message. An empty root emits the
 * empty document (zero bytes).
 *
 * Emit ledger (pinned by test/unit/test_toml_emit.cpp and the
 * toml-suite round-trip gate):
 * - layout: each table body writes its scalar and plain-array entries
 *   as `key = value` lines in DOM insertion order, then `[table]`
 *   headers for nested mappings and `[[array-of-tables]]` headers for
 *   non-empty sequences whose elements are all mappings, in DOM
 *   insertion order. Mappings inside arrays or inline tables are inline
 *   tables `{ a = 1 }`; arrays are single-line `[1, 2]` (trailing comma
 *   never). Header blocks are separated by a blank line; every
 *   key/value line ends with '\n'. TOML cannot return to a parent
 *   table after a child header, so a table's subheaders always follow
 *   its own key/value entries.
 * - keys: bare `[A-Za-z0-9_-]+`, otherwise a basic quoted string with
 *   the escapes below; header paths join segments with '.'; a mapping
 *   key is written from its scalar's text. A non-scalar key, or a
 *   duplicate key inside one table, is YEPTRIS_ERROR_UNSUPPORTED.
 * - strings: the text must be valid UTF-8 (UNSUPPORTED otherwise).
 *   Single-line basic `"..."` by default; a literal `'...'` when the
 *   text holds a backslash and no single quote or control character
 *   (so no escaping is needed); text holding a newline is a multiline
 *   basic string `"""\n..."""` (or a multiline literal `'''\n...'''`
 *   under the same backslash rule). Escapes: \b \t \n \f \r \" \\ and
 *   \uXXXX for the remaining C0 controls and DEL.
 * - integers: the DOM text verbatim when it is a valid TOML integer
 *   literal (decimal, 0x, 0o, 0b — a YAML-origin hex text stays hex);
 *   otherwise the decoded value re-spelled in decimal (through the
 *   document's resolver family's forms). A value outside the 64-bit
 *   signed range is YEPTRIS_ERROR_UNSUPPORTED. The parse face
 *   normalizes to canonical decimal, so TOML round-trips are
 *   byte-stable.
 * - floats: the non-finite renderings ("Infinity"/"-Infinity"/"NaN"
 *   from the parse face, YAML's ".inf"/"-.inf"/".nan") spell `inf` /
 *   `-inf` / `nan`; a valid TOML float literal is written verbatim
 *   (the parse face's shortest text round-trips byte-stably); anything
 *   else decodes and re-spells through the shortest round-trip printer.
 * - booleans: `true` / `false` through the resolver's bool word table;
 *   a BOOL-tagged text outside that table is written as a string.
 * - date-times: a tag text `toml:offset-datetime` / `toml:local-datetime`
 *   / `toml:local-date` / `toml:local-time` is validated against that
 *   kind's TOML grammar and written verbatim (a malformed value or an
 *   unknown `toml:` tag is UNSUPPORTED). A foreign timestamp tag (YAML)
 *   whose text matches one of the four TOML date/time grammars is
 *   written bare; any other foreign timestamp text is written as a
 *   string (TOML has no timestamp form that carries it).
 * - `null` scalars, aliases, invalid-UTF-8 strings and any value with no
 *   TOML representation fail with YEPTRIS_ERROR_UNSUPPORTED; nesting
 *   past the DOM depth guard is YEPTRIS_ERROR_DEPTH; a NULL document or
 *   out pointer is YEPTRIS_ERROR_ARG. Nodes still carrying their lazy
 *   tape are materialized first. */
YEPTRIS_API YeptrisStatus yeptris_toml_emit(YeptrisDocument doc, char** out, size_t* out_len);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_TOML_H */
