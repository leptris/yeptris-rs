/* jsonpath_result.c — the public result surface: value views, element
 * and member access, the bulk array read, the Normalized Paths
 * (RFC 9535 §2.7) and the JSON serialization.
 *
 * Results are frozen before they leave the evaluator (every reachable
 * container is synthetic), so every accessor here is a read of
 * immutable data — safe to share across threads. The root handle (0)
 * is the nodelist as a synthetic ARRAY; element i's Normalized Path
 * lives in the result's path chain (key bytes in the value store's
 * string buffer). */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/jmespath.h>
#include <yeptris/jsonpath.h>

#include "query/jmes.h"
#include "query/jsonpath.h"

static void jp_fill_value(const yeptris_jsonpath_result* r, uint32_t h, YeptrisJsonPathValue* out) {
    memset(out, 0, sizeof(*out));
    YeptrisJmesValue jv;
    memset(&jv, 0, sizeof(jv));
    (void)yq_fill_value(r->store, h, &jv);
    out->kind = jv.kind;
    out->b = jv.b;
    out->is_int = jv.is_int;
    out->reserved = 0;
    out->i64 = jv.i64;
    out->f64 = jv.f64;
    out->str = jv.str;
    out->str_len = jv.str_len;
    out->count = jv.count;
}

YEPTRIS_API void yeptris_jsonpath_result_free(yeptris_jsonpath_result* r) {
    if (r == NULL) {
        return;
    }
    if (r->store != NULL) {
        yq_result_dispose(r->store);
    }
    free(r->path_nodes);
    free(r->list_paths);
    free(r);
}

YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_result_root(const yeptris_jsonpath_result* r) {
    return r == NULL ? YEPTRIS_JSONPATH_NONE : 0;
}

YEPTRIS_API size_t yeptris_jsonpath_result_count(const yeptris_jsonpath_result* r) {
    return r == NULL ? 0 : r->count;
}

YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_result_at(const yeptris_jsonpath_result* r,
                                                             size_t index) {
    if (r == NULL || r->store == NULL || index >= r->count) {
        return YEPTRIS_JSONPATH_NONE;
    }
    const yq_val* v = &r->store->vals[0];
    if (v->kind != YQV_ARRAY || v->src != YQV_SYNTH || index >= v->count) {
        return YEPTRIS_JSONPATH_NONE;
    }
    return r->store->items[v->child_off + (uint32_t)index];
}

YEPTRIS_API YeptrisStatus yeptris_jsonpath_value(const yeptris_jsonpath_result* r,
                                                 YeptrisJsonPathHandle h,
                                                 YeptrisJsonPathValue* out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (r == NULL || r->store == NULL || out == NULL || h >= r->store->nvals) {
        return YEPTRIS_ERROR_ARG;
    }
    jp_fill_value(r, h, out);
    return YEPTRIS_OK;
}

YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_array_at(const yeptris_jsonpath_result* r,
                                                            YeptrisJsonPathHandle h, size_t index) {
    if (r == NULL || r->store == NULL || h >= r->store->nvals) {
        return YEPTRIS_JSONPATH_NONE;
    }
    const yq_val* v = &r->store->vals[h];
    if (v->kind != YQV_ARRAY) {
        return YEPTRIS_JSONPATH_NONE;
    }
    if (v->src == YQV_SYNTH) {
        if (index >= v->count) {
            return YEPTRIS_JSONPATH_NONE;
        }
        return r->store->items[v->child_off + (uint32_t)index];
    }
    if (index >= UINT32_MAX) {
        return YEPTRIS_JSONPATH_NONE;
    }
    yeptris_jmes_result* m = r->store;
    yq_iter it;
    if (!yq_iter_init(m, h, 0, &it)) {
        return YEPTRIS_JSONPATH_NONE;
    }
    for (size_t i = 0;; i++) {
        uint32_t eh = YEPTRIS_JMES_NONE;
        if (!yq_iter_next(m, &it, NULL, &eh)) {
            return YEPTRIS_JSONPATH_NONE;
        }
        if (i == index) {
            return eh;
        }
    }
}

