/* writer.c — the single writer engine (TODO.impl/13).
 *
 * One recursive emitter drives both sizing (dry: counts only) and
 * output (wet): the size query and the bytes agree by construction.
 *
 * Layout contract (indent = the CONTENT column of the node):
 *   block map value:  "key: <inline>" or "key:\n<indent+2>…"
 *   block seq item:   "- <inline>" (compact: nested block collections
 *                     start on the dash line at indent+2)
 *   flow collections re-emit compact: {k: v, k2: v2} / [a, b]
 *   scalars re-emit their recorded style; plain values that are not
 *   plain-safe in position fall back to double quotes; any multiline
 *   scalar emits as a literal block (deterministic upgrade: parse of
 *   the upgrade records literal, so byte stability holds)
 *   anchors: "&name " before the node; aliases: "*name"
 *   multi-document streams mark every document with "---"
 */

#include "writer.h"

#include "../scan/scan.h"

#include <limits.h>
#include <string.h>

#include "style.h"

#include <stdio.h>
#include <stdlib.h>

#include "../../include/yeptris/resolve.h"
#include "float/api.h"
#include "resolve/resolver.h"

/* Decodes a compact node string for the writer's configured run. */
static yep_view wv(const yep_writer* w, yep_sview sv) {
    yep_view v = {NULL, 0};
    if (sv.len == 0) {
        return v;
    }
    v.len = sv.len;
    v.p = (sv.off & YEP_SV_INPUT ? w->sv_arena : w->sv_input) + (sv.off & YEP_SV_OFF);
    return v;
}

/* Streaming flush (13C): append-only output means any high-water
 * crossing is a safe cut point. */
static void wr_maybe_flush(yep_writer* w) {
    if (w->sink == NULL || w->dry || w->len < w->watermark) {
        return;
    }
    if (w->sink(w->sink_ctx, w->p, w->len) != 0) {
        w->sink_aborted = 1;
        return;
    }
    w->flushed += w->len;
    w->len = 0;
}

/* the write primitives below are writer.h-visible: the marshal reader
 * (marshal/to_json.c) writes through the same engine (#904 item 5's
 * move kept ONE writer). */

/* The out-of-line gate on the #1490 helpers: inlined, the purity scans
 * bloated every hot caller's frame (the auto-vectorizer spills). MSVC
 * has no GNU attributes — __declspec(noinline) is the same switch
 * (port.h's popcount/ctz branches are the idiom). */
#if defined(_MSC_VER) && !defined(__clang__)
#define WR_NOINLINE __declspec(noinline)
#elif defined(__GNUC__)
#define WR_NOINLINE __attribute__((noinline))
#else
#define WR_NOINLINE
#endif

/* The column is in CHARACTERS (code points) wherever a span carries
 * multi-byte text (#1490: libyaml's emitter->column counts characters);
 * a UTF-8 continuation byte (10xxxxxx) adds nothing. */
static inline int wr_char_cols(const char* p, uint32_t n) {
    int cols = 0;
    for (uint32_t i = 0; i < n; i++) {
        cols += ((unsigned char)p[i] & 0xC0u) != 0x80u;
    }
    return cols;
}

static void WR_NOINLINE wr_col_update_mb(yep_writer* w, const char* p, uint32_t n);

void wr_col_update(yep_writer* w, const char* p, uint32_t n) {
    if (w->skip_col) {
        return; /* the non-pretty JSON lanes never read col (#739) */
    }
    if (w->doc_ascii == 1) {               /* the run's purity fact: bytes are columns */
        for (uint32_t i = n; i > 0; i--) { /* last newline wins */
            if (p[i - 1] == '\n') {
                w->col = (int)(n - i);
                return;
            }
        }
        w->col += (int)n;
        return;
    }
    wr_col_update_mb(w, p, n);
}

/* The dirty-document twin: the same backward pass, OR-riding the
 * bytes' high bits — purity falls out of the scan the newline search
 * already is (no second pass). Out of line ON PURPOSE: inlined into
 * wr_put, the dual loop re-bloated the hot frame and the walk lanes
 * paid it per scalar (the #1490 restoration's measured lesson). */
static void WR_NOINLINE wr_col_update_mb(yep_writer* w, const char* p, uint32_t n) {
    unsigned hi = 0;
    for (uint32_t i = n; i > 0; i--) { /* last newline wins */
        unsigned char c = (unsigned char)p[i - 1];
        hi |= c;
        if (c == '\n') {
            w->col = (hi & 0x80u) ? wr_char_cols(p + i, n - i) : (int)(n - i);
            return;
        }
    }
    w->col += (hi & 0x80u) ? wr_char_cols(p, n) : (int)n;
}

void wr_reserve(yep_writer* w, size_t need);

/* The writer gives up through ONE door (#1876). oom means "count on,
 * touch nothing" — and the primitives consult w->reserve BEFORE they
 * consult oom (wr_byte and wr_put_raw both refill only when the
 * reservation is exhausted), so a reservation left standing behind a
 * refused write is a write past the buffer. Every site that sets oom
 * goes through here; the invariant is oom => reserve == 0. */
static inline void wr_oom(yep_writer* w) {
    w->oom = 1;
    w->reserve = 0;
}

void wr_grow(yep_writer* w, size_t need) {
    if (w->oom || w->p == NULL) {
        w->oom = w->p == NULL;
        return;
    }
    size_t want = w->len + need + 1;
    if (want < w->cap * 2) {
        want = w->cap * 2;
    }
    if (w->scr_sys != NULL) {
        /* an OWNED scratch: the bigger block comes from its allocator and
         * the bytes cross (realloc may not touch what an allocator owns);
         * a failed allocation is the route's oom — the count runs on */
        char* own = (char*)yep_alloc(w->scr_sys, want);
        if (own == NULL) {
            wr_oom(w);
            return;
        }
        memcpy(own, w->p, w->len);
        yep_free(w->scr_sys, w->p);
        w->p = own;
        w->cap = want;
        return;
    }
    /* raw realloc ON PURPOSE (#904 item 3): w->p is either the buffer
     * the serializers RETURN (release contract: the host's free(),
     * emit.h) or the caller's own bytes — no document allocator may
     * own either, or the host's free() breaks */
    char* np = (char*)realloc(w->p, want);
    if (np == NULL) {
        wr_oom(w);
        return;
    }
    w->p = np;
    w->cap = want;
}

/* wr_put's write half: everything after the last-byte/column bookkeeping.
 * The fused span writers below (wr_put_nonl) own that bookkeeping themselves. */
static void wr_put_raw(yep_writer* w, const char* p, uint32_t n) {
    if (w->dry) {
        w->len += n;
        return;
    }
    if (w->sink != NULL && !w->grow && !w->bounded && w->cap > 0 &&
        (size_t)n > w->cap - w->len - 1) {
        /* the fixed-window streaming route cannot hold this put even
         * after the watermark flush: CHUNK it — window-sized pieces
         * with a flush between each. Append-only output makes any cut
         * a safe cut; the sink sees more, smaller chunks. Memory stays
         * bounded by the window (the route's whole point) — the old
         * unconditional memcpy wrote straight past it for any scalar
         * larger than the remaining room (the 2026-10-31 audit's
         * streaming-overflow finding). */
        size_t off = 0;
        while (off < (size_t)n) {
            if (w->sink_aborted) {
                w->len += (size_t)n - off; /* keep counting: the caller fails */
                return;
            }
            size_t room = w->cap - w->len - 1;
            if (room > (size_t)n - off) {
                room = (size_t)n - off;
            }
            memcpy(w->p + w->len, p + off, room);
            w->len += room;
            off += room;
            if (off < (size_t)n) {
                if (w->sink(w->sink_ctx, w->p, w->len) != 0) {
                    w->sink_aborted = 1;
                } else {
                    w->flushed += w->len;
                    w->len = 0;
                }
            }
        }
        return;
    }
    /* the +1 reserves the terminator slot: the serializers write the
     * NUL at p[len] after the run, and a write landing exactly on cap
     * (len + n == cap) put that NUL one byte past the buffer — the
     * first byte of the next heap block's header (the #182 flake:
     * corrupt deterministic, detected later, timing-varying) */
    if (w->reserve < (size_t)n) {
        wr_reserve(w, n);
        if (w->oom) {
            w->len += n; /* keep counting: the caller fails on oom */
            return;
        }
    }
    if ((size_t)n <= w->reserve) {
        w->reserve -= n;
    } else {
        w->reserve = 0; /* grow=0 trusts the count: the write rides past
                         * the bookkeeping exactly as before */
    }
    /* the short spans inline (#1815 cut 3's law, applied to the YAML
     * walk): the walk's spans are 2-12 bytes (a key, a quoted word, a
     * run between folds) and the memcpy CALL was 7-10% of the hot
     * write's samples on every shape; wr_copy's overlapping moves never
     * read outside [p, p + n) and never overlap q (the output buffer vs
     * the input, the arena or a stack scratch — memcpy's own contract) */
    if (n > 16) {
        memcpy(w->p + w->len, p, n);
    } else {
        wr_copy(w->p + w->len, p, n);
    }
    w->len += n;
}

void wr_put(yep_writer* w, const char* p, uint32_t n) {
    if (n > 0) {
        w->last = p[n - 1];
    }
    wr_col_update(w, p, n);
    wr_put_raw(w, p, n);
}

/* A span PROVEN to carry no break (a plain-safe scalar — plain-safety
 * rejects '\n' and '\r' —, a double-quoted clean run — '\n' is an
 * attention byte there —, a literal body line, a fixed separator): on a
 * pure-ASCII document the column is arithmetic. wr_put's own update
 * walks the span BACKWARD for the last '\n' once per put, and the hot
 * YAML write is a stream of such puts (wr_put + memcpy were 38% of the
 * scalar-heavy samples, 33% of flow-json's). The dirty-document twin
 * keeps wr_put: its column is priced in characters, which is the walk.
 * Callers hold the no-break proof — never pass a span that may carry
 * one. */
static inline void wr_put_nonl(yep_writer* w, const char* p, uint32_t n) {
    if (w->doc_ascii != 1) {
        wr_put(w, p, n);
        return;
    }
    if (n > 0) {
        w->last = p[n - 1];
    }
    if (!w->skip_col) {
        w->col += (int)n;
    }
    wr_put_raw(w, p, n);
}

/* #739 lane 1: refill the writable reservation. The grow and flush
 * checks move from every byte to every refill; the watermark law is
 * unchanged in spirit (append-only output — any crossing is a safe
 * cut, a sink just sees chunks up to one reserve past the mark).
 * ONLY the growing routes hold a reservation: the cap==0 trusted-count
 * routes keep cap bookkeeping that is not the writer's to reason about,
 * so their writes stay exactly the old per-call trust.
 *
 * #1876 — THE BOUNDED LAW lives here, in the one primitive every write
 * that is not a fused span goes through (wr_put_raw behind wr_put /
 * wr_put_nonl / seg_flush, wr_byte, wr_indent). The fused writers carry
 * their own copy of the same test because they bypass the primitives
 * (fused_room, emit_dq_json_raw, the JSON pair); a route with
 * bounded=1 is a CALLER-OWNED buffer, so a write that does not fit
 * stops there: oom is set, the count keeps running (the caller reads
 * the exact size off the same pass) and not one byte lands past cap.
 * Before this the route fell into the `reserve = 0` arm below, which
 * let wr_put_raw/wr_byte memcpy straight on and the entry put the
 * terminator at buf + cap — a heap out-of-bounds write on the
 * documented partial-document path (a guard page one byte past the
 * buffer faulted on every flow shape at cap = need / 2).
 *
 * The reservation the law leaves behind is the room that is actually
 * writable (cap - len - 1: the -1 is the terminator slot), so the
 * primitives stop re-entering this function per write — the bounded
 * route pays the bound ONCE per refill, not per byte. */
void wr_reserve(yep_writer* w, size_t need) {
    /* the FLUSH runs for every route: the fixed-window streaming route
     * (grow=0) has no reservation, so this refill path is its ONLY
     * flush point -- skipping it let len ride to cap and the next
     * write landed past the window (ASan: heap-buffer-overflow WRITE
     * of size 2 exactly 0 bytes after the 128K region; ubuntu's
     * allocator freed-corrupted, macOS's slack absorbed it). */
    wr_maybe_flush(w);
    if (!w->grow || w->bounded) {
        if (w->bounded) {
            /* the bounded law (#1876): oversized is oom, counting goes on */
            if (w->oom || w->len + need + 1 > w->cap) {
                wr_oom(w);
                return;
            }
            w->reserve = w->cap - w->len - 1;
            return;
        }
        w->reserve = 0;
        return;
    }
    if (w->oom) {
        return;
    }
    if (w->len + need + 1 > w->cap) { /* +1: the terminator */
        wr_grow(w, need);
        if (w->oom) {
            return;
        }
    }
    w->reserve = w->cap - w->len - 1;
}

void wr_byte(yep_writer* w, char c) {
    w->last = c;
    if (!w->skip_col) {
        if (c == '\n') {
            w->col = 0;
        } else if (w->doc_ascii == 1) {
            w->col++;
        } else {
            w->col += ((unsigned char)c >> 6) != 2u;
        }
    }
    if (w->dry) {
        w->len++;
        return;
    }
    if (w->reserve == 0) {
        wr_reserve(w, 1);
        if (w->oom) {
            w->len++;
            return;
        }
    }
    if (w->reserve > 0) {
        w->reserve--; /* grow=0 routes keep it at 0: per-call trust */
    }
    w->p[w->len++] = c;
}

/* The block indent (#1846): `depth` spaces. Byte-at-a-time through
 * wr_byte paid the per-byte bookkeeping (last, the column, the dry
 * switch, the reservation) once per SPACE — on deep-nesting documents the
 * indent is most of the output (depth 40 = 80 spaces per line), and the
 * walk priced as a per-byte loop what is one memset. Batched, the bytes
 * and the bookkeeping are exactly the loop's: last = ' ', the column
 * grows by depth (an ASCII byte adds one everywhere the loop did), the
 * dry pass counts, the wet pass takes ONE reservation for the whole run
 * (wr_reserve refills to the remaining capacity, so the loop's per-byte
 * refill fired at most once inside a run anyway). The fixed-window
 * STREAMING route keeps the loop: its per-byte refill is the flush point
 * (wr_reserve -> wr_maybe_flush), and a run wider than the window must
 * cut where the loop cut. */
static void wr_indent(yep_writer* w, int depth) {
    if (depth <= 0) {
        return;
    }
    if (w->sink != NULL && !w->grow && !w->bounded && w->cap > 0) {
        for (int i = 0; i < depth; i++) {
            wr_byte(w, ' '); /* the streaming route: its flush law is per byte */
        }
        return;
    }
    w->last = ' ';
    if (!w->skip_col) {
        w->col += depth;
    }
    if (w->dry) {
        w->len += (size_t)depth;
        return;
    }
    if (w->reserve < (size_t)depth) {
        wr_reserve(w, (size_t)depth);
        if (w->oom) {
            w->len += (size_t)depth; /* keep counting: the caller fails on oom */
            return;
        }
    }
    if ((size_t)depth <= w->reserve) {
        w->reserve -= (size_t)depth;
    } else {
        w->reserve = 0; /* grow=0 routes keep it at 0: per-call trust */
    }
    memset(w->p + w->len, ' ', (size_t)depth);
    w->len += (size_t)depth;
}

/* json_pretty's per-depth indent: the default two spaces per level,
 * or depth copies of the caller's unit (json.h pretty entry). */
static void wr_pretty_indent(yep_writer* w, int depth) {
    if (w->json_indent == NULL) {
        wr_indent(w, depth * 2);
        return;
    }
    for (int i = 0; i < depth; i++) {
        wr_put(w, w->json_indent, (uint32_t)w->json_indent_len);
    }
}

/* The DQ clean run (#1846): the count of leading bytes emit_dq copies
 * raw — everything its last accept takes (>= 0x20, not '"', not '\\',
 * not DEL) that none of its escape arms can lead (not C2/E2/EF). Eight
 * bytes a step: the control-byte borrow test plus one zero-detect per
 * attention byte. The loop then decides exactly the byte the scan
 * stopped on, through its original arms — the skipped bytes all took
 * its clean arm (run++, i++) and nothing else. OUT OF LINE like every
 * other SWAR helper in this file (the wr_span_ascii law): the word loop
 * must not widen a hot caller's frame — the walks that never quote sit
 * next to this code in the inlined emit body. */
uint32_t WR_NOINLINE wr_dq_clean_run(const char* p, uint32_t n) {
    const uint64_t ONES = 0x0101010101010101ull;
    uint32_t i = 0;
    while (i + 8 <= n) {
        uint64_t w = yep_load_le64(p + i);
        uint64_t hit = (w - ONES * 0x20u) & ~w; /* a byte < 0x20 */
        hit |= yep_swar_eq8(w, ONES * '"');     /* the splat: eq8 compares a byte */
        hit |= yep_swar_eq8(w, ONES * '\\');
        hit |= yep_swar_eq8(w, ONES * 0x7fu);
        hit |= yep_swar_eq8(w, ONES * 0xc2u);
        hit |= yep_swar_eq8(w, ONES * 0xe2u);
        hit |= yep_swar_eq8(w, ONES * 0xefu);
        hit &= YEP_SWAR_FLAGS;
        if (hit) {
            return i + (uint32_t)(yep_ctz64(hit) >> 3);
        }
        i += 8;
    }
    for (; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20 || c == '"' || c == '\\' || c == 0x7f || c == 0xc2 || c == 0xe2 || c == 0xef) {
            break;
        }
    }
    return i;
}

static void wr_fold_break(yep_writer* w, int fold_col);

/* emit_dq_ex: the double-quoted scalar writer (the escape law). With a
 * finite fold_width it also runs libyaml's double-quoted fold walk
 * (#1923): at an interior raw space (not the value's first or last byte,
 * no adjacent space — !spaces — and the next byte not a space's escape
 * partner) when the column is past fold_width, the space is replaced by
 * the break + the continuation indent and the character after it starts
 * the new line; a space immediately following the fold point is escaped
 * ('\') so the re-parse keeps it (libyaml's IS_SPACE_AT(string, 1) arm).
 * fold_width == INT_MAX is the flat emit (the fold is a width decision
 * only; the escape arms are shared). */
static void emit_dq_ex(yep_writer* w, const char* p, uint32_t n, int fold_col, int fold_width) {
    wr_byte(w, '"');
    uint32_t run = 0;
    int spaces = 0;
    const int fold_on = fold_width != INT_MAX;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (fold_on && c == ' ') {
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            if (!spaces && w->col > fold_width && i > 0 && i + 1 < n) {
                wr_fold_break(w, fold_col);
                if (p[i + 1] == ' ') {
                    wr_byte(w, '\\');
                }
            } else {
                wr_byte(w, ' ');
            }
            spaces = 1;
            continue;
        }
        if (c >= 0x20 && c != '"' && c != '\\' && c != 0x7f && c != 0xc2 && c != 0xe2 &&
            c != 0xef) {
            spaces = 0;
            if (n - i < 16) {
                run++; /* under two words the scan's setup costs more than its loop */
                continue;
            }
            /* the clean run: a plain sentence paid seven compares per
             * byte (11% of the scalar-heavy hot write's samples) */
            uint32_t k = wr_dq_clean_run(p + i, n - i);
            if (fold_on) {
                /* the fold candidates are the raw spaces: stop the run there */
                const char* sp = memchr(p + i, ' ', k);
                if (sp != NULL) {
                    k = (uint32_t)(sp - (p + i));
                }
            }
            run += k;
            i += k - 1; /* the loop's increment takes the last byte */
            continue;
        }
        spaces = 0;
        /* U+0085 (NEL) is a BREAK in YAML: raw it would fold on
         * re-parse. Escape it ('\N' replaces the exact UTF-8 pair, so
         * lengths stay equal). The nightly's fuzz_roundtrip
         * byte-instability crasher, "\"1 \\N\"". */
        if (c == 0xc2 && i + 1 < n && (unsigned char)p[i + 1] == 0x85) {
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            wr_put_nonl(w, "\\N", 2);
            i++;
            continue;
        }
        /* LS/PS (U+2028/U+2029) are libyaml breaks: raw, re-parse
         * folds them (the nightly's ";\\P" catch). 2-char escapes of
         * 3-byte sequences: the one-pass dry count sizes them. */
        if (c == 0xe2 && i + 2 < n && (unsigned char)p[i + 1] == 0x80 &&
            ((unsigned char)p[i + 2] == 0xa8 || (unsigned char)p[i + 2] == 0xa9)) {
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            wr_put_nonl(w, (unsigned char)p[i + 2] == 0xa8 ? "\\L" : "\\P", 2);
            i += 2;
            continue;
        }
        /* C1 controls (U+0080..U+009F, the UTF-8 pairs c2 80..c2 9f)
         * are NON-PRINTABLE: raw, the re-parse's printability gate
         * rejects the very document we just wrote (the nightly's
         * "\x999" catch — \x99 decodes to U+0099 and the raw pair
         * c2 99 cannot ride). Psych escapes the whole C1 range; the
         * \xNN escape re-enters the doc the same way it left. */
        if (c == 0xc2 && i + 1 < n && (unsigned char)p[i + 1] >= 0x80 &&
            (unsigned char)p[i + 1] <= 0x9f) {
            static const char hd[] = "0123456789ABCDEF";
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            wr_byte(w, '\\');
            wr_byte(w, 'x');
            wr_byte(w, hd[(unsigned char)p[i + 1] >> 4]);
            wr_byte(w, hd[(unsigned char)p[i + 1] & 0xf]);
            i++;
            continue;
        }
        /* U+FFFE/U+FFFF are noncharacters: the printable validator
         * rejects them raw, so emitting them raw makes the document
         * un-re-parseable (the nightly's "["\\uFFFE"]" catch). Their
         * escapes re-enter the doc the same way they left. */
        if (c == 0xef && i + 2 < n && (unsigned char)p[i + 1] == 0xbf &&
            ((unsigned char)p[i + 2] == 0xbe || (unsigned char)p[i + 2] == 0xbf)) {
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            wr_put_nonl(w, (unsigned char)p[i + 2] == 0xbe ? "\\uFFFE" : "\\uFFFF", 6);
            i += 2;
            continue;
        }
        /* U+FEFF must never ride raw: at the buffer head it IS the
         * BOM and re-parse would strip it (the nightly's UTF-32LE
         * catch); Psych escapes it everywhere ("﻿") */
        if (c == 0xef && i + 2 < n && (unsigned char)p[i + 1] == 0xbb &&
            (unsigned char)p[i + 2] == 0xbf) {
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            wr_put_nonl(w, "\\uFEFF", 6);
            i += 2;
            continue;
        }
        if (c >= 0x20 && c != '"' && c != '\\' && c != 0x7f) {
            run++;
            continue;
        }
        if (run) {
            wr_put_nonl(w, p + i - run, run);
            run = 0;
        }
        if (c == '"' || c == '\\') {
            wr_byte(w, '\\');
            wr_byte(w, (char)c);
        } else if (c == '\n') {
            wr_put_nonl(w, "\\n", 2);
        } else if (c == '\r') {
            wr_put_nonl(w, "\\r", 2);
        } else if (c == '\t') {
            wr_put_nonl(w, "\\t", 2);
        } else if (c < 0x20 || c == 0x7f) {
            static const char* named[6] = {"\\0", "\\a", "\\b", "\\v", "\\f", "\\e"};
            static const unsigned char code[6] = {0x00, 0x07, 0x08, 0x0b, 0x0c, 0x1b};
            int k;
            for (k = 0; k < 6; k++) {
                if (code[k] == c) {
                    break;
                }
            }
            if (k < 6) {
                wr_put_nonl(w, named[k], 2);
            } else {
                static const char hd[] = "0123456789abcdef";
                char hex[4] = {'\\', 'x', hd[(c >> 4) & 0xf], hd[c & 0xf]};
                wr_put_nonl(w, hex, 4);
            }
        }
    }
    if (run) {
        wr_put_nonl(w, p + n - run, run);
    }
    wr_byte(w, '"');
}

static void emit_dq(yep_writer* w, const char* p, uint32_t n) {
    emit_dq_ex(w, p, n, 0, INT_MAX);
}

static void emit_sq(yep_writer* w, const char* p, uint32_t n) {
    wr_byte(w, '\'');
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == '\'') {
            wr_put(w, "''", 2);
        } else {
            wr_byte(w, p[i]);
        }
    }
    wr_byte(w, '\'');
}

/* 1 iff EVERY byte of [p, p+n) is ASCII (< 0x80): the per-span purity
 * gate for dirty documents (the doc-level fact covers clean ones).
 * SWAR: eight bytes OR'd per step, the high bits inspected once.
 * OUT OF LINE ON PURPOSE: inlined, the auto-vectorizer turned this
 * reduction into a NEON block that dragged ten callee-saved vector
 * registers into every caller's prologue — the fold walks paid the
 * spill/cleanup per scalar (the -6% the lanes caught). A real call per
 * span on the dirty paths is cheaper than the prologue everywhere. */
static int WR_NOINLINE wr_span_ascii(const char* p, uint32_t n) {
    uint32_t i = 0;
    uint64_t acc = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t x;
        memcpy(&x, p + i, 8);
        acc |= x;
    }
    for (; i < n; i++) {
        acc |= (unsigned char)p[i];
    }
    return (acc & YEP_SWAR_FLAGS) == 0;
}

