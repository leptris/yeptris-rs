/* patch.c — JSON Patch (RFC 6902) and JSON Merge Patch (RFC 7396) over
 * the DOM, issues #1946 on the pointer resolver of #1944.
 *
 * The shape of the face: the document's JSON image (yeptris_serialize_
 * json) is parsed into a SCRATCH document, every operation runs there
 * (through the one pointer locator of query/ptr.c and the builder's
 * mutation primitives of dom/mutate.c), and only when the whole patch
 * succeeded are the caller's document's contents swapped for the
 * scratch's (yep_doc_release_contents + the scratch's fields). A failing
 * operation frees the scratch and leaves the caller's document exactly
 * as it was — the atomicity law.
 */

#include <stdio.h>
#include <string.h>

#include <yeptris/dom.h>
#include <yeptris/json.h>
#include <yeptris/query.h>

#include "common/error.h"
#include "common/string_view.h"
#include "doc.h"
#include "dom/dom.h"
#include "memory/allocator.h"
#include "parse/numbers.h"
#include "query/query_in.h"
#include "resolve/resolver.h"
#include "scan/json.h"

#define PATCH_SYS() yep_system_allocator()

/* ---- small helpers ----------------------------------------------------- */

static int vstr_eq(yep_view v, const char* s) {
    size_t n = strlen(s);
    return v.len == n && (n == 0 || memcmp(v.p, s, n) == 0);
}

/* The value node of member `key` in mapping `map`, or UINT32_MAX. The
 * first matching key wins (the DOM's own map_get law). */
static uint32_t map_lookup(const yep_dom* d, uint32_t map, const char* key, size_t klen) {
    const yep_dnode* m = yep_dom_node(d, map);
    if (m == NULL || m->kind != YEP_DOM_MAPPING) {
        return UINT32_MAX;
    }
    uint32_t c = m->first_child;
    while (c != UINT32_MAX) {
        const yep_dnode* k = yep_dom_node(d, c);
        if (k == NULL) {
            break;
        }
        uint32_t v = k->next_sibling;
        if (v == UINT32_MAX) {
            break;
        }
        if (k->kind == YEP_DOM_SCALAR) {
            yep_view kv = yep_dom_view(d, k->value);
            if (kv.len == klen && (klen == 0 || memcmp(kv.p, key, klen) == 0)) {
                return v;
            }
        }
        const yep_dnode* vn = yep_dom_node(d, v);
        c = vn == NULL ? UINT32_MAX : vn->next_sibling;
    }
    return UINT32_MAX;
}

/* Appends a member whose key is the STRING `key`/`klen` (a JSON key is
 * always a string, so the key node is built double-quoted: a plain empty
 * key would type as null through the resolver). An existing key is
 * replaced in place (its position and its key node kept). 0 ok. */
static int map_put(yep_dom* d, uint32_t map, const char* key, size_t klen, uint32_t value) {
    uint32_t kn = yep_mut_scalar(d, key != NULL ? key : "", klen, YEP_STYLE_DOUBLE_QUOTED);
    if (kn == UINT32_MAX) {
        return -1;
    }
    int rc = yep_mut_map_add_node(d, map, kn, value);
    if (rc == -2) { /* duplicate key: replace the value, keep the pair */
        rc = yep_mut_map_set(d, map, key != NULL ? key : "", klen, value);
        return rc < 0 ? -1 : 0;
    }
    return rc < 0 ? -1 : 0;
}

/* Deep-copies the subtree `id` of `src` into `dst` (the RFC 6902 `copy`
 * operation and the patch values' entry into the scratch document; `src`
 * and `dst` may be the same DOM). Scalar bytes are COPIED into dst's
 * arena (yep_mut_scalar's law); the recorded style is kept so the typing
 * SSOT re-decides each plain scalar exactly as its parse did. Tags and
 * anchors are not carried: the patch face is a JSON face. Includes the
 * declared aliases: an alias clones as its target's value. Returns the
 * new node id, or UINT32_MAX (OOM / depth / dangling alias). */
