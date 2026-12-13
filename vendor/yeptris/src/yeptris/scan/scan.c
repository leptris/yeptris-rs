/* scan.c — line facts and span location (TODO.impl/06).
 *
 * Byte classification truth lives in chartype; SIMD kernels accelerate
 * the span scans; this module owns YAML's line/span semantics only.
 */

#include <string.h>

#include "common/chartype.h"
#include "common/simd_text.h"
#include "encoding/encoding.h" /* the c-printable table (#1877): scan/ reads
                                * the charset, encoding/ alone declares it */
#include "scan.h"

size_t yep_scan_break_len(const char* p, size_t len, size_t pos) {
    if (pos >= len) {
        return 0;
    }
    if (p[pos] == '\n') {
        return 1;
    }
    if (p[pos] == '\r') {
        return (pos + 1 < len && p[pos + 1] == '\n') ? 2 : 1;
    }
    /* NEL/LS/PS are breaks like LF/CR (libyaml's IS_BREAK): the byte
     * scanners ride them as content otherwise, and a plain value
     * folds across the break INTO a following document marker (the
     * nightly's r74: "&k:\":(<PS>---" read as one scalar, libyaml
     * two events) */
    return yep_scan_mb_break_len(p, len, pos);
}

size_t yep_scan_mb_break_len(const char* p, size_t len, size_t pos) {
    if (pos + 1 < len && (unsigned char)p[pos] == 0xC2 && (unsigned char)p[pos + 1] == 0x85) {
        return 2; /* NEL */
    }
    if (pos + 2 < len && (unsigned char)p[pos] == 0xE2 && (unsigned char)p[pos + 1] == 0x80 &&
        ((unsigned char)p[pos + 2] & 0xFE) == 0xA8) {
        return 3; /* LS / PS */
    }
    return 0;
}

void yep_scan_advance_line(const char* p, size_t* from, size_t to, uint32_t* line,
                           size_t* line_start) {
    for (size_t i = *from; i < to; i++) {
        if (p[i] == '\n') {
            (*line)++;
            *line_start = i + 1;
        } else if (p[i] == '\r' && i + 1 < to && p[i + 1] != '\n') {
            /* a lone \r is a break too (the engine's break rule):
             * the JSON fast path's walk missed it and marked every
             * event after the \r one line low while the general
             * kernel (which walks \r) marked them correctly — whole
             * vs chunked diverged on `\r`-containing JSON-class flow
             * (the nightly's run 38549939326) */
            (*line)++;
            *line_start = i + 1;
        } else {
            size_t mb = yep_scan_mb_break_len(p, to, i);
            if (mb > 0) {
                (*line)++;
                i += mb - 1;
                *line_start = i + 1;
            }
        }
    }
    *from = to;
}

/* ONE home for the \n/\r break class (scan owns the concept): the
 * engine's multiline walk shares it — it had rebuilt a duplicate per
 * quoted scalar. Prebuilt nibble-class tables (TODO.restructure/68);
 * the StopsetLiterals spec pins them against yep_stopset_init. */
const yep_stopset yep_break_stopset = {
    .bitmap = {0x00, 0x24, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    .groups = 1,
    .lo = {{0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x02,
            0x00, 0x00}},
    .hi = {{0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00}},
};

void yep_scan_facts(const char* p, size_t len, size_t pos, yep_line_facts* out) {
    yep_text_active()->line_facts(p, len, pos, out);
}

/* Line facts -> line info (the flags/marker derivation, facts-free).
 * One kernel pass feeds BOTH this and the shape classifier via the
 * engine's combined memo (TODO.restructure/76). */
void yep_scan_line_f(const char* p, size_t len, size_t pos, const yep_line_facts* f,
                     yep_line_info* out) {
    yep_line_info li;
    li.offset = (uint32_t)pos;
    li.indent = 0;
    li.flags = 0;
    li.first = 0;
    li.end = f->end;
    size_t j = f->indent;
    li.indent = (uint32_t)(j - pos);
    if (j < li.end && p[j] == '\t') {
        size_t k = j;
        while (k < li.end && (p[k] == ' ' || p[k] == '\t')) {
            k++;
        }
        if (k >= li.end) {
            li.flags |= YEP_LF_BLANK;
            if (li.indent == 0) {
                li.flags |= YEP_LF_TAB;
            }
            *out = li;
            return;
        }
        li.flags |= YEP_LF_TAB;
    }

    if (j >= li.end) {
        li.flags |= YEP_LF_BLANK;
        *out = li;
        return;
    }

    li.first = (unsigned char)p[j];
    if (li.first == '#') {
        li.flags |= YEP_LF_COMMENT;
        *out = li;
        return;
    }
    if (li.first == '%' && li.indent == 0) {
        li.flags |= YEP_LF_DIRECTIVE;
        *out = li;
        return;
    }

    /* "---" / "..." at column 0, followed by EOL/space/tab/comment —
     * content may follow on the same line ("--- > folded"). */
    if (li.indent == 0 && li.end - j >= 3 && memcmp(p + j, "---", 3) == 0 &&
        (li.end - j == 3 || p[j + 3] == ' ' || p[j + 3] == '\t')) {
        li.flags |= YEP_LF_DOC_START;
    } else if (li.indent == 0 && li.end - j >= 3 && memcmp(p + j, "...", 3) == 0 &&
               (li.end - j == 3 || p[j + 3] == ' ' || p[j + 3] == '\t')) {
        li.flags |= YEP_LF_DOC_END;
    }
    *out = li;
}

yep_line_info yep_scan_line(const char* p, size_t len, size_t pos) {
    yep_line_info li;
    yep_line_facts f;
    yep_scan_facts(p, len, pos, &f);
    yep_scan_line_f(p, len, pos, &f, &li);
    return li;
}

/* Terminator check for ':' — blank, EOL, or (in flow) a flow indicator. */
static int yep_colon_terminates(const char* p, size_t len, size_t colon, int flow) {
    size_t next = colon + 1;
    if (next >= len) {
        return 1; /* ':' at EOF terminates */
    }
    unsigned char c = (unsigned char)p[next];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        return 1;
    }
    /* a raw NEL/LS/PS is a break like LF (libyaml's IS_BLANKZ): the
     * value-position separator arm the #833 dig pinned — the LF twin
     * terminated while the PS spelling kept the colon in the plain */
    if (yep_scan_mb_break_len(p, len, next) > 0) {
        return 1;
    }
    if (flow && yep_ct_is(c, YEP_CT_FLOW_IND)) {
        return 1;
    }
    return 0;
}

