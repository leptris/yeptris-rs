/* batch.c — the batch load API (TODO.ffi-batch).
 *
 * ONE module owns batch orchestration (the MECE law): N separate
 * inputs fan out over a fixed worker set — static stride assignment,
 * one document per worker at a time, zero shared mutable state (the
 * repo's concurrency contract: documents never share; join gives the
 * happens-before). Each item is exactly one yeptris_parse_ex call, so
 * per-item semantics (statuses, error channel, zero-copy views) are
 * the single-parse contract by construction — this file only decides
 * WHO runs the item and WHERE the outcome lands.
 *
 * Threading shims: pthread on POSIX; _beginthreadex on Windows (the
 * CRT-safe form — parse paths use the CRT, CreateThread threads would
 * risk its TLS). Thread-create failure degrades gracefully: the
 * calling thread absorbs the un-created workers' ranges, so the batch
 * completes single-threaded rather than failing.
 */

#include <stdlib.h>
#include <string.h>

#include "common/cpu.h"
#include "common/port.h"
#include "memory/allocator.h"
#include <yeptris/dom.h> /* yeptris_document_free (the free path's owner) */
#include <yeptris/parse.h>

/* GLIBC symbol-version pins — the 2.34 libpthread-into-libc fold.
 *
 * Compiling on a glibc >= 2.34 host binds every pthread reference to the
 * symbols' new default version (GLIBC_2.34), silently raising this
 * library's effective floor from the documented glibc 2.14 to 2.34 —
 * the vendored-gem release gate refuses such a .so (yeptris-ruby #404,
 * the leptris-ruby #2109 class; the ruby sibling pinned the same trio in
 * leptris-ruby #655). The floor is the owner's requirement, so the CODE
 * meets it: `.symver` redirects each reference to the symbol's original
 * compat version, which every glibc >= 2.14 provides (it is the
 * pre-2.34 default, and >= 2.34 keeps it as a compat alias for exactly
 * this). Old and new hosts link identically; behavior is untouched —
 * the compat alias resolves to the same code.
 *
 * Guarded to glibc/linux: macOS, MSVC and musl have no ELF symbol
 * versioning (musl/macos don't define __GLIBC__). The compat version is
 * per-arch (glibc only defines versions down to the port's baseline:
 * x86_64 ships from 2.2.5, the aarch64 port from 2.17), so unlisted
 * arches stay unpinned rather than guessing a version that may not
 * exist — pthread_* only appears in this TU, which owns the pins. */
#if defined(__GLIBC__) && defined(__linux__)
#if defined(__x86_64__)
#define YEP_PTHREAD_SYMVER_V "GLIBC_2.2.5"
#elif defined(__aarch64__)
#define YEP_PTHREAD_SYMVER_V "GLIBC_2.17"
#endif
#endif
#if defined(YEP_PTHREAD_SYMVER_V)
#define YEP_PTHREAD_SYMVER(sym) __asm__(".symver " #sym "," #sym "@" YEP_PTHREAD_SYMVER_V)
YEP_PTHREAD_SYMVER(pthread_attr_init);
YEP_PTHREAD_SYMVER(pthread_attr_setstacksize);
YEP_PTHREAD_SYMVER(pthread_attr_destroy);
YEP_PTHREAD_SYMVER(pthread_create);
YEP_PTHREAD_SYMVER(pthread_join);
#endif

#if defined(_WIN32)
#include <process.h>
typedef unsigned __stdcall yep_thread_fn(void*);
typedef void* yep_thread_handle;
#else
typedef void* (*yep_thread_fn)(void*);
typedef pthread_t yep_thread_handle;
#endif

/* One worker's assignment: its stride range over the shared tables.
 * Everything here is read-only after start — the worker writes only its
 * own results[i] slots (disjoint from every other worker's). */
typedef struct yep_batch_worker {
    const char* const* bufs;
    const size_t* lens;
    YeptrisBatchResult* results;
    const YeptrisParseOptions* opts;
    size_t n;
    size_t stride; /* worker count W: worker k takes items k, k+W, ... */
    size_t id;
} yep_batch_worker;

static void yep_batch_run_range(yep_batch_worker* w) {
    for (size_t i = w->id; i < w->n; i += w->stride) {
        YeptrisStatus st = YEPTRIS_OK;
        /* The single-parse contract, unchanged: NULL doc + per-item
         * code; the item's views borrow bufs[i] (still owned by the
         * caller); no abort-the-batch. */
        w->results[i].document = yeptris_parse_ex(w->bufs[i], w->lens[i], w->opts, &st);
        w->results[i].status = st;
    }
}

#if defined(_WIN32)
static unsigned __stdcall yep_batch_thread(void* arg) {
#else
static void* yep_batch_thread(void* arg) {
#endif
    yep_batch_run_range((yep_batch_worker*)arg);
#if defined(_WIN32)
    return 0;
#else
    return NULL;
#endif
}

/* Worker stacks ride the repo's documented ASan floor (the nightly's
 * `ulimit -s 32768` law): ASan-instrumented parse frames are ~8 KB per
 * nesting level and the 1000-level depth guard must FIRE, not overflow
 * first. pthread's default (512 KB on macOS) dies at ~60 levels under
 * ASan — the CI macOS lane's stack-overflow (found by
 * fuzz-batch-regression, r420-adjacent). Only sized, never allocated:
 * the pages back on touch. */
#define YEP_BATCH_STACK_BYTES (32u * 1024u * 1024u)

static int yep_thread_start(yep_thread_fn fn, void* arg, yep_thread_handle* out) {
#if defined(_WIN32)
    uintptr_t h = _beginthreadex(NULL, YEP_BATCH_STACK_BYTES, fn, arg, 0, NULL);
    if (h == 0) {
        return -1;
    }
    *out = (yep_thread_handle)h;
    return 0;
#else
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        return -1;
    }
    int rc = -1;
    if (pthread_attr_setstacksize(&attr, YEP_BATCH_STACK_BYTES) == 0) {
        rc = pthread_create(out, &attr, fn, arg);
    }
    pthread_attr_destroy(&attr);
    return rc;
#endif
}