static uint32_t dom_clone(yep_dom* dst, const yep_dom* src, uint32_t id, int depth) {
    if (depth > YEP_DOM_MAX_DEPTH) {
        return UINT32_MAX;
    }
    id = yep_ptr_dom_final(src, id);
    const yep_dnode* n = id == UINT32_MAX ? NULL : yep_dom_node(src, id);
    if (n == NULL) {
        return UINT32_MAX;
    }
    switch (n->kind) {
    case YEP_DOM_SCALAR: {
        yep_view v = yep_dom_view(src, n->value);
        return yep_mut_scalar(dst, v.p, v.len, n->style);
    }
    case YEP_DOM_SEQUENCE: {
        uint32_t s = yep_mut_seq(dst, n->flow);
        if (s == UINT32_MAX) {
            return UINT32_MAX;
        }
        uint32_t c = n->first_child;
        while (c != UINT32_MAX) {
            const yep_dnode* cn = yep_dom_node(src, c);
            uint32_t cc = dom_clone(dst, src, c, depth + 1);
            if (cc == UINT32_MAX || yep_mut_seq_add(dst, s, cc) != 0) {
                return UINT32_MAX;
            }
            c = cn == NULL ? UINT32_MAX : cn->next_sibling;
        }
        return s;
    }
    case YEP_DOM_MAPPING: {
        uint32_t m = yep_mut_map(dst, n->flow);
        if (m == UINT32_MAX) {
            return UINT32_MAX;
        }
        uint32_t c = n->first_child;
        while (c != UINT32_MAX) {
            const yep_dnode* kn = yep_dom_node(src, c);
            if (kn == NULL) {
                return UINT32_MAX;
            }
            uint32_t v = kn->next_sibling;
            if (v == UINT32_MAX) {
                return UINT32_MAX;
            }
            uint32_t kc = dom_clone(dst, src, c, depth + 1);
            uint32_t vc = dom_clone(dst, src, v, depth + 1);
            if (kc == UINT32_MAX || vc == UINT32_MAX) {
                return UINT32_MAX;
            }
            /* append without a duplicate scan: the source's own pair list
             * is carried verbatim (JSON duplicates included) */
            if (yep_mut_map_append(dst, m, kc, vc) != 0) {
                return UINT32_MAX;
            }
            const yep_dnode* vn = yep_dom_node(src, v);
            c = vn == NULL ? UINT32_MAX : vn->next_sibling;
        }
        return m;
    }
    default:
        return UINT32_MAX;
    }
}

/* ---- RFC 6902 `test` equality ------------------------------------------ */

static int node_is_number(const yep_dnode* n) {
    return n != NULL && n->kind == YEP_DOM_SCALAR &&
           (n->tag_id == YEPTRIS_TAG_INT || n->tag_id == YEPTRIS_TAG_FLOAT);
}

/* JSON number equality by VALUE (RFC 6902 §4.6): 1 and 1.0 are equal;
 * a number never equals a string. */
static int num_equal(yep_view a, yep_view b) {
    size_t ja = 0;
    size_t jb = 0;
    int sa = 0;
    int sb = 0;
    int64_t ia = 0;
    int64_t ib = 0;
    double da = 0;
    double db = 0;
    int oka = yep_json_number_scan(a.p, a.len, &ja, &sa, &ia, &da) && ja == a.len;
    int okb = yep_json_number_scan(b.p, b.len, &jb, &sb, &ib, &db) && jb == b.len;
    if (!oka || !okb) {
        /* YAML number forms the JSON grammar rejects (radix prefixes, …) */
        if (yep_num_i64(a.p, a.len, &ia) == 0 && yep_num_i64(b.p, b.len, &ib) == 0) {
            return ia == ib;
        }
        if (yep_num_f64(a.p, a.len, &da) == 0 && yep_num_f64(b.p, b.len, &db) == 0) {
            return da == db;
        }
        return a.len == b.len && (a.len == 0 || memcmp(a.p, b.p, a.len) == 0);
    }
    if (sa == 0 && sb == 0) {
        return ia == ib;
    }
    return (sa == 0 ? (double)ia : da) == (sb == 0 ? (double)ib : db);
}

