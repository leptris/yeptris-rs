/* emit.h — serialization (TODO.impl/13).
 *
 * One writer engine serves DOM walks and (with 13C) event streams;
 * sizing runs the SAME engine dry, so the size query and the write
 * agree by construction — zero reallocations after the reserve.
 *
 * Roundtrip fidelity: re-serializing a parsed document re-emits its
 * recorded scalar styles (a plain stays plain where safe, quoted stays
 * quoted, block scalars stay block). Byte stability:
 * serialize(parse(serialize(x))) == serialize(x) — gated by the
 * corpus roundtrip test.
 */
#ifndef YEPTRIS_EMIT_H
#define YEPTRIS_EMIT_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/api.h>
#include <yeptris/types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Output byte encoding (#1951 — libyaml's yaml_emitter_set_encoding
 * parity). The emitter writes UTF-8 by default; UTF-16LE/UTF-16BE
 * transcode the output at the flush and OPEN the stream with its BOM
 * (LE FF FE, BE FE FF), exactly libyaml's rule
 * (yaml_emitter_emit_stream_start: a non-UTF-8 stream writes
 * yaml_emitter_write_bom before its first document). UTF-8 emits no
 * BOM. The returned byte counts are bytes in the requested encoding. */
typedef enum {
    YEPTRIS_EMIT_ENCODING_UTF8 = 0,    /* the default: no BOM, no transcode */
    YEPTRIS_EMIT_ENCODING_UTF16LE = 1, /* BOM FF FE, little-endian units */
    YEPTRIS_EMIT_ENCODING_UTF16BE = 2, /* BOM FE FF, big-endian units */
} YeptrisEmitEncoding;

/* Emission options (13B). Versioned by size: initialize with
 * {sizeof(yeptris_emit_options)} so future fields stay optional.
 *
 * Deliberately omitted: a flowLevel knob (libyaml's best_width +
 * default_flow_style interplay). The engine's style chooser is
 * recorded-style driven — flow is whatever the document recorded
 * (plus the fixed canonical/JSON forms) — so there is no "switch to
 * flow past level N" decision to expose; revisit only if a binding
 * face actually needs PyYAML's default_flow_style mapping. */
typedef struct yeptris_emit_options {
    uint32_t size;            /* sizeof(yeptris_emit_options) */
    int canonical;            /* fixed form: flow collections, quoted strings,
                               * typed words, shortest floats; a parse of the
                               * output re-serializes byte-identically */
    int best_width;           /* (#1257) the fold/wrap column, clamped the
                               * way libyaml's emitter init does:
                               * `best_width < 0` NEVER wraps (Psych's
                               * `line_width: -1` unwrap); `0 <= width <=
                               * best_indent*2` snaps to 80; 0 or absent =
                               * the library default 80. Drives the flow
                               * wrap (13B) and — with folding on (the
                               * default, #1257) — the block scalar fold
                               * column (#903). Only read when the
                               * caller's struct is large enough. */
    int explicit_doc_start;   /* nonzero: every document carries the
                               * leading --- marker (Psych/libyaml's
                               * implicit=false parity). Default 0: a
                               * single document is emitted bare. Only
                               * read when the caller's struct is large
                               * enough (size-versioned). */
    int best_indent;          /* (#903) block indentation per level: the
                               * content column of a nested block mapping
                               * and the "- " item level. Out of range
                               * (< 2 or > 9, libyaml's clamp) or 0 = the
                               * library default 2. Only read when the
                               * caller's struct is large enough. */
    int block_fold;           /* (#903, the #1257 default flip) nonzero:
                               * plain and single-quoted scalars in block
                               * context fold at best_width the way
                               * libyaml/Psych/PyYAML do — at an interior
                               * single space past the width the break
                               * replaces the space and the continuation
                               * re-indents to parent_col + best_indent.
                               * DEFAULT ON (a fold default matches
                               * Psych's stored-file bytes; an explicit 0
                               * unwraps, as does best_width < 0). Keys
                               * and flow members never fold;
                               * canonical/JSON keep their fixed forms.
                               * Only read when the caller's struct is
                               * large enough. */
    int prefer_single_quotes; /* (#203) nonzero: a scalar the default
                               * routing double-quotes — recorded
                               * double-quoted, or style-any — takes the
                               * single-quoted form instead where
                               * libyaml's single_quoted_allowed law
                               * permits it (the simple scalar "a: b"
                               * emits 'a: b'): Psych.dump's quoting
                               * style for simple scalars. A scalar
                               * already recorded plain/single/block
                               * keeps its recorded style; canonical and
                               * JSON keep their fixed forms. Only read
                               * when the caller's struct is large
                               * enough. */
    int encoding;             /* (#1951) output byte encoding: a
                               * YeptrisEmitEncoding value (UTF-8 default,
                               * UTF-16LE, UTF-16BE). A UTF-16 document is
                               * transcoded at the flush and opens with its
                               * BOM; a value outside the enum rides the
                               * default UTF-8. Only read when the caller's
                               * struct is large enough (size-versioned). */
    int preserve_comments;    /* (#1948) nonzero: re-emit the comment spans
                               * the parse recorded (#1948 CST-lite) at
                               * their recorded place and indentation — an
                               * own-line comment before its node, a
                               * trailing comment at the end of its node's
                               * line, document comments at the top/bottom.
                               * DEFAULT 0: the emitted bytes are exactly
                               * today's (comments are not emitted; the
                               * comment table is never read). Only read
                               * when the caller's struct is large enough
                               * (size-versioned). */
    int explicit_doc_end;     /* (#2032) nonzero: every document of a
                               * serialized set is closed with an explicit
                               * '...' end-marker line (libyaml's
                               * implicit=false document-end parity). The
                               * bytes: the document's trailing newline,
                               * then "...\n" on its own line — a single
                               * document emits content + "...\n", a
                               * multi-document set emits "---" / document
                               * / "..." per document. DEFAULT 0: today's
                               * bytes. Honored by the YAML emitters
                               * (serialize / _ex / _into_ex / _stream /
                               * _into_trusted) and the ydoc writer;
                               * ignored by the JSON serializers. Only
                               * read when the caller's struct is large
                               * enough (size-versioned). */
    int yaml_version;         /* 0 = no directive; 11 or 12 = open every
                               * YAML document with the "%YAML 1.1" /
                               * "%YAML 1.2" directive line followed by
                               * its explicit "---" marker (Psych's
                               * `header: true` writes "%YAML 1.1").
                               * Any other value = no directive. The
                               * directive forces the explicit document
                               * start even when explicit_doc_start is 0.
                               * Ignored by the JSON serializers. Only
                               * read when the caller's struct is large
                               * enough (size-versioned). */
    int psych_yaml;           /* nonzero: Psych YAMLTree scalar-style
                               * selection parity for string scalars —
                               * the visit_String laws decide the style
                               * (multiline -> literal block; '<<' ->
                               * tagged single-quoted; y/Y/n/N -> double;
                               * folded block when a line width is given
                               * and the string is longer; leading
                               * non-word -> double; YAML 1.1 scalar
                               * token (bool/int/float/octal-ish) ->
                               * single; else plain) and libyaml's
                               * analyze/select degradation decides the
                               * final form (plain -> single -> double,
                               * block styles illegal in keys/flow or on
                               * blocked content -> double). A null
                               * scalar renders as Psych's empty scalar
                               * (nothing after "a:" / "-"). With
                               * canonical nonzero the Psych/libyaml
                               * canonical document is emitted (verbose
                               * flow collections with "? key" / ": value"
                               * lines and trailing commas, DQ strings
                               * folded at best_width, typed scalars as
                               * ! "7" / ! "true", null as !!null "",
                               * inline empty [] / {}). Non-string scalars
                               * keep the default routing.
                               * DEFAULT 0: today's bytes. Only read when
                               * the caller's struct is large enough
                               * (size-versioned). */
    int psych_line_width;     /* the implicit line_width of the Psych
                               * mode above: 0 or greater = an explicit
                               * width (a string longer than this takes
                               * folded block style, degraded as the
                               * context requires); -1 = unlimited (no
                               * folded selection); any value below -1
                               * = line_width was not given (no folded
                               * selection; the fold column still comes
                               * from best_width). Ignored unless
                               * psych_yaml is set. Only read when the
                               * caller's struct is large enough
                               * (size-versioned). */
} yeptris_emit_options;

