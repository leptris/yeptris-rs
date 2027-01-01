/* ptr.c — the ONE JSON Pointer resolver (RFC 6901, issue #1944).
 *
 * The walk runs twice — over the strict JSON tape's records
 * (yeptris_tape_at_pointer, and the document face when the document
 * still carries its lazy JSON tape: no tree, no re-parse) and over the
 * DOM — but every VERDICT lives once here: the reference-token
 * scanner (RFC 6901 §3-§4 escapes), the array-index grammar, the
 * key-match rule and the view-filling contract. A pointer has one
 * meaning however the document was built (the route law).
 */

#include <string.h>

#include <yeptris/query.h>

#include "common/error.h"
#include "common/string_view.h"
#include "doc.h"
#include "dom/dom.h"
#include "memory/allocator.h"
#include "parse/numbers.h"
#include "parse/scalars.h" /* yep_finish_double_into: the JSON string unescape */
#include "query/query_in.h"
#include "resolve/resolver.h"
#include "scan/json.h"

static const yep_allocator* ptr_sys(void) {
    return yep_system_allocator();
}

/* ---- the syntax + tokenizer (shared by both routes) ------------------- */

/* RFC 6901 §3-§4: the empty string is the whole document; otherwise the
 * pointer starts with '/' and every '~' introduces an escape — ~0 or
 * ~1 only (a dangling '~' or any other escape is invalid). O(len). */
static int ptr_syntax_ok(const char* p, size_t len) {
    if (len == 0) {
        return 1;
    }
    if (p == NULL || p[0] != '/') {
        return 0;
    }
    for (size_t i = 0; i < len; i++) {
        if (p[i] != '~') {
            continue;
        }
        if (i + 1 >= len) {
            return 0;
        }
        if (p[i + 1] != '0' && p[i + 1] != '1') {
            return 0;
        }
        i++;
    }
    return 1;
}

typedef struct ptr_iter {
    const char* p;
    size_t len;
    size_t at;
    int root;
} ptr_iter;

static void ptr_iter_init(ptr_iter* it, const char* p, size_t len) {
    it->p = p;
    it->len = len;
    it->at = 0;
    it->root = (len == 0);
}

/* Yields the next RAW (still ~-escaped) reference token: the bytes
 * between the leading '/' and the next '/' (or the end). 0 when done. */
static int ptr_iter_next(ptr_iter* it, const char** raw, size_t* raw_len) {
    if (it->root || it->at >= it->len) {
        return 0;
    }
    size_t start = it->at + 1;
    size_t end = start;
    while (end < it->len && it->p[end] != '/') {
        end++;
    }
    *raw = it->p + start;
    *raw_len = end - start;
    it->at = end;
    return 1;
}

/* Decodes one raw token: ~1 -> '/', ~0 -> '~', ONE pass ("~01" is the
 * two-byte text "~1"). A token with no '~' borrows the pointer's bytes;
 * an escaped one decodes into t->inl, or a heap buffer when it
 * overflows. 0 ok, -1 allocation failure. */
static int ptr_tok_decode(yep_ptr_tok* t, const char* raw, size_t raw_len) {
    t->p = raw;
    t->len = raw_len;
    t->heap = NULL;
    if (raw_len == 0 || memchr(raw, '~', raw_len) == NULL) {
        return 0;
    }
    char* dst;
    if (raw_len <= sizeof(t->inl)) {
        dst = t->inl;
    } else {
        dst = (char*)yep_alloc(ptr_sys(), raw_len);
        if (dst == NULL) {
            return -1;
        }
        t->heap = dst;
    }
    size_t o = 0;
    for (size_t i = 0; i < raw_len; i++) {
        if (raw[i] == '~' && i + 1 < raw_len) {
            dst[o++] = raw[i + 1] == '1' ? '/' : '~';
            i++;
        } else {
            dst[o++] = raw[i];
        }
    }
    t->p = dst;
    t->len = o;
    return 0;
}