static int json_equal(const yep_dom* da, uint32_t ai, const yep_dom* db, uint32_t bi, int depth) {
    if (depth > YEP_DOM_MAX_DEPTH) {
        return 0;
    }
    ai = yep_ptr_dom_final(da, ai);
    bi = yep_ptr_dom_final(db, bi);
    const yep_dnode* na = ai == UINT32_MAX ? NULL : yep_dom_node(da, ai);
    const yep_dnode* nb = bi == UINT32_MAX ? NULL : yep_dom_node(db, bi);
    if (na == NULL || nb == NULL) {
        return 0;
    }
    if (node_is_number(na) && node_is_number(nb)) {
        yep_view va = yep_dom_view(da, na->value);
        yep_view vb = yep_dom_view(db, nb->value);
        return num_equal(va, vb);
    }
    if (na->kind != nb->kind) {
        return 0;
    }
    switch (na->kind) {
    case YEP_DOM_SCALAR: {
        if (na->tag_id != nb->tag_id) {
            return 0;
        }
        yep_view va = yep_dom_view(da, na->value);
        yep_view vb = yep_dom_view(db, nb->value);
        if (na->tag_id == YEPTRIS_TAG_BOOL) {
            int ba = yep_tag_bool_value(va.p, va.len);
            if (ba < 0) {
                ba = yep_num_bool(va.p, va.len);
            }
            int bb = yep_tag_bool_value(vb.p, vb.len);
            if (bb < 0) {
                bb = yep_num_bool(vb.p, vb.len);
            }
            return (ba != 0) == (bb != 0);
        }
        if (na->tag_id == YEPTRIS_TAG_NULL) {
            return 1;
        }
        return va.len == vb.len && (va.len == 0 || memcmp(va.p, vb.p, va.len) == 0);
    }
    case YEP_DOM_SEQUENCE: {
        uint32_t ca = na->first_child;
        uint32_t cb = nb->first_child;
        while (ca != UINT32_MAX && cb != UINT32_MAX) {
            if (!json_equal(da, ca, db, cb, depth + 1)) {
                return 0;
            }
            const yep_dnode* xa = yep_dom_node(da, ca);
            const yep_dnode* xb = yep_dom_node(db, cb);
            ca = xa == NULL ? UINT32_MAX : xa->next_sibling;
            cb = xb == NULL ? UINT32_MAX : xb->next_sibling;
        }
        return ca == UINT32_MAX && cb == UINT32_MAX;
    }
    case YEP_DOM_MAPPING: {
        uint32_t ca = na->first_child;
        size_t pairs = 0;
        while (ca != UINT32_MAX) {
            const yep_dnode* ka = yep_dom_node(da, ca);
            if (ka == NULL) {
                return 0;
            }
            uint32_t va = ka->next_sibling;
            if (va == UINT32_MAX) {
                return 0;
            }
            pairs++;
            const yep_dnode* kna = yep_dom_node(da, yep_ptr_dom_final(da, ca));
            if (kna == NULL || kna->kind != YEP_DOM_SCALAR) {
                return 0;
            }
            yep_view kv = yep_dom_view(da, kna->value);
            uint32_t mb = map_lookup(db, bi, kv.p != NULL ? kv.p : "", kv.len);
            if (mb == UINT32_MAX) {
                return 0;
            }
            if (!json_equal(da, va, db, mb, depth + 1)) {
                return 0;
            }
            const yep_dnode* van = yep_dom_node(da, va);
            ca = van == NULL ? UINT32_MAX : van->next_sibling;
        }
        return pairs == (size_t)nb->count / 2;
    }
    default:
        return 0;
    }
}

/* ---- the patch context and the operations ------------------------------ */

typedef struct patch_ctx {
    yep_dom* d;        /* the scratch document's DOM (mutated in place) */
    uint32_t root;     /* the scratch root (moves on a root add/replace) */
    const yep_dom* pd; /* the patch document's DOM (borrowed, read-only) */
} patch_ctx;

static void patch_err(size_t op_index, const char* path, size_t path_len, const char* what) {
    char pbuf[64];
    size_t n = path_len;
    if (path == NULL) {
        path = "";
        n = 0;
    }
    if (n > sizeof(pbuf) - 1) {
        n = sizeof(pbuf) - 1;
    }
    if (n > 0) {
        memcpy(pbuf, path, n);
    }
    pbuf[n] = '\0';
    yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0, "json patch: op %zu (path %s): %s",
                  op_index, pbuf, what != NULL ? what : "failed");
}

/* RFC 6902 `add`'s placement: a container member is set (an existing
 * object member is replaced, position kept), an array element is
 * INSERTED at the index (or appended at count / on "-"). `node` is a
 * detached node of the scratch DOM. 0 ok. */
static int op_place(patch_ctx* c, const char* path, size_t plen, uint32_t node, const char** what) {
    yep_ptr_hit h;
    YeptrisStatus st = yep_ptr_dom_locate(c->d, c->root, path, plen, &h);
    int rc = -1;
    if (st == YEPTRIS_ERROR_ARG) {
        *what = "invalid JSON Pointer syntax";
        goto out;
    }
    if (st == YEPTRIS_ERROR_MEMORY) {
        *what = "out of memory";
        goto out;
    }
    if (h.is_root) {
        rc = yep_mut_doc_set_root(c->d, 0, node);
        if (rc != 0) {
            *what = "the document root could not be replaced";
        }
        goto out;
    }
    if (h.parent == YEP_PTR_NONE) {
        *what = "the parent location does not exist";
        goto out;
    }
    const yep_dnode* p = yep_dom_node(c->d, h.parent);
    if (p == NULL) {
        *what = "the parent location does not exist";
        goto out;
    }
    if (p->kind == YEP_DOM_MAPPING) {
        if (map_put(c->d, h.parent, h.tok.p, h.tok.len, node) != 0) {
            *what = "the member could not be added";
            goto out;
        }
        rc = 0;
    } else if (p->kind == YEP_DOM_SEQUENCE) {
        if (h.is_append) {
            rc = yep_mut_seq_insert(c->d, h.parent, p->count, node);
        } else if (h.is_index) {
            rc = yep_mut_seq_insert(c->d, h.parent, (uint32_t)h.index, node);
        } else {
            *what = "a token that is not an array index names no element of this array";
            goto out;
        }
        if (rc != 0) {
            *what = "the array element could not be inserted";
            rc = -1;
        }
    } else {
        *what = "the parent location is not a container";
    }
out:
    yep_ptr_hit_release(&h);
    return rc;
}

