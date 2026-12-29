/* json_pull.c — the strict-JSON pull cursor (issue #1960).
 *
 * events.h's pull shape over the strict-JSON grammar (scan/json.c is
 * the one truth — the same primitives yeptris_parse_json's strict
 * path and the DOM's JSON builder ride). The grammar walk is
 * yep_json_document, the encoding gate + validator are parse_json's
 * own pair, and the simple-key budget mirrors the engine fallback
 * parse_json reaches for a key over the limit — so the accept/reject
 * verdict matches yeptris_parse_json exactly. Events then fall out
 * lazily, one per call, zero-copy into the caller's buffer (escaped
 * strings decode into the puller's scratch, the YAML pull's validity
 * window). No DOM, no event store, no allocation per event.
 */

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../../include/yeptris/dom.h" /* YeptrisScalarStyle */
#include "../../include/yeptris/json_events.h"

#include "common/error.h"
#include "common/simd_text.h"
#include "encoding/encoding.h"
#include "parse/scalars.h"
#include "scan/json.h"

/* yep_json_document's nesting cap: 255 nested containers (its virtual
 * root frame takes one of the 256 slots). The puller's stack carries
 * the root frame plus that many containers. */
#define JP_MAX_CONTAINERS 255
#define JP_MAX_STACK (JP_MAX_CONTAINERS + 2)

#define JP_KEY_LIMIT 1024 /* YAML 1.2 simple-key budget (libyaml parity) */

enum { FR_ROOT = 0, FR_MAP = 1, FR_SEQ = 2 };

/* per-frame phases */
enum {
    /* root */
    ROOT_VALUE = 0,
    ROOT_DONE,
    /* map */
    MAP_KEY_OR_CLOSE = 0,
    MAP_KEY,
    MAP_COLON,
    MAP_VALUE,
    MAP_COMMA_OR_CLOSE,
    /* seq */
    SEQ_VALUE_OR_CLOSE = 0,
    SEQ_VALUE,
    SEQ_COMMA_OR_CLOSE,
};

enum {
    JP_STREAM_START = 0,
    JP_DOC_START,
    JP_RUN,
    JP_DOC_END,
    JP_STREAM_END,
    JP_DONE,
};

typedef struct {
    uint8_t kind;
    uint8_t phase;
} jp_frame;

struct yeptris_json_pull {
    const char* buf;
    size_t len;
    size_t i;          /* scan cursor */
    uint32_t line;     /* 1-based line at line_start */
    size_t line_start; /* offset of the current line's first byte */
    int step;          /* JP_* mode */
    YeptrisStatus status;
    uint32_t err_line;
    uint32_t err_col;
    char* scratch; /* decoded escaped strings, reset per public call */
    size_t scratch_len;
    size_t scratch_cap;
    jp_frame frames[JP_MAX_STACK];
    int top;
    YeptrisEvent current;
};

/* 1-based line/col of an arbitrary byte offset (the error position
 * conversion). Line breaks: \n, \r\n (one), lone \r; byte columns. */
static void jp_pos_of(const char* buf, size_t off, uint32_t* line, uint32_t* col) {
    uint32_t l = 1;
    size_t ls = 0;
    size_t k = 0;
    while (k < off) {
        char c = buf[k];
        if (c == '\r') {
            k++;
            if (k < off && buf[k] == '\n') {
                k++;
            }
            l++;
            ls = k;
        } else if (c == '\n') {
            k++;
            l++;
            ls = k;
        } else {
            k++;
        }
    }
    *line = l;
    *col = (uint32_t)(off - ls + 1);
}

/* Maps an offset to 1-based line/col through the cursor's marks. */
static void jp_set_marks(const struct yeptris_json_pull* p, size_t start, size_t end,
                         YeptrisEvent* ev) {
    ev->line = p->line;
    ev->col = (uint32_t)(start - p->line_start + 1);
    ev->end_line = p->line;
    ev->end_col = (uint32_t)(end - p->line_start + 1);
}

