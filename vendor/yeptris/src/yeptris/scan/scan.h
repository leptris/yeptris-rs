/* scan.h — structure facts from bytes (TODO.impl/06).
 *
 * MECE law: scan answers "where does this line's content start and where
 * do spans end" — never grammar decisions, never allocation. The engine
 * (07) owns grammar. Line facts are produced lazily, one line at a time;
 * no whole-document table (streaming-friendly).
 */
#ifndef YEP_SCAN_H
#define YEP_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h> /* memcpy: the bounded word loads below */

#include "common/chartype.h"  /* yep_ct_any, YEP_CT_* (the flags below) */
#include "common/simd_text.h" /* yep_stopset (the stop-class form) */
#ifdef __cplusplus
extern "C" {
#endif

typedef struct yep_line_info {
    uint32_t offset; /* byte offset of the line start */
    uint32_t end;    /* byte offset of the line break (exclusive content end) */
    uint32_t indent; /* column of the first non-space (== end - offset when blank);
                      * 32-bit: a 65536-space line wrapped to 0 and read as a
                      * dedent (the 2026-10-31 audit) */
    uint16_t flags;
    unsigned char first; /* first content byte ('\0' for blank lines) */
} yep_line_info;

enum {
    YEP_LF_BLANK = 1u << 0,     /* only spaces */
    YEP_LF_COMMENT = 1u << 1,   /* first content char is '#' */
    YEP_LF_DOC_START = 1u << 2, /* "---" (then EOL / space / comment) */
    YEP_LF_DOC_END = 1u << 3,   /* "..." (then EOL / space / comment) */
    YEP_LF_DIRECTIVE = 1u << 4, /* '%' at column 0 */
    YEP_LF_TAB = 1u << 5,       /* tab within the indentation (error) */
};

/* Facts for the line starting at pos. Handles \n, \r\n, lone \r breaks. */
yep_line_info yep_scan_line(const char* p, size_t len, size_t pos);

/* What terminated a plain-scalar span. */
typedef enum {
    YEP_TERM_EOF = 0,
    YEP_TERM_EOL,
    YEP_TERM_COMMENT,  /* " #" — span excludes the preceding space */
    YEP_TERM_COLON,    /* ':' followed by blank/EOL — span ends before ':' */
    YEP_TERM_FLOW,     /* flow indicator (flow context only) */
    YEP_TERM_BAD_COLON /* ':' in a position YAML forbids (error context) */
} yep_span_term;

typedef struct yep_span {
    uint32_t start;
    uint32_t end; /* trimmed span end (exclusive) */
    yep_span_term term;
} yep_span;

/* Line-shape classification (TODO.restructure/49): byte-class FACTS for
 * the engine's one-per-line dispatch decision — scan walks, the engine
 * decides. A shape is only produced for the dominant block line forms;
 * every other line classifies NONE and keeps the general paths. */
typedef enum {
    YEP_LSHAPE_NONE = 0, /* not classified: use the general chain */
    YEP_LSHAPE_DASH,     /* "- " entry at the content start */
    YEP_LSHAPE_KEY,      /* plain key + terminating ':' */
} yep_line_kind;

typedef enum {
    YEP_LVAL_NONE = 0,     /* value not classified (bail) */
    YEP_LVAL_EMPTY,        /* EOL or comment after the ':' / '-' */
    YEP_LVAL_PLAIN,        /* plain scalar (val_span + term) */
    YEP_LVAL_ALIAS,        /* '*name' at val_start */
    YEP_LVAL_ANCHOR_PLAIN, /* '&name' then a plain scalar */
    YEP_LVAL_FLOW,         /* '[' / '{' at val_start: the flow kernel owns it */
} yep_line_val;

typedef struct yep_line_shape {
    yep_line_kind kind;
    yep_line_val val;
    uint32_t dash;      /* '-' offset (DASH) */
    uint32_t key_start; /* trimmed plain key span (KEY) */
    uint32_t key_end;
    uint32_t colon;      /* the terminating ':' offset (KEY) */
    uint32_t val_start;  /* first value byte (all non-EMPTY vals) */
    uint32_t anchor_end; /* ANCHOR_PLAIN: end of the anchor name */
    yep_span val_span;   /* PLAIN / ANCHOR_PLAIN: the scalar span + term */
} yep_line_shape;

/* Classifies the content line described by li (its own line; flags must
 * be clear). Zero-initializes *out, then fills the facts. */
void yep_scan_shape(const char* p, size_t len, const yep_line_info* li, yep_line_shape* out);
void yep_scan_shape_f(const char* p, size_t len, const yep_line_info* li, const yep_line_facts* f,
                      yep_line_shape* out);
void yep_scan_line_f(const char* p, size_t len, size_t pos, const yep_line_facts* f,
                     yep_line_info* out);

/* ns-anchor-name byte: not blank/break/flow-indicator, not ',' or '#'.
 * Header-inline: the anchor/alias/props name scans ride it PER BYTE, so
 * the per-byte extern call leaves the hot path (strictly less work, the
 * ledger's 18A memcmp precedent); the classification truth stays
 * declared here, in scan/'s home. */
static inline int yep_scan_prop_char(unsigned char c) {
    return !yep_ct_any(c, YEP_CT_BLANK | YEP_CT_LBREAK | YEP_CT_FLOW_IND) && c != ',' && c != '#';
}

/* First offset at/after pos that cannot continue an anchor/alias name. */
size_t yep_scan_prop_end(const char* p, size_t len, size_t pos);

/* A YAML comment span (issue #1948: the CST-lite comment record). */
typedef struct yep_comment_span {
    uint32_t off;     /* byte offset of the '#' in the scanned buffer */
    uint32_t len;     /* bytes from '#' through the last non-blank of the line */
    uint32_t line;    /* 1-based line of the comment */
    uint32_t col;     /* 1-based byte column of the '#' */
    uint32_t indent;  /* leading blank count of the comment's line */
    uint8_t own_line; /* 1 = only blanks precede '#' on its line (else trailing) */
    uint8_t pad[3];
} yep_comment_span;

/* Finds the comment spans of a YAML buffer (bytes -> facts; the grammar's
 * '#' rule: a '#' starts a comment at line start or after a blank, outside
 * quoted scalars and block scalars). Writes at most cap spans into out in
 * source order and returns the total count (out == NULL or cap == 0
 * counts without writing). The scan is lexical: it tracks the quote state
 * of single/double-quoted scalars across lines and the indentation
 * extent of block scalars (| and >), so a '#' inside a scalar's content is
 * not a comment. */
size_t yep_scan_comments(const char* p, size_t len, yep_comment_span* out, size_t cap);

/* The dq-forced byte set (issue #352 lane 2): NEL, LS/PS, the BOM, the
 * noncharacters — (#1877) every code point OUTSIDE c-printable: the
 * C0 controls save TAB/LF/CR, DEL, and the C1 controls — and (#1881) the
 * content CR. The bytes whose only stable spelling is the double-quoted
 * escape. One home for the emitter's route check AND the DOM's parse-time
 * fact bit, so the two cannot drift; the printable half of the set is
 * encoding/'s own table (yep_ascii_printable — the same predicate the
 * input validator enforces), so the emitter can never write what the
 * parser rejects.
 *
 * CR is in the set because it is a line break (b-break ::= CR | LF | CRLF)
 * even though it is c-printable: a single-quoted scalar folds a raw CR to a
 * space and cannot carry one in a simple key, and a block scalar normalizes
 * its line breaks — so a content CR (a lone one, or the CR of a CRLF pair:
 * both fold) leaves the double-quoted \r escape as its only round-trip
 * spelling, whatever style was requested (LF is NOT in the set: the
 * single-quoted and block styles spell a line feed stably). */
int yep_scan_dq_forced(const char* p, uint32_t len);

/* The plain-safety truth table (issue #352 lane 3): 1 when the span
 * re-parses as a plain scalar in BLOCK context (value or key — the
 * key wrapper is the same predicate; the colon rule covers keys).
 * The bytes→facts home: the emitter's style chooser AND the DOM's
 * parse-time fact bit read this one walk, so the verdicts cannot
 * drift. Multibyte-aware (raw NEL/LS/PS reject; a leading U+FEFF
 * rejects; mid-token BOMs ride). A non-printable code point rejects
 * too (#1877) — a plain scalar cannot carry one, and neither can any
 * other style. */
int yep_scan_plain_safe(const char* p, uint32_t len);

/* Both emit facts in ONE pass (#1846): *plain_ok receives the
 * yep_scan_plain_safe verdict and the return is the yep_scan_dq_forced
 * complement (1 = no exotic byte). The plain-safety walk already loads
 * every byte and already breaks on the first high byte, so it reports
 * whether it observed an all-ASCII span — which is no-exotic by
 * construction (every forced SEQUENCE leads with a high byte). Only a
 * non-ASCII or head-rejected span pays the second scan — and, #1877, a
 * span the walk caught carrying a non-printable: those are ASCII bytes
 * (DEL, the C0 controls), so the walk's own reject is what keeps the
 * all-ASCII early return from hiding them. Same verdicts as the two
 * entries called in sequence, by construction.
 *
 * #1881: a content CR reaches the second scan too — it is the ASCII member
 * of the forced set that c-printable CLEARS, so the plain walk rejects the
 * span on its break rule and never takes the all-ASCII early return that
 * would hide the byte from the dq verdict. */
int yep_scan_scalar_facts(const char* p, uint32_t len, int* plain_ok);

/* The JSON-clean fact (#739): 1 when the span carries no byte that
 * emit_dq_json escapes — '"' (0x22), '\\' (0x5c), or C0 (0x00-0x1f).
 * DEL and every non-ASCII byte ride raw in JSON, so they stay clean.
 * One home for the JSON builder's parse-time fact bit AND any
 * emit-side re-check, so the verdicts cannot drift. */
int yep_scan_json_clean(const char* p, uint32_t len);

/* The same fact for a caller that knows its window (#1935): the flat-tape
 * JSON write probes every string it writes, and object documents are
 * short spans — a call per token was a third of that lane's samples. One
 * masked word answers a span up to 8 bytes, two words up to 16, with the
 * SAME three tests as the extern above (the truth lives in scan.c's
 * yep_scan_json_clean; this is its inlined shape, byte-identical by the
 * TapeJsonRoute parity suite). `end` bounds the loads: a word may be read
 * only while it sits inside [p, end) — a read past the span is legal
 * inside the document's own input window, never past it. A span longer
 * than 16 bytes, or a window shorter than a word, rides the extern (the
 * byte loop's own tail law). */
static inline int yep_scan_json_clean_bounded(const char* p, uint32_t len, const char* end) {
    if (len == 0) {
        return 1;
    }
    if ((size_t)(end - p) < 8u) {
        return yep_scan_json_clean(p, len); /* no word of room: the SSOT's loop */
    }
    uint64_t w;
    memcpy(&w, p, 8);
    uint64_t lanes = 0x8080808080808080ull;
    if (len < 8u) {
        lanes = (uint64_t)1 << (len * 8u); /* the high bit of each VALID lane */
        lanes = (lanes - 1u) & 0x8080808080808080ull;
    }
    uint64_t q = w ^ 0x2222222222222222ull;           /* '"' */
    uint64_t b = w ^ 0x5c5c5c5c5c5c5c5cull;           /* '\\' */
    uint64_t ctrl = (w - 0x2020202020202020ull) & ~w; /* a byte < 0x20 */
    uint64_t hit = ((q - 0x0101010101010101ull) & ~q) | ((b - 0x0101010101010101ull) & ~b) |
                   (ctrl & 0x8080808080808080ull);
    if (hit & lanes) {
        return 0;
    }
    if (len <= 8u) {
        return 1;
    }
    if ((size_t)(end - p) >= 16u) {
        memcpy(&w, p + 8, 8);
        uint64_t lanes2 = 0x8080808080808080ull;
        if (len < 16u) {
            lanes2 = (uint64_t)1 << ((len - 8u) * 8u);
            lanes2 = (lanes2 - 1u) & 0x8080808080808080ull;
        }
        q = w ^ 0x2222222222222222ull;
        b = w ^ 0x5c5c5c5c5c5c5c5cull;
        ctrl = (w - 0x2020202020202020ull) & ~w;
        hit = ((q - 0x0101010101010101ull) & ~q) | ((b - 0x0101010101010101ull) & ~b) |
              (ctrl & 0x8080808080808080ull);
        if (hit & lanes2) {
            return 0;
        }
        if (len <= 16u) {
            return 1;
        }
        return yep_scan_json_clean(p + 16, len - 16u);
    }
    return yep_scan_json_clean(p + 8, len - 8u);
}

/* The single-quoted FLAT fact (#1815 cut 4): 1 when the span carries no
 * content break ('\n', '\r'), no apostrophe and no space — a single-quoted
 * scalar over such content cannot fold or double, so the writer emits it
 * as one run between the quotes. The fold law fires only at an interior
 * space, so a space-free span is fold-inert whatever the width; a span
 * WITH a space declines and rides the byte loop (which decides per
 * space). */
int yep_scan_sq_flat(const char* p, uint32_t len);

/* A byte-presence fact for the writer's short-span probes (the block
 * member's fold space, the route's content break): SWAR words while the
 * span is short — the probes sit on values, and memchr's call setup was
 * 13% of the hot YAML write (#1815 cut 4 profile) — and memchr beyond,
 * where its vector loop wins. */
int yep_span_has(const char* p, uint32_t len, char c);

/* The same fact's inlined shape for a caller that knows its window
 * (#1935 remainder): two masked SWAR words answer a span up to 16 bytes
 * with no call — the flat-tape JSON write probes every string it spells,
 * and the extern's frame plus its tail loop were a quarter of that lane.
 * BRANCHLESS inside the window on purpose: the first shape of this probe
 * branched on `len < 8`, `len <= 8`, `len < 16` — three data-dependent
 * branches per string on a corpus whose string lengths run 4..20, and the
 * mispredicts cost more than the tests (1.12x with them, 1.20x without:
 * the lanes are selects now, not branches). `end` bounds the loads exactly
 * as yep_scan_json_clean_bounded's does: a word may be read only while it
 * sits inside [p, end) — a read past the span is legal inside the
 * document's own input window, never past it. Verdict-identical to the
 * extern (test_line_shape's differential pins it against yep_span_has over
 * random buffers, lengths and window ends); a longer span, or a window
 * shorter than two words, rides the extern. */
#if defined(__GNUC__) || defined(__clang__)
#define YEP_SPAN_SHORT_INLINE __attribute__((always_inline)) inline
#else
#define YEP_SPAN_SHORT_INLINE inline
#endif

static YEP_SPAN_SHORT_INLINE int yep_span_has_short(const char* p, uint32_t len, char c,
                                                    const char* end) {
    if (len == 0) {
        return 0;
    }
    if (len > 16u || (size_t)(end - p) < 16u) {
        return yep_span_has(p, len, c); /* the extern's own loop / memchr */
    }
    const uint64_t cc = (uint64_t)(unsigned char)c * 0x0101010101010101ull;
    uint64_t w0;
    uint64_t w1;
    memcpy(&w0, p, 8);
    memcpy(&w1, p + 8, 8);
    /* the valid lanes: the first word covers min(len, 8) bytes, the second
     * the rest (none when len <= 8). 0x8080.. >> (64 - 8n) IS the high bit
     * of the first n bytes for n in 0..8 — a shift, never a branch. */
    uint32_t n0 = len < 8u ? len : 8u;
    uint32_t n1 = len > 8u ? len - 8u : 0u;
    uint64_t m0 = 0x8080808080808080ull >> (64u - 8u * n0);
    uint64_t m1 = (n1 != 0u) ? (0x8080808080808080ull >> (64u - 8u * n1)) : 0u;
    uint64_t x0 = w0 ^ cc;
    uint64_t x1 = w1 ^ cc;
    return ((((x0 - 0x0101010101010101ull) & ~x0) & m0) |
            (((x1 - 0x0101010101010101ull) & ~x1) & m1)) != 0;
}

/* Tag-shorthand suffix byte: libyaml's URI set (";/?:@&=+$,_.!~*'()%"
 * plus alphanumerics; flow indicators and ',' terminate instead).
 * Stray non-set bytes stay visible as the props follower, which
 * e_props rejects ("did not find expected whitespace or line break
 * while scanning a tag"). */
int yep_scan_tag_char(unsigned char c);

/* Scans a plain scalar starting at pos (must be content, not a comment).
 * flow != 0 adds flow stop characters; in flow, ':' terminates when
 * followed by blank/EOL/flow indicator. Leading whitespace is NOT
 * consumed. Trailing spaces are trimmed from the span. */
yep_span yep_scan_plain(const char* p, size_t len, size_t pos, int flow);

/* ns-plain-first truth: whether c may START a plain scalar. ','
 * ']' '}' are c-flow-indicators, excluded in every context ('[' '{'
 * never reach a plain start: the engine dispatches flow first). */
int yep_plain_first_ok(unsigned char c);

/* The stop classes (scan.c's SSOT; prebuilt nibble-class tables —
 * '\n','\r',':','#' and, in flow, ',','[',']','{','}').
 * Externally linked so the unit suite can pin them against
 * yep_stopset_init — a hand-written literal drift here would silently
 * end every plain scalar early. */
extern const yep_stopset yep_break_stopset;
extern const yep_stopset yep_plain_stop_block;
extern const yep_stopset yep_plain_stop_flow;

/* The fused line-facts sweep (kernel-dispatched): end/indent/stop in
 * one pass — scan_line and scan_shape both consume these. */
void yep_scan_facts(const char* p, size_t len, size_t pos, yep_line_facts* out);

/* Scans a quoted scalar whose opening quote is at pos. Returns span of
 * the CONTENT (between quotes) and sets *term (EOL on unterminated → the
 * caller errors). q is '\'' or '"'. */
yep_span yep_scan_quoted(const char* p, size_t len, size_t pos, int* has_escape);

/* True if a simple key may start at p[pos] (ns-plain-first approximation
 * plus quote/flow openers). Exposed for the engine's dispatch. */
int yep_scan_is_key_start(unsigned char c);

/* Consumed length of the line break at pos (0 if none): \n -> 1,
 * \r\n -> 2, lone \r -> 1. */
size_t yep_scan_break_len(const char* p, size_t len, size_t pos);
/* NEL/LS/PS length at pos (2/3), 0 otherwise — the multibyte half of
 * yep_scan_break_len's law, callable when only the UTF-8 breaks matter */
size_t yep_scan_mb_break_len(const char* p, size_t len, size_t pos);

/* Line/col bookkeeping across a scanned gap: advances *line and
 * *line_start over the bytes in [*from, to) (only the unscanned region
 * is walked — scanning from the line start is quadratic on long
 * lines). *from becomes `to`. Shared by the flow kernel's event pass
 * and the DOM direct builder so their line/col facts cannot drift. */
void yep_scan_advance_line(const char* p, size_t* from, size_t to, uint32_t* line,
                           size_t* line_start);

#ifdef __cplusplus
}
#endif

#endif /* YEP_SCAN_H */