static int op_remove(patch_ctx* c, const char* path, size_t plen, uint32_t* removed,
                     const char** what) {
    yep_ptr_hit h;
    YeptrisStatus st = yep_ptr_dom_locate(c->d, c->root, path, plen, &h);
    int rc = -1;
    if (removed != NULL) {
        *removed = YEP_PTR_NONE;
    }
    if (st == YEPTRIS_ERROR_ARG) {
        *what = "invalid JSON Pointer syntax";
        goto out;
    }
    if (st == YEPTRIS_ERROR_MEMORY) {
        *what = "out of memory";
        goto out;
    }
    if (h.is_root) {
        *what = "the document root cannot be removed";
        goto out;
    }
    if (st != YEPTRIS_OK) {
        *what = "the location does not exist";
        goto out;
    }
    const yep_dnode* p = yep_dom_node(c->d, h.parent);
    if (p == NULL) {
        *what = "the location does not exist";
        goto out;
    }
    if (p->kind == YEP_DOM_MAPPING) {
        rc = yep_mut_map_del(c->d, h.parent, h.tok.p != NULL ? h.tok.p : "", h.tok.len);
    } else if (p->kind == YEP_DOM_SEQUENCE && h.is_index) {
        rc = yep_mut_seq_del(c->d, h.parent, (uint32_t)h.index);
    } else {
        *what = "a token that is not an array index names no element of this array";
        goto out;
    }
    if (rc != 0) {
        *what = "the location could not be removed";
        rc = -1;
    } else if (removed != NULL) {
        *removed = h.target;
    }
out:
    yep_ptr_hit_release(&h);
    return rc;
}

static int op_replace(patch_ctx* c, const char* path, size_t plen, uint32_t node,
                      const char** what) {
    yep_ptr_hit h;
    YeptrisStatus st = yep_ptr_dom_locate(c->d, c->root, path, plen, &h);
    int rc = -1;
    if (st == YEPTRIS_ERROR_ARG) {
        *what = "invalid JSON Pointer syntax";
        goto out;
    }
    if (st == YEPTRIS_ERROR_MEMORY) {
        *what = "out of memory";
        goto out;
    }
    if (h.is_root) {
        if (yep_mut_doc_set_root(c->d, 0, node) != 0) {
            *what = "the document root could not be replaced";
            goto out;
        }
        rc = 0;
        goto out;
    }
    if (st != YEPTRIS_OK) {
        *what = "the location does not exist";
        goto out;
    }
    const yep_dnode* p = yep_dom_node(c->d, h.parent);
    if (p == NULL) {
        *what = "the location does not exist";
        goto out;
    }
    if (p->kind == YEP_DOM_MAPPING) {
        rc = yep_mut_map_set(c->d, h.parent, h.tok.p != NULL ? h.tok.p : "", h.tok.len, node);
    } else if (p->kind == YEP_DOM_SEQUENCE && h.is_index) {
        rc = yep_mut_seq_set(c->d, h.parent, (uint32_t)h.index, node);
    } else {
        *what = "the location cannot be replaced";
        goto out;
    }
    if (rc < 0) {
        *what = "the location could not be replaced";
        rc = -1;
    } else {
        rc = 0;
    }
out:
    yep_ptr_hit_release(&h);
    return rc;
}

/* Reads a string member of an operation object: 1 when the member exists
 * and is a JSON string, 0 otherwise. */
static int op_string(const yep_dom* pd, uint32_t opobj, const char* name, yep_view* out) {
    uint32_t id = map_lookup(pd, opobj, name, strlen(name));
    const yep_dnode* n = id == UINT32_MAX ? NULL : yep_dom_node(pd, id);
    if (n == NULL || n->kind != YEP_DOM_SCALAR || n->tag_id != YEPTRIS_TAG_STR) {
        return 0;
    }
    *out = yep_dom_view(pd, n->value);
    return 1;
}