/* Options-aware entries; opts == NULL selects the fidelity mode
 * (recorded styles re-emitted). Same contracts as below. */
YEPTRIS_API size_t yeptris_serialize_into_ex(YeptrisDocument doc, const yeptris_emit_options* opts,
                                             char* buf, size_t cap);
YEPTRIS_API char* yeptris_serialize_ex(YeptrisDocument doc, const yeptris_emit_options* opts,
                                       size_t* len);

/* Serializes the document set. buf == NULL: returns the exact byte
 * count needed and writes nothing. Otherwise writes at most cap bytes
 * (NUL-terminated when cap allows) and returns the count written;
 * when cap is too small nothing is written and the needed size is
 * returned. Returns 0 on a NULL document. */
YEPTRIS_API size_t yeptris_serialize_into(YeptrisDocument doc, char* buf, size_t cap);

/* Trusted-cap emission (#352): ONE write pass into the caller's
 * fixed buffer — no sizing pass, no per-call allocation. Returns the
 * byte count written when ret < cap (the document is complete and
 * NUL-terminated at buf[ret]); when ret >= cap the output did not
 * fit — buf holds a partial document and ret is the exact total the
 * document needs (re-call with cap >= ret + 1; the retry writes
 * identical bytes). opts == NULL selects the fidelity mode. Returns 0
 * on a NULL document or buffer (use yeptris_serialize_into for the
 * measure-only form). */
YEPTRIS_API size_t yeptris_serialize_into_trusted(YeptrisDocument doc,
                                                  const yeptris_emit_options* opts, char* buf,
                                                  size_t cap);

/* Streaming emission (13C): bytes are delivered in chunks to sink as
 * the walk proceeds — memory bounded by the largest scalar, never the
 * document. Returns the total byte count, or 0 on a NULL argument or
 * when the sink aborts (nonzero return aborts the walk). */
typedef int (*yeptris_emit_sink)(void* ctx, const char* bytes, size_t len);
YEPTRIS_API size_t yeptris_serialize_stream(YeptrisDocument doc, const yeptris_emit_options* opts,
                                            yeptris_emit_sink sink, void* ctx);

/* Convenience: serializes into a malloc'd buffer (caller frees).
 * Returns NULL on allocation failure or a NULL document; *len (may be
 * NULL) receives the byte count. The buffer is NUL-terminated. */
YEPTRIS_API char* yeptris_serialize(YeptrisDocument doc, size_t* len);

/* Frees a buffer the library returned (the serialize* family's
 * "caller frees" contract). The buffer was allocated by THIS
 * library's allocator — freeing it with the host's free is
 * wrong-CRT on Windows (the #318 mingw lesson). NULL is a no-op. */
YEPTRIS_API void yeptris_free(void* p);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_EMIT_H */
