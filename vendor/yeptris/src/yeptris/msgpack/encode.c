/* encode.c — MessagePack encode over the shared DOM (#1949).
 *
 * DOM -> bytes, one item for the document's first root (concatenated
 * streams are yeptris_msgpack_encode_sequence). One exact-sizing walk,
 * one allocation, linear writes. Every integer, length, and ext uses
 * its minimal width; floats use float32 when the value round-trips
 * exactly through float, float64 otherwise (NaN canonicalizes to the
 * float32 qNaN 0x7fc00000, sign dropped).
 *
 * Canonical mode (YEPTRIS_MSGPACK_CANONICAL): minimal widths plus map
 * keys sorted bytewise on their full encoded items. Stability:
 * encode(decode(x)) is byte-identical across repeated encodes.
 *
 * Mapping ledger (mirrors decode.c's; pinned by tests):
 * - tag-INT/FLOAT text re-converts through the number kernel (SSOT);
 *   beyond-int64 shapes encode as float64/float32 (the integer width
 *   does not survive the DOM)
 * - a scalar whose tag text is empty encodes as str when its bytes are
 *   valid UTF-8, bin otherwise (the byte-string fidelity rule)
 * - a scalar whose tag text is "ext:N" encodes as an ext item (type N,
 *   payload the scalar's bytes); a well-formed timestamp payload (N =
 *   -1, #1999) re-encodes in its shortest timestamp form (32 when it
 *   fits, else 64, else 96 — the spec's serializer rule, and what
 *   STRICT decode requires), while a malformed ext:-1 payload stays
 *   opaque bytes; any other tag text — and any tag on a container — is
 *   YEPTRIS_ERROR_UNSUPPORTED
 * - aliases (YAML input) are UNSUPPORTED: the MessagePack model has none
 */
#include "msgpack.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include <yeptris/msgpack.h>
#include <yeptris/resolve.h>

#include "../common/error.h"
#include "../doc.h"
#include "../encoding/encoding.h"
#include "../scan/json.h"

/* ---- minimal-width heads --------------------------------------------- */

static size_t mp_uint_bytes(uint64_t v) {
    if (v <= 0x7f) {
        return 1;
    }
    if (v <= 0xff) {
        return 2;
    }
    if (v <= 0xffff) {
        return 3;
    }
    if (v <= 0xffffffffull) {
        return 5;
    }
    return 9;
}

static void mp_put_uint(uint8_t* out, size_t* pos, uint64_t v) {
    if (v <= 0x7f) {
        out[(*pos)++] = (uint8_t)v;
        return;
    }
    if (v <= 0xff) {
        out[(*pos)++] = 0xcc;
        out[(*pos)++] = (uint8_t)v;
        return;
    }
    if (v <= 0xffff) {
        out[(*pos)++] = 0xcd;
        out[(*pos)++] = (uint8_t)(v >> 8);
        out[(*pos)++] = (uint8_t)v;
        return;
    }
    if (v <= 0xffffffffull) {
        out[(*pos)++] = 0xce;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(v >> (8 * k));
        }
        return;
    }
    out[(*pos)++] = 0xcf;
    for (int k = 7; k >= 0; k--) {
        out[(*pos)++] = (uint8_t)(v >> (8 * k));
    }
}

static size_t mp_int_bytes(int64_t v) {
    if (v >= 0) {
        return mp_uint_bytes((uint64_t)v);
    }
    if (v >= -32) {
        return 1;
    }
    if (v >= -128) {
        return 2;
    }
    if (v >= -32768) {
        return 3;
    }
    if (v >= -2147483648ll) {
        return 5;
    }
    return 9;
}