int yep_plain_first_ok(unsigned char c) {
    return !(c == ',' || c == ']' || c == '}' || c == '%' || c == '@' || c == '`');
}

/* yep_scan_prop_char lives in scan.h as a static inline (the name scans
 * ride it per byte; see the header note). */

int yep_scan_dq_forced(const char* p, uint32_t len) {
    /* The lead-byte gate (#1846): every forced SEQUENCE below leads with a
     * byte >= 0xC2 (NEL C2 85, LS/PS E2 80 A8/A9, the BOM EF BB BF, the
     * noncharacters EF BF BE/BF), so an all-ASCII span is clean without a
     * byte visit. The sweep is the SWAR high-bit test the plain/JSON facts
     * already ride (one OR-test per word); the exact byte table — unchanged
     * — resumes at the first non-ASCII byte (no lead can sit before it).
     *
     * #1877: the gate also stops on the ASCII half of the non-printable
     * class — a C0 control or DEL, the bytes c-printable excludes — because
     * those force the escape from INSIDE an all-ASCII span. The masks are
     * the same two the plain walk rides (a byte < 0x20, the DEL splat), so
     * the gate stays one branch per word. #1881 adds the one c-printable
     * member of that byte class, CR: the word mask already stops on it, so
     * only the tail's byte loop names it. */
    {
        const uint64_t ONES = 0x0101010101010101ull;
        const uint64_t HIGH = 0x8080808080808080ull;
        uint32_t k = 0;
        while (k + 8 <= len) {
            uint64_t w;
            memcpy(&w, p + k, 8);
            if ((w & HIGH) | ((w - ONES * 0x20u) & ~w & HIGH) | yep_swar_eq8(w, ONES * 0x7fu)) {
                break;
            }
            k += 8;
        }
        while (k < len && (unsigned char)p[k] != 0x0Du && ((unsigned char)p[k] & 0x80u) == 0 &&
               yep_ascii_printable((unsigned char)p[k])) {
            k++;
        }
        if (k >= len) {
            return 0; /* every byte observed: printable ASCII, nothing forced */
        }
        p += k;
        len -= k;
    }
    for (uint32_t k = 0; k < len; k++) {
        unsigned char c = (unsigned char)p[k];
        /* #1877: the ASCII half of the class — a C0 control save TAB/LF/CR,
         * or DEL. The range pair comes first so an ordinary byte costs two
         * compares; the FACT is the table's (encoding/'s — the parser's own
         * validator), read only on the path where it decides. This arm reads
         * ONE byte, so the loop runs to the span's last byte: the old
         * pair-shaped bound (k + 1 < len) would have missed a trailing DEL,
         * which is exactly where a suffix leaves it.
         *
         * #1881: CR is the one byte that is c-printable AND a line break
         * (b-break ::= CR | LF | CRLF). It rides this arm because the table
         * clears it, so the break test is named here, where the byte is
         * already in hand: a raw CR in scalar content is folded by the
         * single-quoted style (to a space — silent data loss as a value) and
         * cannot sit in a simple key at all (the re-parse dies), while a
         * block scalar normalizes its line breaks away — only the
         * double-quoted \r escape hands the byte back. */
        if (c < 0x20u || c == 0x7fu) {
            return c == 0x0Du || !yep_ascii_printable(c);
        }
        if (c < 0x80u) {
            continue;
        }
        if (k + 1 >= len) {
            break; /* a trailing high byte: ill-formed, no pair to test */
        }
        /* the C1 controls (c2 80..c2 9f): NEL is a break whose only stable
         * spelling is its escape, and the rest of the range is not
         * c-printable at all — one range test covers both (#1877; the
         * NEL-only pair test this replaces left the range uncovered) */
        if (c == 0xc2 && (unsigned char)p[k + 1] >= 0x80 && (unsigned char)p[k + 1] <= 0x9f) {
            return 1;
        }
        /* LS/PS are breaks like NEL: only their escapes are stable */
        if (c == 0xe2 && k + 2 < len && (unsigned char)p[k + 1] == 0x80 &&
            ((unsigned char)p[k + 2] == 0xa8 || (unsigned char)p[k + 2] == 0xa9)) {
            return 1;
        }
        if (c == 0xef && k + 2 < len && (unsigned char)p[k + 1] == 0xbb &&
            (unsigned char)p[k + 2] == 0xbf) {
            return 1;
        }
        if (c == 0xef && k + 2 < len && (unsigned char)p[k + 1] == 0xbf &&
            ((unsigned char)p[k + 2] == 0xbe || (unsigned char)p[k + 2] == 0xbf)) {
            return 1; /* noncharacter: only its escape re-parses */
        }
    }
    return 0;
}