/* Both span facts the dirty-document fused arm needs, in ONE pass:
 * ascii (the column gate) and space (the #903 fold-candidate byte —
 * the arm's inertness probe, standing in for its memchr so purity
 * rides the scan the arm already paid for). */
typedef struct wr_span_scan {
    int ascii;
    int space;
} wr_span_scan;

static wr_span_scan WR_NOINLINE wr_span_facts(const char* p, uint32_t n) {
    uint64_t hi = 0, sp = 0;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t x;
        memcpy(&x, p + i, 8);
        hi |= x;
        sp |= yep_swar_eq8(x, 0x2020202020202020ull); /* ' ' splat */
    }
    for (; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        hi |= c;
        sp |= (uint64_t)(c == ' ');
    }
    wr_span_scan f;
    f.ascii = (hi & YEP_SWAR_FLAGS) == 0;
    f.space = sp != 0;
    return f;
}

/* Block-side width folding (#903): libyaml's plain/single-quoted fold
 * walk. At an INTERIOR single space (not the value's first or last
 * byte, no adjacent spaces) with the column past best_width, the break
 * REPLACES the space and the continuation re-indents to the fold
 * column — parent_col + indent (libyaml's emit_scalar bumps the write
 * indent to parent_indent + best_indent for the scalar's own lines).
 * The folded bodies carry no breaks by construction: sc_route sends
 * multiline content to DQ/literal, so the walk only decides on ' '
 * (IS_SPACE — a tab is content). EXCEPTION (#1268): single-quoted
 * bodies may carry breaks when the value is single-able (no
 * space_break/break_space/specials) — emit_sq_folded renders those
 * breaks per libyaml's write_single_quoted. Columns are BYTES, matching
 * the engine's existing 13B flow fold; libyaml counts characters, so
 * multi-byte content folds at slightly different points (documented
 * divergence, ASCII input folds byte-identically). */

/* The fold break: libyaml's write_indent mid-scalar — indention is
 * always clear there, so it is exactly a break plus the pad. */
static void wr_fold_break(yep_writer* w, int fold_col) {
    wr_byte(w, '\n');
    wr_indent(w, fold_col);
}

/* The fold walks (#903, dispatched per scalar on the run's purity
 * fact #1490): the fold decision prices the PENDING run in (it flushes
 * only at a fold), so the live column at the candidate space is
 * w->col + run — exactly libyaml's emitter->column at the same byte.
 * An all-ASCII document folds byte-priced (columns ARE byte counts;
 * the loop is the original verbatim); a dirty document rides the
 * character-priced twin. The twins are separate functions ON PURPOSE:
 * one gated body made every caller's frame pay for both loops and the
 * auto-vectorizer's prologue spills (the -6% the lanes caught). On a
 * pure span of a dirty document the dispatch still gates per span
 * (wr_span_ascii) and keeps the byte walk.
 *
 * THE WIDTH SKIP (#1846): between folds the live column is fixed and the
 * pending run counts every byte since the last fold, so the fold's own
 * price test — col + run > best_width — is false for the whole prefix
 * below the width. A scalar that ENDS inside the width therefore takes
 * one run and no byte visit (the per-byte walk was 39% of the
 * scalar-heavy hot write's samples); past the width the loop is the
 * original verbatim, and every fold re-arms the same skip for the new
 * line (the column is the fold column again). The character-priced
 * twin keeps its loop: a skip there would still have to price every
 * skipped byte in code points, which is the loop.
 *
 * fold_width is the column the walk folds past — wr_fold_decide's
 * answer, not w->best_width read here: the unwrap mode rides this walk
 * for a CONTENT break with the width test off (INT_MAX). */
static void emit_plain_folded(yep_writer* w, const char* p, uint32_t n, int fold_col,
                              int fold_width) {
    uint32_t run = 0; /* pending flush span length */
    uint32_t i = 0;
    /* int64: the unwrap width is INT_MAX and n is a uint32. The last
     * candidate space sits at n - 2 (the fold needs bytes on both
     * sides), where the run is n - 2: at or under the width there, no
     * byte of this scalar can decide anything. */
    if (n < 2 || (int64_t)w->col + (int64_t)n - 2 <= (int64_t)fold_width) {
        wr_put_nonl(w, p, n); /* plain-safe: no break in the span */
        return;
    }
    /* THE ENTRY SKIP: the first fold needs a whole width of run too — a
     * candidate's column is col + run, so no position below width - col + 1
     * can decide anything (the post-fold skip's arithmetic, at entry). The
     * long plain members paid the per-byte walk for that prefix. */
    {
        int64_t need = (int64_t)fold_width - w->col + 1;
        uint32_t skip = need > 0 ? (uint32_t)need : 0u;
        uint32_t left = n - 1; /* the last candidate sits at n - 2 */
        if (skip > left) {
            skip = left;
        }
        i = skip;
        run = skip;
    }
    while (i < n) {
        if (p[i] == ' ' && i > 0 && i + 1 < n && w->col + (int)run > fold_width &&
            p[i - 1] != ' ' && p[i + 1] != ' ' && p[i - 1] != '\t' && p[i + 1] != '\t') {
            if (run) {
                wr_put_nonl(w, p + i - run, run);
                run = 0;
            }
            wr_fold_break(w, fold_col);
            i++; /* the fold consumes the space (libyaml: MOVE without WRITE) */
            /* the next fold needs a whole width of run again: skip the
             * bytes that cannot decide anything (run is 0 here) */
            {
                int64_t need = (int64_t)fold_width - w->col + 1;
                uint32_t skip = need > 0 ? (uint32_t)need : 0u;
                uint32_t left = n - i;
                if (skip > left) {
                    skip = left;
                }
                i += skip;
                run += skip;
            }
            continue;
        }
        i++;
        run++;
    }
    if (run) {
        wr_put_nonl(w, p + n - run, run);
    }
}

/* The character-priced twin (#1490): the same walk with the pending
 * run priced in code points (run stays in bytes for the write). Only
 * the dispatch below ever calls it — a document that carried a high
 * byte somewhere. */
static void emit_plain_folded_mb(yep_writer* w, const char* p, uint32_t n, int fold_col,
                                 int fold_width) {
    uint32_t run = 0; /* pending flush span length (bytes) */
    int run_cols = 0; /* the same span in characters */
    uint32_t i = 0;
    while (i < n) {
        if (p[i] == ' ' && i > 0 && i + 1 < n && w->col + run_cols > fold_width &&
            p[i - 1] != ' ' && p[i + 1] != ' ' && p[i - 1] != '\t' && p[i + 1] != '\t') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
                run_cols = 0;
            }
            wr_fold_break(w, fold_col);
            i++; /* the fold consumes the space (libyaml: MOVE without WRITE) */
            continue;
        }
        run_cols += ((unsigned char)p[i] & 0xC0u) != 0x80u;
        i++;
        run++;
    }
    if (run) {
        wr_put(w, p + n - run, run);
    }
}

/* libyaml's single_quoted_allowed predicate (emitter.c analyze):
 * disabled ONLY by special characters, a space immediately before a
 * break (space_break), or a break immediately followed by a space
 * (break_space). line_breaks and trailing_space do NOT kill it — so a
 * trailing-newline scalar like "x y z\n" rides single-quoted in
 * libyaml/psych ('x y z\n\n  '), not double-quoted. */
static int writer_sq_allowed(const char* p, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c < 0x20 && c != '\n' && c != '\r') {
            return 0; /* special characters (the breaks ride the two
                         adjacency checks below) */
        }
        if (c == 0x7f) {
            return 0;
        }
        if (c == ' ' && i + 1 < n && (p[i + 1] == '\n' || p[i + 1] == '\r')) {
            return 0; /* space_break */
        }
        if ((c == '\n' || c == '\r') && i + 1 < n && p[i + 1] == ' ') {
            return 0; /* break_space */
        }
    }
    return 1;
}

/* The single-quoted twin: '' doubling rides the same walk (a doubled
 * apostrophe is two written bytes; the column tracking through wr_put
 * prices it in automatically). Content breaks render libyaml's
 * write_single_quoted law: the first '\n' of a run writes an extra
 * break (single-quoted clips one raw newline per content newline on
 * re-parse), each break byte writes as-is, the byte after a break run
 * re-indents to the fold column, and a trailing break re-indents
 * before the closing quote (#1268: 'x y z\n\n  ').
 *
 * fold_width is wr_fold_decide's answer (INT_MAX in the unwrap mode):
 * the CONTENT breaks below are written whatever it says — they are
 * data — while the space fold stays a width decision. */
static void emit_sq_folded(yep_writer* w, const char* p, uint32_t n, int fold_col, int fold_width) {
    if (yep_scan_sq_flat(p, n)) {
        /* the flat arm (#1815 cut 4): no break, no apostrophe, no space —
         * the loop below would write exactly one run between the quotes
         * (the fold law fires only at a space), so write that run now.
         * The hot YAML write's profile had the loop at 12.5%: every
         * quoted timestamp, id and path paid a per-byte decision for
         * content that carries none of the three. */
        wr_byte(w, '\'');
        wr_put_nonl(w, p, n); /* the flat scan: no break in the span */
        wr_byte(w, '\'');
        return;
    }
    wr_byte(w, '\'');
    uint32_t run = 0;
    uint32_t i = 0;
    int breaks = 0;
    while (i < n) {
        if (p[i] == '\n' || p[i] == '\r') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
            }
            if (!breaks && p[i] == '\n') {
                wr_byte(w, '\n');
            }
            wr_byte(w, p[i]);
            breaks = 1;
            i++;
            continue;
        }
        if (breaks) {
            wr_indent(w, fold_col);
            breaks = 0;
        }
        if (p[i] == '\'') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
            }
            wr_put(w, "''", 2);
            i++;
            continue;
        }
        if (p[i] == ' ' && i > 0 && i + 1 < n && w->col + (int)run > fold_width &&
            p[i - 1] != ' ' && p[i + 1] != ' ' && p[i - 1] != '\t' && p[i + 1] != '\t') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
            }
            wr_fold_break(w, fold_col);
            i++;
            continue;
        }
        i++;
        run++;
    }
    if (breaks) {
        wr_indent(w, fold_col);
    } else if (run) {
        wr_put(w, p + n - run, run);
    }
    wr_byte(w, '\'');
}

/* The character-priced twin (#1490) of emit_sq_folded: same law, plus
 * the run reset at every content break. */
static void emit_sq_folded_mb(yep_writer* w, const char* p, uint32_t n, int fold_col,
                              int fold_width) {
    if (yep_scan_sq_flat(p, n)) {
        /* the character-priced twin takes the same flat arm: with no
         * break and no space the loop writes one run, and wr_put prices
         * its columns (the multibyte walk is wr_put's) */
        wr_byte(w, '\'');
        wr_put_nonl(w, p, n); /* the flat scan: no break in the span */
        wr_byte(w, '\'');
        return;
    }
    wr_byte(w, '\'');
    uint32_t run = 0;
    int run_cols = 0;
    uint32_t i = 0;
    int breaks = 0;
    while (i < n) {
        if (p[i] == '\n' || p[i] == '\r') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
                run_cols = 0;
            }
            if (!breaks && p[i] == '\n') {
                wr_byte(w, '\n');
            }
            wr_byte(w, p[i]);
            breaks = 1;
            i++;
            continue;
        }
        if (breaks) {
            wr_indent(w, fold_col);
            breaks = 0;
        }
        if (p[i] == '\'') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
                run_cols = 0;
            }
            wr_put(w, "''", 2);
            i++;
            continue;
        }
        if (p[i] == ' ' && i > 0 && i + 1 < n && w->col + run_cols > fold_width &&
            p[i - 1] != ' ' && p[i + 1] != ' ' && p[i - 1] != '\t' && p[i + 1] != '\t') {
            if (run) {
                wr_put(w, p + i - run, run);
                run = 0;
                run_cols = 0;
            }
            wr_fold_break(w, fold_col);
            i++;
            continue;
        }
        run_cols += ((unsigned char)p[i] & 0xC0u) != 0x80u;
        i++;
        run++;
    }
    if (breaks) {
        wr_indent(w, fold_col);
    } else if (run) {
        wr_put(w, p + n - run, run);
    }
    wr_byte(w, '\'');
}
/* JSON string escapes: \" \\ \b \f \n \r \t and \uXXXX for other
 * controls; raw UTF-8 passes through (RFC 8259). */
void emit_dq_json(yep_writer* w, const char* p, uint32_t n) {
    wr_byte(w, '"');
    static const char* named[32] = {
        NULL, NULL,  NULL,  NULL, NULL, NULL, NULL, NULL, "\\b", "\\t", "\\n",
        NULL, "\\f", "\\r", NULL, NULL, NULL, NULL, NULL, NULL,  NULL,  NULL,
        NULL, NULL,  NULL,  NULL, NULL, NULL, NULL, NULL, NULL,  NULL,
    };
    static const char hd[] = "0123456789abcdef";
    /* run-batched (the #352 emit_dq shape): clean spans ride one
     * wr_put each — per-byte wr_byte calls were 14% of the json
     * write lane's leaf samples (yeptris#739) */
    uint32_t run = 0;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c >= 0x20 && c != '"' && c != '\\') {
            run++;
            continue;
        }
        if (run) {
            wr_put(w, p + i - run, run);
            run = 0;
        }
        if (c < 32 && named[c] != NULL) {
            wr_put(w, named[c], 2);
        } else if (c == '"' || c == '\\') {
            wr_byte(w, '\\');
            wr_byte(w, (char)c);
        } else {
            char hex[6] = {'\\', 'u', '0', '0', hd[(c >> 4) & 0xf], hd[c & 0xf]};
            wr_put(w, hex, 6);
        }
    }
    if (run) {
        wr_put(w, p + n - run, run);
    }
    wr_byte(w, '"');
}

/* The fused quote + verbatim + quote write for a string the parse-time
 * fact bit proved JSON-clean (no '"', no '\', no C0 — the #352 law's
 * JSON twin, yeptris#739): the escape loop's per-byte dispatch and the
 * per-run wr_put bookkeeping collapse into one reservation and two
 * memcpys (the quotes sandwich one span). The fixed-window streaming
 * route declines when the whole token cannot fit the window — the
 * general loop chunks it safely (the block specialist's decline law).
 * The trust-the-count routes (grow=0, cap==0) keep wr_put's exact
 * write contract: memcpy at p+len with no capacity reasoning. Shared
 * with the flat-tape JSON write (#1815: the same raw write, same
 * reservation law — one engine). */
void emit_dq_json_raw(yep_writer* w, const char* p, uint32_t n) {
    size_t total = (size_t)n + 2;
    w->last = '"';
    if (!w->skip_col) {
        /* characters (#1490), gated: an ASCII span's columns are byte
         * counts — the JSON fast path keeps its arithmetic unless a
         * high byte rides */
        w->col += (w->doc_ascii == 1 || wr_span_ascii(p, n)) ? (int)total : 2 + wr_char_cols(p, n);
    }
    if (w->dry) {
        w->len += total;
        return;
    }
    if (w->oom) {
        w->len += total; /* a failed growth already stopped the writes */
        return;
    }
    if (w->grow && w->bounded) {
        /* the caller-buffer route: oversized is oom, counting goes on */
        if (w->len + total + 1 > w->cap) {
            wr_oom(w);
            w->len += total;
            return;
        }
    } else if (w->grow) {
        if (w->len + total + 1 > w->cap) {
            wr_grow(w, total);
            if (w->oom) {
                w->len += total; /* keep counting: the caller fails on oom */
                return;
            }
            w->reserve = w->cap - w->len - 1;
        }
    } else if (w->cap != 0 && w->len + total + 1 > w->cap) {
        emit_dq_json(w, p, n); /* the window cannot hold the token */
        return;
    }
    if (w->p == NULL) {
        w->len += total; /* the oom'd growable buffer: keep counting */
        return;
    }
    w->reserve = (size_t)total <= w->reserve ? w->reserve - total : 0;
    w->p[w->len++] = '"';
    if (n > 0) {
        memcpy(w->p + w->len, p, n);
        w->len += n;
    }
    w->p[w->len++] = '"';
    wr_maybe_flush(w);
}

/* Block scalar header hints, in libyaml's write_block_scalar_hints
 * order: the explicit indentation digit FIRST when the body opens on a
 * space or a break (the pad is ambiguous then), then the chomping
 * indicator ('-' strip / '+' keep / none clip). libyaml/Psych write
 * `|2-`, never `|-2`. */
static void emit_block_hints(yep_writer* w, const char* p, uint32_t len) {
    uint32_t trail = 0;
    while (trail < len && p[len - 1 - trail] == '\n') {
        trail++;
    }
    uint32_t body = len - trail;
    /* the digit spells the pad (#903: '2' at the default indent, the
     * caller's level otherwise; F6MC's leading-blank folded bodies) */
    if (body > 0 && (p[0] == ' ' || p[0] == '\n')) {
        wr_byte(w, (char)('0' + w->indent));
    }
    if (trail == 0) {
        wr_byte(w, '-');
    } else if (trail > 1) {
        wr_byte(w, '+');
    }
}

/* Literal block: header at the cursor, body lines at parent_col+indent.
 * The explicit indicator spells the pad when it is ambiguous because
 * the pad is defined as parent_col+indent everywhere (the contract
 * that keeps it valid; indent=2 gives the historical '2'). */
static void emit_literal(yep_writer* w, const yep_dnode* n, int parent_col) {
    yep_view vdec = wv(w, n->value);
    const char* p = (const char*)vdec.p;
    uint32_t len = vdec.len;
    uint32_t trail = 0;
    while (trail < len && p[len - 1 - trail] == '\n') {
        trail++;
    }
    uint32_t body = len - trail;
    wr_byte(w, '|');
    /* libyaml's indicator rules (#290 family 4): the explicit indent
     * appears when the first body line starts with a space or is
     * blank — the base indent is unambiguous otherwise (the pad is
     * parent_col+indent by contract) — and precedes the chomp mark */
    emit_block_hints(w, p, len);
    wr_byte(w, '\n');
    int pad = parent_col + w->indent;
    wr_indent(w, pad);
    /* the body in LINES: each line is one break-free put (the per-byte
     * loop paid wr_byte's bookkeeping once per byte — a literal body is
     * the one place the emitter copies long raw spans one byte at a
     * time). Bytes and indent law exactly the loop's: the break writes,
     * then a following blank line rides unpadded, anything else re-pads. */
    for (uint32_t i = 0; i < body;) {
        uint32_t j = i;
        while (j < body && p[j] != '\n') {
            j++;
        }
        if (j > i) {
            wr_put_nonl(w, p + i, j - i);
        }
        if (j >= body) {
            break;
        }
        wr_byte(w, '\n');
        if (j + 1 < body && p[j + 1] != '\n') {
            wr_indent(w, pad);
        }
        i = j + 1;
    }
    /* The keep spelling writes exactly the parsed trailing breaks:
     * written N reads N. (The round-32 extra break for tab-carrying
     * ws-only last lines compensated a READER bug -- the tab-content
     * arm consumed its line's own break without counting it toward
     * trailing -- and the reader counts it now; the compensation made
     * every pass GROW one break.) */
    for (uint32_t i = 0; i < trail; i++) {
        wr_byte(w, '\n');
    }
}

/* Folded block scalar: header at the cursor, folded body lines at
 * parent_col+indent. libyaml's write_folded_scalar law (emitter.c):
 * content breaks are written as breaks (a break after a non-empty
 * line gains an extra break when the next line is not blank — that is
 * how a blank line stays a blank line), and an interior single space
 * on a line whose column is past best_width folds into a break and
 * re-indent (the space is consumed). Column accounting is the
 * writer's own (wr_* primitives count characters like libyaml), so
 * the fold decision reads w->col exactly where libyaml reads
 * emitter->column. */
static void emit_folded(yep_writer* w, const yep_dnode* n, int parent_col) {
    yep_view vdec = wv(w, n->value);
    const char* p = (const char*)vdec.p;
    uint32_t len = vdec.len;
    wr_byte(w, '>');
    emit_block_hints(w, p, len);
    wr_byte(w, '\n');
    int pad = parent_col + w->indent;
    int fold_width = w->best_width;
    int breaks = 1;
    int leading_spaces = 1;
    uint32_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char)p[i];
        if (c == '\n') {
            if (!breaks && !leading_spaces) {
                uint32_t k = i;
                while (k < len && p[k] == '\n') {
                    k++;
                }
                /* a following blank or end-of-value keeps the break
                 * single; any other content line gains the extra
                 * break that preserves the blank line */
                if (k < len && p[k] != ' ' && p[k] != '\t' && p[k] != '\n') {
                    wr_byte(w, '\n');
                }
            }
            wr_byte(w, '\n');
            breaks = 1;
            i++;
            continue;
        }
        if (breaks) {
            wr_indent(w, pad);
            leading_spaces = (c == ' ' || c == '\t');
            breaks = 0;
        }
        if (c == ' ' && (i + 1 >= len || p[i + 1] != ' ') && w->col > fold_width) {
            wr_byte(w, '\n');
            wr_indent(w, pad);
            i++;
            continue;
        }
        uint32_t cw = 1;
        if (c >= 0x80) {
            /* one UTF-8 character: the column counts characters */
            cw = (c & 0xE0u) == 0xC0u   ? 2u
                 : (c & 0xF0u) == 0xE0u ? 3u
                 : (c & 0xF8u) == 0xF0u ? 4u
                                        : 1u;
            if (i + cw > len) {
                cw = len - i;
            }
        }
        wr_put_nonl(w, p + i, cw);
        i += cw;
    }
}

/* Canonical scalar (13B): typed words and numbers plain, everything
 * else double-quoted; floats re-print through the shortest printer so
 * canonical output is a fixed point (parse of canonical re-prints
 * identically — the byte-stability gate). The DOM stores only the tag
 * + source text, so the typed arms re-derive the VALUE from the
 * resolver's own tables (#937): the bool table decides true/false
 * (the old length guess spelled every non-4-char true-word false), the
 * int decode spells JSON-unspellable forms (0x1F/0o7) in decimal, and
 * the inf/nan words ride quoted in JSON mode (no JSON infinity). */
static int json_int_token(const char* p, uint32_t n) {
    /* the strict JSON int token: -?(0|[1-9][0-9]*) — leading zeros
     * and a '+' are YAML-spellable but not JSON (those decode) */
    uint32_t i = 0;
    if (i < n && p[0] == '-') {
        i = 1;
    }
    if (i >= n) {
        return 0;
    }
    if (p[i] == '0') {
        return i + 1 == n;
    }
    for (uint32_t k = i; k < n; k++) {
        if (p[k] < '0' || p[k] > '9') {
            return 0;
        }
    }
    return 1;
}

/* The strict JSON number token: -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?.
 * The float arm's source-text rule for a token whose double is non-finite
 * (a decimal that overflows: JSON has no infinity, and the token itself is
 * the only value-true strict-JSON image — JSON.parse reads it as Infinity). */
static int json_number_token(const char* p, uint32_t n) {
    uint32_t i = 0;
    if (i < n && p[i] == '-') {
        i++;
    }
    if (i >= n) {
        return 0;
    }
    if (p[i] == '0') {
        i++;
    } else if (p[i] >= '1' && p[i] <= '9') {
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    } else {
        return 0;
    }
    if (i < n && p[i] == '.') {
        i++;
        if (i >= n || p[i] < '0' || p[i] > '9') {
            return 0;
        }
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    }
    if (i < n && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        if (i < n && (p[i] == '+' || p[i] == '-')) {
            i++;
        }
        if (i >= n || p[i] < '0' || p[i] > '9') {
            return 0;
        }
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    }
    return i == n;
}