static void mp_put_int(uint8_t* out, size_t* pos, int64_t v) {
    if (v >= 0) {
        mp_put_uint(out, pos, (uint64_t)v);
        return;
    }
    if (v >= -32) {
        out[(*pos)++] = (uint8_t)(0x100 + v);
        return;
    }
    uint64_t u = (uint64_t)v; /* two's complement */
    if (v >= -128) {
        out[(*pos)++] = 0xd0;
        out[(*pos)++] = (uint8_t)u;
        return;
    }
    if (v >= -32768) {
        out[(*pos)++] = 0xd1;
        out[(*pos)++] = (uint8_t)(u >> 8);
        out[(*pos)++] = (uint8_t)u;
        return;
    }
    if (v >= -2147483648ll) {
        out[(*pos)++] = 0xd2;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(u >> (8 * k));
        }
        return;
    }
    out[(*pos)++] = 0xd3;
    for (int k = 7; k >= 0; k--) {
        out[(*pos)++] = (uint8_t)(u >> (8 * k));
    }
}

static size_t mp_str_bytes(size_t n) {
    if (n <= 31) {
        return 1 + n;
    }
    if (n <= 0xff) {
        return 2 + n;
    }
    if (n <= 0xffff) {
        return 3 + n;
    }
    return 5 + n;
}

static void mp_put_str(uint8_t* out, size_t* pos, const void* p, size_t n) {
    if (n <= 31) {
        out[(*pos)++] = (uint8_t)(0xa0 | n);
    } else if (n <= 0xff) {
        out[(*pos)++] = 0xd9;
        out[(*pos)++] = (uint8_t)n;
    } else if (n <= 0xffff) {
        out[(*pos)++] = 0xda;
        out[(*pos)++] = (uint8_t)(n >> 8);
        out[(*pos)++] = (uint8_t)n;
    } else {
        out[(*pos)++] = 0xdb;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(n >> (8 * k));
        }
    }
    if (n > 0) { /* memcpy(_, NULL, 0) is UB (gcc UBSan) */
        memcpy(out + *pos, p, n);
        *pos += n;
    }
}

static size_t mp_bin_bytes(size_t n) {
    if (n <= 0xff) {
        return 2 + n;
    }
    if (n <= 0xffff) {
        return 3 + n;
    }
    return 5 + n;
}

static void mp_put_bin(uint8_t* out, size_t* pos, const void* p, size_t n) {
    if (n <= 0xff) {
        out[(*pos)++] = 0xc4;
        out[(*pos)++] = (uint8_t)n;
    } else if (n <= 0xffff) {
        out[(*pos)++] = 0xc5;
        out[(*pos)++] = (uint8_t)(n >> 8);
        out[(*pos)++] = (uint8_t)n;
    } else {
        out[(*pos)++] = 0xc6;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(n >> (8 * k));
        }
    }
    if (n > 0) {
        memcpy(out + *pos, p, n);
        *pos += n;
    }
}

static size_t mp_ext_bytes(size_t n) {
    size_t head;
    if (n == 1 || n == 2 || n == 4 || n == 8 || n == 16) {
        head = 2; /* fixext marker + type */
    } else if (n <= 0xff) {
        head = 3; /* ext 8: marker + length + type */
    } else if (n <= 0xffff) {
        head = 4; /* ext 16 */
    } else {
        head = 6; /* ext 32 */
    }
    return head + n;
}

static void mp_put_ext(uint8_t* out, size_t* pos, int8_t type, const void* p, size_t n) {
    if (n == 1) {
        out[(*pos)++] = 0xd4;
    } else if (n == 2) {
        out[(*pos)++] = 0xd5;
    } else if (n == 4) {
        out[(*pos)++] = 0xd6;
    } else if (n == 8) {
        out[(*pos)++] = 0xd7;
    } else if (n == 16) {
        out[(*pos)++] = 0xd8;
    } else if (n <= 0xff) {
        out[(*pos)++] = 0xc7;
        out[(*pos)++] = (uint8_t)n;
    } else if (n <= 0xffff) {
        out[(*pos)++] = 0xc8;
        out[(*pos)++] = (uint8_t)(n >> 8);
        out[(*pos)++] = (uint8_t)n;
    } else {
        out[(*pos)++] = 0xc9;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(n >> (8 * k));
        }
    }
    out[(*pos)++] = (uint8_t)type;
    if (n > 0) {
        memcpy(out + *pos, p, n);
        *pos += n;
    }
}