/* The JSON string fact: a span is clean when no byte needs a JSON escape
 * — a control byte (< 0x20), the quote, the backslash. Byte-at-a-time
 * was the #1815 tape walk's second-largest lane (19% of the hot write:
 * once per string per serialize) and the materializer pays the same
 * call once per node. The word loop carries the three SWAR tests the
 * tape's string arm already proved (tape.c LSTR_SCAN): haszero over the
 * XOR with the byte sought, and the hasless form for the control bytes.
 * Every 8-B load sits inside [p, p + len): the loop runs only while 8
 * bytes remain; the tail keeps the byte loop. */
int yep_scan_json_clean(const char* p, uint32_t len) {
    while (len >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        uint64_t q = w ^ 0x2222222222222222ull;           /* '"' */
        uint64_t b = w ^ 0x5c5c5c5c5c5c5c5cull;           /* '\\' */
        uint64_t ctrl = (w - 0x2020202020202020ull) & ~w; /* a byte < 0x20 */
        uint64_t hit =
            ((q - 0x0101010101010101ull) & ~q) | ((b - 0x0101010101010101ull) & ~b) | ctrl;
        if (hit & 0x8080808080808080ull) {
            return 0;
        }
        p += 8;
        len -= 8;
    }
    for (uint32_t k = 0; k < len; k++) {
        unsigned char c = (unsigned char)p[k];
        if (c < 0x20 || c == '"' || c == '\\') {
            return 0;
        }
    }
    return 1;
}

/* The single-quoted FLAT fact (see scan.h): the four tests ride the same
 * SWAR forms as yep_scan_json_clean — haszero over the XOR with each
 * byte sought (break LF, break CR, apostrophe, space). Every load sits
 * inside [p, p + len). */
int yep_scan_sq_flat(const char* p, uint32_t len) {
    while (len >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        uint64_t lf = w ^ 0x0a0a0a0a0a0a0a0aull;
        uint64_t cr = w ^ 0x0d0d0d0d0d0d0d0dull;
        uint64_t q = w ^ 0x2727272727272727ull; /* '\'' */
        uint64_t sp = w ^ 0x2020202020202020ull;
        uint64_t hit = ((lf - 0x0101010101010101ull) & ~lf) | ((cr - 0x0101010101010101ull) & ~cr) |
                       ((q - 0x0101010101010101ull) & ~q) | ((sp - 0x0101010101010101ull) & ~sp);
        if (hit & 0x8080808080808080ull) {
            return 0;
        }
        p += 8;
        len -= 8;
    }
    for (uint32_t k = 0; k < len; k++) {
        char c = p[k];
        if (c == '\n' || c == '\r' || c == '\'' || c == ' ') {
            return 0;
        }
    }
    return 1;
}

int yep_span_has(const char* p, uint32_t len, char c) {
    if (len > 64) {
        return memchr(p, c, len) != NULL;
    }
    const uint64_t cc = (uint64_t)(unsigned char)c * 0x0101010101010101ull;
    while (len >= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        uint64_t x = w ^ cc;
        if (((x - 0x0101010101010101ull) & ~x) & 0x8080808080808080ull) {
            return 1;
        }
        p += 8;
        len -= 8;
    }
    if (len >= 4) {
        uint32_t w32;
        memcpy(&w32, p, 4);
        uint32_t x32 = w32 ^ (uint32_t)cc;
        if (((x32 - 0x01010101u) & ~x32) & 0x80808080u) {
            return 1;
        }
        p += 4;
        len -= 4;
    }
    while (len-- > 0) {
        if (*p++ == c) {
            return 1;
        }
    }
    return 0;
}

/* ---- the plain-safety truth table (moved from emit/style.c,
 * #352 lane 3: scan owns bytes→facts; the emitter and the DOM's
 * parse-time fact bit both read THIS walk so they cannot drift) ---- */

static int is_blank(char c) {
    return c == ' ' || c == '\t';
}

/* is_break() lived here until #1877: the walk's byte loops now reject the
 * whole class below 0x20 in one range test (a break is inside it), so the
 * named helper had no caller left. scan/'s break CLASS is still declared
 * once — yep_break_stopset and yep_scan_break_len above. */

/* The walk behind both entries below. all_ascii receives the run's
 * purity fact ONLY on the paths that observed every byte (the all-boring
 * accept and the full interior scan); the head's early rejects leave 0 =
 * unknown, and the caller's no-exotic twin then takes its own scan
 * (#1846: one pass answers both emit facts on the hot path).
 *
 * not_printable receives the #1877 fact: the span carries a code point
 * OUTSIDE c-printable (the C0 controls save TAB/LF/CR, DEL, or a C1
 * control save NEL). Those bytes end the plain verdict like a break
 * does, but they are a different fact: a break is printable and merely
 * ends a plain scalar, while a non-printable has NO style at all — only
 * its double-quoted escape can carry it — so every style must demote to
 * DQ and the fact must survive the all-ASCII early return (DEL and the
 * C0 range are ASCII bytes). The table itself is encoding/'s
 * (yep_ascii_printable, the charset SSOT): this walk and the parser's
 * printable validator read the same predicate, so the emitter can never
 * write what the parser rejects. */