/* Applies one operation object. 0 ok; -1 with the error channel set. */
static int apply_one(patch_ctx* c, uint32_t opobj, size_t i) {
    const yep_dom* pd = c->pd;
    const yep_dnode* on = yep_dom_node(pd, opobj);
    if (on == NULL || on->kind != YEP_DOM_MAPPING) {
        patch_err(i, "", 0, "an operation must be a JSON object");
        return -1;
    }
    yep_view opname;
    if (!op_string(pd, opobj, "op", &opname)) {
        patch_err(i, "", 0, "the operation has no string \"op\" member");
        return -1;
    }
    yep_view path;
    if (!op_string(pd, opobj, "path", &path)) {
        patch_err(i, "", 0, "the operation has no string \"path\" member");
        return -1;
    }
    const char* what = NULL;

    if (vstr_eq(opname, "add") || vstr_eq(opname, "replace") || vstr_eq(opname, "test")) {
        uint32_t vv = map_lookup(pd, opobj, "value", 5);
        if (vv == UINT32_MAX) {
            patch_err(i, path.p, path.len, "the operation has no \"value\" member");
            return -1;
        }
        if (vstr_eq(opname, "test")) {
            yep_ptr_hit h;
            YeptrisStatus st = yep_ptr_dom_locate(c->d, c->root, path.p, path.len, &h);
            int ok = 0;
            if (st == YEPTRIS_OK) {
                ok = json_equal(c->d, h.target, pd, vv, 0);
            }
            yep_ptr_hit_release(&h);
            if (st == YEPTRIS_ERROR_ARG) {
                patch_err(i, path.p, path.len, "invalid JSON Pointer syntax");
                return -1;
            }
            if (st == YEPTRIS_ERROR_MEMORY) {
                patch_err(i, path.p, path.len, "out of memory");
                return -1;
            }
            if (!ok) {
                patch_err(i, path.p, path.len,
                          "the \"test\" operation failed: the value is not equal");
                return -1;
            }
            return 0;
        }
        uint32_t node = dom_clone(c->d, pd, vv, 0);
        if (node == UINT32_MAX) {
            patch_err(i, path.p, path.len, "out of memory");
            return -1;
        }
        int rc = vstr_eq(opname, "add") ? op_place(c, path.p, path.len, node, &what)
                                        : op_replace(c, path.p, path.len, node, &what);
        if (rc != 0) {
            patch_err(i, path.p, path.len, what);
            return -1;
        }
        c->root = c->d->docs[0];
        return 0;
    }

    if (vstr_eq(opname, "remove")) {
        if (op_remove(c, path.p, path.len, NULL, &what) != 0) {
            patch_err(i, path.p, path.len, what);
            return -1;
        }
        return 0;
    }

    if (vstr_eq(opname, "move")) {
        yep_view from;
        if (!op_string(pd, opobj, "from", &from)) {
            patch_err(i, path.p, path.len, "the operation has no string \"from\" member");
            return -1;
        }
        if (from.len == path.len && (from.len == 0 || memcmp(from.p, path.p, from.len) == 0)) {
            return 0; /* moving a value onto itself is a no-op (RFC 6902 §4.4) */
        }
        /* RFC 6902 §4.4: `from` MUST NOT be a proper prefix of `path` — a
         * value cannot move into one of its own children */
        if (path.len > from.len && (from.len == 0 || memcmp(path.p, from.p, from.len) == 0) &&
            path.p[from.len] == '/') {
            patch_err(i, path.p, path.len, "\"from\" is a proper prefix of \"path\"");
            return -1;
        }
        uint32_t moved = YEP_PTR_NONE;
        if (op_remove(c, from.p, from.len, &moved, &what) != 0) {
            patch_err(i, from.p, from.len, what);
            return -1;
        }
        if (op_place(c, path.p, path.len, moved, &what) != 0) {
            patch_err(i, path.p, path.len, what);
            return -1;
        }
        c->root = c->d->docs[0];
        return 0;
    }

    if (vstr_eq(opname, "copy")) {
        yep_view from;
        if (!op_string(pd, opobj, "from", &from)) {
            patch_err(i, path.p, path.len, "the operation has no string \"from\" member");
            return -1;
        }
        yep_ptr_hit h;
        YeptrisStatus st = yep_ptr_dom_locate(c->d, c->root, from.p, from.len, &h);
        if (st != YEPTRIS_OK) {
            yep_ptr_hit_release(&h);
            patch_err(i, from.p, from.len,
                      st == YEPTRIS_ERROR_MEMORY ? "out of memory"
                                                 : "the \"from\" location does not exist");
            return -1;
        }
        uint32_t copy = dom_clone(c->d, c->d, h.target, 0);
        yep_ptr_hit_release(&h);
        if (copy == UINT32_MAX) {
            patch_err(i, path.p, path.len, "out of memory");
            return -1;
        }
        if (op_place(c, path.p, path.len, copy, &what) != 0) {
            patch_err(i, path.p, path.len, what);
            return -1;
        }
        c->root = c->d->docs[0];
        return 0;
    }

    {
        char mbuf[48];
        size_t n = opname.len > 24 ? 24 : opname.len;
        snprintf(mbuf, sizeof(mbuf), "unknown \"op\" '%.*s'", (int)n,
                 opname.p != NULL ? opname.p : "");
        patch_err(i, path.p, path.len, mbuf);
    }
    return -1;
}