/* The ext item's payload as it goes on the wire. A well-formed timestamp
 * extension payload (type -1) re-encodes in its shortest timestamp form
 * (#1999); every other type and every malformed ext:-1 payload keeps the
 * DOM's bytes verbatim. tmp (YEP_MP_TIMESTAMP_MAX_LEN bytes) hosts a
 * normalized timestamp; *body (when requested) receives the source. */
static size_t mp_ext_body(const yep_view* v, int8_t type, const unsigned char** body,
                          unsigned char* tmp) {
    if (type == -1) {
        int64_t sec;
        uint32_t ns;
        if (yep_msgpack_timestamp_decode((const unsigned char*)v->p, v->len, &sec, &ns)) {
            if (body != NULL) {
                *body = tmp;
            }
            return yep_msgpack_timestamp_encode(sec, ns, tmp);
        }
    }
    if (body != NULL) {
        *body = (const unsigned char*)v->p;
    }
    return v->len;
}

static size_t mp_array_head_bytes(uint32_t count) {
    if (count <= 15) {
        return 1;
    }
    if (count <= 0xffff) {
        return 3;
    }
    return 5;
}

static size_t mp_map_head_bytes(uint32_t pairs) {
    if (pairs <= 15) {
        return 1;
    }
    if (pairs <= 0xffff) {
        return 3;
    }
    return 5;
}

static void mp_put_array_head(uint8_t* out, size_t* pos, uint32_t count) {
    if (count <= 15) {
        out[(*pos)++] = (uint8_t)(0x90 | count);
    } else if (count <= 0xffff) {
        out[(*pos)++] = 0xdc;
        out[(*pos)++] = (uint8_t)(count >> 8);
        out[(*pos)++] = (uint8_t)count;
    } else {
        out[(*pos)++] = 0xdd;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(count >> (8 * k));
        }
    }
}

static void mp_put_map_head(uint8_t* out, size_t* pos, uint32_t pairs) {
    if (pairs <= 15) {
        out[(*pos)++] = (uint8_t)(0x80 | pairs);
    } else if (pairs <= 0xffff) {
        out[(*pos)++] = 0xde;
        out[(*pos)++] = (uint8_t)(pairs >> 8);
        out[(*pos)++] = (uint8_t)pairs;
    } else {
        out[(*pos)++] = 0xdf;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(pairs >> (8 * k));
        }
    }
}

/* ---- float width ----------------------------------------------------- */

static int mp_float32_exact(double d) {
    if (d != d) {
        return 1; /* NaN canonicalizes to the float32 qNaN */
    }
    float f = (float)d;
    return (double)f == d;
}

static void mp_put_float(uint8_t* out, size_t* pos, double d) {
    if (d != d) {
        /* canonical NaN: float32 0x7fc00000, sign dropped */
        out[(*pos)++] = 0xca;
        out[(*pos)++] = 0x7f;
        out[(*pos)++] = 0xc0;
        out[(*pos)++] = 0x00;
        out[(*pos)++] = 0x00;
        return;
    }
    float f = (float)d;
    if ((double)f == d) {
        uint32_t bits;
        memcpy(&bits, &f, sizeof(bits));
        out[(*pos)++] = 0xca;
        for (int k = 3; k >= 0; k--) {
            out[(*pos)++] = (uint8_t)(bits >> (8 * k));
        }
        return;
    }
    uint64_t bits;
    memcpy(&bits, &d, sizeof(bits));
    out[(*pos)++] = 0xcb;
    for (int k = 7; k >= 0; k--) {
        out[(*pos)++] = (uint8_t)(bits >> (8 * k));
    }
}

/* ---- scalar decoding of node text (the number-kernel SSOT) ----------- */

typedef struct {
    int is_float;
    int64_t iv;
    double dv;
} mp_num;

