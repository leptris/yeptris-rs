/* bounded.h — the bounded-parse law's arithmetic, one home (issue #2020).
 *
 * A parse over N input bytes may allocate O(N) — never O(N^2) and never
 * an unbounded expansion. The caps are the published contract
 * (docs/security.md):
 *
 *   - nodes: at most N + 1024 (every node consumes at least one input
 *     byte, so the grammar makes the bound airtight for valid documents);
 *   - expanded bytes: at most 128 * N + 1 MiB (the DOM string arena's
 *     headroom for folds, escapes, tags and anchors, and — same formula —
 *     the engine's resolved-tag composition budget; a %TAG prefix
 *     repeated per node is otherwise quadratic in the input).
 *
 * N is the input length the parse front-end handed the engine (post
 * BOM strip / UTF-16-32 transcode / NEL-LS-PS normalization), the same
 * basis the DOM's `input_len` records. N == 0 means "no source input"
 * (the document-building mutation API): uncapped, the caps are
 * parse-only.
 *
 * A parse that would cross a cap fails YEPTRIS_ERROR_MEMORY — the same
 * status on every route, so the eager DOM build, the lazy tape build
 * and the event faces cannot disagree. */
#ifndef YEP_BOUNDED_H
#define YEP_BOUNDED_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define YEP_BOUND_NODE_SLACK 1024u
#define YEP_BOUND_BYTE_FACTOR 128u
#define YEP_BOUND_BYTE_SLACK (1u << 20)

/* The byte cap for an input of input_len bytes, saturating at SIZE_MAX
 * (an absurd input_len can never wrap the formula past the cap). */
static inline size_t yep_bound_bytes(size_t input_len) {
    if (input_len > (SIZE_MAX - (size_t)YEP_BOUND_BYTE_SLACK) / (size_t)YEP_BOUND_BYTE_FACTOR) {
        return SIZE_MAX;
    }
    return input_len * (size_t)YEP_BOUND_BYTE_FACTOR + (size_t)YEP_BOUND_BYTE_SLACK;
}

/* The node cap for an input of input_len bytes (saturating). */
static inline size_t yep_bound_nodes(size_t input_len) {
    if (input_len > SIZE_MAX - (size_t)YEP_BOUND_NODE_SLACK) {
        return SIZE_MAX;
    }
    return input_len + (size_t)YEP_BOUND_NODE_SLACK;
}

/* Would `used + need` expanded bytes cross the cap? 1 = within, 0 = past.
 * Wrap-free: both sides are checked against the cap before subtracting. */
static inline int yep_bound_bytes_ok(size_t input_len, size_t used, size_t need) {
    if (input_len == 0) {
        return 1;
    }
    size_t cap = yep_bound_bytes(input_len);
    if (used > cap || need > cap - used) {
        return 0;
    }
    return 1;
}

/* Is `count` nodes within the node cap? */
static inline int yep_bound_nodes_ok(size_t input_len, size_t count) {
    return input_len == 0 || count <= yep_bound_nodes(input_len);
}

#ifdef __cplusplus
}
#endif

#endif /* YEP_BOUNDED_H */
