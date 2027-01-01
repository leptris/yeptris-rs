/* keydup.h — decoded JSON key identity for duplicate-key detection (#2032).
 *
 * MECE: the ONE truth for "are these two object member names the same
 * key?" — RFC 8259 compares member names by their DECODED string values
 * ("a" and "\u0061" are duplicates). Both duplicate-key detectors (the
 * fast lazy-tape walk in tape.c and the general strict-JSON walker in
 * parse/strict_json.c) ride these helpers; escape decoding is the
 * existing finisher (yep_finish_double_into) — no second escape grammar.
 */
#ifndef YEP_KEYDUP_H
#define YEP_KEYDUP_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Growable scratch for decoded key content (rare: only keys carrying a
 * backslash escape ever decode). */
typedef struct yep_key_scratch {
    char* buf;
    size_t cap;
} yep_key_scratch;

/* Ensures the scratch holds at least `need` bytes. 1 ok, 0 OOM. */
int yep_key_scratch_reserve(yep_key_scratch* s, size_t need);

/* Releases the scratch's storage (NULL-safe). */
void yep_key_scratch_free(yep_key_scratch* s);

/* Decodes the raw string content p[off, off+len) (quotes excluded; the
 * escape grammar is already validated) into dst (capacity >= len);
 * returns the decoded byte count. Decoding only shrinks. */
size_t yep_json_key_decode(const char* p, size_t off, size_t len, char* dst);

/* Exact decoded equality of two key contents. Identical raw bytes are
 * identical decoded (the common case, no decode). Otherwise, when neither
 * key carries an escape the raw forms ARE the decoded forms and a byte
 * mismatch is final; when either carries one, both decode into the
 * scratch and compare. 1 equal, 0 different, -1 OOM. */
int yep_json_key_equal(const char* p, size_t o1, size_t l1, int esc1, size_t o2, size_t l2,
                       int esc2, yep_key_scratch* s);

/* FNV-1a 64 of the DECODED key bytes (unescaped keys hash their raw
 * content in place; escaped keys decode into the scratch first). 1 ok,
 * 0 OOM. */
int yep_json_key_hash(const char* p, size_t off, size_t len, int esc, yep_key_scratch* s,
                      uint64_t* out);

/* The common comparison inlined for hot walks: equal lengths and equal
 * raw bytes (no scratch, no decode). */
static inline int yep_key_raw_eq(const char* p, uint32_t o1, uint32_t l1, uint32_t o2,
                                 uint32_t l2) {
    if (l1 != l2) {
        return 0;
    }
    if (l1 <= 16) {
        for (uint32_t k = 0; k < l1; k++) {
            if (p[o1 + k] != p[o2 + k]) {
                return 0;
            }
        }
        return 1;
    }
    return memcmp(p + o1, p + o2, l1) == 0;
}

#ifdef __cplusplus
}
#endif

#endif /* YEP_KEYDUP_H */
