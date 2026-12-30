/* query_in.h — the query module's internal seams (not public ABI).
 *
 * ptr.c is the ONE JSON Pointer resolver (RFC 6901): its tokenizer,
 * index grammar and key-match rule are shared by the tape leg and the
 * DOM leg, and the patch face (patch.c) re-walks the DOM through the
 * same locator so a pointer has one meaning in every face.
 */
#ifndef YEP_QUERY_IN_H
#define YEP_QUERY_IN_H

#include <stddef.h>
#include <stdint.h>

#include <yeptris/error.h>
#include <yeptris/query.h>

#include "dom/dom.h"

#ifdef __cplusplus
extern "C" {
#endif

#define YEP_PTR_NONE UINT32_MAX
#define YEP_PTR_TOK_INLINE 128

/* A decoded reference token (RFC 6901 §4: `~1` -> '/', `~0` -> '~',
 * one pass). A token with no '~' borrows the pointer's own bytes; an
 * escaped one decodes into inl, or a heap buffer (heap != NULL) when it
 * overflows inl. Release with yep_ptr_tok_release. */
typedef struct yep_ptr_tok {
    const char* p;
    size_t len;
    char* heap;
    char inl[YEP_PTR_TOK_INLINE];
} yep_ptr_tok;

/* What the DOM locator found.
 *
 * target != YEP_PTR_NONE: the pointer names an existing node.
 * target == YEP_PTR_NONE (NOT_FOUND):
 *   - parent != YEP_PTR_NONE: the pointer's parent prefix resolved to a
 *     CONTAINER and the FINAL token named nothing in it; tok/is_index/
 *     is_append/index describe the final step (the `add` shape);
 *   - parent == YEP_PTR_NONE: an earlier step failed (a missing member,
 *     a step through a scalar, an index out of range mid-path).
 * is_root is set for the empty pointer (target = the root, parent =
 * YEP_PTR_NONE). The target is the node as stored — an alias child is
 * not followed (removal must unlink the alias node itself); the view
 * fill follows aliases. */
typedef struct yep_ptr_hit {
    uint32_t target;
    uint32_t parent;
    int is_root;
    int is_index;  /* the final token is an RFC 6901 array index (index set) */
    int is_append; /* the final token is "-" (the end-of-array marker) */
    size_t index;
    yep_ptr_tok tok;
} yep_ptr_hit;

/* Resolves ptr/len over the DOM from `root` (a node id, or the
 * document's root). Returns YEPTRIS_OK (target found),
 * YEPTRIS_ERROR_NOT_FOUND (hit says where the walk stopped),
 * YEPTRIS_ERROR_ARG (malformed pointer syntax), or
 * YEPTRIS_ERROR_MEMORY. hit->tok may own heap memory: release with
 * yep_ptr_hit_release on every path. */
YeptrisStatus yep_ptr_dom_locate(const yep_dom* d, uint32_t root, const char* ptr, size_t len,
                                 yep_ptr_hit* hit);
void yep_ptr_hit_release(yep_ptr_hit* hit);

/* Fills a view from a DOM node (kind, decoded bytes, typed value) —
 * the DOM half of the route law (ptr.c's tape leg fills the tape half). */
void yep_ptr_dom_view(const yep_dom* d, uint32_t node, YeptrisPointerView* out);

/* Follows alias chains to the target (bounded: a cycle answers
 * YEP_PTR_NONE) — the alias law shared by the view fill and the patch
 * face's node comparisons. */
uint32_t yep_ptr_dom_final(const yep_dom* d, uint32_t id);

/* Compares a raw tape STR span (inner bytes, escapes intact) with a
 * decoded token: 1 match, 0 no match, -1 allocation failure. The tape
 * half's key-match rule, shared with the JMESPath face. */
int yep_ptr_tape_key_eq(const char* src, uint32_t off, uint32_t len, const char* tok,
                        size_t tok_len);

#ifdef __cplusplus
}
#endif

#endif /* YEP_QUERY_IN_H */
