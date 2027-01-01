/* capabilities.h — the library build's capability manifest (#2032).
 *
 * One static table (capabilities.c) feeds both entries: the JSON manifest
 * and the name lookup — a capability can never be reported present by one
 * and absent by the other. */
#ifndef YEPTRIS_CAPABILITIES_H
#define YEPTRIS_CAPABILITIES_H

#include <yeptris/api.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Immutable JSON manifest of the library build:
 * {"library":"yeptris","version":"<yeptris_version()>","capabilities":{"<name>":true|false,...}}
 * Static storage; valid for the process lifetime; never freed;
 * NUL-terminated. */
YEPTRIS_API const char* yeptris_capabilities_json(void);

/* 1 when the named capability is present and enabled in this build, 0
 * otherwise (NULL/unknown -> 0). Memory: static storage; allocates nothing. */
YEPTRIS_API int yeptris_has_capability(const char* name);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_CAPABILITIES_H */
