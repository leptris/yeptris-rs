/* keydup.c — decoded JSON key identity (#2032); see keydup.h. */

#include <string.h>

#include "keydup.h"

#include "../memory/allocator.h"
#include "../parse/scalars.h"

int yep_key_scratch_reserve(yep_key_scratch* s, size_t need) {
    if (need <= s->cap) {
        return 1;
    }
    size_t cap = s->cap ? s->cap : 64;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            return 0;
        }
        cap *= 2;
    }
    const yep_allocator* sys = yep_system_allocator();
    char* nb = (char*)yep_alloc(sys, cap);
    if (nb == NULL) {
        return 0;
    }
    if (s->buf != NULL) {
        memcpy(nb, s->buf, s->cap < need ? s->cap : need);
        yep_free(sys, s->buf);
    }
    s->buf = nb;
    s->cap = cap;
    return 1;
}

void yep_key_scratch_free(yep_key_scratch* s) {
    if (s == NULL) {
        return;
    }
    if (s->buf != NULL) {
        yep_free(yep_system_allocator(), s->buf);
    }
    s->buf = NULL;
    s->cap = 0;
}

size_t yep_json_key_decode(const char* p, size_t off, size_t len, char* dst) {
    /* the JSON double-quoted finisher (the DOM builders' own decoder) */
    return (size_t)yep_finish_double_into(p, (uint32_t)off, (uint32_t)(off + len), dst,
                                          (uint32_t)len);
}

int yep_json_key_equal(const char* p, size_t o1, size_t l1, int esc1, size_t o2, size_t l2,
                       int esc2, yep_key_scratch* s) {
    if (l1 == l2 && yep_key_raw_eq(p, (uint32_t)o1, (uint32_t)l1, (uint32_t)o2, (uint32_t)l2)) {
        return 1;
    }
    if (!esc1 && !esc2) {
        return 0; /* neither key has escapes: raw content IS the decoded content */
    }
    if (!yep_key_scratch_reserve(s, l1 + l2 + 1)) {
        return -1;
    }
    size_t n1 = yep_json_key_decode(p, o1, l1, s->buf);
    size_t n2 = yep_json_key_decode(p, o2, l2, s->buf + l1);
    return (n1 == n2 && memcmp(s->buf, s->buf + l1, n1) == 0) ? 1 : 0;
}

static uint64_t fnv1a(const char* p, size_t n) {
    uint64_t h = 0xCBF29CE484222325ull;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

int yep_json_key_hash(const char* p, size_t off, size_t len, int esc, yep_key_scratch* s,
                      uint64_t* out) {
    if (!esc) {
        *out = fnv1a(p + off, len);
        return 1;
    }
    if (!yep_key_scratch_reserve(s, len + 1)) {
        return 0;
    }
    size_t n = yep_json_key_decode(p, off, len, s->buf);
    *out = fnv1a(s->buf, n);
    return 1;
}