/* Applies every operation of the patch array (in order). 0 ok; -1 a
 * failed operation (the error channel carries the op index + path);
 * -2 the patch root is not an array. */
static int apply_patch(patch_ctx* c, uint32_t patch_root) {
    const yep_dnode* arr = yep_dom_node(c->pd, yep_ptr_dom_final(c->pd, patch_root));
    if (arr == NULL || arr->kind != YEP_DOM_SEQUENCE) {
        return -2;
    }
    uint32_t cid = arr->first_child;
    size_t i = 0;
    while (cid != UINT32_MAX) {
        if (apply_one(c, cid, i) != 0) {
            return -1;
        }
        const yep_dnode* on = yep_dom_node(c->pd, cid);
        cid = on == NULL ? UINT32_MAX : on->next_sibling;
        i++;
    }
    return 0;
}

/* ---- RFC 7396 JSON Merge Patch ----------------------------------------- */

typedef struct merge_ctx {
    yep_dom* d;        /* the scratch DOM (mutated) */
    const yep_dom* pd; /* the patch DOM (read-only) */
} merge_ctx;

static int merge_apply(merge_ctx* c, uint32_t target, uint32_t patch, int depth, uint32_t* out) {
    if (depth > YEP_DOM_MAX_DEPTH) {
        return -1;
    }
    patch = yep_ptr_dom_final(c->pd, patch);
    const yep_dnode* pn = patch == UINT32_MAX ? NULL : yep_dom_node(c->pd, patch);
    if (pn == NULL) {
        return -1;
    }
    if (pn->kind != YEP_DOM_MAPPING) {
        /* any non-object patch replaces the target wholesale */
        uint32_t n = dom_clone(c->d, c->pd, patch, 0);
        if (n == UINT32_MAX) {
            return -1;
        }
        *out = n;
        return 0;
    }
    /* an object patch merges member by member into an object target (a
     * non-object or absent target becomes a fresh empty object) */
    uint32_t base = YEP_PTR_NONE;
    if (target != YEP_PTR_NONE) {
        uint32_t t = yep_ptr_dom_final(c->d, target);
        const yep_dnode* tn = t == UINT32_MAX ? NULL : yep_dom_node(c->d, t);
        if (tn != NULL && tn->kind == YEP_DOM_MAPPING) {
            base = t;
        }
    }
    if (base == YEP_PTR_NONE) {
        base = yep_mut_map(c->d, 0);
        if (base == UINT32_MAX) {
            return -1;
        }
    }
    uint32_t cid = pn->first_child;
    while (cid != UINT32_MAX) {
        const yep_dnode* kn = yep_dom_node(c->pd, cid);
        if (kn == NULL) {
            return -1;
        }
        uint32_t v = kn->next_sibling;
        const yep_dnode* vn = v == UINT32_MAX ? NULL : yep_dom_node(c->pd, v);
        if (kn->kind != YEP_DOM_SCALAR || vn == NULL) {
            return -1;
        }
        yep_view key = yep_dom_view(c->pd, kn->value);
        const char* kp = key.p != NULL ? key.p : "";
        int is_null = vn->kind == YEP_DOM_SCALAR && vn->tag_id == YEPTRIS_TAG_NULL;
        if (is_null) {
            if (map_lookup(c->d, base, kp, key.len) != UINT32_MAX) {
                if (yep_mut_map_del(c->d, base, kp, key.len) != 0) {
                    return -1;
                }
            }
        } else {
            uint32_t cur = map_lookup(c->d, base, kp, key.len);
            uint32_t merged = UINT32_MAX;
            if (merge_apply(c, cur, v, depth + 1, &merged) != 0) {
                return -1;
            }
            if (cur != YEP_PTR_NONE) {
                if (merged != cur) { /* merged in place: the pair is already right */
                    int rc = yep_mut_map_set(c->d, base, kp, key.len, merged);
                    if (rc < 0) {
                        return -1;
                    }
                }
            } else if (map_put(c->d, base, kp, key.len, merged) != 0) {
                return -1;
            }
        }
        const yep_dnode* vnn = yep_dom_node(c->pd, v);
        cid = vnn == NULL ? UINT32_MAX : vnn->next_sibling;
    }
    *out = base;
    return 0;
}