YEPTRIS_API size_t yeptris_jsonpath_array_values(const yeptris_jsonpath_result* r,
                                                 YeptrisJsonPathHandle h, YeptrisJsonPathValue* out,
                                                 size_t cap) {
    if (r == NULL || r->store == NULL || h >= r->store->nvals) {
        return 0;
    }
    const yq_val* v = &r->store->vals[h];
    if (v->kind != YQV_ARRAY) {
        return 0;
    }
    if (v->src == YQV_SYNTH) {
        size_t n = v->count;
        for (size_t i = 0; i < cap && i < n; i++) {
            jp_fill_value(r, r->store->items[v->child_off + (uint32_t)i], &out[i]);
        }
        return n;
    }
    yeptris_jmes_result* m = r->store;
    yq_iter it;
    if (!yq_iter_init(m, h, 0, &it)) {
        return 0;
    }
    size_t i = 0;
    for (;;) {
        uint32_t eh = YEPTRIS_JMES_NONE;
        if (!yq_iter_next(m, &it, NULL, &eh)) {
            break;
        }
        if (out != NULL && i < cap) {
            jp_fill_value(r, eh, &out[i]);
        }
        i++;
    }
    return i;
}

YEPTRIS_API int yeptris_jsonpath_object_at(const yeptris_jsonpath_result* r,
                                           YeptrisJsonPathHandle h, size_t index, const char** key,
                                           size_t* key_len, YeptrisJsonPathHandle* value) {
    if (key != NULL) {
        *key = NULL;
    }
    if (key_len != NULL) {
        *key_len = 0;
    }
    if (value != NULL) {
        *value = YEPTRIS_JSONPATH_NONE;
    }
    if (r == NULL || r->store == NULL || h >= r->store->nvals) {
        return 0;
    }
    const yq_val* v = &r->store->vals[h];
    if (v->kind != YQV_OBJECT || v->src != YQV_SYNTH) {
        return 0;
    }
    if (index >= v->count) {
        return 0;
    }
    const yq_pair* p = &r->store->pairs[v->child_off + (uint32_t)index];
    if (key != NULL) {
        *key = p->key_len != 0 ? r->store->sbuf + p->key_off : NULL;
    }
    if (key_len != NULL) {
        *key_len = p->key_len;
    }
    if (value != NULL) {
        *value = p->val;
    }
    return 1;
}

YEPTRIS_API YeptrisJsonPathHandle yeptris_jsonpath_object_get(const yeptris_jsonpath_result* r,
                                                              YeptrisJsonPathHandle h,
                                                              const char* key, size_t key_len) {
    if (r == NULL || r->store == NULL || h >= r->store->nvals || (key == NULL && key_len != 0)) {
        return YEPTRIS_JSONPATH_NONE;
    }
    const yq_val* v = &r->store->vals[h];
    if (v->kind != YQV_OBJECT || v->src != YQV_SYNTH) {
        return YEPTRIS_JSONPATH_NONE;
    }
    for (uint32_t i = 0; i < v->count; i++) {
        const yq_pair* p = &r->store->pairs[v->child_off + i];
        if (p->key_len == key_len &&
            (key_len == 0 || memcmp(r->store->sbuf + p->key_off, key, key_len) == 0)) {
            return p->val;
        }
    }
    return YEPTRIS_JSONPATH_NONE;
}

/* ---- Normalized Paths (RFC 9535 §2.7) ------------------------------------ */

static size_t jp_escaped_len(const char* p, size_t n, int* overflow) {
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        size_t add;
        if (c == '\b' || c == '\f' || c == '\n' || c == '\r' || c == '\t' || c == '\'' ||
            c == '\\') {
            add = 2;
        } else if (c < 0x20) {
            add = 6; /* \u00xx */
        } else {
            add = 1;
        }
        if (out > SIZE_MAX - add) {
            *overflow = 1;
            return 0;
        }
        out += add;
    }
    return out;
}