static void ptr_tok_release(yep_ptr_tok* t) {
    if (t->heap != NULL) {
        yep_free(ptr_sys(), t->heap);
        t->heap = NULL;
    }
}

/* RFC 6901 §4: array-index = "0" / (%x31-39 *(%x30-39)). "01", "-1",
 * "1e0", "-" and "" are NOT indices (on a sequence they name nothing;
 * on a mapping they are ordinary member names); a digit run that
 * overflows size_t is out of range. 1 = index, *out set. */
static int ptr_index(const char* p, size_t len, size_t* out) {
    if (len == 0) {
        return 0;
    }
    if (p[0] == '0') {
        if (len == 1) {
            *out = 0;
            return 1;
        }
        return 0;
    }
    if (p[0] < '1' || p[0] > '9') {
        return 0;
    }
    size_t v = 0;
    for (size_t i = 0; i < len; i++) {
        if (p[i] < '0' || p[i] > '9') {
            return 0;
        }
        if (v > (SIZE_MAX - 9) / 10) {
            return 0;
        }
        v = v * 10 + (size_t)(p[i] - '0');
    }
    *out = v;
    return 1;
}

/* ---- the tape leg ------------------------------------------------------ */

typedef struct ptr_trec {
    uint8_t k;
    uint32_t off;
    uint32_t len;
} ptr_trec;

/* One record read: the interleaved record is primary when the walk
 * filled it (the fused/lenient routes); otherwise the columns carry
 * the tape (the strict columns route). Never materializes. */
static void tape_rec(const yeptris_json_tape* t, size_t i, ptr_trec* r) {
    if (t->recs != NULL && t->_rec_primary) {
        yeptris_tape_rec v = t->recs[i];
        r->k = (uint8_t)(v & 0xFFu);
        r->len = (uint32_t)((v >> 8) & 0xFFFFFFu);
        r->off = (uint32_t)(v >> 32);
    } else {
        r->k = t->kinds[i];
        r->off = t->offs[i];
        r->len = t->lens[i];
    }
}

/* The index one past the value recorded at i (a container spans to its
 * matching CLOSE record). */
static size_t tape_rec_next(size_t i, ptr_trec r) {
    if (r.k == YEP_T_SEQ_OPEN || r.k == YEP_T_MAP_OPEN) {
        return (size_t)r.off + 1;
    }
    return i + 1;
}

/* Compares a raw JSON string span (inner bytes, escapes intact) with a
 * decoded token. 1 match, 0 no match, -1 allocation failure. Shared
 * with the JMESPath face (query_in.h) — the one tape-key equality. */
int yep_ptr_tape_key_eq(const char* src, uint32_t off, uint32_t len, const char* tok,
                        size_t tok_len) {
    const char* p = src + off;
    if (memchr(p, '\\', len) == NULL) {
        return len == tok_len && (len == 0 || memcmp(p, tok, len) == 0);
    }
    char inl[128];
    char* heap = NULL;
    char* dst;
    if (len <= sizeof(inl)) {
        dst = inl;
    } else {
        dst = (char*)yep_alloc(ptr_sys(), len);
        if (dst == NULL) {
            return -1;
        }
        heap = dst;
    }
    uint32_t n = yep_finish_double_into(src, off, off + len, dst, len);
    int eq = (size_t)n == tok_len && (n == 0 || memcmp(dst, tok, n) == 0);
    if (heap != NULL) {
        yep_free(ptr_sys(), heap);
    }
    return eq;
}

/* Fills the view from one tape record: the tape half of the view
 * contract (the DOM half is yep_ptr_dom_view). */
