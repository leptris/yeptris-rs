/* error.h — public status codes.
 *
 * Public entry points write only these codes (the internal error channel —
 * thread-local + per-document messages with line/column — lands with
 * TODO.impl/02). Enum values are ABI: bindings hard-code them and the ABI
 * pinning test (test/unit/test_abi.cpp) fails if one shifts without a major
 * version bump.
 */
#include <stdint.h>

#ifndef YEPTRIS_ERROR_H
#define YEPTRIS_ERROR_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    YEPTRIS_OK = 0,                /* success */
    YEPTRIS_ERROR_PARSE = 1,       /* malformed YAML (details + line/col via the error channel) */
    YEPTRIS_ERROR_MEMORY = 2,      /* allocation failure; document remains freeable */
    YEPTRIS_ERROR_DEPTH = 3,       /* nesting exceeds max_depth (default 1000) */
    YEPTRIS_ERROR_ENCODING = 4,    /* invalid input encoding / ill-formed UTF-8 */
    YEPTRIS_ERROR_IO = 5,          /* caller-supplied I/O failure */
    YEPTRIS_ERROR_ARG = 6,         /* invalid argument (NULL handle, bad option) */
    YEPTRIS_ERROR_UNSUPPORTED = 7, /* requested feature not built in */
    YEPTRIS_ERROR_INTERNAL = 8,    /* invariant violation — a bug, please report */
    YEPTRIS_ERROR_SCHEMA = 9,      /* validation: the report carries diagnostics (#882);
                                    * descriptor materialization: REQUIRED missing (#238) */
    YEPTRIS_ERROR_NOT_FOUND = 10,  /* a JSON Pointer (RFC 6901) names no value in the
                                    * document/tape: a missing member, an array index at
                                    * or past the end, an index into a non-array, or a
                                    * step through a scalar (query.h, #1944) */
    YEPTRIS_ERROR_PATCH = 11,      /* a JSON Patch (RFC 6902) operation could not be
                                    * applied: an unknown op, a malformed op object, a
                                    * missing/absent target, a failed `test`. The op
                                    * index and path ride yeptris_last_error(); the
                                    * document is unchanged (query.h, #1946) */
    YEPTRIS_ERROR_JMESPATH_SYNTAX = 12,           /* malformed JMESPath expression: a lexical or
                                                   * syntax error at compile (jmespath.h, #1945) */
    YEPTRIS_ERROR_JMESPATH_UNKNOWN_FUNCTION = 13, /* a JMESPath function name is not in
                                                   * the built-in table (jmespath.h) */
    YEPTRIS_ERROR_JMESPATH_ARITY = 14,            /* wrong argument count for a JMESPath function
                                                   * (jmespath.h) */
    YEPTRIS_ERROR_JMESPATH_TYPE = 15,             /* a JMESPath function argument's type disagrees
                                                   * with its signature (jmespath.h) */
    YEPTRIS_ERROR_JMESPATH_VALUE = 16,            /* a semantically invalid JMESPath value: a slice
                                                   * step of zero (jmespath.h) */
    YEPTRIS_ERROR_JSONPATH_SYNTAX = 17,           /* malformed JSONPath query: a lexical or syntax
                                                   * error at compile (jsonpath.h, #1978) */
    YEPTRIS_ERROR_JSONPATH_UNKNOWN_FUNCTION = 18, /* a JSONPath function name is not in the
                                                   * built-in table (jsonpath.h) */
    YEPTRIS_ERROR_JSONPATH_ARITY = 19,            /* wrong argument count for a JSONPath function
                                                   * (jsonpath.h) */
    YEPTRIS_ERROR_JSONPATH_TYPE = 20,             /* a JSONPath function expression is not
                                                   * well-typed for its context (jsonpath.h) */
    YEPTRIS_ERROR_JSONPATH_VALUE = 21,            /* a JSONPath integer selector or slice bound
                                                   * is outside the I-JSON exact range
                                                   * (jsonpath.h) */
    YEPTRIS_ERROR_LIMIT = 22, /* a caller-configured resource limit was exceeded:
                               * max_bytes / max_line_bytes / max_documents /
                               * max_documents (json.h, jsonl.h, docstream.h, #2032) */
} YeptrisStatus;

/* Message of the most recent failure on the calling thread, with its
 * 1-based line/column (0 = unknown). Returns "" when the last operation
 * succeeded. Memory: thread-local static storage; valid until the next
 * library call on this thread. */
YEPTRIS_API const char* yeptris_last_error(uint32_t* line, uint32_t* col);

#ifdef __cplusplus
}
#endif

#endif /* YEPTRIS_ERROR_H */