static void emit_canonical_scalar(yep_writer* w, const yep_dnode* n) {
    yep_view vdec = wv(w, n->value);
    const char* p = (const char*)vdec.p;
    uint32_t len = vdec.len;
    if (n->tag.len == 0) {
        switch (n->tag_id) {
        case YEPTRIS_TAG_NULL:
            if (w->json) {
                wr_put(w, "null", 4);
            } else {
                wr_put(w, "~", 1);
            }
            return;
        case YEPTRIS_TAG_BOOL: {
            int bv = yep_tag_bool_value(p, len);
            if (bv < 0) {
                break; /* not a bool word: quoted (the resolver only
                          tags the table's words; defense) */
            }
            wr_put(w, bv ? "true" : "false", bv ? 4u : 5u);
            return;
        }
        case YEPTRIS_TAG_FLOAT: {
            const char* word = yep_tag_float_word(p, len);
            if (word != NULL) {
                uint32_t wl = (uint32_t)strlen(word);
                if (w->json) {
                    /* the inf/nan words are punctuation-only constants:
                     * the fused raw write is safe without any scan */
                    emit_dq_json_raw(w, word, wl);
                } else {
                    wr_put(w, word, wl);
                }
                return;
            }
            char buf[40];
            char* end = NULL;
            char tmp[40];
            uint32_t tl = len < sizeof(tmp) - 1 ? len : (uint32_t)sizeof(tmp) - 1;
            memcpy(tmp, p, tl);
            tmp[tl] = '\0';
            double d = strtod(tmp, &end);
            if (end != NULL && *end == '\0' && end != tmp) {
                int nf = yep_d2s_nonfinite(d, buf);
                if (nf > 0) {
                    /* the finite printers refuse a non-finite value:
                     * canonical YAML writes the word plain (value-true);
                     * JSON keeps a JSON-number token's source text
                     * ("2e999" — JSON.parse reads it as Infinity, and
                     * the image stays strict JSON and a fixed point),
                     * while any other text (a decoder's "Infinity")
                     * falls through to quoting */
                    if (!w->json) {
                        wr_put(w, buf, (uint32_t)nf);
                        return;
                    }
                    if (json_number_token(p, len)) {
                        wr_put(w, p, len);
                        return;
                    }
                    break; /* not a JSON number: quoted */
                }
                /* JSON floats carry the json-gem byte shape so
                 * JSON.generate round trips stay byte-identical
                 * (yeptris#651); YAML keeps the shortest shape. */
                int wl = w->json ? yep_d2s_json(d, buf) : yep_d2s_shortest(d, buf);
                wr_put(w, buf, (uint32_t)wl);
                return;
            }
            break; /* unparseable view: fall through to quoting */
        }
        case YEPTRIS_TAG_INT:
            if (!w->json || json_int_token(p, len)) {
                /* YAML keeps the source text (stable, lossless); JSON
                 * keeps JSON-number-shaped text (big ints stay exact) */
                wr_put(w, p, len);
                return;
            }
            {
                int compat = w->resolver == yep_resolver_compat11();
                int64_t v;
                if (yep_tag_int64(p, len, compat, &v) == 0) {
                    char buf[24];
                    int nl = snprintf(buf, sizeof buf, "%lld", (long long)v);
                    wr_put(w, buf, (uint32_t)nl);
                    return;
                }
            }
            break; /* undecodable int text: quoted keeps JSON valid */
        default:
            break;
        }
    }
    if (w->json) {
        /* the parse-time fact bit (#739): a JSON builder-proven clean
         * span skips the escape loop for the fused quote+memcpy+quote
         * write; 0 (YAML-built, mutation-built, tape-decoded-dirty)
         * keeps the byte loop — derive means derive */
        if (n->json_clean) {
            emit_dq_json_raw(w, p, len);
        } else {
            emit_dq_json(w, p, len);
        }
    } else {
        emit_dq(w, p, len);
    }
}

/* The fidelity-mode emission route for one scalar (#352): the dry
 * pass derives it exactly once; the wet pass consumes the recorded
 * byte and skips the multiline/blockable/safety analysis entirely. */
enum { YEP_SC_NOTHING = 0, YEP_SC_PLAIN, YEP_SC_SQ, YEP_SC_DQ, YEP_SC_LITERAL, YEP_SC_TILDE };
/* psych_yaml additions (appended so the existing codes keep their values) */
enum { YEP_SC_FOLDED = 7, YEP_SC_SQ_TAGGED = 8 };
#define YEP_SC_MEMO_MIN 32u /* bytes; derive-below, memoize-above */

/* U+0085 is a break (only its \\N escape is byte-stable), U+FEFF raw is
 * the BOM (re-parse would strip it), U+2028/29 plus the
 * noncharacters are their twins, and (#1881) so is the content CR: content
 * carrying any of these forces
 * the double-quoted route BEFORE the plain fast path can take it (the
 * nightly's fuzz_roundtrip crashers). The NEL scan matches the UTF-8
 * PAIR only — a lone 0x85 is a continuation byte (U+315B = E3 85 9B).
 * The block map's explicit-key promotion consults the same predicate:
 * a key whose content demotes to DQ re-parses as a QUOTED key and must
 * ride simple, or round two's render differs (the nightly's round 118). */

/* The block_allowed facts of one multiline span (#1264's family-A control)
 * in ONE SWAR pass: nonws (a byte that is neither a blank nor a break),
 * has_cr, and space_break — a blank immediately before a break, byte to
 * byte across the word edges. Eight bytes a step, the tail on the byte
 * loop, and every read inside [p, p + n). The per-byte walk was the whole
 * derive cost of a literal-styled value — its content IS the document's
 * long text (scalar-heavy's `b: |` members paid ~70 decisions a member on
 * every serialize). OUT OF LINE like every other SWAR helper in this file:
 * inlined, the word loop widens the caller's frame (the wr_span_ascii
 * law). */
typedef struct wr_block_facts {
    int nonws;
    int has_cr;
    int space_break;
} wr_block_facts;

static wr_block_facts WR_NOINLINE wr_block_scan(const char* p, uint32_t n) {
    const uint64_t ONES = 0x0101010101010101ull;
    const uint64_t F = YEP_SWAR_FLAGS;
    uint64_t nonws = 0, cr = 0, sbrk = 0, prev_blank = 0;
    uint32_t i = 0;
    while (i + 8 <= n) {
        uint64_t w = yep_load_le64(p + i);
        uint64_t blank = yep_swar_eq8(w, ONES * ' ') | yep_swar_eq8(w, ONES * '\t');
        uint64_t r = yep_swar_eq8(w, ONES * '\r');
        uint64_t brk = yep_swar_eq8(w, ONES * '\n') | r;
        nonws |= ~(blank | brk) & F;
        cr |= r;
        sbrk |= blank & (brk >> 8);           /* byte i a blank, byte i + 1 a break */
        sbrk |= (prev_blank >> 56) & brk & F; /* the word edge: lane 7 meets lane 0 */
        prev_blank = blank;
        i += 8;
    }
    wr_block_facts f;
    f.nonws = nonws != 0;
    f.has_cr = cr != 0;
    f.space_break = sbrk != 0;
    /* the edge between the last word and the tail's first byte */
    if (i < n && (prev_blank >> 63) != 0 && (p[i] == '\n' || p[i] == '\r')) {
        f.space_break = 1;
    }
    for (; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        int b = (c == ' ' || c == '\t');
        int k = (c == '\n' || c == '\r');
        if (!b && !k) {
            f.nonws = 1;
        }
        if (c == '\r') {
            f.has_cr = 1;
        }
        if (b && i + 1 < n && (p[i + 1] == '\n' || p[i + 1] == '\r')) {
            f.space_break = 1;
        }
    }
    return f;
}

/* ---- Psych YAMLTree scalar-style parity (yeptris_emit_options.
 * psych_yaml) --------------------------------------------------
 * A string scalar's style is Psych's visit_String law
 * (psych/visitors/yaml_tree.rb) followed by libyaml's analyze /
 * select degradation (libyaml emitter.c). The helpers below answer
 * the visit_String predicates over bytes; psych_str_route composes
 * them and applies the degradation order:
 *     PLAIN -> SQ when plain is not allowed
 *     SQ    -> DQ when !single_quoted_allowed
 *     LITERAL/FOLDED -> DQ when !block_allowed, in flow, or in a
 *                       simple key
 *     simple key + multiline (any break) -> DQ
 */
static int psych_word_byte(unsigned char c) {
    /* Ruby [[:word:]] at a leading byte: ASCII alnum / '_', or a
     * non-ASCII byte (a Unicode letter/digit start) */
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_' ||
           c >= 0x80;
}

/* /^[^[:word:]][^"]*$/ */
static int psych_head_nonword(const char* p, uint32_t len) {
    if (len == 0 || psych_word_byte((unsigned char)p[0])) {
        return 0;
    }
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] == '"') {
            return 0;
        }
    }
    return 1;
}

/* /\A0[0-7]*[89]/ — the octal-looking-with-8/9 rule */
static int psych_octalish(const char* p, uint32_t len) {
    if (len < 2 || p[0] != '0') {
        return 0;
    }
    uint32_t i = 1;
    while (i < len && p[i] >= '0' && p[i] <= '7') {
        i++;
    }
    return i < len && (p[i] == '8' || p[i] == '9');
}

static int psych_ieq(const char* p, uint32_t len, const char* lit) {
    uint32_t n = (uint32_t)strlen(lit);
    if (n != len) {
        return 0;
    }
    for (uint32_t i = 0; i < n; i++) {
        unsigned char a = (unsigned char)p[i];
        unsigned char b = (unsigned char)lit[i];
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a + 32);
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b + 32);
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

/* the visit_String prefix class: [[:alpha:]]_[:space:]!@#$%^&*(){}<>|/\~;= */
static int psych_tok_class(unsigned char c) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80) {
        return 1;
    }
    if (c == '_' || c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
        return 1;
    }
    switch (c) {
    case '!':
    case '@':
    case '#':
    case '$':
    case '%':
    case '^':
    case '&':
    case '*':
    case '(':
    case ')':
    case '{':
    case '}':
    case '<':
    case '>':
    case '|':
    case '/':
    case '\\':
    case '~':
    case ';':
    case '=':
        return 1;
    default:
        return 0;
    }
}

/* string.match?(%r{^[^\d.:-]?[[:alpha:]_\s!@#$%\^&*(){}<>|/\\~;=]+}) or /\n/ */
static int psych_tok_first(const char* p, uint32_t len) {
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] == '\n') {
            return 1;
        }
    }
    if (len == 0) {
        return 0;
    }
    if (psych_tok_class((unsigned char)p[0])) {
        return 1; /* the optional atom backtracks to empty */
    }
    unsigned char c = (unsigned char)p[0];
    if ((c >= '0' && c <= '9') || c == '.' || c == ':' || c == '-') {
        return 0;
    }
    return len > 1 && psych_tok_class((unsigned char)p[1]);
}

static int psych_is_hex(unsigned char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* INTEGER_LEGACY = /^(?:[-+]?0b[_,]*[0-1][0-1_,]*|[-+]?0[_,]*[0-7][0-7_,]*
 *   |[-+]?(?:0|[1-9](?:[0-9]|,[0-9]|_[0-9])*)|[-+]?0x[_,]*[0-9a-fA-F][0-9a-fA-F_,]*)$/ */
static int psych_is_int_legacy(const char* p, uint32_t len) {
    uint32_t i = 0;
    if (i < len && (p[i] == '-' || p[i] == '+')) {
        i++;
    }
    if (i >= len) {
        return 0;
    }
    if (p[i] != '0') {
        if (p[i] < '1' || p[i] > '9') {
            return 0;
        }
        uint32_t j = i + 1;
        while (j < len) {
            if (p[j] >= '0' && p[j] <= '9') {
                j++;
                continue;
            }
            if ((p[j] == ',' || p[j] == '_') && j + 1 < len && p[j + 1] >= '0' && p[j + 1] <= '9') {
                j += 2;
                continue;
            }
            break;
        }
        return j == len;
    }
    if (i + 1 == len) {
        return 1; /* "0" */
    }
    if (p[i + 1] == 'b') {
        uint32_t j = i + 2;
        while (j < len && (p[j] == ',' || p[j] == '_')) {
            j++;
        }
        if (j >= len || (p[j] != '0' && p[j] != '1')) {
            return 0;
        }
        j++;
        while (j < len && (p[j] == '0' || p[j] == '1' || p[j] == ',' || p[j] == '_')) {
            j++;
        }
        return j == len;
    }
    if (p[i + 1] == 'x') {
        uint32_t j = i + 2;
        while (j < len && (p[j] == ',' || p[j] == '_')) {
            j++;
        }
        if (j >= len || !psych_is_hex((unsigned char)p[j])) {
            return 0;
        }
        j++;
        while (j < len && (psych_is_hex((unsigned char)p[j]) || p[j] == ',' || p[j] == '_')) {
            j++;
        }
        return j == len;
    }
    /* old octal [-+]?0[_,]*[0-7][0-7_,]* */
    uint32_t j = i + 1;
    while (j < len && (p[j] == ',' || p[j] == '_')) {
        j++;
    }
    if (j >= len || p[j] < '0' || p[j] > '7') {
        return 0;
    }
    j++;
    while (j < len && ((p[j] >= '0' && p[j] <= '7') || p[j] == ',' || p[j] == '_')) {
        j++;
    }
    return j == len;
}

/* FLOAT = /^(?:[-+]?([0-9][0-9_,]*)?\.[0-9]*([eE][-+][0-9]+)?)$/ (a bare
 * "." / "+." is returned as a String by tokenize's own guard) */
static int psych_is_float(const char* p, uint32_t len) {
    uint32_t i = 0;
    if (i < len && (p[i] == '-' || p[i] == '+')) {
        i++;
    }
    uint32_t int_len = 0;
    if (i < len && p[i] >= '0' && p[i] <= '9') {
        i++;
        int_len = 1;
        while (i < len && ((p[i] >= '0' && p[i] <= '9') || p[i] == '_' || p[i] == ',')) {
            i++;
            int_len++;
        }
    }
    if (i >= len || p[i] != '.') {
        return 0;
    }
    i++;
    uint32_t frac_len = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9') {
        i++;
        frac_len++;
    }
    if (int_len == 0 && frac_len == 0) {
        return 0; /* "." and "+." are strings */
    }
    if (i < len && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        if (i >= len || (p[i] != '-' && p[i] != '+')) {
            return 0;
        }
        i++;
        uint32_t es = i;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
        if (i == es) {
            return 0;
        }
    }
    return i == len;
}

/* sexagesimal ^[-+]?[0-9][0-9_]*(:[0-5]?[0-9]){1,2}$ and its float
 * twin ending \.[0-9_]*$ */
static int psych_is_sexagesimal(const char* p, uint32_t len) {
    uint32_t i = 0;
    if (i < len && (p[i] == '-' || p[i] == '+')) {
        i++;
    }
    if (i >= len || p[i] < '0' || p[i] > '9') {
        return 0;
    }
    i++;
    while (i < len && ((p[i] >= '0' && p[i] <= '9') || p[i] == '_')) {
        i++;
    }
    int groups = 0;
    while (i < len && p[i] == ':') {
        if (groups == 2) {
            return 0;
        }
        i++;
        if (i + 1 < len && p[i] >= '0' && p[i] <= '5' && p[i + 1] >= '0' && p[i + 1] <= '9') {
            i += 2;
        } else if (i < len && p[i] >= '0' && p[i] <= '9') {
            i += 1;
        } else {
            return 0;
        }
        groups++;
    }
    if (groups == 0) {
        return 0;
    }
    if (i < len && p[i] == '.') {
        i++;
        while (i < len && ((p[i] >= '0' && p[i] <= '9') || p[i] == '_')) {
            i++;
        }
    }
    return i == len;
}

/* TIME / date: the ISO date (YYYY-M(M)-D(D)) and the timestamp shape
 * tokenize resolves to Time/Date (a non-String) */
static int psych_is_time_or_date(const char* p, uint32_t len) {
    uint32_t i = 0;
    int neg = 0;
    if (i < len && p[i] == '-') {
        neg = 1;
        i++;
    }
    uint32_t ds = i;
    while (i < len && p[i] >= '0' && p[i] <= '9' && i - ds < 5) {
        i++;
    }
    if (i - ds != 4 || i >= len || p[i] != '-') {
        return 0;
    }
    i++;
    int m = 0, ml = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9' && ml < 2) {
        m = m * 10 + (p[i] - '0');
        i++;
        ml++;
    }
    if (ml == 0 || i >= len || p[i] != '-') {
        return 0;
    }
    i++;
    int dd = 0, dl = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9' && dl < 2) {
        dd = dd * 10 + (p[i] - '0');
        i++;
        dl++;
    }
    if (dl == 0 || m < 1 || m > 12 || dd < 1 || dd > 31) {
        return 0;
    }
    if (i == len) {
        return !neg; /* the bare date (Date.strptime) */
    }
    /* timestamp: (T|t|\s+)HH:MM:SS(.frac)?(\s*(Z|[-+]\d{1,2}(:?\d\d)?))? */
    if (p[i] == 'T' || p[i] == 't') {
        i++;
    } else if (p[i] == ' ' || p[i] == '\t') {
        while (i < len && (p[i] == ' ' || p[i] == '\t')) {
            i++;
        }
    } else {
        return 0;
    }
    int hl = 0;
    while (i < len && p[i] >= '0' && p[i] <= '9' && hl < 2) {
        i++;
        hl++;
    }
    if (hl == 0 || i + 5 >= len || p[i] != ':' || p[i + 3] != ':') {
        return 0;
    }
    for (uint32_t k = 1; k <= 4; k++) {
        if (k == 2) {
            continue;
        }
        if (p[i + k] < '0' || p[i + k] > '9') {
            return 0;
        }
    }
    i += 6;
    if (i < len && p[i] == '.') {
        i++;
        while (i < len && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    }
    while (i < len && (p[i] == ' ' || p[i] == '\t')) {
        i++;
    }
    if (i == len) {
        return 1;
    }
    if (p[i] == 'Z') {
        return i + 1 == len;
    }
    if (p[i] == '+' || p[i] == '-') {
        i++;
        int tl = 0;
        while (i < len && p[i] >= '0' && p[i] <= '9' && tl < 2) {
            i++;
            tl++;
        }
        if (tl == 0) {
            return 0;
        }
        if (i < len && p[i] == ':') {
            i++;
        }
        int ul = 0;
        while (i < len && p[i] >= '0' && p[i] <= '9' && ul < 2) {
            i++;
            ul++;
        }
        return i == len && (ul == 0 || ul == 2);
    }
    return 0;
}

/* Psych::ScalarScanner#tokenize: "does the token stay a String?" */
static int psych_tokenize_is_string(const char* p, uint32_t len) {
    if (len == 0) {
        return 0; /* nil */
    }
    if (psych_tok_first(p, len)) {
        if (len > 5) {
            return 1;
        }
        unsigned char c0 = (unsigned char)p[0];
        unsigned char l0 = (c0 >= 'A' && c0 <= 'Z') ? (unsigned char)(c0 + 32) : c0;
        if (l0 != 'y' && l0 != 't' && l0 != 'o' && l0 != 'n' && l0 != 'f' && l0 != '~') {
            return 1;
        }
        if (len == 1 && p[0] == '~') {
            return 0; /* nil */
        }
        if (psych_ieq(p, len, "null")) {
            return 0;
        }
        if (psych_ieq(p, len, "yes") || psych_ieq(p, len, "true") || psych_ieq(p, len, "on")) {
            return 0;
        }
        if (psych_ieq(p, len, "no") || psych_ieq(p, len, "false") || psych_ieq(p, len, "off")) {
            return 0;
        }
        return 1;
    }
    if (psych_is_time_or_date(p, len)) {
        return 0;
    }
    if (psych_ieq(p, len, ".inf") || psych_ieq(p, len, "+.inf") || psych_ieq(p, len, "-.inf") ||
        psych_ieq(p, len, ".nan")) {
        return 0;
    }
    if (len >= 2 && p[0] == ':') {
        return 0; /* a Symbol */
    }
    if (psych_is_sexagesimal(p, len)) {
        return 0;
    }
    if (psych_is_float(p, len)) {
        return 0;
    }
    if (psych_is_int_legacy(p, len)) {
        return 0;
    }
    return 1;
}

/* libyaml's block_allowed for one scalar (analyze_scalar): non-empty
 * content, no trailing space, no CR, no blank before a break, no
 * special characters (the caller already routed specials to DQ). */
static int psych_block_allowed(const char* p, uint32_t len) {
    if (len == 0) {
        return 0;
    }
    unsigned char last = (unsigned char)p[len - 1];
    if (last == ' ' || last == '\t') {
        return 0;
    }
    wr_block_facts bf = wr_block_scan(p, len);
    return bf.nonws && !bf.has_cr && !bf.space_break;
}

/* The Psych string-style route for one scalar (tag str, no explicit
 * tag, psych_yaml set): visit_String selection, then libyaml's
 * select_scalar_style degradation. */
static uint8_t psych_str_route(yep_writer* w, const char* p, uint32_t len, int as_key) {
    /* libyaml's special characters (TAB included) disarm every style
     * but DQ; the engine's dq-forced scan covers everything but TAB */
    if (yep_scan_dq_forced(p, len) || (len > 0 && memchr(p, '\t', len) != NULL)) {
        return YEP_SC_DQ;
    }
    int has_nl = 0;
    int internal_nl = 0; /* /\n(?!\Z)/: any newline not at the very end */
    for (uint32_t i = 0; i < len; i++) {
        if (p[i] == '\n') {
            has_nl = 1;
            if (i != len - 1) {
                internal_nl = 1;
            }
        }
    }
    int multiline = has_nl;
    uint8_t style;
    if (len == 0) {
        style = YEP_SC_SQ; /* tokenize("") -> nil */
    } else if (internal_nl) {
        style = YEP_SC_LITERAL;
    } else if (len == 2 && p[0] == '<' && p[1] == '<') {
        style = YEP_SC_SQ_TAGGED;
    } else if (len == 1 && (p[0] == 'y' || p[0] == 'Y' || p[0] == 'n' || p[0] == 'N')) {
        style = YEP_SC_DQ;
    } else if (w->psych_line_width >= 0 && len > (uint32_t)w->psych_line_width) {
        style = YEP_SC_FOLDED;
    } else if (psych_head_nonword(p, len)) {
        style = YEP_SC_DQ;
    } else if (!psych_tokenize_is_string(p, len) || psych_octalish(p, len)) {
        style = YEP_SC_SQ;
    } else {
        style = YEP_SC_PLAIN;
    }
    if (as_key && multiline) {
        return YEP_SC_DQ; /* simple_key_context && multiline */
    }
    if (style == YEP_SC_PLAIN) {
        int allowed = (len > 0 && yep_style_plain_safe(p, len));
        if (allowed && w->in_flow) {
            /* flow_plain_allowed: the flow indicators disarm PLAIN */
            for (uint32_t i = 0; i < len; i++) {
                switch (p[i]) {
                case ',':
                case '?':
                case '[':
                case ']':
                case '{':
                case '}':
                case ':':
                    allowed = 0;
                    break;
                default:
                    break;
                }
                if (!allowed) {
                    break;
                }
            }
        }
        if (!allowed) {
            style = YEP_SC_SQ; /* block/flow plain not allowed */
        }
        if (len == 0 && (w->in_flow || as_key)) {
            style = YEP_SC_SQ;
        }
    }
    if (style == YEP_SC_SQ && !writer_sq_allowed(p, len)) {
        style = YEP_SC_DQ;
    }
    if ((style == YEP_SC_LITERAL || style == YEP_SC_FOLDED) &&
        (!psych_block_allowed(p, len) || w->in_flow || as_key)) {
        style = YEP_SC_DQ;
    }
    return style;
}

/* The flow arm below is a per-byte switch ON PURPOSE (#904 item 4's
 * measured skip): the stopset SIMD kernel variant was measured at
 * ~+3% median on flow-json emit (the only shape that enters the arm;
 * 4-sample A/B, build-bench harness) — under the ledger's ~5% bar for
 * touching the hot derive path, and within run noise under a loaded
 * machine. PERF-LEDGER carries the numbers. */