static void jp_skip_ws(struct yeptris_json_pull* p) {
    while (p->i < p->len) {
        char c = p->buf[p->i];
        if (c == ' ' || c == '\t') {
            p->i++;
        } else if (c == '\n') {
            p->i++;
            p->line++;
            p->line_start = p->i;
        } else if (c == '\r') {
            p->i++;
            if (p->i < p->len && p->buf[p->i] == '\n') {
                p->i++;
            }
            p->line++;
            p->line_start = p->i;
        } else {
            break;
        }
    }
}

/* The engine's simple-key budget over an already-validated document:
 * a member key's token spans more than 1024 characters from its
 * opening quote through the colon (YAML 1.2's simple-key limit —
 * yep_simple_key_chars counts characters, libyaml's round-108 law).
 * In valid JSON any string followed by ':' is a map key, so one
 * token pass finds the first offender; *at (may be NULL) receives the
 * key token's first byte (the engine's own error mark). Returns 1 when
 * a key is over budget. */
static int jp_key_budget(const char* buf, size_t len, size_t* at) {
    size_t i = 0;
    while (i < len) {
        char c = buf[i];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            i++;
            continue;
        }
        if (c == '"') {
            size_t start = i;
            size_t close = 0;
            int esc = 0;
            if (!yep_json_string(buf, len, &i, &close, &esc)) {
                return 0; /* validated input: unreachable */
            }
            size_t j = i;
            while (j < len &&
                   (buf[j] == ' ' || buf[j] == '\t' || buf[j] == '\n' || buf[j] == '\r')) {
                j++;
            }
            if (j < len && buf[j] == ':' &&
                yep_simple_key_chars(buf + start, j - start) > JP_KEY_LIMIT) {
                if (at != NULL) {
                    *at = start; /* the key token's first byte: the engine's mark */
                }
                return 1;
            }
            continue;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            int flt = 0;
            if (!yep_json_number_shape(buf, len, &i, &flt)) {
                return 0; /* validated input: unreachable */
            }
            continue;
        }
        if (c == 't' || c == 'f' || c == 'n') {
            const char* word = (c == 't') ? "true" : (c == 'f') ? "false" : "null";
            if (!yep_json_literal(buf, len, &i, word)) {
                return 0; /* validated input: unreachable */
            }
            continue;
        }
        i++; /* structural byte or scalar edge */
    }
    return 0;
}

YEPTRIS_API YeptrisJsonPullParser yeptris_json_pull_new(const char* buf, size_t len) {
    if (buf == NULL && len != 0) {
        return NULL;
    }
    const char* b = buf != NULL ? buf : "";
    struct yeptris_json_pull* p = calloc(1, sizeof(*p));
    if (p == NULL) {
        yep_error_set(yep_error_tls(), YEP_ERR_MEMORY, 0, 0, 0, "%s",
                      yep_error_string(YEP_ERR_MEMORY));
        return NULL;
    }
    p->buf = b;
    p->len = len;
    p->line = 1;
    p->line_start = 0;
    p->step = JP_STREAM_START;
    p->status = YEPTRIS_OK;
    p->frames[0].kind = FR_ROOT;
    p->frames[0].phase = ROOT_VALUE;
    p->top = 0;

    /* Verdict, in yeptris_parse_json's exact order (parse.c's strict
     * sequence): grammar first, then encoding when the gate trips. */
    size_t verr = 0;
    if (!yep_json_document(b, len, &verr)) {
        uint32_t l = 0, c = 0;
        jp_pos_of(b, verr, &l, &c);
        p->status = YEPTRIS_ERROR_PARSE;
        p->err_line = l;
        p->err_col = c;
        yep_error_set(yep_error_tls(), YEP_ERR_UNEXPECTED, l, c, verr,
                      "not strict JSON at byte %zu", verr);
        return p;
    }
    int gated = len > 0 && yep_text_active()->gate_scan(b, len);
    if (gated) {
        size_t uerr = 0;
        if (!yep_utf8_validate((const unsigned char*)b, len, &uerr)) {
            uint32_t l = 0, c = 0;
            jp_pos_of(b, uerr, &l, &c);
            p->status = YEPTRIS_ERROR_ENCODING;
            p->err_line = l;
            p->err_col = c;
            yep_error_set(yep_error_tls(), YEP_ERR_ENCODING, l, c, uerr,
                          "ill-formed UTF-8 at byte %zu", uerr);
            return p;
        }
    }
    size_t kat = 0;
    if (jp_key_budget(b, len, &kat)) {
        uint32_t l = 0, c = 0;
        jp_pos_of(b, kat, &l, &c);
        p->status = YEPTRIS_ERROR_PARSE;
        p->err_line = l;
        p->err_col = c;
        yep_error_set(yep_error_tls(), YEP_ERR_KEY_TOO_LONG, l, c, kat, "%s",
                      yep_error_string(YEP_ERR_KEY_TOO_LONG));
        return p;
    }
    return p;
}