static int mp_scalar_number(const yep_view* v, mp_num* out) {
    size_t i = 0;
    int shape = 0;
    int64_t iv = 0;
    double dv = 0;
    if (v->len == 0 || v->len > 32) { /* shortest text needed; d2s maxes ~24 */
        return 0;
    }
    if (v->len == 3 && memcmp(v->p, "NaN", 3) == 0) {
        out->is_float = 1;
        out->dv = (double)NAN;
        return 1;
    }
    if ((v->len == 8 && memcmp(v->p, "Infinity", 8) == 0) ||
        (v->len == 9 && memcmp(v->p, "-Infinity", 9) == 0)) {
        out->is_float = 1;
        out->dv = v->p[0] == '-' ? -(double)INFINITY : (double)INFINITY;
        return 1;
    }
    if (!yep_json_number_scan(v->p, v->len, &i, &shape, &iv, &dv) || i != v->len) {
        return 0;
    }
    if (shape == 0) {
        out->is_float = 0;
        out->iv = iv;
        return 1;
    }
    out->is_float = 1;
    out->dv = dv;
    return 1;
}

static int mp_bool_value(const yep_view* v) {
    /* first byte decides: t/y/on-class true, f/n/off-class false
     * (the YAML 1.1 resolver already typed the node as BOOL) */
    if (v->len == 0) {
        return 0;
    }
    switch (v->p[0]) {
    case 't':
    case 'T':
    case 'y':
    case 'Y':
    case 'o':
    case 'O':
        return 1;
    default:
        return 0;
    }
}

/* "ext:N" (N a signed decimal int8) -> the extension type; 0 otherwise. */
static int mp_tag_ext(const yep_view* tag, int8_t* type_out) {
    if (tag->len < 5 || memcmp(tag->p, "ext:", 4) != 0) {
        return 0;
    }
    size_t i = 4;
    int neg = 0;
    if (tag->p[i] == '-') {
        neg = 1;
        i++;
    }
    if (i >= tag->len) {
        return 0;
    }
    int val = 0;
    for (; i < tag->len; i++) {
        if (tag->p[i] < '0' || tag->p[i] > '9') {
            return 0;
        }
        val = val * 10 + (tag->p[i] - '0');
        if (val > 128) {
            return 0;
        }
    }
    if (neg) {
        if (val > 128) {
            return 0;
        }
        val = -val;
    } else if (val > 127) {
        return 0;
    }
    *type_out = (int8_t)val;
    return 1;
}

/* ---- canonical map ordering (bytewise on encoded keys) --------------- */

typedef struct {
    uint32_t map; /* map node id */
    uint32_t pairs;
    uint32_t* child; /* map children ids in chain order (k,v,k,v) */
    uint32_t* order; /* pair emit order (indices into child) */
} mmap;

typedef struct {
    const yep_dom* d;
    int canonical;
    int failed;
    YeptrisStatus status;
    mmap* maps;
    size_t nmaps, maps_cap;
    size_t next_map; /* write-order cursor: preps are consumed in the
                        same pre-order the sizing pass built them */
} menc;

static size_t mp_size_item(menc* e, uint32_t id);
static void mp_write_item(menc* e, uint32_t id, uint8_t* out, size_t* pos);

static void menc_maps_free(menc* e) {
    for (size_t m = 0; m < e->nmaps; m++) {
        free(e->maps[m].child);
        free(e->maps[m].order);
    }
    free(e->maps);
    e->maps = NULL;
    e->nmaps = 0;
    e->maps_cap = 0;
}

static mmap* menc_map_add(menc* e) {
    if (e->nmaps >= e->maps_cap) {
        size_t cap = e->maps_cap ? e->maps_cap * 2 : 16;
        mmap* nm = realloc(e->maps, cap * sizeof(*nm));
        if (nm == NULL) {
            e->failed = 1;
            e->status = YEPTRIS_ERROR_MEMORY;
            return NULL;
        }
        e->maps = nm;
        e->maps_cap = cap;
    }
    mmap* m = &e->maps[e->nmaps++];
    m->map = 0;
    m->pairs = 0;
    m->child = NULL;
    m->order = NULL;
    return m;
}