static uint8_t sc_route(yep_writer* w, const char* p, uint32_t len, int as_key, uint8_t sty_in,
                        int has_tag, int no_exotic, int plain_fact, int psych_str, int psych_null) {
    /* psych_yaml: a string scalar (no explicit tag) takes Psych's
     * visit_String style and libyaml's degradation, overriding the
     * recorded/built style (the dump lane's Psych parity); a null
     * scalar is Psych's empty scalar (nothing after "a:" / "-") */
    if (w->psych_yaml && psych_str) {
        return psych_str_route(w, p, len, as_key);
    }
    if (w->psych_yaml && psych_null) {
        return YEP_SC_NOTHING;
    }
    /* DQ-preservation rides the recorded style (#352 tail cell): a
     * scalar recorded double-quoted at parse stays double-quoted at
     * emit, and ANY rides the switch's default arm — for sty_in 3 and
     * 0 every route below returns YEP_SC_DQ (the dq-forced check, the
     * flow indicator arm, the switch's default), so the body's walks
     * (the dq-forced rescan, the per-scalar flow indicator loop, the
     * multiline memchr + blockable walk) are dead work on the
     * DQ-heavy cells. Recorded style answers; no re-scan. */
    if (sty_in == 3 || sty_in == 0) {
        if (!w->prefer_single_quotes) {
            return YEP_SC_DQ;
        }
        /* #203: prefer_single_quotes falls through — the shared
         * dq-forced / flow-indicator arms run, then the prefer arm
         * below answers the single-quoted route. */
    }
    /* the parse-time fact bits (#352 lanes 2-3): a dnode verified clean
     * of the dq-forced set skips that rescan, and a verified plain-safe
     * span skips the safety walk — 0 (mutation-built or JSON classes)
     * keeps the derive */
    if (!no_exotic && yep_scan_dq_forced(p, len)) {
        return YEP_SC_DQ;
    }
    if (w->in_flow && len > 0) {
        /* flow context: the indicators TERMINATE a plain scalar — a
         * raw ']' inside "{}" re-parses as a stray close (the
         * nightly's "555555ta]" explicit-key crasher). Per-byte switch
         * ON PURPOSE: the stopset kernel variant measured under the
         * skip bar (the comment above; PERF-LEDGER has the numbers). */
        for (uint32_t k = 0; k < len; k++) {
            switch (p[k]) {
            case ',':
            case '[':
            case ']':
            case '{':
            case '}':
            case '"':  /* flips the flow scanner into quoted mode */
            case '\\': /* opens an escape sequence there */
            case '\'': /* opens flow single-quote mode */
            case '!':  /* a tag indicator everywhere — "a!%!!a" rode
                        * plain inside a flow-rendered explicit key and
                        * the re-parse died in tag scanning (the
                        * nightly's run 38139449828) */
            case '&':  /* an anchor indicator — "&)J" inside a
                        * flow-rendered explicit key opened an anchor
                        * scan on ')' and the re-parse died ("did not
                        * find expected alphabetic or numeric
                        * character"; the nightly's run 38250474732) */
            case '*':  /* the alias twin of '&' */
            case ':':  /* a separating ':' — "{a: b : c}" died at the
                        * second ':' (the completed-pair law, catch 60);
                        * the nightly's run 38255134508 */
            case '?':  /* the explicit-key twin of ':' */
                return YEP_SC_DQ;
            default:
                break;
            }
        }
    }
    if (w->prefer_single_quotes && (sty_in == 3 || sty_in == 0)) {
        /* #203: prefer_single_quotes — a scalar the default routing
         * double-quotes takes the style-1 arm's single-quoted
         * eligibility law: a simple scalar (no control byte) rides
         * single-quoted, a multiline value only where libyaml's
         * single_quoted_allowed permits (not a key, not flow). It is
         * never promoted to plain. */
        int prefer_multiline = (len > 0 && yep_span_has(p, len, '\n'));
        if (!prefer_multiline) {
            for (uint32_t i = 0; i < len; i++) {
                if ((unsigned char)p[i] < 0x20 || (unsigned char)p[i] == 0x7f) {
                    return YEP_SC_DQ;
                }
            }
            return YEP_SC_SQ;
        }
        if (!as_key && !w->in_flow && writer_sq_allowed(p, len)) {
            return YEP_SC_SQ;
        }
        return YEP_SC_DQ;
    }
    /* the plain verdict is computed AT MOST ONCE: the case-1 arm below
     * re-tests the same bytes when the head check already ran — the
     * #742 profile's second call site (every plain-UNSAFE scalar paid
     * the walk twice) */
    int plain_ok = 0;
    int plain_checked = 0;
    if ((sty_in == 1) && len > 0) {
        plain_ok = plain_fact;
        if (!plain_ok) {
            plain_ok = as_key ? yep_style_plain_key_safe(p, len) : yep_style_plain_safe(p, len);
        }
        plain_checked = 1;
        if (plain_ok) {
            return YEP_SC_PLAIN; /* plain-safe implies no breaks: memchr skipped */
        }
    }
    int multiline = (len > 0 && yep_span_has(p, len, '\n'));
    int blockable = 0;
    if (multiline && !as_key) {
        /* libyaml's block_allowed law: trailing_space (a trailing
         * blank), space_break (a blank immediately before a break) and
         * special characters kill the block forms (#1264's family-A
         * control: "x \ny" stays DQ, not `|-` with a trailing-space
         * line); the all-whitespace and CR exclusions are the
         * engine's established law. The three whole-span facts ride
         * wr_block_scan; the trailing one is the last byte's own. */
        wr_block_facts bf = wr_block_scan(p, len);
        int trailing_blank = 0;
        if (len > 0) {
            unsigned char last = (unsigned char)p[len - 1];
            trailing_blank = last == ' ' || last == '\t';
        }
        /* nonws IS "! all-whitespace": a block scalar needs content */
        blockable = bf.nonws && !bf.has_cr && !bf.space_break && !trailing_blank;
    }
    uint8_t sty = sty_in;
    if (sty == 4 || sty == 5) {
        /* BLOCK SCALARS ARE ILLEGAL IN FLOW: a flow-rendered explicit
         * key's subtree wrote `yaml: |` + literal content lines and
         * the emission could never re-parse (the nightly's run
         * 38154662070, "? !\n- name: ..." — the forced-flow key
         * subtree carried literal members). In flow, literal/folded
         * values ride DQ. */
        if (w->in_flow) {
            return YEP_SC_DQ;
        }
        if (multiline && as_key) {
            return YEP_SC_DQ;
        }
        if (multiline && blockable) {
            return YEP_SC_LITERAL;
        }
        if (multiline) {
            return YEP_SC_DQ;
        }
        if (len == 0) {
            return YEP_SC_DQ;
        }
        /* A TAGGED block scalar keeps the block form even single-line
         * (psych's !binary emits `!binary |-` + one base64 line; an
         * untagged single-line literal re-emits plain — libyaml parity,
         * the #290 family) */
        if (has_tag) {
            return YEP_SC_LITERAL;
        }
        sty = 1;
    }
    switch (sty) {
    case 1:
        if (len == 0) {
            return as_key ? YEP_SC_DQ : YEP_SC_NOTHING;
        }
        if (!plain_checked) {
            plain_ok = plain_fact;
            if (!plain_ok) {
                plain_ok = as_key ? yep_style_plain_key_safe(p, len) : yep_style_plain_safe(p, len);
            }
            plain_checked = 1;
        }
        if (plain_ok) {
            return YEP_SC_PLAIN;
        }
        if (!multiline) {
            for (uint32_t i = 0; i < len; i++) {
                if ((unsigned char)p[i] < 0x20 || (unsigned char)p[i] == 0x7f) {
                    return YEP_SC_DQ;
                }
            }
            return YEP_SC_SQ;
        }
        /* libyaml's analyze keeps single_quoted_allowed through plain
         * line breaks (only special_characters/space_break/break_space
         * kill it), so a multiline plain-unsafe VALUE rides
         * single-quoted — psych's 'x y z\n\n  ' shape (#1268). Keys
         * never go multiline-simple, and flow bodies ride the
         * breakless emit_sq, so both stay DQ. */
        if (!as_key && !w->in_flow && writer_sq_allowed(p, len)) {
            return YEP_SC_SQ;
        }
        return YEP_SC_DQ;
    case 2:
        if (!multiline) {
            return YEP_SC_SQ;
        }
        if (!as_key && !w->in_flow && writer_sq_allowed(p, len)) {
            return YEP_SC_SQ;
        }
        return YEP_SC_DQ;
    default:
        return YEP_SC_DQ;
    }
}

/* The block-side multi-line form decision (#1890) — ONE place, read by
 * both modes. Two independent reasons put a scalar on the fold walks:
 *
 *   1. WIDTH, a MODE: block_fold says block plain and single-quoted
 *      bodies fold at best_width (libyaml's walk, #903/#1257). Off means
 *      the walk's width test must never fire — a caller asking for
 *      unwrapped output gets it.
 *   2. CONTENT, DATA: a line break already IN THE VALUE is written as a
 *      multi-line scalar whatever the mode says. The flat writers copy a
 *      break raw, and a raw break is not a continuation: `k: 'a\nb'`
 *      dies at re-parse ("inconsistent indentation") while the document
 *      root `'a\nb'` re-parses as "a b" — a silent data change, in the
 *      exact shape the WASM fidelity door asks this mode for. So
 *      "unwrapped" means no WIDTH fold; the continuation indent of a
 *      break that is already in the data stays (#1268's break law).
 *
 * Keys and flow members never ride the walks: sc_route routes a
 * multiline key and a multiline flow body to DQ, and a breakless key or
 * flow body is the flat writers' own shape. */
typedef struct wr_fold_form {
    int fold;       /* 1: the scalar rides the fold walks */
    int fold_width; /* the column the walk folds past; INT_MAX = never */
} wr_fold_form;

static wr_fold_form wr_fold_decide(const yep_writer* w, const char* p, uint32_t len, int as_key) {
    wr_fold_form f;
    f.fold = 0;
    f.fold_width = INT_MAX;
    if (as_key || w->in_flow || len == 0) {
        return f;
    }
    if (w->block_fold) {
        f.fold = 1;
        f.fold_width = w->best_width;
        return f;
    }
    /* the unwrap mode pays ONE break scan per scalar, and only here —
     * the fold-on mode answered above without touching the bytes. */
    if (yep_span_has(p, len, '\n')) {
        f.fold = 1;
    }
    return f;
}

static void emit_scalar(yep_writer* w, const yep_dnode* n, int parent_col, int as_key) {
    yep_view vdec = wv(w, n->value);
    const char* p = (const char*)vdec.p;
    uint32_t len = vdec.len;
    if (w->canonical || w->json) {
        emit_canonical_scalar(w, n);
        return;
    }
    (void)0;
    const int psych_str = w->psych_yaml && n->tag.len == 0 && n->tag_id == (uint8_t)YEPTRIS_TAG_STR;
    const int psych_null =
        w->psych_yaml && n->tag.len == 0 && n->tag_id == (uint8_t)YEPTRIS_TAG_NULL;
    uint8_t route;
    /* The memo pays only for LONG scalars: the derive cost scales with
     * len (safety walk, quote scans) while the memo is a fixed store +
     * cold load — on the short scalars of table-shaped documents the
     * memo measured SLOWER than re-deriving (the #357 first artifact:
     * json-users -36%, scalar-heavy +24%). Below the threshold both
     * passes derive; the consumption-order index covers only the
     * memoized long scalars, in visit order either way. */
    if (w->sc_dec != NULL && len >= YEP_SC_MEMO_MIN) {
        if (w->dry) {
            route = sc_route(w, p, len, as_key, n->style, n->tag.len > 0, n->no_exotic, n->plain_ok,
                             psych_str, psych_null);
            w->sc_dec[w->sc_i] = route;
        } else {
            route = w->sc_dec[w->sc_i];
        }
        w->sc_i++;
    } else {
        route = sc_route(w, p, len, as_key, n->style, n->tag.len > 0, n->no_exotic, n->plain_ok,
                         psych_str, psych_null);
    }
    if (route == YEP_SC_SQ_TAGGED) {
        wr_put(w, "!!str ", 6); /* Psych visit_String's '<<' tag */
        route = YEP_SC_SQ;
    }
    switch (route) {
    case YEP_SC_NOTHING:
        if (w->flow_item) {
            /* a null flow-SEQ item must stay re-parseable: nothing
             * after '[' reads as a leading comma ("[, x]", rejected by
             * libyaml and Psych alike) — libyaml renders it '~' */
            wr_put(w, "~", 1);
            break;
        }
        /* the round-44 twin on the empty-inline spell: an anchor whose
         * name ends at ':' must never spell line-final — "k: &n:" + EOL
         * hands the scanner's riding-colon law to the NEXT line, and a
         * props/flow/block-led follower un-consumes the colon (the r358
         * artifact: "&4:- \"\": &4: " + "\n&1 ..." died at re-parse,
         * "mapping values are not allowed in this context" at the
         * stripped colon). A non-empty inline value already puts a
         * plain-led byte on the anchor's own line; the explicit-empty
         * quoted spell gives the empty twin the same follower
         * ("k: &n: ''"), and round 2 re-spells it byte-identically (the
         * quoted style is sticky). Non-scalar and block-style twins
         * keep the round-44 fail in anchor_name_unspellable. */
        if (n->anchor.len > 0) {
            yep_view av = wv(w, n->anchor);
            if (av.len > 0 && av.p[av.len - 1] == ':') {
                wr_put(w, "''", 2);
                break;
            }
        }
        break; /* an empty plain value emits as nothing (libyaml's null
                  rendering, issue #290) */
    case YEP_SC_PLAIN: {
        /* plain-safe implies no break (scan/'s walk rejects break bytes),
         * so the CONTENT arm of the decision cannot fire here — the arm
         * reads the same decision as SQ anyway: one law, both styles. */
        wr_fold_form ff = wr_fold_decide(w, p, len, as_key);
        if (ff.fold) {
            /* #903: block-context width folding; keys never fold
             * (libyaml: allow_breaks = !simple_key_context) and flow
             * members keep the flow walk */
            if (w->doc_ascii == 1 || wr_span_ascii(p, len)) {
                emit_plain_folded(w, p, len, parent_col + w->indent, ff.fold_width);
            } else {
                emit_plain_folded_mb(w, p, len, parent_col + w->indent, ff.fold_width);
            }
        } else {
            wr_put_nonl(w, p, len); /* plain-safe: no break in the span */
        }
        break;
    }
    case YEP_SC_SQ: {
        wr_fold_form ff = wr_fold_decide(w, p, len, as_key);
        if (ff.fold) {
            if (w->doc_ascii == 1 || wr_span_ascii(p, len)) {
                emit_sq_folded(w, p, len, parent_col + w->indent, ff.fold_width);
            } else {
                emit_sq_folded_mb(w, p, len, parent_col + w->indent, ff.fold_width);
            }
        } else {
            emit_sq(w, p, len);
        }
        break;
    }
    case YEP_SC_LITERAL:
        emit_literal(w, n, parent_col);
        break;
    case YEP_SC_FOLDED:
        emit_folded(w, n, parent_col);
        break;
    default: {
        /* #1923: libyaml's double-quoted fold walk — the same block-width
         * law the plain/single-quoted walks run (keys and flow members
         * keep the flat form: wr_fold_decide returns 0 for both). */
        wr_fold_form ff = wr_fold_decide(w, p, len, as_key);
        if (ff.fold && ff.fold_width != INT_MAX) {
            emit_dq_ex(w, p, len, parent_col + w->indent, ff.fold_width);
        } else {
            emit_dq(w, p, len);
        }
        break;
    }
    }
}

/* Canonical mode renames anchors to generated names (a0, a1, ...):
 * exotic source names (flow indicators inside them) cannot survive
 * flow context raw, and renaming preserves the binding semantics.
 * Deterministic by definition order -> byte-stable across roundtrips.
 * The emitter's nametab lives in yep_emitter (owner: yep_emit_run). */
/* An anchor name carrying an indicator byte rides raw fine in block
 * context (the suite's W5VH/2SXE/8XYN round-trip byte-stably), but in
 * FLOW context the bytes flip scanners or terminate the entry — and
 * anchors have no quoting syntax. Such a document has no safe flow
 * spelling: mark it unserializable; serialize fails rather than
 * emitting a form that can never re-parse (the nightly's "&\""/bang/
 * question anchor vein). */
static void wr_anchor_check(yep_writer* w, const yep_view* name) {
    if (!w->in_flow) {
        return;
    }
    for (uint32_t i = 0; i < name->len; i++) {
        switch (name->p[i]) {
        case '"':
        case '\'':
        case '!':
        case '?':
        case '&':
        case '*':
        case ',':
        case '[':
        case ']':
        case '{':
        case '}':
        case '%':
        case '@':
        case '`':
        case '#':
            w->unserializable = 1;
            return;
        default:
            break;
        }
    }
}

/* The anchor-name spell laws, shared by every anchor write path (the
 * node lead AND the line-tail props: the round-45 bonus catch -- a
 * PS-named anchor on a SEQ spelled raw through emit_props_tail and
 * the re-parse died on the normalized break). Returns nonzero when
 * the serialize must fail. */
static int anchor_name_unspellable(yep_writer* w, const yep_dnode* n) {
    yep_view chk = wv(w, n->anchor);
    if (chk.len == 0) {
        return 0;
    }
    if (chk.p[chk.len - 1] == ':') {
        /* a SCALAR keeps riding raw only when it spells INLINE
         * ("k: &n: v" is byte-stable); a BLOCK-style spell puts the
         * header where the separator should be ("&: |" -- the
         * nightly's round 44, crash-07ad9ecc) -- there is no spell:
         * fail the serialize */
        if (n->kind != 0 || n->style == 4 || n->style == 5) {
            w->unserializable = 1;
            return 1;
        }
    }
    /* a NORMALIZE-SUBJECT byte (LS/PS raw, NEL, or a hard break)
     * re-reads as a folded break: pass2 sees a broken/empty name and
     * dies. YAML has no quoted anchor names: fail the serialize. */
    for (size_t ci = 0; ci < chk.len; ci++) {
        unsigned char cb = (unsigned char)chk.p[ci];
        if (cb == '\n' || cb == '\r') {
            w->unserializable = 1;
            return 1;
        }
        if (cb == 0xC2 && ci + 1 < chk.len && (unsigned char)chk.p[ci + 1] == 0x85) {
            w->unserializable = 1; /* NEL */
            return 1;
        }
        if (cb == 0xE2 && ci + 2 < chk.len && (unsigned char)chk.p[ci + 1] == 0x80 &&
            ((unsigned char)chk.p[ci + 2] & 0xFE) == 0xA8) {
            w->unserializable = 1; /* LS/PS */
            return 1;
        }
    }
    return 0;
}

static void emit_anchor_ex(yep_emitter* em, const yep_dnode* n) {
    yep_writer* w = &em->w;
    if (n->anchor.len == 0) {
        return;
    }
    if (anchor_name_unspellable(w, n)) {
        return;
    }
    yep_view adec = wv(w, n->anchor);
    if (w->json) {
        /* JSON spells no anchors — but a name the emitter could never
         * spell still fails the entry (the "{k: &a?b v}" law) */
        wr_anchor_check(w, &adec);
        return;
    }
    wr_byte(w, '&');
    if (w->canonical) {
        uint32_t idx = yep_nametab_get(&em->canon_names, adec);
        if (idx == YEP_NAMETAB_NIL) {
            idx = em->canon_names.count;
            yep_nametab_set(&em->canon_names, adec, idx);
        }
        char name[24];
        int nl = snprintf(name, sizeof(name), "a%u", idx);
        wr_put(w, name, (uint32_t)nl);
    } else {
        wr_anchor_check(w, &adec);
        wr_put(w, (const char*)adec.p, adec.len);
    }
    wr_byte(w, ' ');
}

static void emit_alias_ex(yep_emitter* em, const yep_dnode* n) {
    yep_writer* w = &em->w;
    if (w->json) {
        /* JSON has no alias references: the projection writes null
         * (bounded — dereferencing would loop on cycles) */
        wr_put(w, "null", 4);
        return;
    }
    yep_view name_v = wv(w, n->value);
    if (w->in_flow && !w->canonical) {
        /* the alias twin of wr_anchor_check: a flow alias is spelled
         * raw and the re-parse truncates the name -- a trailing ':'
         * reads as the key/value separator there ("*n:}" names "n",
         * the block definition "n:" went unmatched: the nightly's
         * run 39021984786, "alias references an undefined anchor"
         * 3:15), and quote bytes hit the engine's flow-alias law.
         * Block aliases ride raw (2SXE/Y2GN round-trip byte-stably). */
        wr_anchor_check(w, &name_v);
        if (name_v.len > 0 && name_v.p[name_v.len - 1] == ':') {
            w->unserializable = 1;
        }
    }
    wr_byte(w, '*');
    if (w->canonical) {
        uint32_t idx = yep_nametab_get(&em->canon_names, name_v);
        char name[24];
        int nl;
        if (idx == YEP_NAMETAB_NIL) {
            nl = snprintf(name, sizeof(name), "%.*s", (int)name_v.len, (const char*)name_v.p);
        } else {
            nl = snprintf(name, sizeof(name), "a%u", idx);
        }
        wr_put(w, name, (uint32_t)nl);
    } else {
        wr_put(w, (const char*)name_v.p, name_v.len);
    }
}

/* Tag bytes outside ns-tag-char ride %XX (the parse side decodes them
 * per the URI rule — a decoded newline emitted raw was the nightly's
 * byte-instability crasher "!%0a"). Uppercase hex, libyaml's form. */
static void wr_tag_uri(yep_writer* w, const yep_view* v) {
    static const char hd[] = "0123456789ABCDEF";
    const unsigned char* p = (const unsigned char*)v->p;
    for (uint32_t i = 0; i < v->len; i++) {
        unsigned char c = p[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            c == '-' || c == ';' || c == '/' || c == '?' || c == ':' || c == '@' || c == '&' ||
            c == '=' || c == '+' || c == '$' || c == ',' || c == '.' || c == '!' || c == '~' ||
            c == '*' || c == '\'' || c == '(' || c == ')') {
            wr_byte(w, (char)c);
        } else {
            wr_byte(w, '%');
            wr_byte(w, hd[c >> 4]);
            wr_byte(w, hd[c & 0xf]);
        }
    }
}

/* Explicit tag, verbatim URI form ("!<tag:…> "). Never skipped: a
 * recorded tag always re-emits (implied-by-style skipping made the
 * roundtrip byte-unstable: plain+!!str and ""+!!str collided). */
/* The tag token without separators: the core namespace rides the
 * DEFAULT secondary handle (libyaml writes !!str, never
 * !<tag:yaml.org,2002:str>); a leading-'!' shorthand re-escapes its
 * interior bangs (a local tag's URI can carry them — re-parsed raw
 * they read as handles and the meaning flips); everything else is a
 * verbatim !<URI> wrap. Hosts pass the full core URI — the verbatim
 * shorthand "!!str" as a node tag collides with a LOCAL tag of the
 * same bytes (the binding's chevron-key dump regressed there). */
static void wr_tag_token(yep_writer* w, const yep_view* tdec) {
    static const char k_core_ns[] = "tag:yaml.org,2002:";
    if (tdec->len > sizeof(k_core_ns) - 1 &&
        memcmp(tdec->p, k_core_ns, sizeof(k_core_ns) - 1) == 0) {
        yep_view suffix = {tdec->p + sizeof(k_core_ns) - 1, tdec->len - (sizeof(k_core_ns) - 1)};
        int scan_ok = 1;
        for (uint32_t si = 0; si < suffix.len; si++) {
            if (!yep_scan_tag_char((unsigned char)suffix.p[si])) {
                scan_ok = 0;
                break;
            }
        }
        /* the shorthand only holds if the suffix re-scans: the parse
         * side's tag charset terminates on ',' (and flow indicators —
         * our lenience vs libyaml's URI set), so a suffix carrying one
         * re-parses truncated and the round-trip dies (the nightly's
         * run 38132505901, the verbatim tag with an interior ',');
         * the verbatim !<...> wrap carries those */
        if (scan_ok) {
            wr_put(w, "!!", 2);
            wr_tag_uri(w, &suffix);
            return;
        }
    }
    if (tdec->len > 0 && tdec->p[0] == '!') {
        yep_view rest = {tdec->p + 1, tdec->len - 1};
        /* the LOCAL shorthand re-scans too: the parse side's tag
         * charset terminates on ',' (our lenience vs libyaml's URI
         * set), so a suffix carrying one re-parses truncated — the
         * same law the core-namespace arm gained (catch 47); the
         * verbatim !<...> wrap carries those (the nightly's run
         * 38165476712, "!<!<<b,,,,,-,,,,ar> :yam" emitted
         * "!%3C%3Cb,,,,,-,,,,ar" and died at the first comma) */
        int scan_ok = 1;
        for (uint32_t si = 0; si < rest.len; si++) {
            if (!yep_scan_tag_char((unsigned char)rest.p[si])) {
                scan_ok = 0;
                break;
            }
        }
        if (scan_ok) {
            wr_byte(w, '!');
            uint32_t run = 0;
            for (uint32_t i = 0; i < rest.len; i++) {
                if (rest.p[i] == '!') {
                    if (run > 0) {
                        yep_view seg = {rest.p + i - run, run};
                        wr_tag_uri(w, &seg);
                        run = 0;
                    }
                    wr_put(w, "%21", 3);
                } else {
                    run++;
                }
            }
            if (run > 0) {
                yep_view seg = {rest.p + rest.len - run, run};
                wr_tag_uri(w, &seg);
            }
            return;
        }
    }
    wr_byte(w, '!');
    wr_byte(w, '<');
    wr_tag_uri(w, tdec);
    wr_byte(w, '>');
}

static void emit_tag(yep_writer* w, const yep_dnode* n) {
    if (n->tag.len == 0) {
        return;
    }
    if (w->json) {
        return; /* JSON spells no tags (the ts probe: "k: !" -> {"k": ! ""}) */
    }
    yep_view tdec = wv(w, n->tag);
    wr_tag_token(w, &tdec);
    wr_byte(w, ' ');
}

/* Line-tail properties for block collections: "!<t> &a" after
 * "key:"/"-" — properties may not precede a dash entry directly (the
 * suite's SY6V rule). */
static void emit_props_tail(yep_writer* w, const yep_dnode* n) {
    if (n->anchor.len > 0 && anchor_name_unspellable(w, n)) {
        return;
    }
    if (w->json) {
        return; /* JSON spells no properties */
    }
    if (n->tag.len > 0) {
        wr_byte(w, ' ');
        yep_view tdec2 = wv(w, n->tag);
        wr_tag_token(w, &tdec2);
    }
    if (n->anchor.len > 0) {
        wr_byte(w, ' ');
        yep_view adec2 = wv(w, n->anchor);
        wr_anchor_check(w, &adec2);
        wr_byte(w, '&');
        wr_put(w, (const char*)adec2.p, adec2.len);
    }
}

static void emit_node(yep_emitter* em, uint32_t id, int parent_col, int as_key);
static void emit_node_p(yep_emitter* em, const yep_dnode* n, int parent_col, int as_key);
static void emit_block_map_n(yep_emitter* em, const yep_dnode* n, int content_col);
static void emit_block_seq_n(yep_emitter* em, const yep_dnode* n, int content_col);

/* The simple-key law counts the WRITTEN token. A quoted render
 * expands escapes (a '"' doubles, controls ride \xNN, non-ASCII may);
 * raw-length predicates let escape-heavy scalars through (the
 * nightly's run 38145696566: a ~1000-raw key rendering ~3000
 * written). Conservative factor-4 estimate for every expandable
 * byte — overestimating only takes the (always-legal) explicit form. */
