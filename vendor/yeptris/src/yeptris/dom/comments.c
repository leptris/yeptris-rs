/* comments.c — the CST-lite comment record (#1948).
 *
 * The DOM side of the comment feature: scan/ owns the bytes->facts half
 * (yep_scan_comments); this TU attaches each recorded span to its
 * neighbouring node by source line and stores the table on yep_dom.
 * Nothing is recorded for an input with no '#'. */

#include <string.h>

#include "dom/dom.h"
#include "memory/allocator.h"
#include "scan/scan.h"

/* Maps input byte offsets to 1-based lines the way the scanner counts
 * them (CRLF one break, lone CR/LF one break). Preorder walk offsets are
 * mostly ascending: the cursor only moves forward unless a node reports
 * an earlier offset (then the count restarts — rare, correctness first). */
typedef struct cmt_lpos {
    const char* p;
    size_t len;
    size_t pos;
    uint32_t line;
} cmt_lpos;

static uint32_t cmt_line_of(cmt_lpos* lp, uint32_t off) {
    if (off < lp->pos) {
        lp->pos = 0;
        lp->line = 1;
    }
    size_t i = lp->pos;
    size_t target = off < lp->len ? off : lp->len;
    while (i < target) {
        if (lp->p[i] == '\r') {
            if (i + 1 < lp->len && lp->p[i + 1] == '\n' && i + 1 < target) {
                i++;
            }
            lp->line++;
        } else if (lp->p[i] == '\n') {
            lp->line++;
        }
        i++;
    }
    lp->pos = i;
    return lp->line;
}

typedef struct cmt_ent {
    uint32_t id;
    uint32_t line;
    uint32_t tgt; /* the node the comment attaches to (flow-hoisted) */
} cmt_ent;

static uint32_t cmt_node_line(const yep_dom* d, uint32_t id, cmt_lpos* lp) {
    const yep_dnode* n = &d->nodes[id];
    if (n->kind == YEP_DOM_SCALAR || n->kind == YEP_DOM_ALIAS) {
        yep_sview sv = n->value;
        if (sv.len > 0 && !(sv.off & YEP_SV_INPUT)) {
            return cmt_line_of(lp, sv.off & YEP_SV_OFF);
        }
    }
    return UINT32_MAX;
}

static void cmt_walk(yep_dom* d, uint32_t id, uint32_t flow_root, cmt_ent* ent, size_t* ne,
                     size_t cap, cmt_lpos* lp) {
    if (id >= d->ncount) {
        return;
    }
    const yep_dnode* n = &d->nodes[id];
    uint32_t tgt = flow_root != UINT32_MAX ? flow_root : id;
    uint32_t line = cmt_node_line(d, id, lp);
    if (line != UINT32_MAX && *ne < cap) {
        ent[*ne].id = id;
        ent[*ne].line = line;
        ent[*ne].tgt = tgt;
        (*ne)++;
    }
    uint32_t child_root = flow_root;
    if (child_root == UINT32_MAX && n->flow &&
        (n->kind == YEP_DOM_SEQUENCE || n->kind == YEP_DOM_MAPPING) && n->count > 0) {
        child_root = id; /* the flow body emits as one block line: children hoist */
    }
    uint32_t c = n->first_child;
    while (c != UINT32_MAX) {
        uint32_t next = c < d->ncount ? d->nodes[c].next_sibling : UINT32_MAX;
        cmt_walk(d, c, child_root, ent, ne, cap, lp);
        c = next;
    }
}

int yep_dom_capture_comments(yep_dom* d) {
    if (d == NULL || d->input_base == NULL || d->input_len == 0 || d->comments != NULL) {
        return 0;
    }
    const char* p = d->input_base;
    size_t len = d->input_len;
    /* the fast gate: a '#'-free input has no comments (a comment always
     * starts with '#'); SWAR words first, memchr for the tail */
    {
        size_t i = 0;
        int found = 0;
        while (i + 8 <= len) {
            uint64_t w;
            memcpy(&w, p + i, 8);
            if (yep_swar_eq8(w, 0x2323232323232323ull) != 0) {
                found = 1;
                break;
            }
            i += 8;
        }
        if (!found && memchr(p + i, '#', len - i) != NULL) {
            found = 1;
        }
        if (!found) {
            return 0;
        }
    }
    yep_comment_span* spans = NULL;
    size_t count = yep_scan_comments(p, len, NULL, 0);
    if (count == 0) {
        return 0;
    }
    size_t nent_cap = (size_t)d->ncount + 1;
    cmt_ent* ent = yep_alloc(d->sys, nent_cap * sizeof(*ent));
    spans = yep_alloc(d->sys, count * sizeof(*spans));
    if (ent == NULL || spans == NULL) {
        yep_free(d->sys, ent);
        yep_free(d->sys, spans);
        return -1;
    }
    (void)yep_scan_comments(p, len, spans, count);
    size_t ne = 0;
    cmt_lpos lp = {p, len, 0, 1};
    for (uint32_t di = 0; di < d->dcount; di++) {
        cmt_walk(d, d->docs[di], UINT32_MAX, ent, &ne, nent_cap, &lp);
    }
    yep_comment* arr = yep_alloc(d->sys, count * sizeof(*arr));
    if (arr == NULL) {
        yep_free(d->sys, ent);
        yep_free(d->sys, spans);
        return -1;
    }
    size_t h = 0;
    for (size_t i = 0; i < count; i++) {
        const yep_comment_span* s = &spans[i];
        while (h < ne && ent[h].line < s->line) {
            h++;
        }
        uint32_t node = UINT32_MAX;
        uint8_t place = YEP_CMT_FOOTER;
        if (s->own_line) {
            size_t k = h;
            while (k < ne && ent[k].line <= s->line) {
                k++;
            }
            if (k < ne) {
                node = ent[k].tgt;
                place = YEP_CMT_LEADING;
            }
        } else {
            size_t k = h;
            size_t last = ne;
            while (k < ne && ent[k].line == s->line) {
                last = k;
                k++;
            }
            if (last < ne) {
                node = ent[last].tgt;
                place = YEP_CMT_TRAILING;
            } else {
                while (k < ne && ent[k].line <= s->line) {
                    k++;
                }
                if (k < ne) {
                    node = ent[k].tgt;
                    place = YEP_CMT_LEADING;
                }
            }
        }
        yep_comment* c = &arr[i];
        c->off = s->off;
        c->len = s->len;
        c->node = node;
        c->line = s->line;
        c->col = s->col;
        c->indent = s->indent;
        c->place = place;
        c->pad[0] = c->pad[1] = c->pad[2] = 0;
    }
    yep_free(d->sys, ent);
    yep_free(d->sys, spans);
    d->comments = arr;
    d->ncomments = (uint32_t)count;
    d->ccap = (uint32_t)count;
    return 0;
}