/* Encodes one KEY item (any node) into exactly-sized scratch with the
 * canonical profile, so sort order and emitted bytes agree. */
static uint8_t* mp_encode_key(const yep_dom* d, uint32_t key_id, size_t* out_len,
                              YeptrisStatus* st_out) {
    menc ke;
    ke.d = d;
    ke.canonical = 1;
    ke.failed = 0;
    ke.status = YEPTRIS_OK;
    ke.maps = NULL;
    ke.nmaps = 0;
    ke.maps_cap = 0;
    ke.next_map = 0;
    size_t sz = mp_size_item(&ke, key_id);
    if (ke.failed) {
        *st_out = ke.status;
        menc_maps_free(&ke);
        return NULL;
    }
    uint8_t* buf = malloc(sz ? sz : 1);
    if (buf == NULL) {
        *st_out = YEPTRIS_ERROR_MEMORY;
        menc_maps_free(&ke);
        return NULL;
    }
    size_t pos = 0;
    mp_write_item(&ke, key_id, buf, &pos);
    int bad = ke.failed || pos != sz;
    if (bad) {
        *st_out = ke.failed ? ke.status : YEPTRIS_ERROR_INTERNAL;
    }
    menc_maps_free(&ke);
    if (bad) {
        free(buf);
        return NULL;
    }
    *st_out = YEPTRIS_OK;
    *out_len = pos;
    return buf;
}

/* Builds the canonical permutation for one map (stable bytewise sort
 * of encoded keys). The child array also serves the write pass. */
static int mp_canon_prepare(menc* e, uint32_t id, uint32_t pairs) {
    const yep_dom* d = e->d;
    mmap* m = menc_map_add(e);
    if (m == NULL) {
        return 0;
    }
    m->map = id;
    m->pairs = pairs;
    m->child = malloc((size_t)pairs * 2 * sizeof(uint32_t) + 1);
    m->order = malloc((size_t)pairs * sizeof(uint32_t) + 1);
    uint8_t** keys = malloc((size_t)pairs * sizeof(uint8_t*) + 1);
    size_t* klen = malloc((size_t)pairs * sizeof(size_t) + 1);
    if (m->child == NULL || m->order == NULL || keys == NULL || klen == NULL) {
        free(keys);
        free(klen);
        e->failed = 1;
        e->status = YEPTRIS_ERROR_MEMORY;
        return 0;
    }
    uint32_t c = d->nodes[id].first_child;
    for (uint32_t k = 0; k < pairs * 2; k++) {
        m->child[k] = c;
        c = d->nodes[c].next_sibling;
    }
    for (uint32_t p = 0; p < pairs; p++) {
        keys[p] = NULL;
        klen[p] = 0;
    }
    for (uint32_t p = 0; p < pairs; p++) {
        YeptrisStatus kst = YEPTRIS_OK;
        keys[p] = mp_encode_key(d, m->child[p * 2], &klen[p], &kst);
        if (keys[p] == NULL) {
            e->failed = 1;
            e->status = kst != YEPTRIS_OK ? kst : YEPTRIS_ERROR_UNSUPPORTED;
            for (uint32_t q = 0; q < pairs; q++) {
                free(keys[q]);
            }
            free(keys);
            free(klen);
            return 0;
        }
    }
    for (uint32_t p = 0; p < pairs; p++) {
        m->order[p] = p;
    }
    for (uint32_t p = 1; p < pairs; p++) { /* insertion sort: stable */
        uint32_t cur = m->order[p];
        size_t j = p;
        while (j > 0) {
            uint32_t other = m->order[j - 1];
            const uint8_t* a = keys[cur];
            const uint8_t* b = keys[other];
            size_t la = klen[cur];
            size_t lb = klen[other];
            size_t min = la < lb ? la : lb;
            int cmp = memcmp(a, b, min);
            if (cmp < 0 || (cmp == 0 && la < lb)) {
                m->order[j] = m->order[j - 1];
                j--;
            } else {
                break;
            }
        }
        m->order[j] = cur;
    }
    for (uint32_t p = 0; p < pairs; p++) {
        free(keys[p]);
    }
    free(keys);
    free(klen);
    return 1;
}