static int key_written_over_limit(yep_writer* w, const yep_dnode* kn) {
    if (w->json) {
        return 0; /* JSON has no simple-key law: every key writes (#739) */
    }
    yep_view kv_ = wv(w, kn->value);
    if (kn->anchor.len == 0 && kn->tag.len == 0 && kv_.len <= 255) {
        /* the exact bound: even at the factor-4 expansion the walk
         * budgets per byte, 255 raw bytes top out at est = 2 + 1020 —
         * under the law. Table-shaped documents pay the two field
         * checks instead of the byte walk (the #742 profile's 22%
         * lane) */
        return 0;
    }
    uint64_t est = 2; /* the quotes */
    const unsigned char* q = (const unsigned char*)kv_.p;
    uint32_t n = kv_.len;
    /* NO early return on an empty value: the tag arm below must run —
     * a TAGGED EMPTY key writes ~2300 bytes of escaped tag and the
     * re-parse's simple-key law rejects it ("the nightly's run
     * 38200627503") */
    if (q != NULL) {
        for (uint32_t i = 0; i < n; i++) {
            /* a single-quoted render DOUBLES every apostrophe; without
             * it the estimate missed a 892-char key carrying 137
             * quotes (rendered 1031, re-parse rejected the simple
             * key — the nightly's crash-b8a18e43) */
            est += (q[i] < 0x20 || q[i] >= 0x7F || q[i] == '"' || q[i] == '\\' || q[i] == '\'')
                       ? 4u
                       : 1u;
        }
    }
    if (kn->anchor.len > 0) {
        /* the key's ANCHOR rides the same written token: the re-parse
         * counts the '&name' bytes in the simple-key candidate, and
         * anchor names carry interior colons (Y2GN) — a ~1700-byte
         * name blew a 2-byte key past the law (the nightly's run
         * 38206305189) */
        est += (uint64_t)kn->anchor.len + 2u;
    }
    if (kn->tag.len > 0) {
        /* the key's TAG rides the same written token: wr_tag_uri
         * escapes every byte outside its URI set as %XX (even '_'),
         * inflating a ~1000-byte tag past the re-parse's simple-key
         * law (the nightly's run 38176016091: a ~975-raw tag wrote
         * ~1030 and the emission never re-parsed) */
        yep_view tv = wv(w, kn->tag);
        const unsigned char* t = (const unsigned char*)tv.p;
        for (uint32_t i = 0; i < tv.len; i++) {
            unsigned char c = t[i];
            int plain = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                        (c >= 'A' && c <= 'Z') || c == '-' || c == ';' || c == '/' || c == '?' ||
                        c == ':' || c == '@' || c == '&' || c == '=' || c == '+' || c == '$' ||
                        c == ',' || c == '.' || c == '!' || c == '~' || c == '*' || c == '\'' ||
                        c == '(' || c == ')';
            est += plain ? 1u : 3u;
        }
        est += 6u; /* the !!/!< > wrapper and the separating space */
    }
    return est > 1024u;
}

/* The cursor for a FUSED write of `total` bytes: one reservation covers
 * the whole span (the block member's line, a sequence item's line). NULL
 * = the bytes must not land through this path — the dry pass and a failed
 * growth keep counting (`w->len += total`), and the fixed streaming window
 * that cannot hold the whole span DECLINES: the caller falls back to the
 * piecewise writes, which chunk safely (the same bytes). cap==0 routes
 * are the old trusted-count forms: the writer cannot reason about their
 * capacity, and they keep the fused write. The caller owns the last-byte
 * and column bookkeeping, then `w->len += total; wr_maybe_flush(w);`. */
static char* fused_room(yep_writer* w, uint32_t total) {
    if (w->dry) {
        return NULL;
    }
    if (!w->grow && w->cap != 0 && w->len + (size_t)total + 1 > w->cap) {
        return NULL; /* declined: the window */
    }
    if (w->oom) {
        return NULL;
    }
    if (w->grow && w->len + (size_t)total + 1 > w->cap) {
        if (w->bounded) {
            wr_oom(w); /* keep counting: the trusted caller reads the size */
            return NULL;
        }
        wr_grow(w, total);
        if (w->oom) {
            return NULL;
        }
    }
    /* the fused write bypasses wr_put/wr_byte: keep the reservation
     * honest (the #739 lane-1 law) */
    w->reserve = (size_t)total <= w->reserve ? w->reserve - (size_t)total : 0;
    return w->p + w->len;
}

/* ============================================================
 * The flow segment assembler — the flow shapes' lane.
 *
 * The profile of every flow shape (flow-json, flow-single, json-users;
 * PR #1847 left them at 0.43-0.47x ryml) was dispatch, not bytes: per
 * token the general walk paid emit_node (an id lookup, the kind/flow
 * ladder, a tag call and an anchor call that both return at once),
 * emit_scalar, sc_route, emit_dq's loop and three writer primitives
 * whose own bookkeeping (the reservation, the column, a memcpy CALL for
 * a two-byte key) cost more than the bytes — 60-70% of the samples.
 *
 * So a flow collection gathers its bytes into ONE line segment on
 * yep_emit_run's stack and hands the segment to wr_put in one put:
 * separators, keys, ": ", values, brackets. The bytes are exactly the
 * general walk's, by three laws:
 *
 *  1. A token the assembler writes itself is one whose general route is
 *     PROVEN by its class (flow_tok below): the proof is spelled against
 *     sc_route's arms and emit_dq's clean arm — anything not proven
 *     declines.
 *  2. A declining member FLUSHES the segment first and takes the very
 *     general member writer (flow_member) — the reference path, not a
 *     copy of it.
 *  3. The segment never holds a break except the wrap's own ",\n", so
 *     wr_put's column update is exact for the whole segment; the live
 *     column between flushes is w->col + seg_len (pure-ASCII documents
 *     only: bytes are columns there — a dirty document keeps the
 *     general walk, whose column is priced in characters).
 *
 * Nested flow collections append to the SAME buffer (no per-level
 * buffer, no flush at their close); the segment flushes at a wrap, when
 * full, before a general write, and at the outermost collection's close.
 * ============================================================ */

#define YEP_FLOW_SEG_CAP 512u

static void emit_flow_n(yep_emitter* em, const yep_dnode* n);

/* A plain token's byte classes + the two attention sets, one table:
 *   01 a plain-token byte at any interior position
 *   02 allowed as a plain token's FIRST byte (no leading '.')
 *   04 an emit_dq attention byte (an escape arm's lead)
 *   08 an alias-name byte that rides raw in flow context */
#define YEP_FT_PLAIN 0x01u
#define YEP_FT_FIRST 0x02u
#define YEP_FT_DQATT 0x04u
#define YEP_FT_ALIAS 0x08u

/* [0-9A-Za-z_+.-]: none is a c-indicator, a blank, a break, ':' or '#',
 * so plain_safe_walk's head switch takes its default arm and its interior
 * scan rejects nothing — the span is plain-SAFE. Flow context's extra
 * rule (sc_route's indicator loop: , [ ] { } " \ ' ! & * : ?) rejects
 * none of them either, and every dq-forced sequence leads a high byte.
 * So a span of this class routed style-plain is PLAIN in flow, raw. */
static const uint8_t k_flow_tok[256] = {
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x00, 0x0b, 0x09, 0x00,
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x00, 0x04, 0x00, 0x00, 0x0b,
    0x00, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b,
    0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x04,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x0b, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};

/* flow_tok's answers: the token's spelling in the segment. */
enum { YEP_TOK_NONE = 0, YEP_TOK_PLAIN = 1, YEP_TOK_DQ = 2, YEP_TOK_ALIAS = 3 };

/* The token a scalar (or alias) takes in the segment, or NONE:
 *
 *  PLAIN — an unpropertied style-plain scalar whose bytes are the plain
 *          class: sc_route answers PLAIN (the proof at the table) and
 *          emit_scalar writes the span raw (flow members never fold).
 *  DQ    — an unpropertied style-double-quoted (or any) scalar with no
 *          attention byte: sc_route's first arm answers DQ and emit_dq's
 *          clean arm copies every byte between two quotes.
 *  ALIAS — an alias whose name is plain-class: emit_alias_ex's flow
 *          checks (wr_anchor_check's indicator set, the trailing ':')
 *          reject none of it, so the name rides raw after '*'.
 * A leading '-' needs a second byte (a lone dash is the dash
 * indicator), and "---" is the document marker (quoted by the walk). */
static int flow_tok(const yep_writer* w, const yep_dnode* n, yep_view* v) {
    if (n->anchor.len != 0 || n->tag.len != 0) {
        return YEP_TOK_NONE; /* properties write through emit_node */
    }
    if (n->kind == 3) {
        *v = wv(w, n->value);
        if (v->len == 0) {
            return YEP_TOK_NONE;
        }
        for (uint32_t i = 0; i < v->len; i++) {
            if ((k_flow_tok[(unsigned char)v->p[i]] & YEP_FT_ALIAS) == 0) {
                return YEP_TOK_NONE;
            }
        }
        return YEP_TOK_ALIAS;
    }
    if (n->kind != 0) {
        return YEP_TOK_NONE;
    }
    *v = wv(w, n->value);
    if ((n->style == 3 || n->style == 0) && !w->prefer_single_quotes) {
        if (v->len >= 16) {
            return wr_dq_clean_run(v->p, v->len) == v->len ? YEP_TOK_DQ : YEP_TOK_NONE;
        }
        for (uint32_t i = 0; i < v->len; i++) {
            if (k_flow_tok[(unsigned char)v->p[i]] & YEP_FT_DQATT) {
                return YEP_TOK_NONE;
            }
        }
        return YEP_TOK_DQ;
    }
    if (n->style != 1 || v->len == 0) {
        return YEP_TOK_NONE;
    }
    const unsigned char* p = (const unsigned char*)v->p;
    if (p[0] == '-') {
        if (v->len == 1) {
            return YEP_TOK_NONE;
        }
        if (v->len == 3 && p[1] == '-' && p[2] == '-') {
            return YEP_TOK_NONE; /* the document marker */
        }
    } else if ((k_flow_tok[p[0]] & YEP_FT_FIRST) == 0) {
        return YEP_TOK_NONE;
    }
    for (uint32_t i = 1; i < v->len; i++) {
        if ((k_flow_tok[p[i]] & YEP_FT_PLAIN) == 0) {
            return YEP_TOK_NONE;
        }
    }
    return YEP_TOK_PLAIN;
}

/* The segment leaves through ONE raw put. The assembler runs only on
 * pure-ASCII documents (bytes are columns there), and a segment carries a
 * break only as the wrap's own trailing ",\n" (every token class is
 * break-free) — so the column is arithmetic here too: wr_put's own update
 * would walk the whole segment for that one possible break. */
static inline void seg_flush(yep_writer* w) {
    uint32_t n = w->seg_len;
    if (n != 0) {
        const char* p = w->seg;
        w->seg_len = 0;
        w->last = p[n - 1];
        if (!w->skip_col) {
            w->col = p[n - 1] == '\n' ? 0 : w->col + (int)n; /* the wrap resets */
        }
        wr_put_raw(w, p, n);
    }
}

/* ---- #1948: comment re-emission (preserve_comments) -------------------
 *
 * The DOM carries the comment spans the parse recorded (dom/comments.c);
 * emit with preserve_comments=true re-emits each at its recorded place:
 * LEADING before its node (own line at the recorded indentation, never
 * deeper than the node's block column), TRAILING at the end of its
 * node's line, FOOTER after the document. The default (0) never reaches
 * these helpers and the fused fast paths stay untouched. The spans read
 * bytes from the DOM's input region (input_base), which the parse
 * contract keeps alive for the document's lifetime. */
static const char* cmt_span_text(const yep_emitter* em, const yep_comment* c, uint32_t* len) {
    const yep_dom* d = em->doc->dom;
    if (d->input_base == NULL || c->off > d->input_len || c->len > d->input_len - c->off) {
        *len = 0;
        return NULL;
    }
    *len = c->len;
    return d->input_base + c->off;
}

static int wr_cmt_leading(yep_emitter* em, uint32_t node, int col) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    if (!w->preserve_comments || d->comments == NULL) {
        return 0;
    }
    int wrote = 0;
    for (uint32_t i = 0; i < d->ncomments; i++) {
        const yep_comment* c = &d->comments[i];
        if (c->place != YEP_CMT_LEADING || c->node != node) {
            continue;
        }
        uint32_t len = 0;
        const char* t = cmt_span_text(em, c, &len);
        if (t == NULL || len == 0) {
            continue;
        }
        seg_flush(w);
        int ind = (int)c->indent;
        if (col >= 0 && ind > col) {
            ind = col; /* never deeper than the node's own block column */
        }
        if (w->last != '\n' && w->last != 0) {
            if (w->last == ' ') {
                /* the caller pre-indented the node's line: ride those
                 * spaces (no blank line) and top up to the comment column */
                int have = w->col;
                if (ind > have) {
                    wr_indent(w, ind - have);
                }
            } else {
                wr_byte(w, '\n');
                if (ind > 0) {
                    wr_indent(w, ind);
                }
            }
        } else if (ind > 0) {
            wr_indent(w, ind);
        }
        wr_put(w, t, len);
        wr_byte(w, '\n');
        wrote = 1;
    }
    return wrote;
}

static void wr_cmt_trailing(yep_emitter* em, uint32_t node) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    if (!w->preserve_comments || d->comments == NULL) {
        return;
    }
    for (uint32_t i = 0; i < d->ncomments; i++) {
        const yep_comment* c = &d->comments[i];
        if (c->place != YEP_CMT_TRAILING || c->node != node) {
            continue;
        }
        uint32_t len = 0;
        const char* t = cmt_span_text(em, c, &len);
        if (t == NULL || len == 0) {
            continue;
        }
        seg_flush(w);
        if (w->last != '\n' && w->last != 0) {
            wr_byte(w, ' ');
        }
        wr_put(w, t, len);
    }
}

static void wr_cmt_footer(yep_emitter* em) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    if (!w->preserve_comments || d->comments == NULL) {
        return;
    }
    for (uint32_t i = 0; i < d->ncomments; i++) {
        const yep_comment* c = &d->comments[i];
        if (c->place != YEP_CMT_FOOTER) {
            continue;
        }
        uint32_t len = 0;
        const char* t = cmt_span_text(em, c, &len);
        if (t == NULL || len == 0) {
            continue;
        }
        seg_flush(w);
        if (w->last != '\n' && w->last != 0) {
            wr_byte(w, '\n');
        }
        if (c->indent > 0) {
            wr_indent(w, (int)c->indent);
        }
        wr_put(w, t, len);
        wr_byte(w, '\n');
    }
}

static inline void seg_byte(yep_writer* w, char c) {
    if (w->seg_len == YEP_FLOW_SEG_CAP) {
        seg_flush(w);
    }
    w->seg[w->seg_len++] = c;
}

static inline void seg_lit2(yep_writer* w, char a, char b) {
    if (w->seg_len + 2 > YEP_FLOW_SEG_CAP) {
        seg_flush(w);
    }
    char* q = w->seg + w->seg_len;
    q[0] = a;
    q[1] = b;
    w->seg_len += 2;
}

/* One token into the segment (its lead byte, its bytes, its trail
 * byte). A token longer than the whole buffer goes out through the
 * piecewise writes — the same bytes emit_dq / the plain route write. */
static void seg_tok(yep_writer* w, const yep_view* v, int tok) {
    uint32_t lead = tok == YEP_TOK_DQ ? 2u : (tok == YEP_TOK_ALIAS ? 1u : 0u);
    if (v->len > YEP_FLOW_SEG_CAP - lead) {
        seg_flush(w);
        if (tok == YEP_TOK_DQ) {
            wr_byte(w, '"');
        } else if (tok == YEP_TOK_ALIAS) {
            wr_byte(w, '*');
        }
        wr_put_nonl(w, v->p, v->len); /* the token classes carry no break */
        if (tok == YEP_TOK_DQ) {
            wr_byte(w, '"');
        }
        return;
    }
    if (w->seg_len + v->len + lead > YEP_FLOW_SEG_CAP) {
        seg_flush(w);
    }
    char* q = w->seg + w->seg_len;
    if (tok == YEP_TOK_DQ) {
        *q++ = '"';
    } else if (tok == YEP_TOK_ALIAS) {
        *q++ = '*';
    }
    wr_copy(q, v->p, v->len); /* inline up to 16 B: no call per token */
    q += v->len;
    if (tok == YEP_TOK_DQ) {
        *q++ = '"';
    }
    w->seg_len = (uint32_t)(q - w->seg);
}

/* A flow map pair whose key and value are both tokens — `"key": value` —
 * in ONE capacity check and ONE contiguous write. The assembler wrote it as
 * three pieces (the key, ": ", the value): three calls and three checks per
 * pair, and flow-single's maps are three pairs of two-to-six-byte tokens.
 * Declines (0, nothing written) when the pair cannot fit even an empty
 * segment or the key is an alias (the explicit form is the caller's): the
 * caller then takes the per-token path — the same bytes, since a segment
 * flush between pieces is transparent to the byte stream. */
static inline int seg_pair(yep_writer* w, const yep_view* kv, int kt, const yep_view* vv, int vt) {
    uint32_t total = kv->len + vv->len + 2u; /* ": " */
    if (kt == YEP_TOK_DQ) {
        total += 2u;
    }
    if (vt == YEP_TOK_DQ) {
        total += 2u;
    } else if (vt == YEP_TOK_ALIAS) {
        total += 1u;
    }
    if (total > YEP_FLOW_SEG_CAP) {
        return 0;
    }
    if (w->seg_len + total > YEP_FLOW_SEG_CAP) {
        seg_flush(w);
    }
    char* q = w->seg + w->seg_len;
    if (kt == YEP_TOK_DQ) {
        *q++ = '"';
    }
    wr_copy(q, kv->p, kv->len);
    q += kv->len;
    if (kt == YEP_TOK_DQ) {
        *q++ = '"';
    }
    *q++ = ':';
    *q++ = ' ';
    if (vt == YEP_TOK_DQ) {
        *q++ = '"';
    } else if (vt == YEP_TOK_ALIAS) {
        *q++ = '*';
    }
    wr_copy(q, vv->p, vv->len);
    q += vv->len;
    if (vt == YEP_TOK_DQ) {
        *q++ = '"';
    }
    w->seg_len = (uint32_t)(q - w->seg);
    return 1;
}

/* The separator before every member but the first: ", " — or past
 * best_width the break AFTER the previous value and the re-indent to
 * the opening bracket's column (the 13B flow wrap, value boundaries
 * only). The wrap's ",\n" closes the segment (the pad opens the next). */
static void seg_sep(yep_writer* w, int flow_indent) {
    if (w->best_width > 0 && w->col + (int)w->seg_len > w->best_width) {
        seg_lit2(w, ',', '\n');
        seg_flush(w);
        if (flow_indent > 0) {
            if ((uint32_t)flow_indent > YEP_FLOW_SEG_CAP) {
                wr_indent(w, flow_indent); /* same bytes: the pad is spaces */
                return;
            }
            memset(w->seg, ' ', (size_t)flow_indent);
            w->seg_len = (uint32_t)flow_indent;
        }
        return;
    }
    seg_lit2(w, ',', ' ');
}

/* The general key/value separator behind a flow map's key (the JSON
 * lanes' spellings included — the general walk serves them). */
static void flow_key_sep(yep_emitter* em) {
    yep_writer* w = &em->w;
    if (w->json_pretty) {
        wr_put(w, ": ", 2);
    } else if (w->json_compact) {
        wr_byte(w, ':');
    } else {
        wr_put(w, ": ", 2);
    }
}

/* The general flow map member — the REFERENCE path: the explicit
 * "? key : " form when the key cannot ride simple, else the key and its
 * separator. The value follows through emit_node at the call site. */
static void flow_member(yep_emitter* em, uint32_t child, int explicit_key) {
    yep_writer* w = &em->w;
    if (explicit_key) {
        wr_put(w, "? ", 2);
        emit_node(em, child, 0, 1);
        /* a collection key is a nested flow collection: its bytes sit in
           the segment — hand them over before the separator writes */
        seg_flush(w);
        wr_put(w, " : ", 3);
        return;
    }
    emit_node(em, child, 0, 1);
    seg_flush(w);
    flow_key_sep(em);
}

static void emit_flow_asm(yep_emitter* em, const yep_dnode* n) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    int saved_flow = w->in_flow;
    w->in_flow = 1;
    if (n->tag.len > 0 || n->anchor.len > 0) {
        seg_flush(w); /* the properties write ahead of the bracket */
        if (n->tag.len > 0) {
            emit_tag(w, n);
        }
        if (n->anchor.len > 0) {
            emit_anchor_ex(em, n);
        }
    }
    int map = (n->kind == 2);
    seg_byte(w, map ? '{' : '[');
    /* the wrap re-indents to the opening bracket's column: the live one */
    int flow_indent = w->col + (int)w->seg_len;
    uint32_t child = n->first_child;
    uint32_t idx = 0;
    while (child != UINT32_MAX) {
        const yep_dnode* cn = yep_dom_node(d, child);
        if (idx > 0) {
            seg_sep(w, flow_indent);
        }
        if (map) {
            uint32_t vid = cn->next_sibling;
            yep_view kv;
            int kt = flow_tok(w, cn, &kv);
            if (kt == YEP_TOK_ALIAS) {
                kt = YEP_TOK_NONE; /* a key is scalar: an alias key rides
                                      the explicit form (kind != 0) */
            }
            const yep_dnode* vn = yep_dom_node(d, vid);
            /* the value's token class (a nested collection is not a token:
             * it appends through emit_flow_n) */
            yep_view vv;
            int vt = YEP_TOK_NONE;
            if (vn != NULL && vn->kind != 1 && vn->kind != 2) {
                vt = flow_tok(w, vn, &vv);
            }
            if (kt != YEP_TOK_NONE && vt != YEP_TOK_NONE &&
                !(kv.len > 255 && key_written_over_limit(w, cn)) && seg_pair(w, &kv, kt, &vv, vt)) {
                /* the pair is written: one check, one contiguous span */
            } else {
                if (kt == YEP_TOK_NONE) {
                    int explicit_key = cn->anchor.len > 0 || cn->tag.len > 0 || cn->kind != 0;
                    if (!explicit_key && key_written_over_limit(w, cn)) {
                        /* the quoted render's span vs the simple-key law
                         * (the general walk's comment) */
                        explicit_key = 1;
                    }
                    seg_flush(w);
                    flow_member(em, child, explicit_key);
                } else {
                    if (kv.len > 255 && key_written_over_limit(w, cn)) {
                        /* a >1024-token key cannot ride simple (the general
                         * walk's law): the explicit form carries it */
                        seg_flush(w);
                        flow_member(em, child, 1);
                        kt = YEP_TOK_NONE;
                    } else {
                        seg_tok(w, &kv, kt);
                        seg_lit2(w, ':', ' ');
                    }
                }
                if (vn != NULL) {
                    if (vn->kind == 1 || vn->kind == 2) {
                        /* == emit_node for a collection inside flow context
                         * (the catch-55 law: every nested collection renders
                         * flow); it appends to the same segment */
                        emit_flow_n(em, vn);
                    } else if (vt != YEP_TOK_NONE) {
                        seg_tok(w, &vv, vt);
                    } else {
                        seg_flush(w);
                        emit_node(em, vid, 0, 0);
                    }
                }
            }
            /* the next member follows the VALUE (the general walk's step);
               a key with no value ends the collection */
            child = vn != NULL ? vn->next_sibling : vid;
        } else {
            yep_view vv;
            int vt = flow_tok(w, cn, &vv);
            if (vt != YEP_TOK_NONE) {
                seg_tok(w, &vv, vt);
                /* the general walk's per-item law: it sets flow_item around
                 * EVERY sequence item and clears it after. A token never
                 * reads the flag, but the member after a sequence KEY does
                 * — "[? [a]]" renders "{? [a] : }" while "[? {b: 1}]" keeps
                 * its '~' (Parse.FlowExplicitKeyWithoutColonKeepsItsKey) */
                w->flow_item = 0;
            } else {
                seg_flush(w);
                w->flow_item = 1; /* a null item must ride '~' */
                emit_node(em, child, 0, 0);
                w->flow_item = 0;
            }
            child = cn->next_sibling;
        }
        idx++;
    }
    seg_byte(w, map ? '}' : ']');
    if (saved_flow == 0) {
        seg_flush(w); /* the outermost flow collection hands the line over
                         — the block walks read w->last and w->col next */
    }
    w->in_flow = saved_flow;
}

/* The by-pointer entry: the walks already hold the node (the DOM is const
 * during emit), so a collection costs no second id lookup. */