static YeptrisStatus tape_fill_view(const yeptris_json_tape* t, ptr_trec r,
                                    YeptrisPointerView* out) {
    const char* src = (const char*)t->_src;
    switch (r.k) {
    case YEP_T_NULL:
        out->kind = YEPTRIS_POINTER_NULL;
        return YEPTRIS_OK;
    case YEP_T_TRUE:
        out->kind = YEPTRIS_POINTER_BOOL;
        out->b = 1;
        return YEPTRIS_OK;
    case YEP_T_FALSE:
        out->kind = YEPTRIS_POINTER_BOOL;
        out->b = 0;
        return YEPTRIS_OK;
    case YEP_T_SEQ_OPEN:
        out->kind = YEPTRIS_POINTER_SEQUENCE;
        return YEPTRIS_OK;
    case YEP_T_MAP_OPEN:
        out->kind = YEPTRIS_POINTER_MAPPING;
        return YEPTRIS_OK;
    case YEP_T_STR: {
        const char* p = src + r.off;
        out->kind = YEPTRIS_POINTER_STRING;
        if (memchr(p, '\\', r.len) == NULL) {
            out->str = r.len ? p : NULL;
            out->str_len = r.len;
            return YEPTRIS_OK;
        }
        /* an escaped span decodes into a heap buffer the view OWNS:
         * the decoded bytes are the answer on both routes (route law) */
        char* dst = (char*)yep_alloc(ptr_sys(), r.len ? r.len : 1);
        if (dst == NULL) {
            return YEPTRIS_ERROR_MEMORY;
        }
        uint32_t n = yep_finish_double_into(src, r.off, r.off + r.len, dst, r.len);
        out->str = dst;
        out->str_len = n;
        out->owned = 1;
        return YEPTRIS_OK;
    }
    case YEP_T_INT:
    case YEP_T_FLOAT:
    case YEP_T_NUM: {
        size_t j = 0;
        int shape = 0;
        int64_t iv = 0;
        double dv = 0;
        if (!yep_json_number_scan(src + r.off, r.len, &j, &shape, &iv, &dv) || j != r.len) {
            /* only a lenient tape's deferred NUM record can land here */
            yep_error_set(yep_error_tls(), YEP_ERR_POINTER, 0, 0, r.off,
                          "json pointer: the tape's number span at byte %u does not re-scan",
                          (unsigned)r.off);
            return YEPTRIS_ERROR_PARSE;
        }
        out->str = src + r.off;
        out->str_len = r.len;
        if (shape == 0) {
            out->kind = YEPTRIS_POINTER_INT;
            out->i64 = iv;
            out->exact = 1;
        } else if (shape == 1) {
            out->kind = YEPTRIS_POINTER_FLOAT;
            out->f64 = dv;
        } else {
            out->kind = YEPTRIS_POINTER_INT; /* integer text beyond int64 */
            out->f64 = dv;
        }
        return YEPTRIS_OK;
    }
    default:
        return YEPTRIS_ERROR_INTERNAL;
    }
}

/* The tape walk: r starts at the root record (index 1) and every
 * reference token steps it. */