/* ---- the shared scaffold: scratch document, commit ---------------------- */

/* Serializes `doc`'s JSON image, parses it into a scratch document and
 * materializes the scratch DOM. Returns OK and fills the out-params;
 * ARG when the document has no JSON image (empty / unserializable). */
static YeptrisStatus scratch_open(YeptrisDocument doc, char** base_out, size_t* base_len_out,
                                  yeptris_document** work_out, yep_dom** dom_out) {
    *base_out = NULL;
    *work_out = NULL;
    *dom_out = NULL;
    size_t blen = 0;
    char* base = yeptris_serialize_json(doc, &blen);
    if (base == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0,
                      "the document has no JSON image (empty, or not serializable as JSON)");
        return YEPTRIS_ERROR_ARG;
    }
    /* a document with no root serializes to nothing: no image to patch */
    size_t nonws = 0;
    while (nonws < blen && (base[nonws] == ' ' || base[nonws] == '\t' || base[nonws] == '\n' ||
                            base[nonws] == '\r')) {
        nonws++;
    }
    if (nonws == blen) {
        yep_free(PATCH_SYS(), base);
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0, "the document has no root");
        return YEPTRIS_ERROR_ARG;
    }
    YeptrisStatus st = YEPTRIS_OK;
    YeptrisDocument w = yeptris_parse_json(base, blen, &st);
    if (w == NULL) {
        yep_free(PATCH_SYS(), base);
        return st == YEPTRIS_OK ? YEPTRIS_ERROR_MEMORY : st;
    }
    yeptris_document* wd = (yeptris_document*)w;
    yep_dom* dom = yep_doc_dom(wd);
    if (dom == NULL || dom->dcount == 0) {
        yeptris_document_free(w);
        yep_free(PATCH_SYS(), base);
        if (dom == NULL) {
            return YEPTRIS_ERROR_MEMORY;
        }
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0, "the document has no root");
        return YEPTRIS_ERROR_ARG;
    }
    *base_out = base;
    *base_len_out = blen;
    *work_out = wd;
    *dom_out = dom;
    return YEPTRIS_OK;
}

static void scratch_drop(yeptris_document* w, char* base) {
    if (w != NULL) {
        yeptris_document_free((YeptrisDocument)w);
    }
    if (base != NULL) {
        yep_free(PATCH_SYS(), base);
    }
}

/* THE COPY LAW (query.h): the caller's document takes the scratch
 * document's contents; the old contents are released. `base` becomes the
 * document's OWNED input (the new DOM's clean string spans borrow it —
 * document_free releases it with doc->transcoded). */
static void patch_commit(yeptris_document* d, yeptris_document* w, char* base, size_t base_len) {
    w->transcoded = (unsigned char*)base;
    w->transcoded_len = base_len;
    w->input = base;
    yep_doc_release_contents(d);
    d->dom = w->dom;
    d->schema = w->schema;
    d->transcoded = w->transcoded;
    d->transcoded_len = w->transcoded_len;
    d->input = w->input;
    d->finish_pool = w->finish_pool;
    d->lazy_tape = w->lazy_tape;
    d->lazy_kind = w->lazy_kind;
    d->lazy_input_ascii = w->lazy_input_ascii;
    w->dom = NULL;
    w->transcoded = NULL;
    w->transcoded_len = 0;
    w->input = NULL;
    w->finish_pool = NULL;
    w->lazy_tape = NULL;
    yeptris_document_free((YeptrisDocument)w);
}

static YeptrisStatus ret_status(YeptrisStatus st, YeptrisStatus* out) {
    if (out != NULL) {
        *out = st;
    }
    return st;
}

/* The shared argument gate: both faces demand the same handle, the same
 * system allocator (the scratch document is built with it — a document
 * from any public constructor uses it too) and a non-NULL patch. */
static int args_ok(YeptrisDocument doc, const char* patch_json, size_t len) {
    yeptris_document* d = (yeptris_document*)doc;
    (void)len;
    if (d == NULL || patch_json == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0, "invalid argument");
        return 0;
    }
    if (d->sys != yep_system_allocator()) {
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0,
                      "the document's allocator is not the system allocator");
        return 0;
    }
    return 1;
}

/* ---- the public faces ---------------------------------------------------- */

