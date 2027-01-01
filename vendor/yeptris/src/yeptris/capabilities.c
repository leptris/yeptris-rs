/* capabilities.c — the capability manifest and name lookup (#2032).
 *
 * SSOT: ONE X-macro list below is expanded twice — into the static
 * {name, enabled} table yeptris_has_capability reads, and into the static
 * manifest literal yeptris_capabilities_json returns. Nothing is built at
 * runtime: both are compile-time constants (no init, no locking, no
 * allocation).
 */

#include <string.h>

#include <yeptris/capabilities.h>
#include <yeptris/version.h>

/* Build-conditional capabilities: the integer the table carries and the
 * JSON literal the manifest spells, from the same preprocessor branch. */
#ifdef YEPTRIS_WITH_CBOR
#define YEP_CAP_CBOR 1
#define YEP_CAP_CBOR_S "true"
#else
#define YEP_CAP_CBOR 0
#define YEP_CAP_CBOR_S "false"
#endif
#ifdef YEPTRIS_WITH_MSGPACK
#define YEP_CAP_MSGPACK 1
#define YEP_CAP_MSGPACK_S "true"
#else
#define YEP_CAP_MSGPACK 0
#define YEP_CAP_MSGPACK_S "false"
#endif
#ifdef YEPTRIS_WITH_TOML
#define YEP_CAP_TOML 1
#define YEP_CAP_TOML_S "true"
#else
#define YEP_CAP_TOML 0
#define YEP_CAP_TOML_S "false"
#endif

/* name, table int, manifest literal, separator ("" for the first row). */
#define YEP_CAPABILITY_LIST(X)                                                                     \
    X("json.strict", 1, "true", "")                                                                \
    X("json.strict.duplicate_keys", 1, "true", ",")                                                \
    X("json.strict.raw_tokens", 1, "true", ",")                                                    \
    X("json.strict.nonfinite_policy", 1, "true", ",")                                              \
    X("json.strict.bom_policy", 1, "true", ",")                                                    \
    X("json.strict.limits", 1, "true", ",")                                                        \
    X("json.pull.options", 1, "true", ",")                                                         \
    X("jsonl.reader", 1, "true", ",")                                                              \
    X("yaml.multidoc.reader", 1, "true", ",")                                                      \
    X("yaml.multidoc.writer", 1, "true", ",")                                                      \
    X("yaml.multidoc.markers", 1, "true", ",")                                                     \
    X("yaml.multidoc.tags_anchors_aliases_merge", 1, "true", ",")                                  \
    X("cbor.cddl", YEP_CAP_CBOR, YEP_CAP_CBOR_S, ",")                                              \
    X("cbor.canonical", YEP_CAP_CBOR, YEP_CAP_CBOR_S, ",")                                         \
    X("msgpack.canonical", YEP_CAP_MSGPACK, YEP_CAP_MSGPACK_S, ",")                                \
    X("toml.parse", YEP_CAP_TOML, YEP_CAP_TOML_S, ",")                                             \
    X("query.jmespath", 1, "true", ",")                                                            \
    X("query.jsonpath", 1, "true", ",")                                                            \
    X("schema.2020_12", 1, "true", ",")                                                            \
    X("schema.2020_12.streaming", 1, "true", ",")

static const struct yep_cap_row {
    const char* name;
    int enabled;
} k_caps[] = {
#define YEP_CAP_ROW(name, on, ons, sep) {name, on},
    YEP_CAPABILITY_LIST(YEP_CAP_ROW)
#undef YEP_CAP_ROW
};

static const char k_manifest[] =
    "{\"library\":\"yeptris\",\"version\":\"" YEPTRIS_VERSION_STRING "\",\"capabilities\":{"
#define YEP_CAP_MANIFEST(name, on, ons, sep) sep "\"" name "\":" ons
    YEP_CAPABILITY_LIST(YEP_CAP_MANIFEST)
#undef YEP_CAP_MANIFEST
        "}}";

YEPTRIS_API const char* yeptris_capabilities_json(void) {
    return k_manifest;
}

YEPTRIS_API int yeptris_has_capability(const char* name) {
    if (name == NULL) {
        return 0;
    }
    for (size_t i = 0; i < sizeof(k_caps) / sizeof(k_caps[0]); i++) {
        if (strcmp(k_caps[i].name, name) == 0) {
            return k_caps[i].enabled ? 1 : 0;
        }
    }
    return 0;
}