/* Reserves cap bytes in the scratch arena; returns the write position
 * or NULL on allocation failure. */
static char* jp_scratch_tail(struct yeptris_json_pull* p, size_t cap) {
    if (p->scratch_len + cap > p->scratch_cap) {
        size_t ncap = p->scratch_cap ? p->scratch_cap : 256;
        while (p->scratch_len + cap > ncap) {
            ncap *= 2;
        }
        char* ns = realloc(p->scratch, ncap);
        if (ns == NULL) {
            p->status = YEPTRIS_ERROR_MEMORY;
            p->err_line = 0;
            p->err_col = 0;
            return NULL;
        }
        p->scratch = ns;
        p->scratch_cap = ncap;
    }
    return p->scratch + p->scratch_len;
}

/* One string SCALAR event: value decoded (escapes resolved through the
 * double-quote finisher, the DOM JSON builder's own decoder), borrowed
 * from buf when there is nothing to decode. Advances p->i past the
 * closing quote. Returns 0 on failure (status set). */
static int jp_string_event(struct yeptris_json_pull* p, YeptrisEvent* ev) {
    size_t start = p->i;
    size_t close = 0;
    int esc = 0;
    if (!yep_json_string(p->buf, p->len, &p->i, &close, &esc)) {
        p->status = YEPTRIS_ERROR_INTERNAL; /* validated input: unreachable */
        return 0;
    }
    memset(ev, 0, sizeof(*ev));
    ev->type = YEPTRIS_EV_SCALAR;
    ev->style = YEPTRIS_STYLE_DOUBLE_QUOTED;
    jp_set_marks(p, start, p->i, ev);
    if (esc) {
        uint32_t span = (uint32_t)(close - start - 1);
        char* dst = jp_scratch_tail(p, span);
        if (dst == NULL) {
            return 0;
        }
        uint32_t n =
            yep_finish_double_into(p->buf, (uint32_t)(start + 1), (uint32_t)close, dst, span);
        p->scratch_len += n;
        if (n > 0) {
            ev->value = dst;
            ev->value_len = n;
        }
    } else if (close > start + 1) {
        ev->value = p->buf + start + 1;
        ev->value_len = close - start - 1;
    }
    return 1;
}

/* Emits the next value event at the cursor (a scalar, or a container's
 * START — the container's frame is pushed and the parent's phase moves
 * to its comma-or-close state). */
