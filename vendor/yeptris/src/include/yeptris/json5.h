/* json5.h — the JSON5 1.0 parse face (#2000).
 *
 * JSON5 1.0 (https://spec.json5.org/, "The JSON5 Data Interchange
 * Format" 1.0.0 — the ES5.1-style JSON superset) parses into the same
 * DOM yeptris_parse_json builds, so every query, emit, and binding API
 * applies unchanged. Parse only: the emit faces are the existing JSON
 * and YAML writers.
 *
 * Accepted grammar (JSON5 1.0.0; the productions it delegates to the
 * ECMAScript 5.1 lexical grammar, ECMA-262 5.1 §7.2/§7.6/§7.8):
 * - comments: `//` line comments (to LF, CR, LS U+2028 or PS U+2029) and
 *   non-nesting block comments (slash-star through star-slash); comments may appear before and
 *   after any token (between tokens, never inside a number or identifier)
 * - trailing commas: one comma may follow the last member of an object
 *   or the last element of an array; `{,}`, `[,]` and `[1,,]` stay errors
 * - strings: single- or double-quoted; the ES5.1 escapes
 *   \' \" \\ \b \f \n \r \t \v, \0 (not before a decimal digit; \1-\9
 *   reject), \xHH, \uXXXX (a UTF-16 surrogate pair combines into its
 *   scalar; lone surrogates reject), the NonEscapeCharacter rule (a
 *   backslash before an ordinary character yields that character), and
 *   line continuations (\ + LF, CR, CRLF, U+2028 or U+2029). A raw
 *   LF/CR in a string rejects; raw U+2028/U+2029 are allowed as content
 *   (JSON5 §5.2). Raw control characters other than LF/CR are content
 *   (SourceCharacter per ES5.1 §6) and are escaped by the JSON writer
 * - member names: a string or an ECMAScript 5.1 IdentifierName —
 *   IdentifierStart is `$`, `_`, or a UnicodeLetter (Lu Ll Lt Lm Lo
 *   Nl); IdentifierPart adds Nd, Mn, Mc, Pc, U+200C (ZWNJ) and U+200D
 *   (ZWJ); `\uXXXX` escapes decode to a character that must itself be
 *   legal in its position. Reserved words are IdentifierNames and are
 *   accepted as keys (`{while: true}`); a bare identifier in VALUE
 *   position is only the literal true/false/null/Infinity/NaN
 * - numbers: an optional `+`/`-` sign on a decimal literal (leading
 *   and trailing decimal point, optional exponent), a hex literal
 *   (`0x`/`0X` + hex digits), or `Infinity`/`NaN`. Leading zeros
 *   (`01`, `08`) reject; the character following a number must not be
 *   an IdentifierStart or DecimalDigit (`1x`, `1e2.3` reject)
 * - whitespace: TAB, LF, VT, FF, CR, SPACE, NBSP, LS, PS, BOM (U+FEFF)
 *   and any Unicode Zs code point anywhere a token may start (JSON5
 *   Table 3). The category tables are the regex kernel's generated
 *   Unicode 13.0.0 set (ES5.1 §7.2/§7.6 permit later Unicode editions)
 *
 * Extension beyond JSON5 1.0.0 (allowed by §10, "a JSON5 parser may
 * accept non-JSON5 forms or extensions"): the ECMAScript 2015 braced
 * code-point escape \u{H...} is accepted in strings and member names
 * (one or more hex digits, value <= U+10FFFF, surrogates reject).
 * ES5.1 defines \uXXXX only.
 *
 * Representation ledger (pinned by test/unit/test_json5.cpp):
 * - mapping keys are tag-STR scalars in the double-quoted style carrying
 *   the decoded member name (identifier escapes resolved), tag_id 0 —
 *   the parse faces' key convention
 * - string values decode to tag-STR scalars in the source's quote style
 *   (YEPTRIS_STYLE_DOUBLE_QUOTED or YEPTRIS_STYLE_SINGLE_QUOTED); an
 *   unescaped string borrows the input buffer (the yeptris_parse_json
 *   zero-copy contract)
 * - booleans are BOOL scalars ("true"/"false"), null is the NULL scalar
 *   ("null") — plain style, implicit, borrowed from the input
 * - numbers are normalized to a JSON-compatible decimal spelling and
 *   typed through the YAML 1.2 core resolver (the JSON builder's typing
 *   SSOT): a leading `+` drops, a leading decimal point gains its 0
 *   (`.5` -> `0.5`), a trailing decimal point gains its 0 (`5.` -> `5.0`,
 *   `5.e2` -> `5.0e2`), hex converts to exact decimal integer text
 *   (`0xdecaf` -> `912559`, `-0xC0FFEE` -> `-12648430`; arbitrary
 *   length, so text past int64 stays exact like a JSON big integer).
 *   Decimal integers are INT, decimal literals with a point or exponent
 *   are FLOAT
 * - non-finite numbers (the JSON face's spelling rule — JSON has no
 *   Infinity/NaN token): `Infinity` and `+Infinity` are the FLOAT scalar
 *   `.inf`, `-Infinity` is `-.inf`, and `NaN`/`+NaN`/`-NaN` are `.nan`
 *   (NaN's sign is not represented). YAML emit spells these as the YAML
 *   core words (.inf/-.inf/.nan); JSON emit quotes the word as a JSON
 *   string (".inf"/"-.inf"/".nan") — the JSON writer's rule for
 *   non-finite float words — and yeptris_node_float reads the values
 *   back as ±infinity/NaN
 * - containers are mappings/sequences with flow=1, tag_id 0, style 0,
 *   implicit 0 — the yeptris_parse_json shapes
 *
 * Input must be valid UTF-8 (YEPTRIS_ERROR_ENCODING otherwise). For a
 * strict-JSON input the tree is node-for-node the yeptris_parse_json
 * tree (same kinds, styles, tags, value bytes and string facts) and
 * serializes to the same bytes.
 *
 * Memory: buf must remain valid for the lifetime of the returned
 * document (unescaped string content and unnormalized number/literal
 * tokens are borrowed zero-copy views, exactly like yeptris_parse_json).
 * The caller owns the document; yeptris_document_free releases
 * everything in one call.
 *
 * On failure returns NULL; *status (may be NULL) receives the code
 * (YEPTRIS_ERROR_PARSE malformed input, YEPTRIS_ERROR_ENCODING,
 * YEPTRIS_ERROR_DEPTH nesting, YEPTRIS_ERROR_MEMORY, YEPTRIS_ERROR_ARG)
 * and yeptris_last_error() carries the message with a 1-based line:col;
 * a scalar token's diagnostic points at the token's first byte. */
