/* comment.c — the YAML comment scanner (issue #1948, CST-lite).
 *
 * MECE: bytes -> facts. Finds the spans that are COMMENTS in valid YAML
 * input so the DOM can record them and the emitter re-emit them. The
 * grammar's own rule: '#' opens a comment only at line start or after a
 * blank (space/tab), and never inside a quoted scalar or a block
 * scalar's content. The walk is lexical and line-oriented:
 *   - single/double quoted scalars: their quote state persists across
 *     lines while open ('' doubling and backslash escapes honored);
 *   - block scalars (| / > at a value start, with optional chomping/
 *     indent modifiers, then EOL or blanks-then-comment): following lines
 *     indented deeper than the header line's indentation are content
 *     (blank lines are content too) until a non-blank dedent;
 *   - a quote or block indicator only starts a scalar at a token
 *     boundary (line start or after blank/': '/'-' / flow indicator), so
 *     an apostrophe inside a plain scalar ("it's") stays content.
 * The first pass answers '#'-free buffers with no allocation and no
 * second pass (the caller gates on memchr before calling). */

#include <string.h>

#include "scan/scan.h"

static inline int cmt_blank(unsigned char c) {
    return c == ' ' || c == '\t';
}

/* A quote or block indicator begins a scalar only at a token boundary:
 * line start, a blank, ':', '-', ',', '?', or a flow indicator. */
static inline int cmt_token_start(const char* p, size_t line_start, size_t pos) {
    if (pos == line_start) {
        return 1;
    }
    unsigned char prev = (unsigned char)p[pos - 1];
    if (cmt_blank(prev)) {
        return 1;
    }
    return prev == ':' || prev == '-' || prev == ',' || prev == '?' || prev == '[' || prev == '{';
}

size_t yep_scan_comments(const char* p, size_t len, yep_comment_span* out, size_t cap) {
    size_t count = 0;
    if (p == NULL || len == 0) {
        return 0;
    }
    size_t i = 0; /* line start */
    uint32_t line = 1;
    int dq = 0, sq = 0; /* open multi-line quoted scalar */
    int in_block = 0;
    size_t block_parent = 0; /* the block header line's indentation */
    while (i < len) {
        size_t le = i;
        while (le < len && p[le] != '\n' && p[le] != '\r') {
            le++;
        }
        size_t next = le;
        if (next < len) {
            if (p[next] == '\r' && next + 1 < len && p[next + 1] == '\n') {
                next += 2;
            } else {
                next += 1;
            }
        }
        size_t ind = i;
        while (ind < le && cmt_blank((unsigned char)p[ind])) {
            ind++;
        }
        int blank_line = (ind >= le);
        if (in_block) {
            if (blank_line || (ind - i) > block_parent) {
                i = next;
                line++;
                continue; /* block scalar content (or a blank): no comment here */
            }
            in_block = 0; /* a dedent ends the block scalar */
        }
        size_t pos = i;
        while (pos < le) {
            if (dq) {
                while (pos < le) {
                    if (p[pos] == '\\') {
                        pos += 2;
                        continue;
                    }
                    if (p[pos] == '"') {
                        pos++;
                        dq = 0;
                        break;
                    }
                    pos++;
                }
                continue;
            }
            if (sq) {
                while (pos < le) {
                    if (p[pos] == '\'') {
                        if (pos + 1 < le && p[pos + 1] == '\'') {
                            pos += 2;
                            continue;
                        }
                        pos++;
                        sq = 0;
                        break;
                    }
                    pos++;
                }
                continue;
            }
            unsigned char c = (unsigned char)p[pos];
            if (c == '#' && (pos == i || cmt_blank((unsigned char)p[pos - 1]))) {
                size_t end = le;
                while (end > pos && cmt_blank((unsigned char)p[end - 1])) {
                    end--;
                }
                int own = 1;
                for (size_t k = i; k < pos; k++) {
                    if (!cmt_blank((unsigned char)p[k])) {
                        own = 0;
                        break;
                    }
                }
                if (out != NULL && count < cap) {
                    yep_comment_span* s = &out[count];
                    s->off = (uint32_t)pos;
                    s->len = (uint32_t)(end - pos);
                    s->line = line;
                    s->col = (uint32_t)(pos - i + 1);
                    s->indent = (uint32_t)(ind - i);
                    s->own_line = (uint8_t)own;
                    s->pad[0] = s->pad[1] = s->pad[2] = 0;
                }
                count++;
                break; /* the rest of the line is the comment */
            }
            if (c == '"' && cmt_token_start(p, i, pos)) {
                pos++;
                int closed = 0;
                while (pos < le) {
                    if (p[pos] == '\\') {
                        pos += 2;
                        continue;
                    }
                    if (p[pos] == '"') {
                        pos++;
                        closed = 1;
                        break;
                    }
                    pos++;
                }
                if (!closed) {
                    dq = 1;
                }
                continue;
            }
            if (c == '\'' && cmt_token_start(p, i, pos)) {
                pos++;
                int closed = 0;
                while (pos < le) {
                    if (p[pos] == '\'') {
                        if (pos + 1 < le && p[pos + 1] == '\'') {
                            pos += 2;
                            continue;
                        }
                        pos++;
                        closed = 1;
                        break;
                    }
                    pos++;
                }
                if (!closed) {
                    sq = 1;
                }
                continue;
            }
            if ((c == '|' || c == '>') && cmt_token_start(p, i, pos)) {
                size_t k = pos + 1;
                int mods = 0;
                while (k < le && mods < 2 &&
                       (p[k] == '+' || p[k] == '-' || (p[k] >= '1' && p[k] <= '9'))) {
                    k++;
                    mods++;
                }
                size_t b = pos;
                while (b > i && cmt_blank((unsigned char)p[b - 1])) {
                    b--;
                }
                int value_start = (b == i) || p[b - 1] == ':' || p[b - 1] == '-';
                if (value_start && (k >= le || cmt_blank((unsigned char)p[k]))) {
                    in_block = 1;
                    block_parent = ind - i;
                }
                pos = k;
                continue;
            }
            pos++;
        }
        i = next;
        line++;
    }
    return count;
}