static int plain_safe_walk(const char* p, uint32_t len, int* all_ascii, int* not_printable) {
    *all_ascii = 0;
    *not_printable = 0;
    if (len == 0) {
        return 0; /* empty needs quotes or an empty-value slot */
    }
    if (is_blank(p[0]) || is_blank(p[len - 1])) {
        return 0;
    }
    if (len >= 3 && (unsigned char)p[0] == 0xef && (unsigned char)p[1] == 0xbb &&
        (unsigned char)p[2] == 0xbf) {
        /* a LEADING U+FEFF re-parses as a document BOM and vanishes —
         * the emitted form must carry its escape ("\uFEFF", the
         * nightly's run 38258674337); mid-token BOMs ride plain */
        return 0;
    }
    switch (p[0]) {
    case ':':
        /* libyaml (Psych symbol dumps ":name"): a leading colon only
         * indicates when followed by a blank/EOL — the interior rule
         * below covers it; ":name" stays plain */
        break;
    case '-':
    case '?':
        /* indicators only before a blank or EOL: "-5" and "?x" are
         * plain (libyaml emits negative numbers plain; Psych, too) —
         * but fall through: the document-marker check below owns
         * the bare "---"/"..." (libyaml quotes those) */
        if (len == 1 || is_blank(p[1])) {
            return 0;
        }
        break;
    case ',':
    case '[':
    case ']':
    case '{':
    case '}':
    case '#':
    case '&':
    case '*':
    case '!':
    case '|':
    case '>':
    case '\'':
    case '"':
    case '%':
    case '@':
    case '`':
        return 0;
    default:
        break;
    }
    /* The interior scan in SWAR words: every reject condition is a
     * byte-class adjacency, so one masked word test is exact —
     * break/tab bytes reject directly; ':' rejects with a blank at its
     * NEXT lane (or the span's EOL); '#' with a blank at its PREVIOUS
     * lane (the span's first byte is exempt — the head switch already
     * handled a leading '#'). Cross-word adjacency rides one carried
     * byte per boundary; the tail runs the byte loop, whose rules read
     * real neighbors and need no carries. */
    {
        const uint64_t ONES = 0x0101010101010101ull;
        const uint64_t HIGH = 0x8080808080808080ull;
#define YST_ZDET(w, ch)                                                                            \
    ((((w) ^ (uint64_t)(ch) * ONES) - ONES) & ~((w) ^ (uint64_t)(ch) * ONES) & HIGH)
        /* the all-boring accept (#742): a span of pure [0-9A-Za-z_]
         * makes EVERY rule in this function vacuous — no indicators
         * (the head switch), no blanks at the ends, no BOM, no
         * ': '/' #' adjacency, no breaks, and no ---/... marker — so
         * one range test per word accepts without the six-mask walk.
         * Anything else falls through to the exact scan below. */
        {
            uint32_t bi = 0;
            int boring = 1;
            while (bi + 8 <= len) {
                uint64_t bw;
                memcpy(&bw, p + bi, 8);
                if (bw & HIGH) {
                    boring = 0;
                    break;
                }
                /* per-lane unsigned range checks via borrow bits: alpha
                 * is (t - 'a') and ('z' - t) both borrow-free with
                 * t = w|0x20 (A-Z fold); digits bound 0x30..0x39 */
                uint64_t t = bw | (ONES * 0x20);
                uint64_t bad = ((t - ONES * 0x61) | (ONES * 0x7A - t)) & HIGH; /* alpha */
                bad |= ((bw - ONES * 0x30) | (ONES * 0x39 - bw)) & HIGH;       /* digit */
                bad &= ~YST_ZDET(bw, '_'); /* the one extra boring byte */
                if (bad != 0) {
                    boring = 0;
                    break;
                }
                bi += 8;
            }
            if (boring) {
                for (; bi < len; bi++) {
                    char c = p[bi];
                    int a = (c | 0x20);
                    if (!((c >= '0' && c <= '9') || (a >= 'a' && a <= 'z') || c == '_')) {
                        boring = 0;
                        break;
                    }
                }
                if (boring) {
                    *all_ascii = 1; /* [0-9A-Za-z_] is ASCII by construction */
                    return 1;
                }
            }
        }
        uint32_t i = 0;
        int prev_blank7 = 0;
        while (i + 8 <= len) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            if (w & HIGH) {
                /* multibyte content: the byte loop owns the rest — a raw
                 * LS/PS/NEL rides in a scalar value since the quote-aware
                 * normalizer (#638) and is a line break on re-parse, so
                 * the value must be quoted, not plain (the nightly's
                 * round 18, crash-1e79b2e3) */
                break;
            }
            uint64_t space = YST_ZDET(w, ' ');
            uint64_t tab = YST_ZDET(w, '\t');
            uint64_t blank = space | tab;
            uint64_t colon = YST_ZDET(w, ':');
            uint64_t hash = YST_ZDET(w, '#');
            /* tab and the breaks reject outright — and so does everything
             * else below 0x20 plus DEL (#1877: the c-printable ASCII half,
             * the same table the validator enforces). One masked test for
             * the whole class; the three printable members are sorted out
             * only on the reject path, where the fact decides whether the
             * value merely cannot be PLAIN (tab, a break) or cannot ride
             * any style at all (the rest of C0, DEL).
             *
             * Both masks are the borrow-chain form, so either can flag a
             * printable lane sitting ABOVE a real hit (a space over a tab,
             * '~' over DEL). That over-reports the FACT on a span that is
             * being rejected anyway, and the fact is re-derived EXACTLY
             * wherever it decides anything: yep_scan_dq_forced runs the
             * byte table from the first suspicious byte. The byte loop
             * below is exact per byte. */
            uint64_t low = (w - ONES * 0x20u) & ~w & HIGH; /* a byte < 0x20 */
            uint64_t del = YST_ZDET(w, 0x7fu);
            if (low | del) {
                if ((low & ~(tab | YST_ZDET(w, '\n') | YST_ZDET(w, '\r'))) | del) {
                    *not_printable = 1;
                }
                return 0;
            }
            /* ':' + blank next: (blank >> 8) pulls lane i+1's flag down
             * into lane i; the word's last lane takes the peeked byte
             * (EOL at the span end counts as blank — the rule rejects
             * there) */
            if (colon) {
                int next_blank = i + 8 < len ? is_blank(p[i + 8]) : 1;
                if (colon & ((blank >> 8) | (next_blank ? (uint64_t)0x80 << 56 : 0))) {
                    return 0;
                }
            }
            /* '#' + blank prev: (blank << 8) lifts lane i-1's flag up
             * into lane i; lane 0 takes the carried last-lane flag */
            if (hash && (hash & ((blank << 8) | (prev_blank7 ? 0x80 : 0)))) {
                return 0;
            }
            prev_blank7 = (int)((blank >> 63) & 1); /* lane 7's flag is its top bit */
            i += 8;
        }
#undef YST_ZDET
        /* the tail's high-byte accumulator (#1846): the words above were
         * all-ASCII or the loop broke at the first high byte, so the run
         * from i to the end is the only place a non-ASCII byte can sit */
        unsigned char hb = 0;
        for (; i < len; i++) {
            char c = p[i];
            hb |= (unsigned char)c;
            if ((unsigned char)c < 0x20u || (unsigned char)c == 0x7Fu) {
                /* the union of c-printable's ASCII exclusions with the three
                 * whitespace members that end a plain scalar — ONE range
                 * pair, so the ordinary byte pays two compares and no call
                 * (the accept-list form of the same table costs five). The
                 * FACT stays the table's: it is read only on this path. */
                *not_printable = !yep_ascii_printable((unsigned char)c);
                return 0;
            }
            if ((unsigned char)c == 0xE2 && i + 2 < len && (unsigned char)p[i + 1] == 0x80 &&
                ((unsigned char)p[i + 2] & 0xFE) == 0xA8) {
                return 0; /* a raw LS/PS re-parses as a line break */
            }
            /* the C1 controls (the UTF-8 pairs c2 80..c2 9f): NEL is a BREAK
             * in YAML — raw it would fold on re-parse — and the rest of the
             * range is not c-printable at all, so no style but the escape
             * carries it (#1877; the NEL-only test this replaces was the
             * one member of the range that was covered) */
            if ((unsigned char)c == 0xC2 && i + 1 < len) {
                unsigned char c1 = (unsigned char)p[i + 1];
                if (c1 == 0x85u) {
                    return 0;
                }
                if (c1 >= 0x80u && c1 <= 0x9Fu) {
                    *not_printable = 1;
                    return 0;
                }
            }
            if (c == ':') {
                if (i + 1 >= len || is_blank(p[i + 1])) {
                    return 0;
                }
            }
            if (c == '#') {
                if (i > 0 && is_blank(p[i - 1])) {
                    return 0;
                }
            }
        }
        *all_ascii = (hb == 0); /* every byte observed on this path */
    }
    /* document markers */
    if (len >= 3 && (memcmp(p, "---", 3) == 0 || memcmp(p, "...", 3) == 0) &&
        (len == 3 || p[3] == ' ' || p[3] == '\t' || p[3] == '\n' || p[3] == '\r')) {
        /* a PREFIX marker is worse than the bare one: emitted plain at
         * line start, "--- ..." re-reads as a document marker (the
         * nightly's "--- --- >" folded-plain crasher) — libyaml quotes
         * both */
        return 0;
    }
    return 1;
}