static void yep_thread_join(yep_thread_handle h) {
#if defined(_WIN32)
    WaitForSingleObject(h, INFINITE);
    CloseHandle(h);
#else
    pthread_join(h, NULL);
#endif
}

YEPTRIS_API void yeptris_batch_free(YeptrisBatchResult* results, size_t n) {
    if (results == NULL) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        if (results[i].document != NULL) {
            yeptris_document_free(results[i].document);
            results[i].document = NULL; /* idempotent: a second call skips */
        }
        results[i].status = YEPTRIS_OK;
    }
}

YEPTRIS_API YeptrisStatus yeptris_parse_batch(const char* const* bufs, const size_t* lens, size_t n,
                                              const yeptris_batch_options* opts,
                                              YeptrisBatchResult* results) {
    if (n == 0) {
        return YEPTRIS_OK;
    }
    if (bufs == NULL || lens == NULL || results == NULL) {
        return YEPTRIS_ERROR_ARG;
    }
    /* The size-versioned law (#924): every field gates on its own
     * offsetof — a short-old-struct caller gets the defaults for the
     * fields it cannot carry. */
    const YeptrisParseOptions* popts = NULL;
    int want = 0;
    if (opts != NULL) {
        if (opts->size >=
                (uint32_t)(offsetof(yeptris_batch_options, parse) + sizeof(opts->parse)) &&
            opts->parse != NULL) {
            popts = opts->parse;
        }
        if (opts->size >=
            (uint32_t)(offsetof(yeptris_batch_options, threads) + sizeof(opts->threads))) {
            want = opts->threads;
        }
    }
    /* Core-count default (want <= 0); never more workers than items. */
    if (want <= 0) {
        want = yep_cpu_count();
    }
    if (want > (int)n) {
        want = (int)n;
    }
    if (want < 1) {
        want = 1;
    }

    /* The degenerate single-worker shape (n == 1, threads == 1, or any
     * degrade) is FULLY allocation-free: the parity gate (batch with
     * one item within +-2% of the plain parse) has no malloc to blame
     * and the common small-batch path stays lean. */
    yep_batch_worker w0;
    w0.bufs = bufs;
    w0.lens = lens;
    w0.results = results;
    w0.opts = popts;
    w0.n = n;
    w0.stride = 1;
    w0.id = 0;
    if (want == 1) {
        yep_batch_run_range(&w0);
        return YEPTRIS_OK;
    }

    /* The calling thread IS worker 0; want-1 more may be spawned. Each
     * worker's context lives in the caller's frame — alive through the
     * joins, no teardown ordering concerns. Scratch goes through the
     * system allocator (the memory law: no raw malloc outside memory/). */
    const yep_allocator* sys = yep_system_allocator();
    yep_batch_worker* ws =
        (yep_batch_worker*)yep_alloc(sys, sizeof(yep_batch_worker) * (size_t)want);
    if (ws == NULL) {
        /* degrade: the caller runs everything through the stack worker */
        yep_batch_run_range(&w0);
        return YEPTRIS_OK;
    }
    yep_thread_handle* th = NULL;
    if (want > 1) {
        th = (yep_thread_handle*)yep_alloc(sys, sizeof(yep_thread_handle) * (size_t)(want - 1));
        if (th == NULL) {
            /* degrade: no handles = nothing to spawn; the caller owns
             * the whole stride set through the stack worker */
            yep_free(sys, ws);
            yep_batch_run_range(&w0);
            return YEPTRIS_OK;
        }
    }
    for (int k = 0; k < want; k++) {
        ws[k].bufs = bufs;
        ws[k].lens = lens;
        ws[k].results = results;
        ws[k].opts = popts;
        ws[k].n = n;
        ws[k].stride = (size_t)want;
        ws[k].id = (size_t)k;
    }
    /* Spawn ids 1..want-1 in order; the first failure stops spawning.
     * Coverage is exact either way: the caller runs id 0 PLUS every id
     * that never started (spawned+1..want-1), so each item runs exactly
     * once and the batch completes even fully single-threaded. */
    size_t spawned = 0;
    for (int k = 1; k < want; k++) {
        if (yep_thread_start(yep_batch_thread, &ws[k], &th[k - 1]) != 0) {
            break;
        }
        spawned++;
    }
    for (size_t id = 0; id < (size_t)want; id++) {
        if (id >= 1 && id <= spawned) {
            continue; /* created and running: joined below */
        }
        yep_batch_run_range(&ws[id]);
    }
    for (size_t t = 0; t < spawned; t++) {
        yep_thread_join(th[t]);
    }
    yep_free(sys, th);
    yep_free(sys, ws);
    return YEPTRIS_OK;
}