/* ---- the two passes -------------------------------------------------- */

static size_t mp_size_scalar(menc* e, const yep_dnode* n) {
    const yep_dom* d = e->d;
    yep_view v = yep_dom_view(d, n->value);
    switch (n->tag_id) {
    case YEPTRIS_TAG_INT:
    case YEPTRIS_TAG_FLOAT: {
        mp_num num;
        if (!mp_scalar_number(&v, &num)) {
            e->failed = 1;
            e->status = YEPTRIS_ERROR_UNSUPPORTED;
            return 0;
        }
        return num.is_float ? (mp_float32_exact(num.dv) ? 5u : 9u) : mp_int_bytes(num.iv);
    }
    case YEPTRIS_TAG_BOOL:
    case YEPTRIS_TAG_NULL:
        return 1;
    default: {
        if (n->tag.len != 0) {
            yep_view tv = yep_dom_view(d, n->tag);
            int8_t type = 0;
            if (!mp_tag_ext(&tv, &type)) {
                e->failed = 1;
                e->status = YEPTRIS_ERROR_UNSUPPORTED;
                return 0;
            }
            unsigned char tmp[YEP_MP_TIMESTAMP_MAX_LEN];
            return mp_ext_bytes(mp_ext_body(&v, type, NULL, tmp));
        }
        if (v.len == 0 || yep_utf8_validate((const unsigned char*)v.p, v.len, NULL)) {
            return mp_str_bytes(v.len);
        }
        return mp_bin_bytes(v.len);
    }
    }
}

static size_t mp_size_item(menc* e, uint32_t id) {
    const yep_dom* d = e->d;
    const yep_dnode* n = &d->nodes[id];
    if (n->kind == YEP_DOM_SCALAR) {
        return mp_size_scalar(e, n);
    }
    if (n->kind == YEP_DOM_ALIAS || n->tag.len != 0) {
        e->failed = 1;
        e->status = YEPTRIS_ERROR_UNSUPPORTED;
        return 0;
    }
    if (n->kind == YEP_DOM_SEQUENCE) {
        size_t sz = mp_array_head_bytes(n->count);
        uint32_t c = n->first_child;
        for (uint32_t k = 0; k < n->count && !e->failed; k++) {
            sz += mp_size_item(e, c);
            c = d->nodes[c].next_sibling;
        }
        return e->failed ? 0 : sz;
    }
    /* mapping */
    uint32_t pairs = n->count / 2;
    size_t sz = mp_map_head_bytes(pairs);
    /* hold the INDEX, not the pointer: sizing a child recurses into
     * nested maps whose preps REALLOC e->maps */
    size_t canon_mi = 0;
    int canon = 0;
    if (e->canonical) {
        if (!mp_canon_prepare(e, id, pairs)) {
            return 0;
        }
        canon_mi = e->nmaps - 1;
        canon = 1;
    }
    if (canon) {
        for (uint32_t p = 0; p < pairs && !e->failed; p++) {
            const mmap* cm = &e->maps[canon_mi];
            sz += mp_size_item(e, cm->child[cm->order[p] * 2]);
            if (!e->failed) {
                cm = &e->maps[canon_mi];
                sz += mp_size_item(e, cm->child[cm->order[p] * 2 + 1]);
            }
        }
    } else {
        uint32_t c = n->first_child; /* the chain IS the pair order */
        for (uint32_t p = 0; p < pairs && !e->failed; p++) {
            sz += mp_size_item(e, c);
            c = d->nodes[c].next_sibling;
            if (!e->failed && c != UINT32_MAX) {
                sz += mp_size_item(e, c);
                c = d->nodes[c].next_sibling;
            }
        }
    }
    return e->failed ? 0 : sz;
}