int yep_scan_plain_safe(const char* p, uint32_t len) {
    int all_ascii;
    int not_printable;
    return plain_safe_walk(p, len, &all_ascii, &not_printable);
}

int yep_scan_scalar_facts(const char* p, uint32_t len, int* plain_ok) {
    int all_ascii = 0;
    int not_printable = 0;
    *plain_ok = plain_safe_walk(p, len, &all_ascii, &not_printable);
    /* plain-safety does NOT imply the no-exotic verdict (a mid-token BOM
     * and the noncharacters ride plain but force the escape), while an
     * observed-ASCII span does: no forced sequence exists without its
     * high lead byte. Only a non-ASCII (or head-rejected) span pays the
     * second scan, itself gated on the same high-bit sweep.
     *
     * #1877: a non-printable is the one forced class that IS ASCII (DEL and
     * the C0 controls) — the walk above saw it and answered, so the fact
     * rides out here instead of through the all-ASCII early return that
     * used to hide it. */
    if (not_printable) {
        return 0;
    }
    if (all_ascii) {
        return 1;
    }
    return !yep_scan_dq_forced(p, len);
}

size_t yep_scan_prop_end(const char* p, size_t len, size_t pos) {
    while (pos < len) {
        unsigned char c = (unsigned char)p[pos];
        if (!yep_scan_prop_char(c)) {
            break;
        }
        /* NEL/LS/PS end the name (libyaml's IS_BLANKZ anchor law: the
         * suite's ns-anchor-char excludes breaks): the byte-level
         * table cannot classify a multibyte break, and the name run
         * then swallowed it — the r69/r70 nightly divergence class
         * ("&k:":(<PS>..."), shape-dependent clip downstream */
        if (c == 0xC2 && pos + 1 < len && (unsigned char)p[pos + 1] == 0x85) {
            break;
        }
        if (c == 0xE2 && pos + 2 < len && (unsigned char)p[pos + 1] == 0x80 &&
            ((unsigned char)p[pos + 2] & 0xFE) == 0xA8) {
            break;
        }
        pos++;
    }
    return pos;
}