#ifndef YEPTRIS_JSON5_H
#define YEPTRIS_JSON5_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/error.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Parse options, versioned by size: initialize with
 * {sizeof(yeptris_json5_options)}. Every field after `size` is read only
 * when the caller's struct is large enough (its own offsetof + sizeof
 * gate); a shorter struct keeps the defaults. NULL selects the defaults. */
typedef struct yeptris_json5_options {
    uint32_t size; /* sizeof(yeptris_json5_options) */
    int max_depth; /* container nesting cap; 0 = the library default (the
                    * DOM's YEP_DOM_MAX_DEPTH, 1000). Clamped to the DOM's
                    * limit; a container opened at depth == max_depth fails
                    * with YEPTRIS_ERROR_DEPTH. Only read when the caller's
                    * struct is large enough. */
} yeptris_json5_options;

/* Parses one JSON5 1.0 document into a DOM document (the
 * yeptris_parse_json shapes). Same contract as yeptris_parse_json. */
YEPTRIS_API YeptrisDocument yeptris_json5_parse(const char* buf, size_t len, YeptrisStatus* status);

/* The options-carrying twin: NULL opts = the defaults above. */
YEPTRIS_API YeptrisDocument yeptris_json5_parse_ex(const char* buf, size_t len,
                                                   const yeptris_json5_options* opts,
                                                   YeptrisStatus* status);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_JSON5_H */