static void emit_flow_n(yep_emitter* em, const yep_dnode* n) {
    yep_writer* w = &em->w;
    /* THE flow_item BOUNDARY (issue #1904). The flag is the flow-SEQ-item
     * fact "the NEXT scalar is itself an item, so an empty one must ride
     * '~'" (the NOTHING route below). Both seq walks set it around
     * emit_node of EVERY item, collections included — and without this
     * line it survived the descent, so every empty scalar INSIDE a
     * collection that happened to be a sequence item inherited a fact
     * about a position it does not occupy:
     *     "[{{}}]"  -> "[{? {} : ~}]"     the value behind the explicit key
     *     "[{a: }]" -> "[{a: ~}]"         a plain key's value
     *     "[{a: {b: }}]" -> "[{a: {b: ~}}]"  through a nested value too
     * `~` and the empty scalar both resolve to null, but they are
     * DIFFERENT serialization trees — the value bytes moved, so
     * serialize(parse(serialize(x))) was not tree-stable (the r440 sweep's
     * 116 DATA rows, all 22 faces). The empty spelling is the correct one
     * here: 1.2.2 [147] c-ns-flow-map-separate-value ::= c-mapping-value
     * [lookahead != ns-plain-safe(c)] ((s-separate ns-flow-node) | e-node),
     * the "value may be completely empty since its existence is indicated
     * by the ':'" prose in 7.4.2, and 7.2 [106] e-node ::= e-scalar — the
     * spec's own Example 7.3 spells the shape "{ ? foo :°, ... }" with an
     * empty value. Both comparators agree no '~' belongs here, measured on
     * the pinned builds: libfyaml dumps "{{}: }" with the value empty, and
     * libyaml re-styles it to '' — the value BYTES stay empty and the tree
     * survives; only yeptris moved the bytes.
     * Cleared, never restored: the item is finished when this returns, and
     * a restore would re-arm the stale fact for the rest of the enclosing
     * member list ("[{a: {b: }, c: }]" would keep re-spelling its `c:`).
     * An empty scalar ITEM is unaffected — it never reaches a collection
     * walk, so "? -\n: b" still renders its key as "[~]" (without that
     * '~' the item would read as a leading comma, rejected by libyaml and
     * Psych alike). This is the single descent point: emit_flow_asm is
     * reachable only from here, and a collection nested in flow context
     * always renders flow (the catch-55 law), so no block walk can be
     * entered with the flag set. */
    w->flow_item = 0;
    if (w->seg != NULL && !w->json && !w->canonical && w->doc_ascii == 1 && !w->psych_yaml) {
        emit_flow_asm(em, n);
        return;
    }
    int saved_flow = w->in_flow;
    w->in_flow = 1;
    const yep_dom* d = em->doc->dom;
    emit_tag(w, n);
    emit_anchor_ex(em, n);
    int map = (n->kind == 2);
    wr_byte(w, map ? '{' : '[');
    int flow_indent = w->col;
    if (w->json_pretty && n->count > 0) {
        w->pretty_depth++;
        wr_byte(w, '\n');
        wr_pretty_indent(w, w->pretty_depth);
        flow_indent = w->col;
    }
    uint32_t child = n->first_child;
    uint32_t idx = 0;
    while (child != UINT32_MAX) {
        const yep_dnode* cn = yep_dom_node(d, child);
        if (idx > 0) {
            /* 13B: past best_width, break AFTER the previous value
             * (value boundaries only, never inside a scalar) and
             * re-indent to the opening bracket's column */
            if (w->json_pretty) {
                wr_put(w, ",\n", 2);
                wr_pretty_indent(w, w->pretty_depth);
            } else if (w->json_compact) {
                wr_byte(w, ',');
            } else if (w->best_width > 0 && w->col > w->best_width) {
                wr_byte(w, ',');
                wr_byte(w, '\n');
                wr_indent(w, flow_indent);
            } else {
                wr_put(w, ", ", 2);
            }
        }
        if (map) {
            int explicit_key = cn->anchor.len > 0 || cn->tag.len > 0 || cn->kind != 0;
            if (!explicit_key && key_written_over_limit(w, cn)) {
                { /* the quoted render's span vs the simple-key law */
                    /* the simple-key law: a >1024 key cannot ride as a
                     * flow simple key (the re-parse rejects it) — the
                     * explicit "? key : " form carries it. Strict JSON
                     * accepts keys of any length, so the JSON route
                     * parses them and the YAML emission must re-parse
                     * (the nightly's run 38143486175) */
                    explicit_key = 1;
                }
            }
            flow_member(em, child, explicit_key);
            emit_node(em, cn->next_sibling, 0, 0);
            child = cn->next_sibling;
            cn = yep_dom_node(d, child);
        } else {
            w->flow_item = 1; /* a null item must ride '~' */
            emit_node(em, child, 0, 0);
            w->flow_item = 0;
        }
        idx++;
        child = cn->next_sibling;
    }
    if (w->json_pretty && idx > 0) {
        wr_byte(w, '\n');
        wr_pretty_indent(w, w->pretty_depth - 1);
        w->pretty_depth--;
    }
    wr_byte(w, map ? '}' : ']');
    w->in_flow = saved_flow;
}

/* The dirty-document column accounting for the fused member write
 * (#1490): one wr_char_cols walk per high-byte span, byte arithmetic
 * otherwise. Out of line so emit_block_map's hot loop keeps main's
 * exact frame on clean documents (the gated body in the loop cost the
 * wide lane -3%). */
static void WR_NOINLINE wr_fused_cols_mb(yep_writer* w, yep_view kv, yep_view vv, uint32_t f_total,
                                         uint32_t f_nl) {
    int cols = (int)f_total;
    if (!wr_span_ascii(kv.p, kv.len)) {
        cols += wr_char_cols(kv.p, kv.len) - (int)kv.len;
    }
    if (vv.len > 0 && !wr_span_ascii(vv.p, vv.len)) {
        cols += wr_char_cols(vv.p, vv.len) - (int)vv.len;
    }
    if (f_nl) {
        w->col = cols - 1; /* the break resets, then the line */
    } else {
        w->col += cols;
    }
}

/* The general route of ONE block-map member: the member's arms (2-5) and
 * the general body — everything but the fused plain member the map's
 * loops write themselves. OUT OF LINE ON PURPOSE: the arms' fused writes
 * and the general body's ladders are most of the map's code, and inlined
 * into the map loop they priced every FUSED member too (the loop's frame,
 * its spills and its layout: #1875's three layout reverts). A member this
 * function takes is one the caller's fused write declined, so the call is
 * paid only there. `pair` is the member's ordinal in the map (0 = first):
 * the first member's line needs no break and no indent. *next receives the
 * KEY id of the member that follows (UINT32_MAX at the map's end). */
static void WR_NOINLINE emit_block_member(yep_emitter* em, uint32_t child, int content_col,
                                          uint32_t pair, uint32_t* next) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    const int doc_clean = w->doc_ascii == 1;
    const yep_dnode* kn0 = yep_dom_node(d, child);
    const yep_dnode* vn0 = yep_dom_node(d, kn0->next_sibling);
    if (!w->canonical && !w->json && !w->force_flow && !w->preserve_comments && !w->psych_yaml &&
        vn0 != NULL && kn0->kind == 0 && kn0->style == 1 && kn0->anchor.len == 0 &&
        kn0->tag.len == 0 && kn0->count == 0 && kn0->plain_ok) {
        /* The member's OTHER arms — the general body's remaining simple
         * shapes, each proven by the exact predicates its own path
         * consults. They sit in their own branch ON PURPOSE: the plain
         * member above is the table shapes' whole walk (~100 cycles a
         * member on wide-mapping), and one extra arm test on that path
         * measured -15% there.
         *   2  an ANCHORED plain scalar value: "k: &a v" — the name is
         *      printable ASCII, so anchor_name_unspellable's rejects (a
         *      break, NEL, LS/PS; the colon tail only fails
         *      block-style/non-scalar nodes) cannot fire and block
         *      context's wr_anchor_check is a no-op; the value is
         *      plain-safe AND no-exotic (sc_route's dq-forced arm stays
         *      silent), so it rides raw — fold-inert, as above
         *   3  an ALIAS value: "k: *a" — a block alias rides raw
         *      (emit_alias_ex's flow checks never run here); the name
         *      is plain-class (flow_tok's proof)
         *   4  a nested block collection on its own lines: "k:\n<pad>"
         *      with no properties (emit_props_tail writes nothing)
         *   5  an inline empty collection: "k: []" / "k: {}" with no
         *      properties
         * The anchor-heavy, deep-nesting and block-heavy profiles paid
         * the general body's dispatch (two guard calls, the key's
         * emit_scalar + sc_route, a wr_byte pair, a props call, a
         * memset call) once per member for shapes this arm writes in
         * one go. */
        yep_view kv = wv(w, kn0->value);
        yep_view vv = wv(w, vn0->value);
        yep_view av = {NULL, 0}; /* the anchor's (2) or the alias's (3) name */
        int arm = 0;
        if (vn0->kind == 0) {
            if (vn0->style == 1 && vn0->tag.len == 0 && vn0->count == 0 && vn0->anchor.len > 0 &&
                vv.len > 0 && vn0->plain_ok && vn0->no_exotic) {
                arm = 2;
                av = wv(w, vn0->anchor);
                for (uint32_t i = 0; i < av.len; i++) {
                    unsigned char c = (unsigned char)av.p[i];
                    if (c < 0x20 || c >= 0x80) {
                        arm = 0; /* the general body decides (and fails
                                    the unspellable names) */
                    }
                }
                if (arm == 2 && w->block_fold && w->best_width != INT_MAX) {
                    /* the value's line must end inside the width, or
                     * carry no fold candidate (the plain arm's law) */
                    int m_start = (pair == 0 || w->last == '\n') ? content_col : w->col;
                    int64_t line =
                        (int64_t)m_start + (int64_t)kv.len + (int64_t)av.len + (int64_t)vv.len + 4;
                    if (line > (int64_t)w->best_width &&
                        !(doc_clean ? !yep_span_has(vv.p, vv.len, ' ')
                                    : wr_span_facts(vv.p, vv.len).space == 0)) {
                        arm = 0;
                    }
                }
            }
        } else if (vn0->kind == 3) {
            if (flow_tok(w, vn0, &av) == YEP_TOK_ALIAS) {
                arm = 3;
            }
        } else if (vn0->tag.len == 0 && vn0->anchor.len == 0) {
            if (!vn0->flow && vn0->count > 0) {
                arm = 4;
            } else if (vn0->count == 0) {
                arm = 5; /* flow is irrelevant to an empty collection's
                            inline form */
            }
        }
        int val_col = 0;
        if (arm != 0 && kv.len > 0 && !key_written_over_limit(w, kn0)) {
            uint32_t f_ind = pair > 0 ? (uint32_t)content_col : 0u;
            uint32_t f_nl = (pair > 0 && w->last != '\n') ? 1u : 0u;
            uint32_t f_total = f_nl + f_ind + kv.len + 1u;
            if (arm == 2) {
                f_total += av.len + vv.len + 3u;
            } else if (arm == 3) {
                f_total += av.len + 2u;
            } else if (arm == 4) {
                /* libyaml parity (#95): a SEQUENCE value sits at the
                 * key's column, a mapping indents one level (#903) */
                val_col = vn0->kind == 1 ? content_col : content_col + w->indent;
                f_total += (uint32_t)val_col + 1u;
            } else {
                f_total += 3u; /* arm 5 */
            }
            /* ONE reservation covers the whole member line (the plain
             * arm's law); a NULL room is the dry pass, a failed growth
             * (both count), or the fixed streaming window that cannot
             * hold the line — the general body writes the same bytes */
            char* q = fused_room(w, f_total);
            if (q != NULL || w->dry || w->oom) {
                if (arm == 4) {
                    /* the line ends in the pad: the break reset the
                     * column and the pad is its whole width (spaces are
                     * columns on every document) */
                    w->last = ' ';
                    w->col = val_col;
                } else {
                    w->last = arm == 3   ? (char)av.p[av.len - 1]
                              : arm == 5 ? (vn0->kind == 1 ? ']' : '}')
                                         : (char)vv.p[vv.len - 1];
                    /* the column in characters (#1490): a clean
                     * document prices the line in bytes; a dirty one
                     * re-prices its high-byte spans (the name and the
                     * brackets are ASCII), out of line */
                    if (doc_clean) {
                        if (f_nl) {
                            w->col = (int)(f_total - 1u); /* the break resets, then the line */
                        } else {
                            w->col += (int)f_total;
                        }
                    } else {
                        wr_fused_cols_mb(w, kv, vv, f_total, f_nl);
                    }
                }
                if (q != NULL) {
                    if (f_nl) {
                        *q++ = '\n';
                    }
                    for (uint32_t i = 0; i < f_ind; i++) {
                        *q++ = ' ';
                    }
                    wr_copy(q, kv.p, kv.len);
                    q += kv.len;
                    *q++ = ':';
                    if (arm == 2) {
                        *q++ = ' ';
                        *q++ = '&';
                        wr_copy(q, av.p, av.len);
                        q += av.len;
                        *q++ = ' ';
                        wr_copy(q, vv.p, vv.len);
                    } else if (arm == 3) {
                        *q++ = ' ';
                        *q++ = '*';
                        wr_copy(q, av.p, av.len);
                    } else if (arm == 4) {
                        *q++ = '\n';
                        memset(q, ' ', (size_t)val_col);
                    } else {
                        *q++ = ' ';
                        *q++ = vn0->kind == 1 ? '[' : '{';
                        *q++ = vn0->kind == 1 ? ']' : '}';
                    }
                    w->len += f_total;
                    wr_maybe_flush(w);
                } else {
                    w->len += f_total; /* keep counting: the caller fails on oom */
                }
                if (arm == 4) {
                    /* emit_block_seq dashes at parent_col+indent: pass
                     * val_col-indent so the dashes land at val_col exactly
                     * (the general body's call) */
                    emit_node_p(em, vn0, val_col - w->indent, 0);
                }
                *next = vn0->next_sibling;
                return;
            }
        }
    }
    const yep_dnode* kn = yep_dom_node(d, child);
    const yep_dnode* vn = yep_dom_node(d, kn->next_sibling);
    if (pair > 0) {
        if (w->last != '\n') {
            wr_byte(w, '\n'); /* keep-chomped bodies own their break */
        }
        wr_indent(w, content_col);
    }
    int complex_key = (kn->kind != 0);
    /* a literal/folded key cannot ride the simple form: the value
     * separator would glue onto the block's CONTENT line (colons
     * are data there) and the re-parse reads a different tree —
     * the explicit "? key" form carries it. An EMPTY block-styled
     * key rides simple: it has no content line for the separator
     * to glue onto, and sc_route demotes it to the quoted form
     * anyway (the nightly's run 38177622733, ":\n! |-\n r\n:") */
    if (!complex_key && kn->style >= 4 && kn->style <= 5 && kn->value.len > 0 && kn->tag.len > 0 &&
        memchr(wv(w, kn->value).p, '\n', wv(w, kn->value).len) == NULL &&
        (kn->no_exotic || !yep_scan_dq_forced(wv(w, kn->value).p, wv(w, kn->value).len))) {
        /* a TAGGED SINGLE-LINE literal/folded key keeps the block
         * form in sc_route (the #290 law), so the value separator
         * would glue onto the block's CONTENT line (colons are
         * data there) and the re-parse reads a different tree —
         * the explicit "? key" form carries it, and it keeps the
         * block form there too, so both renders agree. A MULTILINE
         * tagged key demotes to quoted even in the explicit path
         * (as_key), so promoting it would UNSTABILIZE it: round
         * two parses a quoted style and rides simple. Untagged and
         * empty block styles demote likewise (the nightly's runs
         * 38177622733 ":\n! |-\n r\n:" and 38181819580
         * ":\n! |\n r\n:") — and so does content carrying
         * NEL/BOM/LS/PS/noncharacters (sc_dq_forced): a BOM in a
         * key's content demoted the explicit form's key to DQ and
         * round two rode simple, one render behind (the nightly's
         * round 118) */
        complex_key = 1;
    }
    if (!complex_key && key_written_over_limit(w, kn)) {
        /* the simple-key law, block side: a >1024 key cannot ride
         * as a block simple key either — the explicit "? key" form
         * carries it (the flow member writer gained the same law;
         * the nightly's run 38143486175) */
        complex_key = 1;
    }
    if (complex_key) {
        w->force_flow = 1; /* collections as flow keys: compact and
                              free of the block '?' layout edges */
        wr_put(w, "? ", 2);
        /* the props emit ONCE: the DQ-promoted path writes its own
         * (emit_dq is bare), everything else lets emit_node/
         * emit_flow carry tag+anchor inline — the pre-emit made
         * every non-DQ explicit key re-emit its props ("? !\n  ! |-
         " — the catch-56 law, explicit-key side) */
        int dq_promoted = (kn->kind == 0 && key_written_over_limit(w, kn));
        if (dq_promoted) {
            emit_props_tail(w, kn);
            if (kn->anchor.len > 0 || kn->tag.len > 0) {
                wr_byte(w, '\n');
                wr_indent(w, content_col + 2);
            }
        }
        if (dq_promoted) {
            /* the 1024-promoted SCALAR key must ride QUOTED in the
             * explicit form: plain, its interior ': ' sequences
             * re-parse through the inline simple-key promotion and
             * die on the very law that forced the promotion (the
             * nightly's run 38145696566, the "? licit k:[...]"
             * emission) */
            emit_dq(w, (const char*)wv(w, kn->value).p, (uint32_t)wv(w, kn->value).len);
        } else {
            emit_node_p(em, kn, content_col, 1);
        }
        wr_byte(w, '\n');
        wr_indent(w, content_col);
        wr_put(w, ": ", 2);
        w->force_flow = 0;
        {
            /* the value's props ride the ':' line and a nested
             * block collection takes the fresh-line form, exactly
             * like the simple arm's path: the explicit twin
             * skipped both, so an anchored map value lost its
             * anchor (or glued it to the first key) and a later
             * alias emitted a dangling reference (the nightly's
             * run 38371134997, "? &d!se: &base\n   name: Esame"
             * with a complex key forcing the explicit form) */
            if (!(vn->kind == 0 || vn->kind == 3 || vn->flow || vn->count == 0)) {
                int seq_val = (vn->kind == 1 && !vn->flow);
                int val_col = seq_val ? content_col : content_col + w->indent;
                emit_props_tail(w, vn);
                wr_byte(w, '\n');
                wr_indent(w, val_col);
                emit_node_p(em, vn, val_col - w->indent, 0);
            } else {
                emit_node_p(em, vn, content_col, 0);
            }
        }
    } else {
        emit_tag(w, kn);
        emit_anchor_ex(em, kn);
        emit_scalar(w, kn, content_col, 1);
        wr_byte(w, ':');
        /* empty collections ride the key line flow (k: [] / k: {})
         * like libyaml — a block-empty has no valid next-line form at
         * the seq indent (an empty [] at the key's column is not a
         * legal value; pyyaml rejects it, issue #52's differential).
         * An implicit-empty plain value rides bare (k:) with no
         * trailing space — libyaml's null rendering (#290) */
        if (vn->kind == 0 || vn->kind == 3 || vn->flow || vn->count == 0) {
            int empty_plain = vn->kind == 0 && vn->style == 1 && vn->anchor.len == 0 &&
                              vn->tag.len == 0 &&
                              (wv(w, vn->value).len == 0 ||
                               (w->psych_yaml && vn->tag_id == (uint8_t)YEPTRIS_TAG_NULL)) &&
                              !w->canonical && !w->json;
            if (!empty_plain) {
                wr_byte(w, ' ');
            }
            emit_node_p(em, vn, content_col, 0);
            if (w->preserve_comments) {
                wr_cmt_trailing(em, kn->next_sibling);
                wr_cmt_trailing(em, child);
            }
        } else {
            /* nested block collection: next line. libyaml parity:
             * a SEQUENCE value sits at the key's column (zero
             * extra indent); mappings indent one level (issue #95;
             * the level width is the #903 indent option) */
            int seq_val = (vn->kind == 1 && !vn->flow);
            int val_col = seq_val ? content_col : content_col + w->indent;
            emit_props_tail(w, vn);
            if (w->preserve_comments) {
                wr_cmt_trailing(em, child); /* k: # note */
            }
            wr_byte(w, '\n');
            wr_indent(w, val_col);
            /* emit_block_seq dashes at parent_col+indent: pass
             * val_col-indent so the dashes land at val_col exactly */
            emit_node_p(em, vn, val_col - w->indent, 0);
        }
    }
    *next = vn->next_sibling;
}

/* Block map: first key at the cursor (the caller placed it at
 * content_col = parent_col+2); following keys on new lines there. */
