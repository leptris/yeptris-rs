/* carve.c — the document carve (see carve.h for the policy). */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "allocator.h"
#include "carve.h"

#include <yeptris/api.h> /* YEPTRIS_CT_ASSERT (the header-alignment gate) */

/* The carve's header: the payload follows it, so a consumer hands out
 * interior pointers and still releases everything through the one base
 * it keeps (the JSON tape's `_block`). The size rides the header because
 * the release path must know it without the consumer's bookkeeping — a
 * rejected walk releases its tape before the length fields are set. */
struct yep_carve {
    struct yep_carve* aux; /* the lazy auxiliary region, owned by this carve */
    size_t size;           /* payload bytes that follow this header */
    size_t inline_storage; /* non-zero: header + payload live in a caller-owned slab
                            * (yep_carve_init_inline); release frees the aux chain
                            * only and leaves the base to the slab's owner (#2016) */
    size_t reserved;       /* pads the header to 16 bytes so the payload keeps the base's
                            * alignment (YEP_CARVE_HDR below) */
};

/* The payload starts right after the header: 32 bytes, so a 16-aligned
 * base (malloc's, or the slab's) yields a 16-aligned payload. */
#define YEP_CARVE_HDR ((size_t)sizeof(struct yep_carve))

YEPTRIS_CT_ASSERT(sizeof(struct yep_carve) % 16 == 0);

static void* carve_alloc(size_t total) {
    return yep_alloc(yep_system_allocator(), total);
}

static void carve_free(yep_carve* c) {
    yep_free(yep_system_allocator(), c);
}

size_t yep_carve_header_size(void) {
    return YEP_CARVE_HDR;
}

yep_carve* yep_carve_reserve(size_t payload) {
    if (payload > (size_t)-1 - YEP_CARVE_HDR) {
        return NULL;
    }
    yep_carve* c = (yep_carve*)carve_alloc(YEP_CARVE_HDR + payload);
    if (c == NULL) {
        return NULL;
    }
    c->aux = NULL;
    c->size = payload;
    c->inline_storage = 0;
    c->reserved = 0;
    return c;
}

yep_carve* yep_carve_init_inline(void* base, size_t payload) {
    if (base == NULL) {
        return NULL;
    }
    yep_carve* c = (yep_carve*)base;
    c->aux = NULL;
    c->size = payload;
    c->inline_storage = 1;
    c->reserved = 0;
    return c;
}

int yep_carve_is_inline(const yep_carve* c) {
    return c != NULL && c->inline_storage != 0;
}

void* yep_carve_ptr(yep_carve* c) {
    return c == NULL ? NULL : (void*)((char*)c + YEP_CARVE_HDR);
}

size_t yep_carve_size(const yep_carve* c) {
    return c == NULL ? 0 : c->size;
}

void* yep_carve_aux(yep_carve* c, size_t payload) {
    yep_carve* a;
    if (c == NULL) {
        return NULL;
    }
    if (c->aux != NULL) {
        return (void*)((char*)c->aux + YEP_CARVE_HDR); /* already carved */
    }
    if (payload > (size_t)-1 - YEP_CARVE_HDR) {
        return NULL;
    }
    a = (yep_carve*)carve_alloc(YEP_CARVE_HDR + payload);
    if (a == NULL) {
        return NULL;
    }
    a->aux = NULL;
    a->size = payload;
    a->inline_storage = 0;
    a->reserved = 0;
    c->aux = a;
    return (void*)((char*)a + YEP_CARVE_HDR);
}

int yep_carve_has_aux(const yep_carve* c) {
    return c != NULL && c->aux != NULL;
}

void yep_carve_release(yep_carve* c) {
    if (c == NULL) {
        return;
    }
    if (c->aux != NULL) {
        carve_free(c->aux);
        c->aux = NULL;
    }
    if (!c->inline_storage) {
        carve_free(c);
    }
}