static YeptrisStatus tape_at_pointer(const yeptris_json_tape* tape, const char* ptr, size_t len,
                                     YeptrisPointerView* out) {
    if (tape->_src == NULL || tape->count < 2) {
        return YEPTRIS_ERROR_NOT_FOUND;
    }
    const char* src = (const char*)tape->_src;
    size_t idx = 1;
    ptr_trec r;
    tape_rec(tape, idx, &r);
    ptr_iter it;
    ptr_iter_init(&it, ptr, len);
    const char* raw;
    size_t raw_len;
    while (ptr_iter_next(&it, &raw, &raw_len)) {
        yep_ptr_tok tok;
        if (ptr_tok_decode(&tok, raw, raw_len) != 0) {
            return YEPTRIS_ERROR_MEMORY;
        }
        YeptrisStatus st = YEPTRIS_ERROR_NOT_FOUND;
        if (r.k == YEP_T_MAP_OPEN) {
            size_t close = (size_t)r.off;
            if (close >= tape->count) {
                ptr_tok_release(&tok);
                return YEPTRIS_ERROR_INTERNAL;
            }
            size_t c = idx + 1;
            while (c + 1 < close) {
                ptr_trec k, v;
                tape_rec(tape, c, &k);
                tape_rec(tape, c + 1, &v);
                if (k.k == YEP_T_STR) {
                    int eq = yep_ptr_tape_key_eq(src, k.off, k.len, tok.p, tok.len);
                    if (eq < 0) {
                        ptr_tok_release(&tok);
                        return YEPTRIS_ERROR_MEMORY;
                    }
                    if (eq) {
                        idx = c + 1;
                        r = v;
                        st = YEPTRIS_OK;
                        break;
                    }
                }
                c = tape_rec_next(c + 1, v);
            }
        } else if (r.k == YEP_T_SEQ_OPEN) {
            size_t index = 0;
            size_t close = (size_t)r.off;
            if (close >= tape->count) {
                ptr_tok_release(&tok);
                return YEPTRIS_ERROR_INTERNAL;
            }
            if (ptr_index(tok.p, tok.len, &index)) {
                size_t c = idx + 1;
                size_t n = 0;
                while (c < close) {
                    ptr_trec v;
                    tape_rec(tape, c, &v);
                    if (n == index) {
                        idx = c;
                        r = v;
                        st = YEPTRIS_OK;
                        break;
                    }
                    n++;
                    c = tape_rec_next(c, v);
                }
            }
        }
        ptr_tok_release(&tok);
        if (st != YEPTRIS_OK) {
            return st;
        }
    }
    return tape_fill_view(tape, r, out);
}

/* ---- the DOM leg ------------------------------------------------------- */

/* Follows alias chains to the target (bounded: a cycle answers NONE). */
static uint32_t dom_final(const yep_dom* d, uint32_t id) {
    for (int hops = 0; id != UINT32_MAX && hops < 64; hops++) {
        const yep_dnode* n = yep_dom_node(d, id);
        if (n == NULL || n->kind != YEP_DOM_ALIAS) {
            return id;
        }
        if (n->target == UINT32_MAX) {
            return UINT32_MAX;
        }
        id = n->target;
    }
    return UINT32_MAX;
}

/* One intermediate step over the DOM: the child `raw` names in `cur`
 * (a mapping member or a sequence element), or YEP_PTR_NONE. */
static uint32_t dom_step(const yep_dom* d, uint32_t cur, const char* raw, size_t raw_len,
                         int* oom) {
    cur = dom_final(d, cur);
    const yep_dnode* cn = cur == UINT32_MAX ? NULL : yep_dom_node(d, cur);
    if (cn == NULL) {
        return UINT32_MAX;
    }
    yep_ptr_tok tok;
    if (ptr_tok_decode(&tok, raw, raw_len) != 0) {
        *oom = 1;
        return UINT32_MAX;
    }
    uint32_t next = UINT32_MAX;
    if (cn->kind == YEP_DOM_MAPPING) {
        uint32_t c = cn->first_child;
        while (c != UINT32_MAX) {
            const yep_dnode* k = yep_dom_node(d, c);
            if (k == NULL) {
                break;
            }
            uint32_t v = k->next_sibling;
            if (v == UINT32_MAX) {
                break;
            }
            const yep_dnode* kn = yep_dom_node(d, dom_final(d, c));
            if (kn != NULL && kn->kind == YEP_DOM_SCALAR) {
                yep_view kv = yep_dom_view(d, kn->value);
                if (kv.len == tok.len && (kv.len == 0 || memcmp(kv.p, tok.p, kv.len) == 0)) {
                    next = v;
                    break;
                }
            }
            const yep_dnode* vn = yep_dom_node(d, v);
            c = vn == NULL ? UINT32_MAX : vn->next_sibling;
        }
    } else if (cn->kind == YEP_DOM_SEQUENCE) {
        size_t index = 0;
        if (ptr_index(tok.p, tok.len, &index) && index < cn->count) {
            uint32_t c = cn->first_child;
            for (size_t i = 0; i < index && c != UINT32_MAX; i++) {
                const yep_dnode* n = yep_dom_node(d, c);
                c = n == NULL ? UINT32_MAX : n->next_sibling;
            }
            next = c;
        }
    }
    ptr_tok_release(&tok);
    return next;
}