YEPTRIS_API YeptrisStatus yeptris_json_patch(YeptrisDocument doc, const char* patch_json,
                                             size_t len, YeptrisStatus* st) {
    if (!args_ok(doc, patch_json, len)) {
        return ret_status(YEPTRIS_ERROR_ARG, st);
    }
    /* the patch document: strict JSON, array root */
    YeptrisStatus pst = YEPTRIS_OK;
    YeptrisDocument pdoc = yeptris_parse_json(patch_json, len, &pst);
    if (pdoc == NULL) {
        return ret_status(pst == YEPTRIS_OK ? YEPTRIS_ERROR_PARSE : pst, st);
    }
    yeptris_document* pd = (yeptris_document*)pdoc;
    yep_dom* pdom = yep_doc_dom(pd);
    if (pdom == NULL || pdom->dcount == 0) {
        yeptris_document_free(pdoc);
        if (pdom == NULL) {
            return ret_status(YEPTRIS_ERROR_MEMORY, st);
        }
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0, "the patch document is empty");
        return ret_status(YEPTRIS_ERROR_PARSE, st);
    }
    uint32_t proot = yep_ptr_dom_final(pdom, pdom->docs[0]);
    const yep_dnode* pn = proot == UINT32_MAX ? NULL : yep_dom_node(pdom, proot);
    if (pn == NULL || pn->kind != YEP_DOM_SEQUENCE) {
        yeptris_document_free(pdoc);
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0,
                      "a JSON Patch document is a JSON array of operation objects");
        return ret_status(YEPTRIS_ERROR_PARSE, st);
    }

    char* base = NULL;
    size_t blen = 0;
    yeptris_document* w = NULL;
    yep_dom* wd = NULL;
    YeptrisStatus sst = scratch_open(doc, &base, &blen, &w, &wd);
    if (sst != YEPTRIS_OK) {
        yeptris_document_free(pdoc);
        return ret_status(sst, st);
    }

    patch_ctx ctx = {wd, wd->docs[0], pdom};
    int rc = apply_patch(&ctx, proot);
    yeptris_document_free(pdoc);
    if (rc != 0) {
        scratch_drop(w, base);
        return ret_status(rc == -2 ? YEPTRIS_ERROR_PARSE : YEPTRIS_ERROR_PATCH, st);
    }
    patch_commit((yeptris_document*)doc, w, base, blen);
    return ret_status(YEPTRIS_OK, st);
}

YEPTRIS_API YeptrisStatus yeptris_json_merge_patch(YeptrisDocument doc, const char* patch_json,
                                                   size_t len, YeptrisStatus* st) {
    if (!args_ok(doc, patch_json, len)) {
        return ret_status(YEPTRIS_ERROR_ARG, st);
    }
    YeptrisStatus pst = YEPTRIS_OK;
    YeptrisDocument pdoc = yeptris_parse_json(patch_json, len, &pst);
    if (pdoc == NULL) {
        return ret_status(pst == YEPTRIS_OK ? YEPTRIS_ERROR_PARSE : pst, st);
    }
    yeptris_document* pd = (yeptris_document*)pdoc;
    yep_dom* pdom = yep_doc_dom(pd);
    if (pdom == NULL || pdom->dcount == 0) {
        yeptris_document_free(pdoc);
        if (pdom == NULL) {
            return ret_status(YEPTRIS_ERROR_MEMORY, st);
        }
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0, "the patch document is empty");
        return ret_status(YEPTRIS_ERROR_PARSE, st);
    }

    char* base = NULL;
    size_t blen = 0;
    yeptris_document* w = NULL;
    yep_dom* wd = NULL;
    YeptrisStatus sst = scratch_open(doc, &base, &blen, &w, &wd);
    if (sst != YEPTRIS_OK) {
        yeptris_document_free(pdoc);
        return ret_status(sst, st);
    }

    merge_ctx mc = {wd, pdom};
    uint32_t merged = UINT32_MAX;
    int rc = merge_apply(&mc, wd->docs[0], pdom->docs[0], 0, &merged);
    if (rc == 0 && merged != wd->docs[0]) {
        if (yep_mut_doc_set_root(wd, 0, merged) != 0) {
            rc = -1;
        }
    }
    yeptris_document_free(pdoc);
    if (rc != 0) {
        scratch_drop(w, base);
        yep_error_set(yep_error_tls(), YEP_ERR_PATCH, 0, 0, 0,
                      "the merge patch could not be applied (out of memory or nesting too deep)");
        return ret_status(YEPTRIS_ERROR_MEMORY, st);
    }
    patch_commit((yeptris_document*)doc, w, base, blen);
    return ret_status(YEPTRIS_OK, st);
}
