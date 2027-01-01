/* carve.h — the document carve: one reservation behind every document
 * face that sizes its storage by the input length (the JSON tape).
 *
 * THE POLICY LIVES HERE, in memory/, and nowhere else: a face that
 * reserves a region it may never touch carves that region on FIRST
 * TOUCH instead (the lazy auxiliary). The reservation then tracks what
 * the document actually pays for, and the primary carve stays inside
 * the allocator's kept-block class — macOS libmalloc's large cache
 * holds a 24 MiB block across frees, while a 45 MiB one misses its
 * byte budget under churn and re-faults every page the parse touches;
 * glibc unmaps an mmap'd block above its dynamic threshold at free and
 * re-faults it 4 KiB at a time (PERF-LEDGER, the carve's first-touch).
 *
 * The header is the whole trick: the payload follows it, so a consumer
 * hands out interior pointers and still releases everything through the
 * one base it keeps, and the release path knows the block's size
 * without the consumer's bookkeeping (a rejected walk releases its
 * storage before any length field is set). No second struct field in
 * the consumer, so the public layouts bindings mirror do not move.
 *
 * The carve rides the system allocator (the tape has never taken an
 * injected allocator — see allocator.h; the tape's `_block` is the
 * library's, hosts free it via yeptris_tape_free only, docs/ABI.md).
 *
 * Memory: every carve is owned by its holder; yep_carve_release frees
 * the auxiliary chain and then the primary in one call.
 */
#ifndef YEP_CARVE_H
#define YEP_CARVE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct yep_carve yep_carve;

/* Reserves payload bytes (16-byte aligned) and returns the carve.
 * NULL on allocation failure. */
yep_carve* yep_carve_reserve(size_t payload);

/* The header's byte size (a multiple of YEP_CARVE_ALIGN, so the payload
 * keeps the base's alignment): a caller that owns one contiguous slab
 * (the small-JSON document route, #2016) reserves this much before the
 * payload and wraps the storage with yep_carve_init_inline. */
size_t yep_carve_header_size(void);

/* Wraps CALLER-OWNED storage as a carve: `base` must be aligned for
 * every type the payload carries (16-byte aligned on every 64-bit
 * target malloc is) and hold at least yep_carve_header_size() + payload
 * bytes. The payload follows the header exactly as a reserved carve's
 * does. yep_carve_release frees the auxiliary chain but NEVER the base
 * — the slab's owner frees it once (the document, in one call). */
yep_carve* yep_carve_init_inline(void* base, size_t payload);

/* Nonzero when the carve lives in caller-owned storage (release leaves
 * the base alone). */
int yep_carve_is_inline(const yep_carve* c);

/* The payload base (NULL only for a NULL carve). */
void* yep_carve_ptr(yep_carve* c);

/* The payload size the carve was reserved with. */
size_t yep_carve_size(const yep_carve* c);

/* Reserves c's auxiliary region on first call (16-byte aligned), or
 * returns the existing one. NULL when the allocation fails (c is
 * unchanged; the caller retries on the next touch). */
void* yep_carve_aux(yep_carve* c, size_t payload);

/* Nonzero when c already carries an auxiliary region. */
int yep_carve_has_aux(const yep_carve* c);

/* Releases the auxiliary region (if any), then the primary. NULL is a
 * no-op. */
void yep_carve_release(yep_carve* c);

#ifdef __cplusplus
}
#endif

#endif /* YEP_CARVE_H */