static int jp_emit_value(struct yeptris_json_pull* p, YeptrisEvent* ev) {
    jp_skip_ws(p);
    if (p->i >= p->len) {
        p->status = YEPTRIS_ERROR_INTERNAL;
        return 0;
    }
    char c = p->buf[p->i];
    jp_frame* parent = &p->frames[p->top];
    if (c == '{' || c == '[') {
        uint8_t kind = (c == '{') ? FR_MAP : FR_SEQ;
        if (p->top + 1 >= JP_MAX_STACK) {
            p->status = YEPTRIS_ERROR_INTERNAL; /* validated: depth capped */
            return 0;
        }
        size_t start = p->i;
        switch (parent->kind) {
        case FR_ROOT:
            parent->phase = ROOT_DONE;
            break;
        case FR_MAP:
            parent->phase = MAP_COMMA_OR_CLOSE;
            break;
        default:
            parent->phase = SEQ_COMMA_OR_CLOSE;
            break;
        }
        p->top++;
        p->frames[p->top].kind = kind;
        p->frames[p->top].phase = (kind == FR_MAP) ? MAP_KEY_OR_CLOSE : SEQ_VALUE_OR_CLOSE;
        p->i++;
        memset(ev, 0, sizeof(*ev));
        ev->type = (kind == FR_MAP) ? YEPTRIS_EV_MAPPING_START : YEPTRIS_EV_SEQUENCE_START;
        ev->flow = 1;
        jp_set_marks(p, start, start + 1, ev);
        return 1;
    }
    switch (parent->kind) {
    case FR_ROOT:
        parent->phase = ROOT_DONE;
        break;
    case FR_MAP:
        parent->phase = MAP_COMMA_OR_CLOSE;
        break;
    default:
        parent->phase = SEQ_COMMA_OR_CLOSE;
        break;
    }
    if (c == '"') {
        return jp_string_event(p, ev);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = p->i;
        if (!yep_json_number(p->buf, p->len, &p->i)) {
            p->status = YEPTRIS_ERROR_INTERNAL;
            return 0;
        }
        memset(ev, 0, sizeof(*ev));
        ev->type = YEPTRIS_EV_SCALAR;
        ev->style = YEPTRIS_STYLE_PLAIN;
        ev->implicit = 1;
        ev->value = p->buf + start;
        ev->value_len = p->i - start;
        jp_set_marks(p, start, p->i, ev);
        return 1;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        size_t start = p->i;
        const char* word = (c == 't') ? "true" : (c == 'f') ? "false" : "null";
        if (!yep_json_literal(p->buf, p->len, &p->i, word)) {
            p->status = YEPTRIS_ERROR_INTERNAL;
            return 0;
        }
        memset(ev, 0, sizeof(*ev));
        ev->type = YEPTRIS_EV_SCALAR;
        ev->style = YEPTRIS_STYLE_PLAIN;
        ev->implicit = 1;
        ev->value = p->buf + start;
        ev->value_len = p->i - start;
        jp_set_marks(p, start, p->i, ev);
        return 1;
    }
    p->status = YEPTRIS_ERROR_INTERNAL; /* validated input: unreachable */
    return 0;
}

static int jp_emit_key(struct yeptris_json_pull* p, YeptrisEvent* ev) {
    jp_skip_ws(p);
    if (p->i >= p->len || p->buf[p->i] != '"') {
        p->status = YEPTRIS_ERROR_INTERNAL; /* validated input: unreachable */
        return 0;
    }
    if (!jp_string_event(p, ev)) {
        return 0;
    }
    p->frames[p->top].phase = MAP_COLON;
    return 1;
}

static int jp_emit_close(struct yeptris_json_pull* p, YeptrisEvent* ev) {
    jp_skip_ws(p);
    if (p->i >= p->len || (p->buf[p->i] != '}' && p->buf[p->i] != ']')) {
        p->status = YEPTRIS_ERROR_INTERNAL; /* validated input: unreachable */
        return 0;
    }
    char c = p->buf[p->i];
    size_t start = p->i;
    p->i++;
    memset(ev, 0, sizeof(*ev));
    ev->type = (c == '}') ? YEPTRIS_EV_MAPPING_END : YEPTRIS_EV_SEQUENCE_END;
    jp_set_marks(p, start, start + 1, ev);
    if (p->top > 0) {
        p->top--;
    }
    return 1;
}