YeptrisStatus yep_ptr_dom_locate(const yep_dom* d, uint32_t root, const char* ptr, size_t len,
                                 yep_ptr_hit* hit) {
    memset(hit, 0, sizeof(*hit));
    hit->target = YEP_PTR_NONE;
    hit->parent = YEP_PTR_NONE;
    if (d == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (!ptr_syntax_ok(ptr, len)) {
        yep_error_set(
            yep_error_tls(), YEP_ERR_POINTER, 0, 0, 0,
            "invalid JSON Pointer syntax: a non-empty pointer starts with '/' and escapes "
            "'~' as ~0 or ~1");
        return YEPTRIS_ERROR_ARG;
    }
    if (len == 0) {
        hit->is_root = 1;
        uint32_t r = dom_final(d, root);
        if (r == UINT32_MAX || yep_dom_node(d, r) == NULL) {
            return YEPTRIS_ERROR_NOT_FOUND;
        }
        hit->target = r;
        return YEPTRIS_OK;
    }
    uint32_t cur = dom_final(d, root);
    if (cur == UINT32_MAX) {
        return YEPTRIS_ERROR_NOT_FOUND;
    }
    ptr_iter it;
    ptr_iter_init(&it, ptr, len);
    const char* raw = NULL;
    const char* prev_raw = NULL;
    size_t raw_len = 0;
    size_t prev_len = 0;
    int have_prev = 0;
    int oom = 0;
    while (ptr_iter_next(&it, &raw, &raw_len)) {
        if (have_prev) {
            uint32_t next = dom_step(d, cur, prev_raw, prev_len, &oom);
            if (oom) {
                return YEPTRIS_ERROR_MEMORY;
            }
            if (next == UINT32_MAX) {
                return YEPTRIS_ERROR_NOT_FOUND;
            }
            cur = next;
        }
        prev_raw = raw;
        prev_len = raw_len;
        have_prev = 1;
    }
    if (!have_prev) {
        return YEPTRIS_ERROR_NOT_FOUND;
    }
    if (ptr_tok_decode(&hit->tok, prev_raw, prev_len) != 0) {
        return YEPTRIS_ERROR_MEMORY;
    }
    cur = dom_final(d, cur);
    const yep_dnode* cn = cur == UINT32_MAX ? NULL : yep_dom_node(d, cur);
    if (cn == NULL) {
        return YEPTRIS_ERROR_NOT_FOUND;
    }
    if (cn->kind == YEP_DOM_MAPPING) {
        hit->parent = cur;
        hit->is_index = ptr_index(hit->tok.p, hit->tok.len, &hit->index);
        hit->is_append = (hit->tok.len == 1 && hit->tok.p[0] == '-');
        uint32_t c = cn->first_child;
        while (c != UINT32_MAX) {
            const yep_dnode* k = yep_dom_node(d, c);
            if (k == NULL) {
                break;
            }
            uint32_t v = k->next_sibling;
            if (v == UINT32_MAX) {
                break;
            }
            const yep_dnode* kn = yep_dom_node(d, dom_final(d, c));
            if (kn != NULL && kn->kind == YEP_DOM_SCALAR) {
                yep_view kv = yep_dom_view(d, kn->value);
                if (kv.len == hit->tok.len &&
                    (kv.len == 0 || memcmp(kv.p, hit->tok.p, kv.len) == 0)) {
                    hit->target = v;
                    return YEPTRIS_OK;
                }
            }
            const yep_dnode* vn = yep_dom_node(d, v);
            c = vn == NULL ? UINT32_MAX : vn->next_sibling;
        }
        return YEPTRIS_ERROR_NOT_FOUND;
    }
    if (cn->kind == YEP_DOM_SEQUENCE) {
        hit->parent = cur;
        hit->is_append = (hit->tok.len == 1 && hit->tok.p[0] == '-');
        if (!ptr_index(hit->tok.p, hit->tok.len, &hit->index)) {
            return YEPTRIS_ERROR_NOT_FOUND;
        }
        hit->is_index = 1;
        if (hit->index >= cn->count) {
            return YEPTRIS_ERROR_NOT_FOUND;
        }
        uint32_t c = cn->first_child;
        for (size_t i = 0; i < hit->index && c != UINT32_MAX; i++) {
            const yep_dnode* n = yep_dom_node(d, c);
            c = n == NULL ? UINT32_MAX : n->next_sibling;
        }
        if (c == UINT32_MAX) {
            return YEPTRIS_ERROR_NOT_FOUND;
        }
        hit->target = c;
        return YEPTRIS_OK;
    }
    return YEPTRIS_ERROR_NOT_FOUND; /* a scalar (or an alias to one) */
}

void yep_ptr_hit_release(yep_ptr_hit* hit) {
    if (hit == NULL) {
        return;
    }
    ptr_tok_release(&hit->tok);
}

uint32_t yep_ptr_dom_final(const yep_dom* d, uint32_t id) {
    return dom_final(d, id);
}

void yep_ptr_dom_view(const yep_dom* d, uint32_t node, YeptrisPointerView* out) {
    memset(out, 0, sizeof(*out));
    uint32_t id = dom_final(d, node);
    const yep_dnode* n = id == UINT32_MAX ? NULL : yep_dom_node(d, id);
    if (n == NULL) {
        out->kind = YEPTRIS_POINTER_NULL;
        return;
    }
    switch (n->kind) {
    case YEP_DOM_SEQUENCE:
        out->kind = YEPTRIS_POINTER_SEQUENCE;
        return;
    case YEP_DOM_MAPPING:
        out->kind = YEPTRIS_POINTER_MAPPING;
        return;
    case YEP_DOM_SCALAR: {
        yep_view v = yep_dom_view(d, n->value);
        switch (n->tag_id) {
        case YEPTRIS_TAG_NULL:
            out->kind = YEPTRIS_POINTER_NULL;
            return;
        case YEPTRIS_TAG_BOOL: {
            int b = yep_tag_bool_value(v.p, v.len);
            if (b < 0) {
                b = yep_num_bool(v.p, v.len);
            }
            out->kind = YEPTRIS_POINTER_BOOL;
            out->b = (uint8_t)(b != 0);
            return;
        }
        case YEPTRIS_TAG_INT:
        case YEPTRIS_TAG_FLOAT: {
            size_t j = 0;
            int shape = 0;
            int64_t iv = 0;
            double dv = 0;
            if (yep_json_number_scan(v.p, v.len, &j, &shape, &iv, &dv) && j == v.len) {
                if (shape == 0) {
                    out->kind = YEPTRIS_POINTER_INT;
                    out->i64 = iv;
                    out->exact = 1;
                } else if (shape == 1) {
                    out->kind = YEPTRIS_POINTER_FLOAT;
                    out->f64 = dv;
                } else {
                    out->kind = YEPTRIS_POINTER_INT;
                    out->f64 = dv;
                }
            } else if (yep_num_i64(v.p, v.len, &iv) == 0) {
                out->kind = YEPTRIS_POINTER_INT;
                out->i64 = iv;
                out->exact = 1;
            } else {
                double f = 0;
                (void)yep_num_f64(v.p, v.len, &f);
                out->kind =
                    n->tag_id == YEPTRIS_TAG_INT ? YEPTRIS_POINTER_INT : YEPTRIS_POINTER_FLOAT;
                out->f64 = f;
            }
            out->str = v.len ? v.p : NULL;
            out->str_len = v.len;
            return;
        }
        default:
            /* STR and every exotic scalar the JSON model has no kind
             * for (timestamp, binary, custom tag) answer STRING */
            out->kind = YEPTRIS_POINTER_STRING;
            out->str = v.len ? v.p : NULL;
            out->str_len = v.len;
            return;
        }
    }
    default:
        out->kind = YEPTRIS_POINTER_NULL;
        return;
    }
}

/* ---- the public entries ------------------------------------------------ */

YEPTRIS_API void yeptris_pointer_view_free(YeptrisPointerView* view) {
    if (view == NULL) {
        return;
    }
    if (view->owned && view->str != NULL) {
        yep_free(ptr_sys(), (void*)view->str);
    }
    memset(view, 0, sizeof(*view));
}

YEPTRIS_API YeptrisStatus yeptris_tape_at_pointer(const yeptris_json_tape* tape, const char* ptr,
                                                  size_t len, YeptrisPointerView* out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (tape == NULL || out == NULL || (ptr == NULL && len > 0)) {
        yep_error_set(yep_error_tls(), YEP_ERR_POINTER, 0, 0, 0,
                      "invalid argument to yeptris_tape_at_pointer");
        return YEPTRIS_ERROR_ARG;
    }
    if (!ptr_syntax_ok(ptr, len)) {
        yep_error_set(
            yep_error_tls(), YEP_ERR_POINTER, 0, 0, 0,
            "invalid JSON Pointer syntax: a non-empty pointer starts with '/' and escapes "
            "'~' as ~0 or ~1");
        return YEPTRIS_ERROR_ARG;
    }
    return tape_at_pointer(tape, ptr, len, out);
}

YEPTRIS_API YeptrisStatus yeptris_document_at_pointer(YeptrisDocument doc, const char* ptr,
                                                      size_t len, YeptrisPointerView* out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (doc == NULL || out == NULL || (ptr == NULL && len > 0)) {
        yep_error_set(yep_error_tls(), YEP_ERR_POINTER, 0, 0, 0,
                      "invalid argument to yeptris_document_at_pointer");
        return YEPTRIS_ERROR_ARG;
    }
    if (!ptr_syntax_ok(ptr, len)) {
        yep_error_set(
            yep_error_tls(), YEP_ERR_POINTER, 0, 0, 0,
            "invalid JSON Pointer syntax: a non-empty pointer starts with '/' and escapes "
            "'~' as ~0 or ~1");
        return YEPTRIS_ERROR_ARG;
    }
    yeptris_document* d = (yeptris_document*)doc;
    /* a document that still carries its lazy JSON tape answers from the
     * tape with no materialization; the mutex keeps a concurrent first
     * touch from dropping the tape under the walk */
    yep_lazy_mutex_lock(&d->lazy_mu);
    if (d->dom == NULL && d->lazy_kind == 0 && d->lazy_tape != NULL) {
        YeptrisStatus st = tape_at_pointer((const yeptris_json_tape*)d->lazy_tape, ptr, len, out);
        yep_lazy_mutex_unlock(&d->lazy_mu);
        return st;
    }
    yep_lazy_mutex_unlock(&d->lazy_mu);
    yep_dom* dom = yep_doc_dom(d);
    if (dom == NULL || dom->dcount == 0) {
        return YEPTRIS_ERROR_NOT_FOUND;
    }
    yep_ptr_hit hit;
    YeptrisStatus st = yep_ptr_dom_locate(dom, dom->docs[0], ptr, len, &hit);
    if (st == YEPTRIS_OK) {
        yep_ptr_dom_view(dom, hit.target, out);
    }
    yep_ptr_hit_release(&hit);
    return st;
}