static void emit_block_map_n(yep_emitter* em, const yep_dnode* n, int content_col) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    uint32_t child = n->first_child;
    uint32_t pair = 0;
    /* #1490: the run's purity fact, cached for the loop (fixed for the
     * whole run by yep_emit_run; the fused arm only rides clean docs) */
    const int doc_clean = w->doc_ascii == 1;
    /* THE FUSED-MEMBER LOOP (#1875's open head: the fold-possible member
     * and the last two lanes). The plain fused member is the whole walk of
     * every table-shaped document (wide-mapping: ~100 cycles a member), and
     * the general loop below paid, per member, for every route the writer
     * serves: the dry/stream/bounded/canonical/json/force_flow tests, the
     * multi-byte column twin's gate, the fixed window's decline, the
     * key-limit call, the per-member flush call and the reservation
     * arithmetic — all re-loaded through the writer pointer because the
     loop also calls the general body, which may change anything. So the
     * routes the two serialize lanes take (wet, buffered, growing, not
     * bounded, a clean-ASCII document, no canonical/json/forced flow) run
     the member through a loop of their own: the configuration is a loop
     * invariant, the cursor/length/room/column/last byte live in locals,
     * and a member the loop does not write (a propertied or quoted key, a
     * literal value, a flow collection, a complex key) hands the writer back and takes
     * emit_block_member, exactly the general body the old loop fell into.
     * The gate below IS the plain arm's `fused` condition with its
     * route-only terms removed (dry, the window, bounded: not this loop)
     * and key_written_over_limit's proven answer spelled out (an
     * unpropertied key of at most 255 bytes is under the law) — so the
     * bytes are the plain arm's, and the plain arm's are the general
     * body's. The fields the member writer cannot change (the sink, the
     * route flags, the width and fold options, the document's purity) are
     * read once; oom and force_flow are re-read after every member. */
    int fast = doc_clean && !w->dry && w->sink == NULL && w->grow && !w->bounded && !w->oom &&
               !w->canonical && !w->json && !w->force_flow && !w->preserve_comments &&
               !w->psych_yaml;
    while (fast) {
        const char* sv_input = w->sv_input;
        const char* sv_arena = w->sv_arena;
        const int best_width = w->best_width;
        const int block_fold = w->block_fold;
        size_t len = w->len;
        char* cur = w->p + len;
        size_t room = w->cap > len + 1 ? w->cap - len - 1 : 0; /* the terminator's slot stays */
        int col = w->col;
        char last = w->last;
        int oomed = 0;
        while (child != UINT32_MAX) {
            const yep_dnode* kn0 = yep_dom_node(d, child);
            const yep_dnode* vn0 = yep_dom_node(d, kn0->next_sibling);
            if (vn0 == NULL || kn0->kind != 0 || kn0->style != 1 || kn0->anchor.len != 0 ||
                kn0->tag.len != 0 || kn0->count != 0 || !kn0->plain_ok) {
                break;
            }
            yep_view kv = {NULL, 0}, vv = {NULL, 0}, av = {NULL, 0}; /* key, value, the name */
            if (kn0->value.len != 0) {
                kv.p = (kn0->value.off & YEP_SV_INPUT ? sv_arena : sv_input) +
                       (kn0->value.off & YEP_SV_OFF);
                kv.len = kn0->value.len;
            }
            if (vn0->value.len != 0) {
                vv.p = (vn0->value.off & YEP_SV_INPUT ? sv_arena : sv_input) +
                       (vn0->value.off & YEP_SV_OFF);
                vv.len = vn0->value.len;
            }
            if (kv.len == 0 || kv.len > 255) {
                break;
            }
            /* The member's shapes — each one the general member's own arm,
             * under that arm's own predicates (its proof is at the arm):
             *   0  a plain value that is plain-safe (or empty)
             *   1  a value recorded double-quoted (or any) whose bytes are
             *      all clean: sc_route's first arm answers DQ for that
             *      style, emit_dq's clean arm copies every byte between two
             *      quotes
             *   2  an ANCHORED plain value: "k: &a v" — the name is printable
             *      ASCII, the value plain-safe and no-exotic
             *   3  an ALIAS value: "k: *a" — a plain-class name
             *   4  a nested block collection on its own lines: "k:\n<pad>"
             *   5  an inline empty collection: "k: []" / "k: {}"
             * A map whose every member is one of these never leaves the loop
             * (anchor-heavy's members are 2, 3 and 4: behind the member
             * call each paid the round trip — a measured 0.87x on its lane
             * before they moved in). Anything else — properties on a key, a
             * quoted key, a literal value, a flow collection, a complex key
             * — is the general member's. */
            int cls;
            if (vn0->kind == 0 && vn0->tag.len == 0 && vn0->count == 0 && vn0->anchor.len == 0) {
                if (vn0->style == 1 && (vv.len == 0 || vn0->plain_ok)) {
                    cls = 0;
                } else if ((vn0->style == 3 || vn0->style == 0) && !w->prefer_single_quotes &&
                           wr_dq_clean_run(vv.p, vv.len) == vv.len) {
                    /* #1923: the clean DQ raw line does not fold — a member
                     * whose double-quoted fold walk could wrap (a space past
                     * best_width) hands the writer back to the general body,
                     * the same rule the plain arm above spells. */
                    const int dq_start = (pair == 0 || last == '\n') ? content_col : col;
                    if (block_fold && best_width != INT_MAX &&
                        dq_start + (int)kv.len + (int)vv.len + 4 > best_width &&
                        yep_span_has(vv.p, vv.len, ' ')) {
                        break;
                    }
                    cls = 1;
                } else {
                    break;
                }
            } else if (vn0->kind == 0 && vn0->style == 1 && vn0->tag.len == 0 && vn0->count == 0 &&
                       vn0->anchor.len > 0 && vv.len > 0 && vn0->plain_ok && vn0->no_exotic) {
                cls = 2;
                av.p = (vn0->anchor.off & YEP_SV_INPUT ? sv_arena : sv_input) +
                       (vn0->anchor.off & YEP_SV_OFF);
                av.len = vn0->anchor.len;
                for (uint32_t i = 0; i < av.len; i++) {
                    if ((unsigned char)av.p[i] < 0x20 || (unsigned char)av.p[i] >= 0x80) {
                        cls = -1; /* the general member decides (and fails the unspellable) */
                    }
                }
                if (cls < 0) {
                    break;
                }
            } else if (vn0->kind == 3 && flow_tok(w, vn0, &av) == YEP_TOK_ALIAS) {
                cls = 3;
            } else if ((vn0->kind == 1 || vn0->kind == 2) && vn0->tag.len == 0 &&
                       vn0->anchor.len == 0 &&
                       ((!vn0->flow && vn0->count > 0) || vn0->count == 0)) {
                cls = vn0->count > 0 ? 4 : 5; /* 4: its own lines; 5: inline and empty */
            } else {
                break;
            }
            const int m_start = (pair == 0 || last == '\n') ? content_col : col;
            if (cls == 2 && block_fold && best_width != INT_MAX) {
                /* the value's line must end inside the width, or carry no
                 * fold candidate (the plain arm's law) */
                int64_t line =
                    (int64_t)m_start + (int64_t)kv.len + (int64_t)av.len + (int64_t)vv.len + 4;
                if (line > (int64_t)best_width && yep_span_has(vv.p, vv.len, ' ')) {
                    break;
                }
            }
            if (cls == 0) {
                const int fits = m_start + (int)kv.len + (int)vv.len + 2 <= best_width;
                if (block_fold && best_width != INT_MAX && !fits && vv.p != NULL &&
                    yep_span_has(vv.p, vv.len, ' ')) {
                    /* FOLD-POSSIBLE plain value: the member's line head (the
                     * break, the indent, the key, ": ") in one write, then the
                     * value through the fold walk itself. The general body's
                     * route for this member is exactly that — the key rides
                     * PLAIN unwritten-by-folds (a key never folds), the value
                     * rides PLAIN and folds at best_width from parent_col +
                     * indent — so the node ladder, the two guard calls and the
                     * two route derivations were its whole overhead (the long
                     * plain members of a scalar-heavy document). */
                    const uint32_t p_ind = pair > 0 ? (uint32_t)content_col : 0u;
                    const uint32_t p_nl = (pair > 0 && last != '\n') ? 1u : 0u;
                    const uint32_t p_total = p_nl + p_ind + kv.len + 2u;
                    if ((size_t)p_total > room) {
                        w->len = len;
                        w->col = col;
                        w->last = last;
                        w->reserve = 0;
                        wr_grow(w, p_total);
                        if (w->oom) {
                            oomed = 1;
                            break;
                        }
                        len = w->len;
                        cur = w->p + len;
                        room = w->cap - len - 1;
                    }
                    char* q = cur;
                    if (p_nl) {
                        *q++ = '\n';
                    }
                    for (uint32_t i = 0; i < p_ind; i++) {
                        *q++ = ' ';
                    }
                    wr_copy(q, kv.p, kv.len);
                    q += kv.len;
                    *q++ = ':';
                    *q++ = ' ';
                    cur = q;
                    len += p_total;
                    room -= p_total;
                    last = ' ';
                    col = p_nl ? (int)(p_total - 1u) : col + (int)p_total;
                    /* the fold walk writes through the primitives: it takes
                     * the writer in sync and may grow the buffer — reload */
                    w->len = len;
                    w->col = col;
                    w->last = last;
                    w->reserve = 0;
                    emit_plain_folded(w, vv.p, vv.len, content_col + w->indent, best_width);
                    len = w->len;
                    col = w->col;
                    last = w->last;
                    cur = w->p + len;
                    room = w->cap > len + 1 ? w->cap - len - 1 : 0;
                    pair++;
                    child = vn0->next_sibling;
                    continue;
                }
            }
            const uint32_t f_ind = pair > 0 ? (uint32_t)content_col : 0u;
            const uint32_t f_nl = (pair > 0 && last != '\n') ? 1u : 0u;
            int val_col = 0; /* shape 4: the nested collection's column */
            uint32_t f_total = f_nl + f_ind + kv.len + 1u;
            if (cls == 0) {
                f_total += vv.len > 0 ? vv.len + 1u : 0u;
            } else if (cls == 1) {
                f_total += vv.len + 3u;
            } else if (cls == 2) {
                f_total += av.len + vv.len + 3u;
            } else if (cls == 3) {
                f_total += av.len + 2u;
            } else if (cls == 4) {
                /* libyaml parity (#95): a SEQUENCE value sits at the key's
                 * column, a mapping indents one level (#903) */
                val_col = vn0->kind == 1 ? content_col : content_col + w->indent;
                f_total += (uint32_t)val_col + 1u;
            } else {
                f_total += 3u;
            }
            if ((size_t)f_total > room) {
                w->len = len;
                w->col = col;
                w->last = last;
                w->reserve = 0;
                wr_grow(w, f_total);
                if (w->oom) {
                    /* unwritten, uncounted, unadvanced: the member is the
                     * general loop's, whose primitives count through oom */
                    oomed = 1;
                    break;
                }
                len = w->len;
                cur = w->p + len;
                room = w->cap - len - 1;
            }
            if (cls == 4) {
                /* the line ends in the pad: the break reset the column and
                 * the pad is its whole width */
                last = ' ';
                col = val_col;
            } else {
                last = cls == 1   ? '"'
                       : cls == 3 ? av.p[av.len - 1]
                       : cls == 5 ? (char)(vn0->kind == 1 ? ']' : '}')
                                  : (vv.len > 0 ? vv.p[vv.len - 1] : ':');
                col = f_nl ? (int)(f_total - 1u)
                           : col + (int)f_total; /* the break resets, then the line */
            }
            /* one span covers the member's line: every shape's bytes carry
             * no break but shape 4's own, so the column stays arithmetic */
            char* q = cur;
            if (f_nl) {
                *q++ = '\n';
            }
            for (uint32_t i = 0; i < f_ind; i++) {
                *q++ = ' ';
            }
            wr_copy(q, kv.p, kv.len);
            q += kv.len;
            *q++ = ':';
            if (cls == 0) {
                if (vv.len > 0) {
                    *q++ = ' ';
                    wr_copy(q, vv.p, vv.len);
                    q += vv.len;
                }
            } else if (cls == 1) {
                *q++ = ' ';
                *q++ = '"';
                wr_copy(q, vv.p, vv.len);
                q += vv.len;
                *q++ = '"';
            } else if (cls == 2) {
                *q++ = ' ';
                *q++ = '&';
                wr_copy(q, av.p, av.len);
                q += av.len;
                *q++ = ' ';
                wr_copy(q, vv.p, vv.len);
                q += vv.len;
            } else if (cls == 3) {
                *q++ = ' ';
                *q++ = '*';
                wr_copy(q, av.p, av.len);
                q += av.len;
            } else if (cls == 4) {
                *q++ = '\n';
                memset(q, ' ', (size_t)val_col);
                q += val_col;
            } else {
                *q++ = ' ';
                *q++ = vn0->kind == 1 ? '[' : '{';
                *q++ = vn0->kind == 1 ? ']' : '}';
            }
            cur = q;
            len += f_total;
            room -= f_total;
            pair++;
            if (cls == 4) {
                /* the nested collection's own lines follow: the writer in
                 * sync, reloaded after (the walk may grow the buffer) */
                w->len = len;
                w->col = col;
                w->last = last;
                w->reserve = 0;
                emit_node_p(em, vn0, val_col - w->indent, 0);
                len = w->len;
                col = w->col;
                last = w->last;
                cur = w->p + len;
                room = w->cap > len + 1 ? w->cap - len - 1 : 0;
            }
            child = vn0->next_sibling;
        }
        w->len = len;
        w->col = col;
        w->last = last;
        w->reserve = 0; /* a primitive refills; nothing stale survives the loop */
        if (oomed || child == UINT32_MAX) {
            break;
        }
        emit_block_member(em, child, content_col, pair, &child);
        pair++;
        /* the member writer cannot touch the route facts read above; the
         * two it can set are re-read here */
        fast = !w->oom && !w->force_flow && !w->psych_yaml;
    }
    while (child != UINT32_MAX) {
        /* #352: the flat plain member specialist — tiny scalar pairs
         * pay dispatch and props checks, not byte work. Strictly
         * narrower than the general body below: plain unpropertied
         * key, plain unpropertied scalar value, both safety-proven by
         * the exact predicates sc_route consults (no memo touch, so
         * the dry/wet sc_i streams stay aligned). Anything else falls
         * through untouched — parity by construction. block_fold
         * (#903) declines only the members folding can actually
         * touch (#1257): the fold walk breaks exclusively at an
         * interior space whose column passes best_width, so a member
         * is fold-inert — the fused write stays byte-identical —
         * when folding is off, the width is the unwrap INT_MAX, the
         * value carries no space at all, or the member line ends
         * within the width. Fold-possible members fall through to
         * the general body, which folds. */
        if (w->preserve_comments) {
            /* #1948: own-line comments before the pair's key (and the value
             * node when a flow body hoisted its inner comments onto it) */
            int wrote = wr_cmt_leading(em, child, content_col);
            const yep_dnode* knv = yep_dom_node(d, child);
            if (knv != NULL && knv->next_sibling != UINT32_MAX) {
                wrote |= wr_cmt_leading(em, knv->next_sibling, content_col);
            }
            if (wrote && pair == 0) {
                wr_indent(w, content_col); /* the comment lines reset the cursor */
            }
        }
        const yep_dnode* kn0 = yep_dom_node(d, child);
        const yep_dnode* vn0 = yep_dom_node(d, kn0->next_sibling);
        if (!w->canonical && !w->json && !w->force_flow && !w->preserve_comments &&
            !w->psych_yaml && vn0 != NULL && kn0->kind == 0 && kn0->style == 1 &&
            kn0->anchor.len == 0 && kn0->tag.len == 0 && kn0->count == 0 && vn0->kind == 0 &&
            vn0->style == 1 && vn0->anchor.len == 0 && vn0->tag.len == 0 && vn0->count == 0) {
            yep_view kv = wv(w, kn0->value);
            yep_view vv = wv(w, vn0->value);
            /* the member's start column: after a written newline the
             * cursor rides the indent (content_col); otherwise the
             * live column (the first member: the caller placed the
             * cursor at content_col) */
            int m_start = (pair == 0 || w->last == '\n') ? content_col : w->col;
            /* the empty value's view is {NULL, 0} (wv) — the probe's
             * nonnull contract forbids the check even at len 0. Clean
             * documents keep main's exact memchr probe; dirty ones scan
             * facts instead — the fold-candidate space AND the column
             * purity (#1490) ride one pass. */
            /* the width test FIRST (#1846): a member whose whole line ends
             * inside the width is fold-inert by arithmetic, and on
             * table-shaped documents that is nearly every member — the
             * space probe below is a span scan they never needed (11% of
             * the hot YAML walk's samples). Pure operands, so the order
             * of the two tests cannot move the verdict. */
            const int fits = m_start + (int)kv.len + (int)vv.len + 2 <= w->best_width;
            int fold_inert = !w->block_fold || w->best_width == INT_MAX || vv.p == NULL || fits ||
                             (doc_clean ? !yep_span_has(vv.p, vv.len, ' ')
                                        : wr_span_facts(vv.p, vv.len).space == 0);
            uint32_t f_ind = 0, f_nl = 0, f_total = 0;
            int fused = fold_inert && kv.len > 0 && !key_written_over_limit(w, kn0) &&
                        kn0->plain_ok && (vv.len == 0 || vn0->plain_ok);
            if (fused) {
                /* fused member write: plain-safe spans carry no breaks,
                 * so the col scan is arithmetic and one reservation
                 * covers the whole member (line + key + ':' + value) */
                f_ind = pair > 0 ? (uint32_t)content_col : 0u;
                f_nl = (pair > 0 && w->last != '\n') ? 1u : 0u;
                f_total = f_nl + f_ind + kv.len + 1u + (vv.len > 0 ? vv.len + 1u : 0u);
                /* the fixed-window streaming route: the fused write
                 * bypasses wr_put (whose chunked path bounds every
                 * put), and this block ends in continue — so a member
                 * that does not fit the window must DECLINE THE WHOLE
                 * ARM to reach the general body, which emits the
                 * identical bytes through wr_put. cap==0 routes are the
                 * old trusted-count forms: the writer cannot reason
                 * about their capacity, and they keep the arm. */
                if (!w->dry && !w->grow && w->cap != 0 && w->len + (size_t)f_total + 1 > w->cap) {
                    fused = 0;
                }
            }
            if (fused) {
                w->last = vv.len > 0 ? (char)vv.p[vv.len - 1] : ':';
                /* the column in characters (#1490), gated on the run's
                 * fact: a clean document's member is priced in bytes
                 * (one reservation covers the whole member); a dirty one
                 * walks only its high-byte spans, out of line */
                if (doc_clean) {
                    if (f_nl) {
                        w->col = (int)(f_total - 1u); /* the break resets, then the line */
                    } else {
                        w->col += (int)f_total;
                    }
                } else {
                    wr_fused_cols_mb(w, kv, vv, f_total, f_nl);
                }
                if (w->dry) {
                    w->len += f_total;
                } else {
                    if (w->grow && w->len + f_total + 1 > w->cap) {
                        if (w->bounded) {
                            wr_oom(w); /* keep counting: the trusted caller reads
                                        * the size */
                        } else {
                            wr_grow(w, f_total);
                        }
                    }
                    if (w->oom) {
                        w->len += f_total; /* keep counting: the caller fails on oom */
                    } else {
                        /* the fused write bypasses wr_put/wr_byte: keep
                         * the reservation honest (the #739 lane-1 law) */
                        w->reserve =
                            (size_t)f_total <= w->reserve ? w->reserve - (size_t)f_total : 0;
                        char* q = w->p + w->len;
                        if (f_nl) {
                            *q++ = '\n';
                        }
                        for (uint32_t i = 0; i < f_ind; i++) {
                            *q++ = ' ';
                        }
                        wr_copy(q, kv.p, kv.len);
                        q += kv.len;
                        *q++ = ':';
                        if (vv.len > 0) {
                            *q++ = ' ';
                            wr_copy(q, vv.p, vv.len);
                        }
                        w->len += f_total;
                        wr_maybe_flush(w);
                    }
                }
                pair++;
                child = vn0->next_sibling;
                continue;
            }
        }
        emit_block_member(em, child, content_col, pair, &child);
        pair++;
    }
}

/* Block seq: "- item" lines at content_col = parent_col+2. */
static void emit_block_seq_n(yep_emitter* em, const yep_dnode* n, int content_col) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    uint32_t child = n->first_child;
    uint32_t idx = 0;
    const int doc_clean = w->doc_ascii == 1;
    /* wr_indent's law: a non-positive depth writes nothing, so the fused
     * arm's pad is priced as an unsigned count off this clamp. The
     * sequence's own column arrives non-negative — the "val_col - indent"
     * pass-through of a key at column 0 is normalized where the child's
     * column is computed (child_content_col, issue #1894) — the clamp is
     * the guard, not the derivation. */
    const int col0 = content_col > 0 ? content_col : 0;
    while (child != UINT32_MAX) {
        const yep_dnode* cn = yep_dom_node(d, child);
        if (w->preserve_comments) {
            int wrote = wr_cmt_leading(em, child, content_col);
            if (wrote && idx == 0) {
                wr_indent(w, content_col); /* the comment lines reset the cursor */
            }
        }
        if (!w->canonical && !w->json && !w->preserve_comments && !w->psych_yaml && cn->kind == 0 &&
            cn->style == 1 && cn->anchor.len == 0 && cn->tag.len == 0 && cn->count == 0) {
            /* the SCALAR item line in one write: the break, the indent, the
             * dash — and the value when its route is the general path's
             * PLAIN (the block member's plain arm's law: plain_ok, and
             * fold-inert — the line ends inside the width, or the value
             * carries no fold candidate). An empty plain item is libyaml's
             * bare dash. flow-json's walk paid three writer calls and the
             * null-item probe's per-item dispatch for each of these. */
            yep_view vv = wv(w, cn->value);
            int take = 0;
            if (vv.len == 0) {
                take = 1; /* a null item: "-" + the break */
            } else if (cn->plain_ok) {
                /* the value starts at col0 + 2: the fold walk's own entry
                 * test is col + n - 2 <= best_width */
                int64_t line = (int64_t)col0 + (int64_t)vv.len;
                if (!w->block_fold || w->best_width == INT_MAX || line <= (int64_t)w->best_width ||
                    (doc_clean ? !yep_span_has(vv.p, vv.len, ' ')
                               : wr_span_facts(vv.p, vv.len).space == 0)) {
                    take = 2;
                }
            }
            if (take != 0) {
                uint32_t nl = (idx > 0 && w->last != '\n') ? 1u : 0u;
                uint32_t ind = idx > 0 ? (uint32_t)col0 : 0u;
                uint32_t total = nl + ind + 2u + (take == 1 ? 0u : vv.len);
                char* q = fused_room(w, total);
                if (q != NULL || w->dry || w->oom) {
                    if (take == 1) {
                        w->last = '\n';
                        w->col = 0;
                    } else {
                        w->last = (char)vv.p[vv.len - 1];
                        if (doc_clean) {
                            if (nl) {
                                w->col = (int)(total - 1u); /* the break resets, then the line */
                            } else {
                                w->col += (int)total;
                            }
                        } else {
                            static const yep_view k_no_span = {NULL, 0};
                            wr_fused_cols_mb(w, k_no_span, vv, total, nl);
                        }
                    }
                    if (q != NULL) {
                        if (nl) {
                            *q++ = '\n';
                        }
                        for (uint32_t i = 0; i < ind; i++) {
                            *q++ = ' ';
                        }
                        *q++ = '-';
                        if (take == 1) {
                            *q++ = '\n';
                        } else {
                            *q++ = ' ';
                            wr_copy(q, vv.p, vv.len);
                        }
                        w->len += total;
                        wr_maybe_flush(w);
                    } else {
                        w->len += total; /* keep counting: the caller fails on oom */
                    }
                    idx++;
                    child = cn->next_sibling;
                    continue;
                }
                /* declined (the fixed window): the general body below writes
                 * the same bytes through the chunking puts */
            }
        }
        if (idx > 0) {
            if (w->last != '\n') {
                wr_byte(w, '\n'); /* keep-chomped bodies own their break */
            }
            wr_indent(w, content_col);
        }
        if (cn->kind == 0 && cn->style == 1 && cn->anchor.len == 0 && cn->tag.len == 0 &&
            (wv(w, cn->value).len == 0 ||
             (w->psych_yaml && cn->tag_id == (uint8_t)YEPTRIS_TAG_NULL)) &&
            !w->canonical && !w->json) {
            wr_put(w, "-\n", 2); /* libyaml: a null item is a bare dash */
            idx++;
            child = cn->next_sibling;
            continue;
        }
        if (cn->kind != 0 && cn->kind != 3 && !cn->flow && cn->count > 0 &&
            (cn->anchor.len > 0 || cn->tag.len > 0)) {
            /* props may not precede a dash: they ride the dash line and
             * the collection starts on the next line (SY6V). The dash
             * carries NO trailing space — emit_props_tail adds its own
             * separator, and "- " + " &a" doubled it (the nightly's run
             * 38161738783). An EMPTY propertied collection takes the
             * compact arm: emit_node's empty-form writes the props
             * itself ("- &a {}"), and the next-line form re-emitted
             * them ("- &a\n  &a {}") — every round grew/duplicated */
            wr_byte(w, '-');
            emit_props_tail(w, cn);
            wr_byte(w, '\n');
            wr_indent(w, content_col + w->indent);
            emit_node_p(em, cn, content_col, 0);
            if (w->preserve_comments) {
                wr_cmt_trailing(em, child);
            }
        } else {
            /* compact: a block collection starts right after "- " */
            wr_put(w, "- ", 2);
            if (w->indent > 2 && cn->kind != 0 && cn->kind != 3 && !cn->flow && cn->count > 0) {
                /* libyaml/PyYAML's indent shape (#903): a nested
                 * block collection's first line rides at the LEVEL
                 * column (dash + indent), not the dash+2 token width
                 * — indent=4 spells "-   a: 1" / "-   - x"; scalars,
                 * aliases and empty/flow collections keep "- x" */
                wr_indent(w, w->indent - 2);
            }
            emit_node_p(em, cn, content_col, 0);
            if (w->preserve_comments) {
                wr_cmt_trailing(em, child);
            }
        }
        idx++;
        child = cn->next_sibling;
    }
}

static void emit_node(yep_emitter* em, uint32_t id, int parent_col, int as_key) {
    emit_node_p(em, yep_dom_node(em->doc->dom, id), parent_col, as_key);
}

/* The content column of a nested block collection: every level adds the
 * indent option to the parent's column (#903), and the DOCUMENT ROOT — the
 * walk's -2 sentinel — rides column 0.
 *
 * The callers that place a collection at an explicit column pass
 * "column - indent" so this addition lands exactly there (the indentless
 * sequence under a key: `val_col - indent`). When the target column is
 * SHALLOWER than the indent option — a sequence value under a root-level
 * key, val_col 0 at indent 4 — that pass-through arrives below the root
 * sentinel, and the bare `parent_col + 2` handed the walk a negative
 * column. The sequence's own dash lines survived that (wr_indent writes
 * nothing at a non-positive depth), but each ITEM was then handed the
 * same negative column and took the root arm right here, so a mapping
 * item's continuation keys were written at column 0 instead of at the
 * item's level column: the emission re-parsed to a different tree, or not
 * at all (issue #1894). A column is never negative — clamp. */
static int child_content_col(int parent_col, int indent) {
    if (parent_col < 0) {
        const int at_root = parent_col + 2;
        return at_root < 0 ? 0 : at_root;
    }
    return parent_col + indent;
}

/* The by-pointer body: the walks carry the nodes they already looked up
 * (the JSON walk's lesson, #739 slice 3 — an id re-lookup per node per
 * level was part of the block walks' per-member overhead). */
static void emit_node_p(yep_emitter* em, const yep_dnode* n, int parent_col, int as_key) {
    yep_writer* w = &em->w;
    if (n == NULL) {
        return;
    }
    if (n->kind == 3) { /* alias */
        emit_alias_ex(em, n);
        return;
    }
    if ((n->kind == 1 || n->kind == 2) &&
        (n->flow || w->in_flow || w->canonical || w->json || w->force_flow)) {
        /* force_flow holds through the subtree: a complex key's nested
         * collections all render flow (scalars are never collections).
         * in_flow is the catch-55 law's collection arm: a block-styled
         * node nested inside a flow member renders FLOW — its block
         * dashes are not node content there (the nightly's run
         * 38168927841) */
        emit_flow_n(em, n);
        return;
    }
    if (n->kind == 2) { /* mapping */
        if (n->count == 0) {
            emit_tag(w, n);
            emit_anchor_ex(em, n);
            wr_put(w, "{}", 2);
        } else {
            emit_block_map_n(em, n, child_content_col(parent_col, w->indent));
        }
        return;
    }
    if (n->kind == 1) { /* sequence */
        if (n->count == 0) {
            emit_tag(w, n);
            emit_anchor_ex(em, n);
            wr_put(w, "[]", 2);
        } else {
            emit_block_seq_n(em, n, child_content_col(parent_col, w->indent));
        }
        return;
    }
    emit_tag(w, n);
    emit_anchor_ex(em, n);
    if (parent_col < 0 && !w->canonical && !w->json && n->kind == 0 && n->style <= 1) {
        /* A DOCUMENT-ROOT empty scalar rides the quoted form: libyaml
         * renders "--- ''" and never a bare marker with nothing after
         * it. A plain-empty root emitted as NOTHING (the value law of
         * issue #290, "k:" — kept below for non-root contexts) sheds
         * the root node entirely; the re-parse of that stream produced
         * an ANY-styled empty root whose render is "" — and the bytes
         * diverged on round two (the nightly's r201 fuzz_roundtrip
         * byte-instability catch, ">\n! \n !<aaa: bbb\n...\n<NEL><NEL>",
         * whose second document's break-only content parses to a
         * plain-empty root). Quoting the root's emptiness makes every
         * empty-root spelling converge on the same fixpoint bytes. */
        yep_view vdec = wv(w, n->value);
        if (vdec.len == 0) {
            emit_dq(w, (const char*)vdec.p, vdec.len);
            return;
        }
    }
    if (parent_col < 0) {
        parent_col = 0; /* root scalar: block body at column 2 */
    }
    emit_scalar(w, n, parent_col, as_key);
}