/* Produces the next event into *ev; 0 = stream done or failure. */
static int jp_step(struct yeptris_json_pull* p, YeptrisEvent* ev) {
    if (p->status != YEPTRIS_OK) {
        return 0;
    }
    for (;;) {
        switch (p->step) {
        case JP_STREAM_START:
            memset(ev, 0, sizeof(*ev));
            ev->type = YEPTRIS_EV_STREAM_START;
            ev->line = 1;
            ev->col = 1;
            ev->end_line = 1;
            ev->end_col = 1;
            p->step = JP_DOC_START;
            return 1;
        case JP_DOC_START:
            jp_skip_ws(p);
            memset(ev, 0, sizeof(*ev));
            ev->type = YEPTRIS_EV_DOCUMENT_START;
            ev->line = p->line;
            ev->col = (uint32_t)(p->i - p->line_start + 1);
            ev->end_line = p->line;
            ev->end_col = ev->col;
            p->step = JP_RUN;
            return 1;
        case JP_RUN: {
            if (p->top == 0 && p->frames[0].phase == ROOT_DONE) {
                p->step = JP_DOC_END;
                continue;
            }
            jp_frame* f = &p->frames[p->top];
            if (f->kind == FR_ROOT) {
                return jp_emit_value(p, ev);
            }
            if (f->kind == FR_MAP) {
                switch (f->phase) {
                case MAP_KEY_OR_CLOSE:
                    jp_skip_ws(p);
                    if (p->i < p->len && p->buf[p->i] == '}') {
                        return jp_emit_close(p, ev);
                    }
                    return jp_emit_key(p, ev);
                case MAP_KEY:
                    return jp_emit_key(p, ev);
                case MAP_COLON:
                    jp_skip_ws(p);
                    p->i++; /* the ':' — grammar-validated */
                    f->phase = MAP_VALUE;
                    continue;
                case MAP_VALUE:
                    return jp_emit_value(p, ev);
                default: /* MAP_COMMA_OR_CLOSE */
                    jp_skip_ws(p);
                    if (p->i < p->len && p->buf[p->i] == ',') {
                        p->i++;
                        f->phase = MAP_KEY;
                        continue;
                    }
                    return jp_emit_close(p, ev);
                }
            }
            switch (f->phase) {
            case SEQ_VALUE_OR_CLOSE:
                jp_skip_ws(p);
                if (p->i < p->len && p->buf[p->i] == ']') {
                    return jp_emit_close(p, ev);
                }
                return jp_emit_value(p, ev);
            case SEQ_VALUE:
                return jp_emit_value(p, ev);
            default: /* SEQ_COMMA_OR_CLOSE */
                jp_skip_ws(p);
                if (p->i < p->len && p->buf[p->i] == ',') {
                    p->i++;
                    f->phase = SEQ_VALUE;
                    continue;
                }
                return jp_emit_close(p, ev);
            }
        }
        case JP_DOC_END:
            jp_skip_ws(p);
            memset(ev, 0, sizeof(*ev));
            ev->type = YEPTRIS_EV_DOCUMENT_END;
            ev->line = p->line;
            ev->col = (uint32_t)(p->i - p->line_start + 1);
            ev->end_line = p->line;
            ev->end_col = ev->col;
            p->step = JP_STREAM_END;
            return 1;
        case JP_STREAM_END:
            memset(ev, 0, sizeof(*ev));
            ev->type = YEPTRIS_EV_STREAM_END;
            ev->line = p->line;
            ev->col = (uint32_t)(p->i - p->line_start + 1);
            ev->end_line = p->line;
            ev->end_col = ev->col;
            p->step = JP_DONE;
            return 1;
        default:
            return 0; /* JP_DONE */
        }
    }
}

YEPTRIS_API const YeptrisEvent* yeptris_json_pull_next(YeptrisJsonPullParser pull) {
    if (pull == NULL) {
        return NULL;
    }
    pull->scratch_len = 0;
    if (pull->status != YEPTRIS_OK) {
        return NULL;
    }
    if (!jp_step(pull, &pull->current)) {
        return NULL;
    }
    return &pull->current;
}

YEPTRIS_API size_t yeptris_json_pull_next_batch(YeptrisJsonPullParser pull, YeptrisEvent* out,
                                                size_t max) {
    if (pull == NULL || out == NULL) {
        return 0;
    }
    pull->scratch_len = 0;
    if (pull->status != YEPTRIS_OK) {
        return 0;
    }
    size_t n = 0;
    while (n < max && jp_step(pull, &out[n])) {
        n++;
    }
    return n;
}

YEPTRIS_API YeptrisStatus yeptris_json_pull_status(const YeptrisJsonPullParser pull, uint32_t* line,
                                                   uint32_t* col) {
    if (pull == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    if (line != NULL) {
        *line = pull->err_line;
    }
    if (col != NULL) {
        *col = pull->err_col;
    }
    return pull->status;
}

YEPTRIS_API void yeptris_json_pull_free(YeptrisJsonPullParser pull) {
    if (pull == NULL) {
        return;
    }
    free(pull->scratch);
    free(pull);
}
