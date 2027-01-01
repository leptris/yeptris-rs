# libyeptris — core library sources.
#
# Subsystems land with their TODO.impl items (common/ 02, memory/ 03,
# simd/ 04, encoding/ 05, scan/ 06, parse/ 07+). The SIMD per-ISA TUs get
# their own -m flags here when item 04 lands.

set(YEPTRIS_SOURCES
    yeptris/version.c
    yeptris/capabilities.c
    yeptris/common/cpu.c
    yeptris/common/chartype.c
    yeptris/common/string_view.c
    yeptris/common/error.c
    yeptris/common/nametab.c
    yeptris/common/regexp.c
    yeptris/common/simd_text.c
    yeptris/common/simd_text_scalar.c
    yeptris/memory/allocator.c
    yeptris/memory/pool.c
    yeptris/memory/arena.c
    yeptris/memory/carve.c
    yeptris/encoding/bom.c
    yeptris/encoding/transcode.c
    yeptris/encoding/utf8_validate.c
    yeptris/scan/json.c
    yeptris/scan/scan.c
    yeptris/scan/comment.c
    yeptris/parse/scalars.c
    yeptris/parse/keydup.c
    yeptris/parse/strict_json.c
    yeptris/parse/engine.c
    yeptris/dom/dom.c
    yeptris/dom/ytape.c
    yeptris/dom/hpool.c
    yeptris/dom/mapindex.c
    yeptris/dom/mutate.c
    yeptris/dom/comments.c
    yeptris/parse.c
    yeptris/jsonl.c
    yeptris/json5/parse.c
    yeptris/batch.c
    yeptris/parse/stream_iter.c
    yeptris/parse/stream_frame.c
    yeptris/parse/ydoc_reader.c
    yeptris/build.c
    yeptris/events/capture.c
    yeptris/events/push.c
    yeptris/events/pull.c
    yeptris/events/recorder.c
    yeptris/events/iterparse.c
    yeptris/events/json_pull.c
    yeptris/events/yaml_compat.c
    yeptris/resolve/tags.c
    yeptris/resolve/core12.c
    yeptris/resolve/compat11.c
    yeptris/resolve/json12.c
    yeptris/resolve/full12.c
    yeptris/parse/numbers.c
    yeptris/events/values.c
    yeptris/schema.c
    yeptris/validate/validate.c
    yeptris/validate/compile.c
    yeptris/validate/resources.c
    yeptris/validate/kwindex.c
    yeptris/validate/jsonschema.c
    yeptris/validate/registry.c
    yeptris/validate/output.c
    yeptris/validate/format.c
    yeptris/validate/stream.c
    yeptris/validate/jsstream.c
    yeptris/tape.c
    yeptris/plan.c

    yeptris/marshal.c
    yeptris/marshal/to_json.c
    yeptris/visit/json_visit.c
    yeptris/visit/yaml_visit.c
    yeptris/visit/dom_visit.c
    yeptris/emit/style.c
    yeptris/emit/writer.c
    yeptris/emit/tape_json.c
    yeptris/emit/ytape_emit.c
    yeptris/emit/emit.c
    yeptris/emit/float/print.c
    yeptris/emit/float/dragon.c
    yeptris/emit/float/fpconv.c
    yeptris/query/ptr.c
    yeptris/query/patch.c
    yeptris/query/jmes_compile.c
    yeptris/query/jmes_value.c
    yeptris/query/jmes_eval.c
    yeptris/query/jmes_result.c
    yeptris/query/jsonpath_compile.c
    yeptris/query/jsonpath_eval.c
    yeptris/query/jsonpath_regex.c
    yeptris/query/jsonpath_result.c
)

if(YEPTRIS_WITH_CBOR)
    list(APPEND YEPTRIS_SOURCES yeptris/cbor/decode.c yeptris/cbor/encode.c
        yeptris/cbor/from_marshal.c yeptris/cbor/diag.c yeptris/cbor/diag_parse.c
        yeptris/cddl/parse.c yeptris/cddl/validate.c)
endif()

if(YEPTRIS_WITH_MSGPACK)
    list(APPEND YEPTRIS_SOURCES yeptris/msgpack/decode.c yeptris/msgpack/encode.c
        yeptris/msgpack/timestamp.c)