int yep_scan_tag_char(unsigned char c) {
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        return 1;
    }
    if (c >= 0x80) {
        return 1; /* UTF-8 suffix bytes pass through */
    }
    switch (c) {
    case '-':
    case '_':
    case ';':
    case '/':
    case '?':
    case ':':
    case '@':
    case '&':
    case '=':
    case '+':
    case '$':
    case '.':
    case '!':
    case '~':
    case '*':
    case '\'':
    case '(':
    case ')':
    case '%':
        return 1;
    default:
        return 0;
    }
}

/* ---- line-shape classification (TODO.restructure/49) ---- */

/* blank/EOL/EOF directly after p[at] (the dash / explicit-key rule). */
static int shape_blank_next(const char* p, size_t len, size_t at) {
    return at + 1 >= len || p[at + 1] == ' ' || p[at + 1] == '\t' || p[at + 1] == '\n' ||
           p[at + 1] == '\r';
}

/* Value bytes the fast arms do not own: quoted/tagged/block/flow
 * scalars and the compact-syntax leads whose semantics belong to the
 * general chain. */
static int shape_val_bail(unsigned char c, const char* p, size_t len, size_t at) {
    switch (c) {
    case '"':
    case '\'':
    case '!':
    case '|':
    case '>':
    case '[':
    case '{':
    case '*': /* an alias after an anchor is an error shape (SR86) */
    case '&': /* a second anchor is the suite's 4JVG error (catch 156) */
        return 1;
    case '-':
    case '?':
        return shape_blank_next(p, len, at);
    default:
        return 0;
    }
}

/* The plain value span straight from the fused facts — the value-side
 * mirror of shape_key_span (TODO.max-perf/03): the pair's value starts
 * past the key's stop, so its first stop byte is facts stop2 (or the
 * break when no second stop exists), already classified by the same
 * sweep. The terminating law is re-checked exactly as the walking
 * scan would apply it; a non-terminating stop or a high byte (the
 * multibyte lead probe's territory) hands the span to the walk. The
 * LineShape spec pins the two together. */
static yep_span shape_value_span(const char* p, size_t len, size_t vt, const yep_line_facts* f) {
    yep_span v;
    v.start = (uint32_t)vt;
    v.term = YEP_TERM_EOF;
    /* Long spans only: the walking scan's own tiny gate keeps a short
     * value's scalar byte loop (cheaper than any facts read); below
     * the threshold the fast path fired on shapes whose walk was
     * already optimal and paid the kernel additions on every line
     * (the anchor-heavy ABBA loss). 64 matches the walk's tiny gate. */
    if (!(f->stop_set && f->stop < vt && !(f->flags & YEP_FACTS_HIGH) &&
          (size_t)(f->end - vt) >= 64)) {
        return yep_scan_plain(p, len, vt, 0);
    }
    size_t cand = 0;
    int have = 0;
    if (f->flags & YEP_FACTS_STOP2) {
        if (f->stop2 >= vt) {
            cand = f->stop2;
            have = 1;
        }
    } else if (f->end >= vt) {
        /* no second stop before the break: the first stop byte at or
         * after the value start is the break itself */
        cand = f->end;
        have = 1;
    }
    if (have && cand <= len) {
        if (cand == len) {
            v.end = (uint32_t)len;
        } else {
            unsigned char c = (unsigned char)p[cand];
            if (c == '\n' || c == '\r') {
                v.end = (uint32_t)cand;
                v.term = YEP_TERM_EOL;
            } else if (c == ':' && yep_colon_terminates(p, len, cand, 0)) {
                v.end = (uint32_t)cand;
                v.term = YEP_TERM_COLON;
            } else if (c == '#' && (cand == vt || p[cand - 1] == ' ' || p[cand - 1] == '\t')) {
                v.end = (uint32_t)cand;
                v.term = YEP_TERM_COMMENT;
            } else {
                return yep_scan_plain(p, len, vt, 0); /* non-terminating: walk */
            }
        }
        while (v.end > v.start && (p[v.end - 1] == ' ' || p[v.end - 1] == '\t')) {
            v.end--;
        }
        return v;
    }
    return yep_scan_plain(p, len, vt, 0);
}

static void shape_value(const char* p, size_t len, const yep_line_info* li, size_t vt,
                        const yep_line_facts* f, yep_line_shape* s) {
    s->val_start = (uint32_t)vt;
    if (vt >= li->end || p[vt] == '#') { /* '#' here follows a blank by construction */
        s->val = YEP_LVAL_EMPTY;
        return;
    }
    unsigned char c = (unsigned char)p[vt];
    if (c == '*') {
        s->val = YEP_LVAL_ALIAS; /* the engine's alias walk owns name semantics */
        return;
    }
    if (c == '[' || c == '{') {
        s->val = YEP_LVAL_FLOW;
        return;
    }
    if (c == '&') {
        size_t a_end = yep_scan_prop_end(p, len, vt + 1);
        if (a_end == vt + 1) {
            return; /* an anchor needs a name (libyaml): the general
                     * chain owns the error */
        }
        size_t t = a_end;
        while (t < len && (p[t] == ' ' || p[t] == '\t')) {
            t++;
        }
        if (t < li->end && p[t] != '#' && !shape_val_bail((unsigned char)p[t], p, len, t) &&
            yep_plain_first_ok((unsigned char)p[t])) {
            yep_span v = shape_value_span(p, len, t, f);
            if (v.term != YEP_TERM_COLON && v.end > v.start) {
                s->val = YEP_LVAL_ANCHOR_PLAIN;
                s->anchor_end = (uint32_t)a_end;
                s->val_span = v;
                return;
            }
        }
        return; /* anchor with a following-lines value / odd content: bail */
    }
    if (shape_val_bail(c, p, len, vt) || !yep_plain_first_ok(c)) {
        return;
    }
    yep_span v = shape_value_span(p, len, vt, f);
    if (v.term == YEP_TERM_COLON) {
        return; /* a second terminating ':' is compact/error territory */
    }
    s->val = YEP_LVAL_PLAIN;
    s->val_span = v;
}

