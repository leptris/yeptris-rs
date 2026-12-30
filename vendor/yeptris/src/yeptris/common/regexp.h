/* regexp.h — the bounded regex kernel shared by the schema pattern
 * keyword and JSONPath's match()/search() (RFC 9485 I-Regexp).
 *
 * The kernel (common/regexp.c) is a Pike-style Thompson NFA over UTF-8
 * code points with fixed program budgets: literals, '.', character
 * classes, groups, alternation, the quantifiers, anchors and the
 * \p{...} / \P{...} Unicode general-category escapes. 1 match, 0 no
 * match, -1 invalid pattern (or over budget). */
#ifndef YEP_RE_H
#define YEP_RE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

int yep_re_search(const char* pat, uint32_t pat_len, const char* s, uint32_t s_len);

/* The retained-program cache behind the compiled schema (#885 item 3):
 * pattern source -> compiled NFA, populated at compile time, immutable
 * afterwards (read-only sharing, the document law). A miss — a NULL
 * cache included — compiles fresh with yep_re_search's exact verdicts;
 * cache_add returns 1 stored, 0 not retained (invalid pattern, empty,
 * table full — misses recompile), -1 allocation failure (loud). */
typedef struct yep_re_cache yep_re_cache;
yep_re_cache* yep_re_cache_new(void);
void yep_re_cache_free(yep_re_cache* t);
int yep_re_cache_add(yep_re_cache* t, const char* pat, uint32_t plen);
int yep_re_cache_search(const yep_re_cache* t, const char* pat, uint32_t plen, const char* s,
                        uint32_t s_len);

/* Unicode general-category membership over the kernel's generated
 * category tables (the one home for category truth). `name` is the
 * RFC 9485 I-Regexp category code ("Lu", "Zs", "Nd", ...); returns 1
 * when the scalar `cp` is in that category, 0 otherwise, -1 for an
 * unknown name. The JSON5 face asks these for the ECMAScript
 * IdentifierName classes and the Zs whitespace set. */
int yep_unicode_prop_has(const char* name, size_t nl, uint32_t cp);

#ifdef __cplusplus
}
#endif

#endif /* YEP_RE_H */