endif()

if(YEPTRIS_WITH_TOML)
    list(APPEND YEPTRIS_SOURCES yeptris/toml/parse.c yeptris/toml/emit.c)
endif()

# batch.c carries the GLIBC .symver compat pins (the 2.34
# libpthread-into-libc fold — see the TU header). Under LTO the pins are
# top-level asm that lto1 emits into whichever partition it likes; when
# that partition is not the one holding the pthread call sites the pins
# are silently lost and the library binds GLIBC_2.34 again. Keep the TU
# out of LTO so the pins apply at assembly time (the TU is orchestration
# only — no hot loop lives here). GNU + Clang only: MSVC has no such
# flags, and the pins themselves are glibc-guarded in the TU.
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(yeptris/batch.c PROPERTIES
        COMPILE_OPTIONS "-fno-lto")
endif()

# AOT SIMD TUs (TODO.impl/04): per-ISA compile flags; the TUs and the
# dispatch share architecture guards, so links resolve on every platform.
# CMAKE_OSX_ARCHITECTURES participates: an -arch x86_64 cross-build on
# an arm Mac compiles the dispatch for x86 — the source pick must
# follow the TARGET arch, not the host (the all-platform wheels ride
# this; host-processor-only selection linked NEON objects into an
# x86_64 image).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|i[3-6]86)$" OR
    CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
    list(APPEND YEPTRIS_SOURCES yeptris/common/simd_text_avx2.c
        yeptris/common/simd_text_avx512.c)
    if(MSVC)
        # MSVC exposes the AVX-512 intrinsics unconditionally (no /arch
        # switch is needed; /arch:AVX512 only exists in VS 2022 17.7+ and
        # gates auto-vectorization). The TU is ISA-pinned by its
        # intrinsic use, and runtime dispatch gates on CPUID + XCR0.
        set_source_files_properties(yeptris/common/simd_text_avx2.c
            PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    else()
        set_source_files_properties(yeptris/common/simd_text_avx2.c
            PROPERTIES COMPILE_OPTIONS "-mavx2;-mpopcnt")
        set_source_files_properties(yeptris/common/simd_text_avx512.c
            PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512bw;-mavx512vl;-mpopcnt")
    endif()
elseif((CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$" OR
    CMAKE_OSX_ARCHITECTURES MATCHES "arm64") AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "x86_64")
    list(APPEND YEPTRIS_SOURCES yeptris/common/simd_text_neon.c)
endif()

# wasm SIMD128 TU (issue #2016): the emscripten build compiles it with
# -msimd128 (__wasm_simd128__) to expose the wasm kernel table; without
# the flag the TU is guard-empty and the dispatch stays scalar. The
# yeptris-ts bundle globs the sources and picks the file up either way.
if(EMSCRIPTEN)
    list(APPEND YEPTRIS_SOURCES yeptris/common/simd_text_wasm.c)
endif()

set(YEPTRIS_PUBLIC_HEADERS
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/api.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/capabilities.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/docstream.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/dom.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/error.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/events.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/json_events.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/emit.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/resolve.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/parse.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/values.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/schema.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/validate.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/tape.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/plan.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/marshal.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/visit.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/json.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/jsonl.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/types.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/query.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/jmespath.h
    ${CMAKE_CURRENT_SOURCE_DIR}/include/yeptris/jsonpath.h
)

set(YEPTRIS_INCLUDE_DIRS
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_BINARY_DIR}/generated>
)

# json-c drop-in (TODO.impl/21): REAL json-c symbol names in its own
# library — users link -lyeptris-jsonc instead of -ljson-c.
option(YEPTRIS_BUILD_YAJL_COMPAT
    "Build libyeptris-yajl: the yajl generator drop-in (TODO.impl/21)" ON)
if(YEPTRIS_BUILD_YAJL_COMPAT AND YEPTRIS_BUILD_STATIC)
    add_library(yeptris_yajl STATIC yeptris/jsonapi/yajl_compat.c)
    set_target_properties(yeptris_yajl PROPERTIES OUTPUT_NAME yeptris-yajl)
    target_link_libraries(yeptris_yajl PUBLIC yeptris_static)
    target_include_directories(yeptris_yajl PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_include_directories(yeptris_yajl PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/yeptris)
    yeptris_set_warnings(yeptris_yajl)
    add_library(yeptris::yajl ALIAS yeptris_yajl)
endif()

if(YEPTRIS_BUILD_JSONC_COMPAT AND YEPTRIS_BUILD_STATIC)
    add_library(yeptris_jsonc STATIC yeptris/jsonapi/jsonc_compat.c)
    set_target_properties(yeptris_jsonc PROPERTIES OUTPUT_NAME yeptris-jsonc)
    target_link_libraries(yeptris_jsonc PUBLIC yeptris_static)
    target_include_directories(yeptris_jsonc PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    # internal headers (emit/writer.h, float/api.h): PRIVATE — they
    # never leak into the compat library's public interface
    target_include_directories(yeptris_jsonc PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/yeptris)
    yeptris_set_warnings(yeptris_jsonc)
    add_library(yeptris::jsonc ALIAS yeptris_jsonc)
endif()

if(YEPTRIS_BUILD_STATIC)
    find_package(Threads REQUIRED)

add_library(yeptris_static STATIC ${YEPTRIS_SOURCES})
    add_library(yeptris::yeptris ALIAS yeptris_static)
    set_target_properties(yeptris_static PROPERTIES OUTPUT_NAME yeptris)
    target_include_directories(yeptris_static
        PUBLIC ${YEPTRIS_INCLUDE_DIRS}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/yeptris) # internal root-relative includes
    target_compile_definitions(yeptris_static PRIVATE YEPTRIS_BUILDING)
    if(YEPTRIS_WITH_CBOR)
        target_compile_definitions(yeptris_static PUBLIC YEPTRIS_WITH_CBOR)
    endif()
    if(YEPTRIS_WITH_MSGPACK)
        target_compile_definitions(yeptris_static PUBLIC YEPTRIS_WITH_MSGPACK)
    endif()
    if(YEPTRIS_WITH_TOML)
        target_compile_definitions(yeptris_static PUBLIC YEPTRIS_WITH_TOML)
    endif()
    target_link_libraries(yeptris_static PRIVATE Threads::Threads)
    # jmes_eval.c calls floor/ceil/fabs - the only libm calls in the
    # library. Link libm explicitly: at -O0 (ASan/UBSan builds) the
    # compiler leaves them as libm symbols, so a target linking only
    # libyeptris.a would fail to link (MSVC has them in the CRT).
    if(NOT MSVC)
        target_link_libraries(yeptris_static PUBLIC m)
    endif()
    yeptris_set_warnings(yeptris_static)
endif()

if(YEPTRIS_BUILD_SHARED)
    find_package(Threads REQUIRED) # batch.c's pthread_create (TODO.ffi-batch)
    add_library(yeptris_shared SHARED ${YEPTRIS_SOURCES})
    set_target_properties(yeptris_shared
        PROPERTIES OUTPUT_NAME yeptris
                    SOVERSION ${PROJECT_VERSION_MAJOR})
    target_include_directories(yeptris_shared
        PUBLIC ${YEPTRIS_INCLUDE_DIRS}
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/yeptris
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/yeptris/emit/float)
    target_compile_definitions(yeptris_shared PRIVATE YEPTRIS_BUILDING)
    if(YEPTRIS_WITH_CBOR)
        target_compile_definitions(yeptris_shared PUBLIC YEPTRIS_WITH_CBOR)
    endif()
    if(YEPTRIS_WITH_MSGPACK)
        target_compile_definitions(yeptris_shared PUBLIC YEPTRIS_WITH_MSGPACK)
    endif()
    if(YEPTRIS_WITH_TOML)
        target_compile_definitions(yeptris_shared PUBLIC YEPTRIS_WITH_TOML)
    endif()
    target_link_libraries(yeptris_shared PRIVATE Threads::Threads)
    if(NOT MSVC)
        target_link_libraries(yeptris_shared PRIVATE m)
    endif()
    yeptris_set_warnings(yeptris_shared)
endif()