static void mp_write_scalar(menc* e, const yep_dnode* n, uint8_t* out, size_t* pos) {
    const yep_dom* d = e->d;
    yep_view v = yep_dom_view(d, n->value);
    switch (n->tag_id) {
    case YEPTRIS_TAG_INT:
    case YEPTRIS_TAG_FLOAT: {
        mp_num num;
        if (!mp_scalar_number(&v, &num)) {
            return; /* pass 1 already failed on this; unreachable */
        }
        if (num.is_float) {
            mp_put_float(out, pos, num.dv);
        } else {
            mp_put_int(out, pos, num.iv);
        }
        return;
    }
    case YEPTRIS_TAG_BOOL:
        out[(*pos)++] = mp_bool_value(&v) ? 0xc3 : 0xc2;
        return;
    case YEPTRIS_TAG_NULL:
        out[(*pos)++] = 0xc0;
        return;
    default: {
        if (n->tag.len != 0) {
            yep_view tv = yep_dom_view(d, n->tag);
            int8_t type = 0;
            if (!mp_tag_ext(&tv, &type)) {
                return; /* pass 1 already failed on this; unreachable */
            }
            unsigned char tmp[YEP_MP_TIMESTAMP_MAX_LEN];
            const unsigned char* body = NULL;
            size_t bn = mp_ext_body(&v, type, &body, tmp);
            mp_put_ext(out, pos, type, body, bn);
            return;
        }
        if (v.len == 0 || yep_utf8_validate((const unsigned char*)v.p, v.len, NULL)) {
            mp_put_str(out, pos, v.p, v.len);
        } else {
            mp_put_bin(out, pos, v.p, v.len);
        }
        return;
    }
    }
}

static void mp_write_item(menc* e, uint32_t id, uint8_t* out, size_t* pos) {
    const yep_dom* d = e->d;
    const yep_dnode* n = &d->nodes[id];
    if (n->kind == YEP_DOM_SCALAR) {
        mp_write_scalar(e, n, out, pos);
        return;
    }
    if (n->kind == YEP_DOM_SEQUENCE) {
        mp_put_array_head(out, pos, n->count);
        uint32_t c = n->first_child;
        for (uint32_t k = 0; k < n->count; k++) {
            mp_write_item(e, c, out, pos);
            c = d->nodes[c].next_sibling;
        }
        return;
    }
    uint32_t pairs = n->count / 2;
    mp_put_map_head(out, pos, pairs);
    mmap* cm = NULL;
    if (e->canonical && e->next_map < e->nmaps) {
        cm = &e->maps[e->next_map++]; /* walk order == build order */
    }
    if (cm != NULL) {
        for (uint32_t p = 0; p < pairs; p++) {
            mp_write_item(e, cm->child[cm->order[p] * 2], out, pos);
            mp_write_item(e, cm->child[cm->order[p] * 2 + 1], out, pos);
        }
    } else {
        uint32_t c = n->first_child;
        for (uint32_t p = 0; p < pairs && c != UINT32_MAX; p++) {
            mp_write_item(e, c, out, pos);
            c = d->nodes[c].next_sibling;
            if (c != UINT32_MAX) {
                mp_write_item(e, c, out, pos);
                c = d->nodes[c].next_sibling;
            }
        }
    }
}

/* ONE sizing walk (it also builds the canonical map preparations);
 * writes only when out and cap allow — the needed size always comes
 * back through *out_len. *written flags whether bytes went out. */