/* ============================================================
 * yeptris#739 slice 3: JSON's own tree walk. In JSON mode every
 * collection is flow, the separators are fixed, and the YAML
 * machinery (props lines, style analysis, explicit-key law,
 * pretty depth) never fires — yet the generic emit_node ->
 * emit_flow path re-tests all of it per node and looks every
 * child up twice. This walk emits the same bytes with one
 * dispatch per node and two per map pair, and carries the node
 * POINTERS down the recursion (the DOM is const during emit; the
 * id re-lookups were 5% of the lane's samples). Pretty output
 * keeps the generic path: its depth/indent bookkeeping is the
 * point there.
 *
 * The pair/item specialists (#739): an unpropertied scalar key whose
 * value is an unpropertied clean STRING (the json_clean fact) writes
 * as one fused token — separator, "key", ':', "value" — through one
 * reservation; a clean string seq item likewise. The general path
 * writes byte-identical output for the same members (the consult is
 * strictly narrower than the general arms), so a declined member
 * changes nothing.
 * ============================================================ */
static void emit_json_node_p(yep_emitter* em, const yep_dnode* n);

/* The JSON-clean string scalar the specialists take: no tag, no
 * anchor, no alias, default tag (str), the fact bit set. */
static int json_plain_clean_str(const yep_dnode* n) {
    return n->kind == 0 && n->tag.len == 0 && n->anchor.len == 0 && n->tag_id == 0 && n->json_clean;
}

/* The typed-simple scalars the specialists take as VALUES/items: an
 * unpropertied null/bool/int/float. Tags decline (JSON quotes tagged
 * scalars — the default arm), anchors decline (the general path's
 * wr_anchor_check unserializable law must stay reachable). */
static int json_pair_value_ok(const yep_dnode* n) {
    if (json_plain_clean_str(n)) {
        return 1;
    }
    return n->kind == 0 && n->tag.len == 0 && n->anchor.len == 0 &&
           (n->tag_id == YEPTRIS_TAG_NULL || n->tag_id == YEPTRIS_TAG_BOOL ||
            n->tag_id == YEPTRIS_TAG_INT || n->tag_id == YEPTRIS_TAG_FLOAT);
}

/* The fused map pair (#739 cut 4): an unpropertied clean-string key
 * whose value is any SIMPLE scalar — clean string, null, bool,
 * JSON-number int, float — writes as one assembled token: separators,
 * "key", ':', value. The typed spellings are exactly
 * emit_canonical_scalar's (the same predicates, the same printer);
 * anything the specialist cannot prove declines to the general path,
 * so the bytes cannot drift. Short pairs cross in ONE stack-buffer
 * memcpy; longer ones ride the same piecewise writes. The
 * fixed-window streaming route never assembles past the window — the
 * piecewise arm declines per piece like emit_dq_json_raw does. */
int json_typed_token(yep_writer* w, uint8_t tag, const char* p, uint32_t len, char* numbuf,
                     const char** tp, uint32_t* tl, int* quoted) {
    (void)w;
    *quoted = 0;
    switch (tag) {
    case YEPTRIS_TAG_NULL:
        *tp = "null";
        *tl = 4;
        return 1;
    case YEPTRIS_TAG_BOOL: {
        int bv = yep_tag_bool_value(p, len);
        if (bv < 0) {
            return 0; /* not a bool word: the general path quotes it */
        }
        *tp = bv ? "true" : "false";
        *tl = bv ? 4u : 5u;
        return 1;
    }
    case YEPTRIS_TAG_INT:
        if (json_int_token(p, len)) {
            *tp = p;
            *tl = len;
            return 1;
        }
        return 0; /* decode-and-respell ints stay on the general path */
    case YEPTRIS_TAG_FLOAT: {
        const char* word = yep_tag_float_word(p, len);
        if (word != NULL) {
            /* the inf/nan words ride QUOTED in JSON (no JSON infinity):
             * punctuation-only constants, safe to assemble raw */
            *tp = word;
            *tl = (uint32_t)strlen(word);
            *quoted = 1;
            return 1;
        }
        char* end = NULL;
        /* the SAME 39-byte truncation the general arm strtod's through
         * (emit_canonical_scalar's tmp[40]): a longer numeric token
         * must accept/parse identically or the d2s bytes would drift */
        uint32_t copy = len < 39u ? len : 39u;
        memcpy(numbuf, p, copy);
        numbuf[copy] = '\0';
        double d = strtod(numbuf, &end);
        if (end == NULL || *end != '\0' || end == numbuf) {
            return 0; /* unparseable view: the general path quotes it */
        }
        int nf = yep_d2s_nonfinite(d, numbuf);
        if (nf > 0) {
            /* a decimal token that overflows to a non-finite double
             * ("2e999"): the JSON-number source token is the only
             * value-true strict-JSON image (the general arm's rule);
             * non-number text like a decoder's "Infinity" declines to
             * the general arm's quoting path */
            if (!json_number_token(p, len)) {
                return 0;
            }
            *tp = p;
            *tl = len;
            *quoted = 0;
            return 1;
        }
        *tl = (uint32_t)yep_d2s_json(d, numbuf);
        *tp = numbuf;
        return 1;
    }
    default:
        return 0;
    }
}

/* The dnode face of json_typed_token: the DOM walk's value node. */
static int json_pair_value_token(yep_writer* w, const yep_dnode* vn, char* numbuf, const char** tp,
                                 uint32_t* tl, int* quoted) {
    yep_view vv = wv(w, vn->value);
    return json_typed_token(w, vn->tag_id, vv.p, vv.len, numbuf, tp, tl, quoted);
}

/* Returns 1 = wrote (dry counts too), 0 = declined (no bytes
 * written — the caller takes the general path). */
static int emit_json_pair_fused(yep_writer* w, const yep_dnode* kn, const yep_dnode* vn, int sep) {
    yep_view kv = wv(w, kn->value);
    yep_view vv = wv(w, vn->value);
    int vstr = json_plain_clean_str(vn);
    char numbuf[48];
    const char* vt = NULL;
    uint32_t vtl = 0;
    int vquoted = 0;
    int typed = vstr ? 0 : json_pair_value_token(w, vn, numbuf, &vt, &vtl, &vquoted);
    if (!vstr && !typed) {
        return 0; /* a typed token the general path must respell/quote */
    }
    uint32_t sep_len = 0;
    if (sep) {
        sep_len = w->json_compact ? 1u : 2u;
    }
    uint32_t colon_len = w->json_compact ? 1u : 2u;
    uint32_t total =
        sep_len + kv.len + 2u + colon_len + (typed ? (vquoted ? 2u : 0u) + vtl : 2u + vv.len);
    /* the run-end law reads w->last for the root newline: spell the
     * byte that actually lands last (a digit tail for plain tokens) */
    w->last = (typed && !vquoted && vtl > 0) ? vt[vtl - 1] : '"';
    if (!w->skip_col && w->doc_ascii != 1) {
        /* #1490: the pair's col scan is arithmetic (bytes), so a dirty
         * document declines to the general pair path, whose wr_put
         * accounting prices characters exactly */
        return 0;
    }
    if (!w->skip_col) {
        w->col += (int)total;
    }
    if (w->dry) {
        w->len += total;
        return 1;
    }
    /* the assembled fast form: short pairs only, and only where the
     * write lands whole (the streaming window declines to piecewise) */
    int can_assemble = total <= 128u;
    if (can_assemble && !w->grow && w->cap != 0 && w->len + (size_t)total + 1 > w->cap) {
        can_assemble = 0; /* the window cannot hold the token */
    }
    if (can_assemble && !w->oom) {
        if (w->grow && !w->bounded && w->len + (size_t)total + 1 > w->cap) {
            wr_grow(w, total);
            if (w->oom) {
                w->len += total; /* keep counting: the caller fails on oom */
                return 1;
            }
            w->reserve = w->cap - w->len - 1;
        } else if (w->grow && w->bounded && w->len + (size_t)total + 1 > w->cap) {
            wr_oom(w);
            w->len += total;
            return 1;
        }
        char* q = w->p + w->len;
        w->reserve = (size_t)total <= w->reserve ? w->reserve - total : 0;
        if (sep_len == 1u) {
            *q++ = ',';
        } else if (sep_len == 2u) {
            memcpy(q, ", ", 2);
            q += 2;
        }
        *q++ = '"';
        if (kv.len > 0) {
            memcpy(q, kv.p, kv.len);
            q += kv.len;
        }
        *q++ = '"';
        if (colon_len == 1u) {
            *q++ = ':';
        } else {
            memcpy(q, ": ", 2);
            q += 2;
        }
        if (typed) {
            if (vquoted) {
                *q++ = '"';
            }
            if (vtl > 0) {
                memcpy(q, vt, vtl);
                q += vtl;
            }
            if (vquoted) {
                *q++ = '"';
            }
        } else {
            *q++ = '"';
            if (vv.len > 0) {
                memcpy(q, vv.p, vv.len);
                q += vv.len;
            }
            *q++ = '"';
        }
        w->len += total;
        wr_maybe_flush(w);
        return 1;
    }
    /* piecewise: same bytes, each piece carries its own decline law */
    if (sep) {
        if (w->json_compact) {
            wr_byte(w, ',');
        } else {
            wr_put(w, ", ", 2);
        }
    }
    emit_dq_json_raw(w, kv.p, kv.len);
    if (w->json_compact) {
        wr_byte(w, ':');
    } else {
        wr_put(w, ": ", 2);
    }
    if (vstr) {
        emit_dq_json_raw(w, vv.p, vv.len);
    } else if (vquoted) {
        emit_dq_json_raw(w, vt, vtl);
    } else {
        wr_put(w, vt, vtl);
    }
    return 1;
}

static void emit_json_flow_p(yep_emitter* em, const yep_dnode* n) {
    yep_writer* w = &em->w;
    int saved_flow = w->in_flow;
    w->in_flow = 1;
    const yep_dom* d = em->doc->dom;
    if (n->tag.len > 0) {
        emit_tag(w, n);
    }
    if (n->anchor.len > 0) {
        emit_anchor_ex(em, n);
    }
    int map = (n->kind == 2);
    wr_byte(w, map ? '{' : '[');
    uint32_t child = n->first_child;
    uint32_t idx = 0;
    while (child != UINT32_MAX) {
        const yep_dnode* cn = yep_dom_node(d, child);
        if (cn == NULL) {
            break;
        }
        if (map) {
            const yep_dnode* vn = yep_dom_node(d, cn->next_sibling);
            /* the specialist: clean string key + simple scalar value */
            if (vn != NULL && json_plain_clean_str(cn) && json_pair_value_ok(vn)) {
                if (emit_json_pair_fused(w, cn, vn, idx > 0)) {
                    child = vn->next_sibling;
                    idx++;
                    continue;
                }
            }
            if (idx > 0) {
                if (w->json_compact) {
                    wr_byte(w, ',');
                } else {
                    wr_put(w, ", ", 2);
                }
            }
            /* the one generic-path rule JSON keeps: a non-scalar key
             * rides the explicit "? key : " form — same bytes emit_flow
             * writes. (Propertied scalar keys used to join it; JSON
             * drops properties, so they ride the plain quoted form.) */
            if (cn->kind != 0) {
                wr_put(w, "? ", 2);
                emit_json_node_p(em, cn);
                wr_put(w, " : ", 3);
            } else {
                emit_json_node_p(em, cn);
                if (w->json_compact) {
                    wr_byte(w, ':');
                } else {
                    wr_put(w, ": ", 2);
                }
            }
            emit_json_node_p(em, vn);
            child = vn != NULL ? vn->next_sibling : UINT32_MAX;
        } else {
            /* the item specialist: a clean string or simple scalar item;
             * the token resolve runs before any byte is written, so a
             * decline reaches the general path untouched */
            char numbuf[48];
            const char* vt = NULL;
            uint32_t vtl = 0;
            int vquoted = 0;
            int fused = json_pair_value_ok(cn) &&
                        (json_plain_clean_str(cn) ||
                         json_pair_value_token(w, cn, numbuf, &vt, &vtl, &vquoted));
            if (fused) {
                if (idx > 0) {
                    if (w->json_compact) {
                        wr_byte(w, ',');
                    } else {
                        wr_put(w, ", ", 2);
                    }
                }
                if (json_plain_clean_str(cn)) {
                    yep_view cv = wv(w, cn->value);
                    emit_dq_json_raw(w, cv.p, cv.len);
                } else if (vquoted) {
                    emit_dq_json_raw(w, vt, vtl);
                } else {
                    wr_put(w, vt, vtl);
                }
                child = cn->next_sibling;
                idx++;
                continue;
            }
            if (idx > 0) {
                if (w->json_compact) {
                    wr_byte(w, ',');
                } else {
                    wr_put(w, ", ", 2);
                }
            }
            emit_json_node_p(em, cn);
            child = cn->next_sibling;
        }
        idx++;
    }
    wr_byte(w, map ? '}' : ']');
    w->in_flow = saved_flow;
}

static void emit_json_node_p(yep_emitter* em, const yep_dnode* n) {
    yep_writer* w = &em->w;
    if (n == NULL) {
        return;
    }
    if (n->kind == 3) { /* alias */
        emit_alias_ex(em, n);
        return;
    }
    if (n->kind == 1 || n->kind == 2) {
        emit_json_flow_p(em, n);
        return;
    }
    if (n->tag.len > 0) {
        emit_tag(w, n);
    }
    if (n->anchor.len > 0) {
        emit_anchor_ex(em, n);
    }
    emit_canonical_scalar(w, n);
}

/* ---- Psych/libyaml canonical document (psych_yaml + canonical) ----
 * libyaml's emitter with emitter->canonical set: every collection is
 * a flow collection written one member per line at best_indent per
 * nesting level, mappings use explicit "? key" / ": value" lines,
 * every member and element carries a trailing comma, the closing
 * bracket sits at the owner's column (root at 0), and every scalar is
 * double-quoted — string scalars bare, typed scalars (int / float /
 * bool) behind the non-specific "!" tag, null as `!!null ""`. Strings
 * fold at best_width with the continuation re-indented one level past
 * the entry column (libyaml's double-quoted fold walk, the same
 * emit_dq_ex the block lanes ride). The libyaml yaml_emit_options
 * canonical matrix (short/wrap/long/multiline/lead-multiline/
 * special × indentation 2 / 4) pins the bytes. */
static void emit_pc_node(yep_emitter* em, const yep_dnode* n, int indent_col);

static void emit_pc_scalar(yep_emitter* em, const yep_dnode* n, int indent_col) {
    yep_writer* w = &em->w;
    if (n->kind == YEP_DOM_ALIAS) {
        emit_alias_ex(em, n);
        return;
    }
    if (n->tag.len > 0) {
        emit_tag(w, n);
    }
    if (n->anchor.len > 0) {
        emit_anchor_ex(em, n);
    }
    yep_view vdec = wv(w, n->value);
    const char* p = (const char*)vdec.p;
    uint32_t len = vdec.len;
    int fold_col = indent_col + w->indent;
    if (n->tag.len == 0) {
        uint8_t tag = n->tag_id;
        if (tag == YEPTRIS_TAG_NULL) {
            wr_put(w, "!!null \"\"", 9);
            return;
        }
        if (tag == YEPTRIS_TAG_INT || tag == YEPTRIS_TAG_FLOAT || tag == YEPTRIS_TAG_BOOL) {
            /* typed scalars: non-specific "!" tag + double-quoted value
             * ("! \"7\"" / "! \"true\"") */
            wr_put(w, "! ", 2);
            emit_dq_ex(w, p, len, fold_col, w->best_width);
            return;
        }
    }
    emit_dq_ex(w, p, len, fold_col, w->best_width);
}

static void emit_pc_node(yep_emitter* em, const yep_dnode* n, int indent_col) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    if (n == NULL) {
        return;
    }
    if (n->kind == YEP_DOM_SCALAR || n->kind == YEP_DOM_ALIAS) {
        emit_pc_scalar(em, n, indent_col);
        return;
    }
    int map = n->kind == YEP_DOM_MAPPING;
    if (n->tag.len > 0) {
        emit_tag(w, n); /* writes its own trailing space */
    }
    if (n->anchor.len > 0) {
        emit_anchor_ex(em, n); /* writes its own trailing space */
    }
    wr_byte(w, map ? '{' : '[');
    if (n->count == 0) {
        wr_byte(w, map ? '}' : ']');
        return;
    }
    wr_byte(w, '\n');
    int child_indent = indent_col + w->indent;
    if (map) {
        uint32_t c = n->first_child;
        while (c != UINT32_MAX) {
            const yep_dnode* kn = yep_dom_node(d, c);
            if (kn == NULL) {
                break;
            }
            const yep_dnode* vn =
                kn->next_sibling != UINT32_MAX ? yep_dom_node(d, kn->next_sibling) : NULL;
            wr_indent(w, child_indent);
            wr_put(w, "? ", 2);
            emit_pc_node(em, kn, child_indent);
            wr_byte(w, '\n');
            wr_indent(w, child_indent);
            wr_put(w, ": ", 2);
            if (vn != NULL) {
                emit_pc_node(em, vn, child_indent);
            } else {
                wr_put(w, "!!null \"\"", 9); /* malformed pair: libyaml's empty null */
            }
            wr_put(w, ",\n", 2);
            c = vn != NULL ? vn->next_sibling : UINT32_MAX;
        }
    } else {
        for (uint32_t c = n->first_child; c != UINT32_MAX; c = yep_dom_node(d, c)->next_sibling) {
            const yep_dnode* cn = yep_dom_node(d, c);
            if (cn == NULL) {
                break;
            }
            wr_indent(w, child_indent);
            emit_pc_node(em, cn, child_indent);
            wr_put(w, ",\n", 2);
        }
    }
    wr_indent(w, indent_col);
    wr_byte(w, map ? '}' : ']');
}

/* One YAML document of the set: the shared per-document body of the
 * combined emit and the multi-document stream writer (#2032). `multi`
 * forces the explicit start marker. */
static void emit_yaml_doc(yep_emitter* em, uint32_t i, int multi) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    const yep_dnode* root = yep_dom_node(d, d->docs[i]);
    if (w->yaml_version) {
        /* the YAML directive line opens the document; a directive
         * requires an explicit "---" marker (Psych's header option) */
        wr_put(w, w->yaml_version == 12 ? "%YAML 1.2\n" : "%YAML 1.1\n", 10);
    }
    if (w->preserve_comments) {
        (void)wr_cmt_leading(em, d->docs[i], 0);
    }
    if (multi || w->explicit_doc_start || w->yaml_version) {
        /* libyaml parity: a scalar root rides the marker line
         * ("--- 42"); collections take the marker alone. Psych's
         * canonical form puts even a scalar root on its own line. */
        wr_put(w,
               ((w->explicit_doc_start || w->yaml_version) && root != NULL &&
                root->kind == YEP_DOM_SCALAR && !root->flow && !(w->psych_yaml && w->canonical) &&
                !(w->psych_yaml && root->tag.len == 0 && root->tag_id == (uint8_t)YEPTRIS_TAG_NULL))
                   ? "--- "
                   : "---\n",
               4);
    }
    if (w->psych_yaml && w->canonical) {
        /* Psych/libyaml canonical document (emit_pc_node above) */
        int saved_flow = w->in_flow;
        w->in_flow = 1; /* flow emission: tag/anchor validity checks */
        if (root != NULL) {
            emit_pc_node(em, root, 0);
        }
        w->in_flow = saved_flow;
        if (w->last != '\n') {
            wr_byte(w, '\n');
        }
        if (w->preserve_comments) {
            wr_cmt_trailing(em, d->docs[i]);
        }
        if (w->explicit_doc_end) {
            wr_put(w, "...\n", 4);
        }
        return;
    }
    if (root != NULL && (root->kind == 1 || root->kind == 2) && !root->flow && !w->canonical &&
        root->count > 0 && (root->tag.len > 0 || root->anchor.len > 0)) {
        /* count > 0: an EMPTY propertied collection takes
         * emit_node's inline empty-form ("! &a {}") — the leading
         * props line DUPLICATED it ("! &a\n! &a {}") and every
         * round shed a line (the nightly's run 38167237445; the
         * catch-56 law, root side) */
        /* root block-collection props ride their own leading line;
         * scalars and flow collections carry them inline */
        if (root->tag.len > 0) {
            yep_view tdec3 = wv(w, root->tag);
            wr_tag_token(w, &tdec3);
        }
        if (root->anchor.len > 0 && !anchor_name_unspellable(w, root)) {
            /* the r235 law: the lead line writes the name UNQUOTED
             * and anchor names have no quoting -- a name the spell
             * law rejects has no safe lead-line spelling. The r235
             * nightly's riding-colon names ("&:" and the artifact's
             * "&k:\"" — run 42739927952, crash-5de6f9ff) re-parsed
             * as an anchored empty KEY of the follow-on collection
             * (the anchor lost, s1 != s2, byte growth); the
             * colon-tail law fails the serialize like every other
             * anchor write path (the r228 "&: |" law) */
            if (root->tag.len > 0) {
                wr_byte(w, ' '); /* props need the separator */
            }
            yep_view adec3 = wv(w, root->anchor);
            wr_byte(w, '&');
            wr_put(w, (const char*)adec3.p, adec3.len);
        }
        wr_byte(w, '\n');
    }
    emit_node(em, d->docs[i], -2, 0); /* root content at column 0 */
    seg_flush(w);                     /* belt and braces: the outermost flow collection
                                       * already handed its line over */
    if (w->preserve_comments) {
        wr_cmt_trailing(em, d->docs[i]);
    }
    if (w->last != '\n') {
        wr_byte(w, '\n');
    }
    if (w->explicit_doc_end) {
        /* #2032: libyaml's implicit=false document end — "..." on its
         * own line after the content's trailing newline. */
        wr_put(w, "...\n", 4);
    }
}

/* The shared run body: every field reset and the per-document loop.
 * only_index >= 0 emits just that document (the stream writer's entry);
 * force_marker makes the explicit '---' line unconditional (a
 * single-document set written as a stream still opens with the marker). */
static size_t yep_emit_run_sel(yep_emitter* em, int dry, int only_index, int force_marker) {
    yep_writer* w = &em->w;
    const yep_dom* d = em->doc->dom;
    /* the flow segment assembler's buffer: one line segment, shared by
     * every nesting level of the pass (the assembler's own comment) */
    char seg[YEP_FLOW_SEG_CAP];
    /* The doc-level purity fact (#1490's gate, hoisted): an all-ASCII
     * document keeps the byte arithmetic everywhere (the hot loops stay
     * byte-priced, no per-span scans); a multibyte document arms the
     * per-span gates. The INPUT half is the parse-side fact (parse.c's
     * encoding gate — no added pass); the arena half holds decoded and
     * copied strings, so it still earns one SWAR pass per run — small
     * by construction (zero-copy views ride the input region). Derived
     * once, shared by the dry and wet passes. */
    if (w->doc_ascii < 0) {
        w->doc_ascii = d->input_ascii &&
                       (d->str == NULL || d->str_len == 0 || wr_span_ascii(d->str, d->str_len));
    }
    w->dry = dry;
    w->len = 0;
    w->reserve = 0;
    w->last = 0;
    w->force_flow = 0;
    w->flushed = 0;
    w->sink_aborted = 0;
    w->col = 0;
    w->sc_i = 0;
    /* #739: the JSON lanes that never fold set skip_col — the fold
     * machinery (plain-fold column, flow wrap, pretty depth) is the
     * only col reader, and none of it arms without json_pretty. One
     * assignment per run covers every em.w init site (the ledger's
     * zero-every-field law). */
    w->skip_col = w->json && !w->json_pretty;
    w->seg = seg;
    w->seg_len = 0;
    yep_nametab_clear(&em->canon_names);
    if (w->json) {
        /* JSON has no multi-document streams and no document marker */
        if (d->dcount == 1) {
            const yep_dnode* root = yep_dom_node(d, d->docs[0]);
            if (w->json_pretty) {
                emit_node(em, d->docs[0], -2, 0);
            } else {
                emit_json_node_p(em, root);
            }
            if (root != NULL && root->kind != 0 && w->last != '\n') {
                wr_byte(w, '\n');
            }
        }
        return w->flushed + w->len;
    }
    int multi = (d->dcount > 1) || w->canonical || force_marker;
    if (only_index >= 0) {
        if ((uint32_t)only_index < d->dcount) {
            emit_yaml_doc(em, (uint32_t)only_index, multi);
            if (w->preserve_comments && (uint32_t)only_index + 1 == d->dcount) {
                wr_cmt_footer(em);
            }
        }
    } else {
        for (uint32_t i = 0; i < d->dcount; i++) {
            emit_yaml_doc(em, i, multi);
        }
        if (w->preserve_comments) {
            wr_cmt_footer(em);
        }
    }
    return w->flushed + w->len;
}

size_t yep_emit_run(yep_emitter* em, int dry) {
    return yep_emit_run_sel(em, dry, -1, 0);
}

size_t yep_emit_run_doc(yep_emitter* em, uint32_t index) {
    return yep_emit_run_sel(em, 0, (int)index, 1);
}