static size_t jp_escape_write(char* dst, const char* p, size_t n) {
    static const char hex[] = "0123456789abcdef";
    size_t w = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        switch (c) {
        case '\b':
            dst[w++] = '\\';
            dst[w++] = 'b';
            break;
        case '\f':
            dst[w++] = '\\';
            dst[w++] = 'f';
            break;
        case '\n':
            dst[w++] = '\\';
            dst[w++] = 'n';
            break;
        case '\r':
            dst[w++] = '\\';
            dst[w++] = 'r';
            break;
        case '\t':
            dst[w++] = '\\';
            dst[w++] = 't';
            break;
        case '\'':
            dst[w++] = '\\';
            dst[w++] = '\'';
            break;
        case '\\':
            dst[w++] = '\\';
            dst[w++] = '\\';
            break;
        default:
            if (c < 0x20) {
                dst[w++] = '\\';
                dst[w++] = 'u';
                dst[w++] = '0';
                dst[w++] = '0';
                dst[w++] = hex[(c >> 4) & 0x0F];
                dst[w++] = hex[c & 0x0F];
            } else {
                dst[w++] = (char)c;
            }
            break;
        }
    }
    return w;
}

static size_t jp_index_len(uint32_t v) {
    size_t n = 1;
    while (v >= 10) {
        v /= 10;
        n++;
    }
    return n;
}

static size_t jp_index_write(char* dst, uint32_t v) {
    char tmp[16];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    } while (v != 0);
    for (size_t i = 0; i < n; i++) {
        dst[i] = tmp[n - 1 - i];
    }
    return n;
}

YEPTRIS_API char* yeptris_jsonpath_result_path(const yeptris_jsonpath_result* r, size_t index,
                                               size_t* len) {
    if (len != NULL) {
        *len = 0;
    }
    if (r == NULL || r->store == NULL || index >= r->count || r->list_paths == NULL) {
        return NULL;
    }
    /* the chain leaf -> root, bounded by the path pool */
    uint32_t id = r->list_paths[index];
    size_t nchain = 0;
    for (uint32_t p = id; p != UINT32_MAX && p < r->npath_nodes && nchain < r->npath_nodes;
         p = r->path_nodes[p].parent) {
        nchain++;
    }
    if (nchain == 0) {
        return NULL;
    }
    uint32_t* chain = malloc(nchain * sizeof(*chain));
    if (chain == NULL) {
        return NULL;
    }
    size_t k = 0;
    for (uint32_t p = id; p != UINT32_MAX && p < r->npath_nodes && k < nchain;
         p = r->path_nodes[p].parent) {
        chain[k++] = p;
    }
    nchain = k;
    size_t total = 1; /* '$' */
    int overflow = 0;
    for (size_t i = nchain; i > 0 && !overflow; i--) {
        const jp_path_node* n = &r->path_nodes[chain[i - 1]];
        if (n->parent == UINT32_MAX) {
            continue; /* the root */
        }
        size_t add;
        if (n->is_index) {
            add = jp_index_len(n->index) + 2;
        } else {
            const char* kp = n->key_len != 0 ? r->store->sbuf + n->key_off : NULL;
            add = jp_escaped_len(kp, n->key_len, &overflow) + 4; /* [' ... '] */
        }
        if (!overflow && total > SIZE_MAX - add) {
            overflow = 1;
        }
        if (!overflow) {
            total += add;
        }
    }
    if (overflow || total == SIZE_MAX) {
        free(chain);
        return NULL;
    }
    char* out = malloc(total + 1);
    if (out == NULL) {
        free(chain);
        return NULL;
    }
    size_t w = 0;
    out[w++] = '$';
    for (size_t i = nchain; i > 0; i--) {
        const jp_path_node* n = &r->path_nodes[chain[i - 1]];
        if (n->parent == UINT32_MAX) {
            continue;
        }
        if (n->is_index) {
            out[w++] = '[';
            w += jp_index_write(out + w, n->index);
            out[w++] = ']';
        } else {
            out[w++] = '[';
            out[w++] = '\'';
            const char* kp = n->key_len != 0 ? r->store->sbuf + n->key_off : NULL;
            w += jp_escape_write(out + w, kp, n->key_len);
            out[w++] = '\'';
            out[w++] = ']';
        }
    }
    out[w] = '\0';
    free(chain);
    if (len != NULL) {
        *len = w;
    }
    return out;
}

YEPTRIS_API char* yeptris_jsonpath_result_json(const yeptris_jsonpath_result* r, size_t* len) {
    if (len != NULL) {
        *len = 0;
    }
    if (r == NULL || r->store == NULL) {
        return NULL;
    }
    return yeptris_jmes_result_json(r->store, len);
}
