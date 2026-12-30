/* jmes_result.c — the public result surface: value views, element and
 * member access, the bulk array read and the JSON serialization.
 *
 * Results are frozen before they leave the evaluator (every reachable
 * container is synthetic), so every accessor here is a read of
 * immutable data — safe to share across threads. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/jmespath.h>

#include "query/jmes.h"

static int yq_fill_value(const yeptris_jmes_result* r, uint32_t h, YeptrisJmesValue* out) {
    memset(out, 0, sizeof(*out));
    const yq_val* v = &r->vals[h];
    switch (v->kind) {
    case YQV_NULL:
        out->kind = YEPTRIS_JMES_NULL;
        break;
    case YQV_BOOL:
        out->kind = YEPTRIS_JMES_BOOL;
        out->b = v->b;
        break;
    case YQV_INT:
        out->kind = YEPTRIS_JMES_NUMBER;
        out->is_int = 1;
        out->i64 = v->i;
        out->f64 = (double)v->i;
        break;
    case YQV_FLOAT:
        out->kind = YEPTRIS_JMES_NUMBER;
        out->is_int = 0;
        out->f64 = v->f;
        break;
    case YQV_STR: {
        size_t len = 0;
        const char* p = yq_str(r, h, &len);
        out->kind = YEPTRIS_JMES_STRING;
        out->str = len != 0 ? p : NULL;
        out->str_len = len;
        break;
    }
    case YQV_ARRAY:
        out->kind = YEPTRIS_JMES_ARRAY;
        out->count = v->count;
        break;
    case YQV_OBJECT:
        out->kind = YEPTRIS_JMES_OBJECT;
        out->count = v->count;
        break;
    default:
        out->kind = YEPTRIS_JMES_NULL;
        break;
    }
    return 0;
}

YEPTRIS_API void yeptris_jmes_result_free(yeptris_jmes_result* r) {
    yq_result_dispose(r);
}

YEPTRIS_API YeptrisJmesHandle yeptris_jmes_result_root(const yeptris_jmes_result* r) {
    return r == NULL ? YEPTRIS_JMES_NONE : 0;
}

YEPTRIS_API YeptrisStatus yeptris_jmes_value(const yeptris_jmes_result* r, YeptrisJmesHandle h,
                                             YeptrisJmesValue* out) {
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
    if (r == NULL || out == NULL || h >= r->nvals) {
        return YEPTRIS_ERROR_ARG;
    }
    yq_fill_value(r, h, out);
    return YEPTRIS_OK;
}

YEPTRIS_API YeptrisJmesHandle yeptris_jmes_array_at(const yeptris_jmes_result* r,
                                                    YeptrisJmesHandle h, size_t index) {
    if (r == NULL || h >= r->nvals) {
        return YEPTRIS_JMES_NONE;
    }
    const yq_val* v = &r->vals[h];
    if (v->kind != YQV_ARRAY) {
        return YEPTRIS_JMES_NONE;
    }
    if (v->src == YQV_SYNTH) {
        if (index >= v->count) {
            return YEPTRIS_JMES_NONE;
        }
        return r->items[v->child_off + (uint32_t)index];
    }
    if (index >= UINT32_MAX) {
        return YEPTRIS_JMES_NONE;
    }
    yq_iter it;
    if (!yq_iter_init((yeptris_jmes_result*)r, h, 0, &it)) {
        return YEPTRIS_JMES_NONE;
    }
    for (size_t i = 0;; i++) {
        uint32_t eh = YEPTRIS_JMES_NONE;
        if (!yq_iter_next((yeptris_jmes_result*)r, &it, NULL, &eh)) {
            return YEPTRIS_JMES_NONE;
        }
        if (i == index) {
            return eh;
        }
    }
}

YEPTRIS_API size_t yeptris_jmes_array_values(const yeptris_jmes_result* r, YeptrisJmesHandle h,
                                             YeptrisJmesValue* out, size_t cap) {
    if (r == NULL || h >= r->nvals) {
        return 0;
    }
    const yq_val* v = &r->vals[h];
    if (v->kind != YQV_ARRAY) {
        return 0;
    }
    if (v->src == YQV_SYNTH) {
        size_t n = v->count;
        for (size_t i = 0; i < cap && i < n; i++) {
            yq_fill_value(r, r->items[v->child_off + (uint32_t)i], &out[i]);
        }
        return n;
    }
    /* a non-frozen array (only an internal call path): walk it once */
    yq_iter it;
    yeptris_jmes_result* m = (yeptris_jmes_result*)r;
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
            yq_fill_value(r, eh, &out[i]);
        }
        i++;
    }
    return i;
}

YEPTRIS_API int yeptris_jmes_object_at(const yeptris_jmes_result* r, YeptrisJmesHandle h,
                                       size_t index, const char** key, size_t* key_len,
                                       YeptrisJmesHandle* value) {
    if (key != NULL) {
        *key = NULL;
    }
    if (key_len != NULL) {
        *key_len = 0;
    }
    if (value != NULL) {
        *value = YEPTRIS_JMES_NONE;
    }
    if (r == NULL || h >= r->nvals) {
        return 0;
    }
    const yq_val* v = &r->vals[h];
    if (v->kind != YQV_OBJECT || v->src != YQV_SYNTH) {
        return 0;
    }
    if (index >= v->count) {
        return 0;
    }
    const yq_pair* p = &r->pairs[v->child_off + (uint32_t)index];
    if (key != NULL) {
        *key = p->key_len != 0 ? r->sbuf + p->key_off : NULL;
    }
    if (key_len != NULL) {
        *key_len = p->key_len;
    }
    if (value != NULL) {
        *value = p->val;
    }
    return 1;
}

YEPTRIS_API YeptrisJmesHandle yeptris_jmes_object_get(const yeptris_jmes_result* r,
                                                      YeptrisJmesHandle h, const char* key,
                                                      size_t key_len) {
    if (r == NULL || h >= r->nvals || (key == NULL && key_len != 0)) {
        return YEPTRIS_JMES_NONE;
    }
    const yq_val* v = &r->vals[h];
    if (v->kind != YQV_OBJECT || v->src != YQV_SYNTH) {
        return YEPTRIS_JMES_NONE;
    }
    for (uint32_t i = 0; i < v->count; i++) {
        const yq_pair* p = &r->pairs[v->child_off + i];
        if (p->key_len == key_len &&
            (key_len == 0 || memcmp(r->sbuf + p->key_off, key, key_len) == 0)) {
            return p->val;
        }
    }
    return YEPTRIS_JMES_NONE;
}

YEPTRIS_API char* yeptris_jmes_result_json(const yeptris_jmes_result* r, size_t* len) {
    if (len != NULL) {
        *len = 0;
    }
    if (r == NULL) {
        return NULL;
    }
    yq_buf b = {0};
    /* a frozen result's containers are synthetic: the writer's
     * synthetic arms read only and allocate nothing on the result */
    yq_json_write((yeptris_jmes_result*)r, 0, &b);
    if (b.oom) {
        yq_buf_free(&b);
        return NULL;
    }
    if (b.p == NULL) {
        b.p = malloc(1);
        if (b.p == NULL) {
            return NULL;
        }
    } else if (b.n + 1 > b.cap) {
        char* grown = realloc(b.p, b.n + 1);
        if (grown == NULL) {
            free(b.p);
            return NULL;
        }
        b.p = grown;
    }
    b.p[b.n] = '\0';
    if (len != NULL) {
        *len = b.n;
    }
    return b.p;
}