/* The key span straight from the fused facts (TODO.restructure/76):
 * the common line's key scan becomes zero byte-walking. Rare shapes
 * (interior ':', embedded '#') fall back to the walking scan — the
 * two must agree, and the LineShape spec pins them together. */
static yep_span shape_key_span(const char* p, size_t len, size_t t, const yep_line_facts* f) {
    yep_span k;
    k.start = (uint32_t)t;
    k.term = YEP_TERM_EOF;
    if (f->stop_set && f->stop >= t) {
        unsigned char c = (unsigned char)p[f->stop];
        if (c == ':') {
            if (yep_colon_terminates(p, len, f->stop, 0)) {
                k.term = YEP_TERM_COLON;
                k.end = f->stop;
                while (k.end > k.start && (p[k.end - 1] == ' ' || p[k.end - 1] == '\t')) {
                    k.end--;
                }
                return k;
            }
        } else if (c == '#' && (f->stop == t || p[f->stop - 1] == ' ' || p[f->stop - 1] == '\t')) {
            k.term = YEP_TERM_COMMENT;
            k.end = f->stop;
            while (k.end > k.start && (p[k.end - 1] == ' ' || p[k.end - 1] == '\t')) {
                k.end--;
            }
            return k;
        }
        return yep_scan_plain(p, len, t, 0); /* non-terminating stop: the walk owns it */
    }
    /* no stop byte before EOL: the span runs to the line end */
    k.end = f->end;
    while (k.end > k.start && (p[k.end - 1] == ' ' || p[k.end - 1] == '\t')) {
        k.end--;
    }
    k.term = f->end < len ? YEP_TERM_EOL : YEP_TERM_EOF;
    return k;
}

void yep_scan_shape_f(const char* p, size_t len, const yep_line_info* li, const yep_line_facts* f,
                      yep_line_shape* s) {
    memset(s, 0, sizeof(*s));
    s->kind = YEP_LSHAPE_NONE;
    s->val = YEP_LVAL_NONE;
    if (li->flags != 0) {
        return; /* blank/comment/doc/directive/tab lines: general paths */
    }
    size_t t = li->offset + li->indent;
    unsigned char c = (unsigned char)p[t];

    if (c == '-' && shape_blank_next(p, len, t)) {
        size_t vt = t + 1;
        while (vt < len && (p[vt] == ' ' || p[vt] == '\t')) {
            vt++;
        }
        s->kind = YEP_LSHAPE_DASH;
        s->dash = (uint32_t)t;
        shape_value(p, len, li, vt, f, s);
        return;
    }

    /* '?' / ':' followed by a blank are the explicit-key and bare-colon
     * lines (the general paths own them); followed by content they are
     * ordinary plain-first bytes. A dash + blank returned as DASH above. */
    if (yep_plain_first_ok(c) && c != '&' && c != '!' && c != '*' && c != '\'' && c != '"' &&
        c != '[' && c != '{' && !((c == '?' || c == ':') && shape_blank_next(p, len, t))) {
        yep_span k = shape_key_span(p, len, t, f);
        if (k.term == YEP_TERM_COLON) {
            /* k.end is the TRIMMED span end: the ':' sits past the
             * trimmed blanks (or past interior stops on the fallback
             * path) — the forward walk is over spaces, a few bytes */
            size_t colon = k.end;
            while (p[colon] != ':') {
                colon++;
            }
            size_t vt = colon + 1;
            while (vt < len && (p[vt] == ' ' || p[vt] == '\t')) {
                vt++;
            }
            s->kind = YEP_LSHAPE_KEY;
            s->key_start = k.start;
            s->key_end = k.end;
            s->colon = (uint32_t)colon;
            shape_value(p, len, li, vt, f, s);
        }
    }
}

void yep_scan_shape(const char* p, size_t len, const yep_line_info* li, yep_line_shape* s) {
    yep_line_facts f;
    yep_scan_facts(p, len, li->offset, &f);
    yep_scan_shape_f(p, len, li, &f, s);
}

/* The two plain-scalar stop classes are constants — they were rebuilt
   on EVERY scan (~2 per line; clear + 4-9 adds ≈ 3M ops on a 100k-line
   document), then became static bitmaps, now prebuilt nibble-class
   tables (TODO.restructure/68). Generated: set[c>>3] |= 1 << (c&7) for
   the stop chars below; lo/hi pinned by the StopsetLiterals spec. */