static int mp_run(YeptrisDocument handle, uint32_t opts, uint8_t* out, size_t cap, size_t* out_len,
                  int* written) {
    yeptris_document* doc = (yeptris_document*)handle;
    yep_dom* d = yep_doc_dom(doc); /* #342 lazy: materialize on encode */
    if (d == NULL) {
        return YEPTRIS_ERROR_MEMORY;
    }
    if (d->dcount == 0) {
        return YEPTRIS_ERROR_ARG;
    }
    menc e;
    e.d = d;
    e.canonical = (opts & YEPTRIS_MSGPACK_CANONICAL) != 0;
    e.failed = 0;
    e.status = YEPTRIS_OK;
    e.maps = NULL;
    e.nmaps = 0;
    e.maps_cap = 0;
    e.next_map = 0;
    size_t total = mp_size_item(&e, d->docs[0]);
    if (e.failed) {
        menc_maps_free(&e);
        return (int)e.status;
    }
    *out_len = total;
    if (out == NULL || cap < total) {
        menc_maps_free(&e);
        *written = 0;
        return YEPTRIS_OK;
    }
    size_t pos = 0;
    mp_write_item(&e, d->docs[0], out, &pos);
    menc_maps_free(&e);
    if (pos != total) { /* the two passes diverged — a bug, refuse */
        return YEPTRIS_ERROR_INTERNAL;
    }
    *out_len = pos;
    *written = 1;
    return YEPTRIS_OK;
}

YEPTRIS_API size_t yeptris_msgpack_encode_into(YeptrisDocument doc, uint32_t opts, void* buf,
                                               size_t cap) {
    if (doc == NULL) {
        return 0;
    }
    size_t out_len = 0;
    int wrote = 0;
    YeptrisStatus st = (YeptrisStatus)mp_run(doc, opts, (uint8_t*)buf, cap, &out_len, &wrote);
    if (st != YEPTRIS_OK) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "msgpack encode failed (status %d)", (int)st);
        return 0;
    }
    return out_len; /* the need when unwritten, the count when written */
}

YEPTRIS_API void* yeptris_msgpack_encode(YeptrisDocument doc, uint32_t opts, size_t* len) {
    size_t need = yeptris_msgpack_encode_into(doc, opts, NULL, 0);
    if (need == 0) {
        return NULL;
    }
    uint8_t* buf = malloc(need);
    if (buf == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, 0, 0, 0,
                      "msgpack encode: out of memory");
        return NULL;
    }
    size_t written = yeptris_msgpack_encode_into(doc, opts, buf, need);
    if (written != need) {
        free(buf);
        return NULL;
    }
    if (len != NULL) {
        *len = written;
    }
    return buf;
}

YEPTRIS_API size_t yeptris_msgpack_encode_sequence_into(YeptrisDocument* items, size_t n,
                                                        uint32_t opts, void* buf, size_t cap) {
    if (items == NULL && n != 0) {
        return 0;
    }
    size_t need = 0;
    size_t* sizes = malloc(n * sizeof(size_t));
    if (sizes == NULL && n != 0) {
        return 0;
    }
    for (size_t k = 0; k < n; k++) {
        if (items[k] == NULL) {
            free(sizes);
            return 0;
        }
        size_t one = 0;
        int wrote = 0;
        if (mp_run(items[k], opts, NULL, 0, &one, &wrote) != YEPTRIS_OK) {
            free(sizes);
            return 0;
        }
        sizes[k] = one;
        need += one;
    }
    if (buf == NULL || cap < need) {
        free(sizes);
        return need;
    }
    size_t pos = 0;
    for (size_t k = 0; k < n; k++) {
        size_t one = 0;
        int wrote = 0;
        if (mp_run(items[k], opts, (uint8_t*)buf + pos, sizes[k], &one, &wrote) != YEPTRIS_OK ||
            !wrote || one != sizes[k]) {
            free(sizes);
            return 0;
        }
        pos += one;
    }
    free(sizes);
    return pos;
}

YEPTRIS_API void* yeptris_msgpack_encode_sequence(YeptrisDocument* items, size_t n, uint32_t opts,
                                                  size_t* len) {
    size_t need = yeptris_msgpack_encode_sequence_into(items, n, opts, NULL, 0);
    if (need == 0) {
        return NULL;
    }
    uint8_t* buf = malloc(need);
    if (buf == NULL) {
        return NULL;
    }
    size_t wrote = yeptris_msgpack_encode_sequence_into(items, n, opts, buf, need);
    if (wrote != need) {
        free(buf);
        return NULL;
    }
    if (len != NULL) {
        *len = wrote;
    }
    return buf;
}
