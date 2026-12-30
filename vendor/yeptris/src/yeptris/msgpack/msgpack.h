/* msgpack.h — the MessagePack codec's internal interface (#1949).
 * The public surface is <yeptris/msgpack.h>. */
#ifndef YEP_MSGPACK_H
#define YEP_MSGPACK_H

#include <stdint.h>

#include "../dom/dom.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One MessagePack item: bytes -> the shared DOM. consumed (may be
 * NULL): when given, returns the item's byte extent and TRAILING BYTES
 * ARE NOT an error (the sequence loop steps on them); NULL keeps the
 * one-item contract. */
int yep_msgpack_decode_dom(yep_dom* d, const unsigned char* p, size_t len, int strict,
                           size_t* consumed);

#ifdef __cplusplus
}
#endif

#endif /* YEP_MSGPACK_H */