const yep_stopset yep_plain_stop_block = {
    .bitmap = {0x00, 0x24, 0x00, 0x00, 0x08, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* members: \n \r # : */
    .groups = 1,
    .lo = {{0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x09, 0x00, 0x00, 0x02,
            0x00, 0x00}},
    .hi = {{0x03, 0x00, 0x04, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00}},
};

const yep_stopset yep_plain_stop_flow = {
    .bitmap = {0x00, 0x24, 0x00, 0x00, 0x08, 0x10, 0x00, 0x04, 0x00, 0x00, 0x00,
               0x28, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
               0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
    /* members: \n \r # , : [ ] { } */
    .groups = 2,
    .lo = {{0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x11, 0xA0, 0x08, 0x42,
            0x00, 0x00},
           {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
            0x00, 0x00}},
    .hi = {{0x03, 0x00, 0x0C, 0x10, 0x00, 0x60, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00},
           {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00}},
};

yep_span yep_scan_plain(const char* p, size_t len, size_t pos, int flow) {
    const yep_text_kernels* k = yep_text_active();
    const yep_stopset* stop = flow ? &yep_plain_stop_flow : &yep_plain_stop_block;
    /* Short spans keep the scalar walk: the kernel dispatch costs more
     * than it saves below a vector (block keys run 2-8 bytes — the
     * same gate scan_line uses for its end-find). */
    const int tiny = (len - pos) < 64;

    yep_span s;
    s.start = (uint32_t)pos;
    s.end = (uint32_t)pos;
    s.term = YEP_TERM_EOF;

    size_t i = pos;
    while (i < len) {
        ptrdiff_t hit;
        if (tiny) {
            size_t at = i;
            while (at < len && !yep_stopset_test(stop->bitmap, (unsigned char)p[at])) {
                at++;
            }
            hit = (at < len) ? (ptrdiff_t)(at - i) : -1;
        } else {
            hit = k->stopset_find(stop, p + i, len - i);
        }
        size_t at = (hit < 0) ? len : i + (size_t)hit;
        /* a multibyte break inside the piece ends it like an EOL: the
         * byte stopset cannot see NEL/LS/PS, and the continuation
         * would ride across the break into the next line's tokens.
         * EVERY lead byte in the piece must be tested: the first lead
         * can be an ordinary multibyte character (the r169 yen U+00A5
         * leading a NEL run) while a later one is a break — testing
         * the first lead only declined the check there and rode the
         * break raw into the scalar (the false-lead ride, the r74
         * plain-ends-at-NEL law defeated by the lead's own position). */
        int mb_broken = 0;
        for (size_t scan = i; at > scan;) {
            const char* lead = (const char*)memchr(p + scan, 0xC2, at - scan);
            const char* lead2 = (const char*)memchr(p + scan, 0xE2, at - scan);
            const char* first =
                (lead && lead2) ? (lead < lead2 ? lead : lead2) : (lead ? lead : lead2);
            if (first == NULL) {
                break;
            }
            if (yep_scan_mb_break_len(p, len, (size_t)(first - p)) > 0) {
                at = (size_t)(first - p);
                mb_broken = 1;
                break;
            }
            scan = (size_t)(first - p) + 1; /* a false lead: advance past it */
        }
        if (mb_broken) {
            i = at;
            s.term = YEP_TERM_EOL;
            break;
        }
        unsigned char c = (at < len) ? (unsigned char)p[at] : 0;

        if (at == len) {
            i = len;
            s.term = YEP_TERM_EOF;
            break;
        }
        if (c == '\n' || c == '\r') {
            i = at;
            s.term = YEP_TERM_EOL;
            break;
        }
        if (c == ':') {
            if (yep_colon_terminates(p, len, at, flow)) {
                i = at;
                s.term = YEP_TERM_COLON;
                break;
            }
            i = at + 1;
            continue;
        }
        if (c == '#') {
            /* '#' starts a comment after a blank or at span start */
            if (at == s.start || (at > s.start && (p[at - 1] == ' ' || p[at - 1] == '\t'))) {
                i = at;
                s.term = YEP_TERM_COMMENT;
                break;
            }
            i = at + 1;
            continue;
        }
        /* flow indicator (flow context only) */
        i = at;
        s.term = YEP_TERM_FLOW;
        break;
    }

    /* Trim trailing spaces/tabs from the span. */
    size_t e = i;
    while (e > s.start && (p[e - 1] == ' ' || p[e - 1] == '\t')) {
        e--;
    }
    s.end = (uint32_t)e;
    if (e == s.start && s.term == YEP_TERM_EOF) {
        s.term = YEP_TERM_EOF;
    }
    return s;
}

yep_span yep_scan_quoted(const char* p, size_t len, size_t pos, int* has_escape) {
    const yep_text_kernels* k = yep_text_active();
    unsigned char q = (unsigned char)p[pos];
    int esc = 0;
    ptrdiff_t r = k->quote_scan(p + pos + 1, len - pos - 1, (char)q, &esc);
    if (has_escape != NULL) {
        *has_escape = esc;
    }
    yep_span s;
    s.start = (uint32_t)(pos + 1);
    if (r < 0) {
        s.end = (uint32_t)len;
        s.term = YEP_TERM_EOL; /* unterminated — caller reports the error */
    } else {
        s.end = (uint32_t)(pos + 1 + (size_t)r);
        s.term = YEP_TERM_EOF;
    }
    return s;
}

int yep_scan_is_key_start(unsigned char c) {
    /* Quotes and flow openers always start a potential key; plain-first
     * excludes most indicators. */
    if (c == '\'' || c == '"' || c == '[' || c == '{' || c == '?') {
        return 1;
    }
    if (c == '&' || c == '!' || c == '*') {
        return 1; /* properties or an alias may open a key node */
    }
    if (yep_ct_is(c, YEP_CT_INDICATOR)) {
        return 0; /* the remaining indicators cannot start a plain scalar */
    }
    return yep_ct_is_ns(c);
}
