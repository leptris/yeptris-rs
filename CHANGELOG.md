# Changelog

All notable changes to this project will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.0.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [Unreleased]

### Added

- Psych yaml_emit_options parity — header, psych styles, folded blocks ([#269](https://github.com/leptris/yeptris-rs/pull/269)) by @[object]

### Other

- Package_version 0.6.132 in the runtime SSOT (release PR sync) by @[object]
- Release v0.6.132 by @[object]
- The engine at v0.6.130 (lockstep with C v0.6.130) by @[object]

### Added

- Psych yaml_emit_options parity — header, psych styles, folded blocks ([#269](https://github.com/leptris/yeptris-rs/pull/269)) by @[object]

### Other

- The engine at v0.6.130 (lockstep with C v0.6.130) by @[object]

### Fixed

- Gate the JMES value layout asserts to 64-bit so 32-bit targets compile by @[object]

### Added

- Expose the TOML parse face and the JMESPath query face (issue #237) by @[object]

### Other

- The generation walk's hot leaves — SWAR escapes, fused appends, inline key fold (issue #256) by @[object]

### Fixed

- Clear the clippy 1.98 lints the shared CI gate denies by @[object]

### Other

- The engine at v0.6.127 (lockstep with C v0.6.127) by @[object]
- Migrate to the shared leptris/.github Rust runtime workflows by @[object]

### Other

- The engine at v0.6.126 by @[object]

### Other

- The engine at v0.6.125 by @[object]

### Fixed

- The AVX-512 TU builds in its own archive with its ISA flags by @[object]

### Other

- The engine at v0.6.124 by @[object]

### Other

- The engine at v0.6.123 by @[object]

### Other

- The engine at v0.6.122 by @[object]

### Added

- The compiled JSON Schema validation face (issue #231) by @[object]
- Borrowed deserialization, events/recorder, and the FFI safety fence by @[object]

### Fixed

- The YeptrisEvent layout assert holds per pointer width (88 on 64-bit, 60 on wasm32) by @[object]
- The zero-row column reads as the empty slice, not an Arg error by @[object]

### Other

- The engine at v0.6.120 by @[object]

### Other

- The engine at v0.6.119 by @[object]

### Other

- The engine at v0.6.118 by @[object]

### Fixed

- Accept modern Emscripten SDK versions for browser builds by @[object]

### Other

- Sync wasm-smoke lockfile before locked wasm builds by @[object]

### Other

- The engine at v0.6.117 by @[object]
- Release v0.6.115 by @[object]

### Other

- Release v0.6.115 by @[object]
- The engine at v0.6.116 by @[object]

### Other

- The engine at v0.6.116 by @[object]

### Added

- EmitOptions::prefer_single_quotes ([#203](https://github.com/leptris/yeptris-rs/pull/203)) by @[object]

### Other

- The engine at v0.6.115 by @[object]

### Other

- The engine at v0.6.114 by @[object]

### Other

- The engine at v0.6.113 by @[object]
- Byte-minimal output by default, and the two hot halves of the Value walk ([#189](https://github.com/leptris/yeptris-rs/pull/189)) by @[object]

### Other

- The engine at v0.6.112 by @[object]

### Other

- The engine at v0.6.111 by @[object]

### Other

- The engine at v0.6.110 by @[object]

### Other

- The engine at v0.6.109 by @[object]

### Other

- The engine at v0.6.108 by @[object]

### Other

- The engine at v0.6.107 by @[object]

### Other

- The engine at v0.6.106 by @[object]

### Other

- The engine at v0.6.105 by @[object]

### Other

- The engine at v0.6.104 by @[object]

### Other

- The engine at v0.6.102 by @[object]

### Other

- The engine at v0.6.101 by @[object]

### Other

- The engine at v0.6.100 by @[object]

### Other

- The engine at v0.6.99 by @[object]

### Other

- The engine at v0.6.98 by @[object]

### Other

- The engine at v0.6.97 by @[object]

### Other

- The engine at v0.6.96 by @[object]

### Other

- The engine at v0.6.95 by @[object]
- The engine at v0.6.94 by @[object]
- Release v0.6.94 by @[object]

### Other

- Release v0.6.94 by @[object]
- The engine at v0.6.93 by @[object]

### Other

- The engine at v0.6.93 by @[object]

### Added

- The plan and raw json tape faces (closes #135) by @[object]

### Fixed

- Skip the -Wl,-rpath link-arg on MSVC (closes #136) by @[object]

### Other

- The leg agreement reads FILLED slots only by @[object]
- Release v0.6.92 by @[object]

### Other

- Release v0.6.92 by @[object]
- The engine at v0.6.92 by @[object]

### Other

- The engine at v0.6.92 by @[object]

### Other

- The engine at v0.6.91 by @[object]

### Other

- The engine at v0.6.90 by @[object]

### Other

- The engine at v0.6.89 by @[object]

### Other

- The engine at v0.6.88 by @[object]

### Other

- The engine at v0.6.87 by @[object]

### Other

- The engine at v0.6.86 by @[object]

### Other

- The engine at v0.6.85 by @[object]

### Other

- The engine at v0.6.84 by @[object]

### Other

- The engine at v0.6.83 by @[object]

### Other

- The engine at v0.6.82 by @[object]
- Rustfmt the slice-2 tree by @[object]
- The tape face through Rust - the #104 marshal cut, slice 2 by @[object]

### Other

- The engine at v0.6.81 by @[object]
- Bulk-drain the Value walk - the #104 marshal cut by @[object]

### Other

- The engine at v0.6.80 by @[object]

### Other

- The engine at v0.6.79 by @[object]
- Release v0.6.78 by @[object]

### Other

- Release v0.6.78 by @[object]
- The engine at v0.6.78 by @[object]

### Other

- The engine at v0.6.78 by @[object]

### Other

- The engine at v0.6.77 by @[object]

### Other

- The engine at v0.6.76 by @[object]

### Other

- The engine at v0.6.75 by @[object]

### Other

- The engine at v0.6.74 by @[object]

### Other

- Release v0.6.72 by @[object]

### Fixed

- Vendor the engine at v0.6.71 ([#80](https://github.com/leptris/yeptris-rs/pull/80)) by @[object]

### Other

- Release v0.6.72 ([#78](https://github.com/leptris/yeptris-rs/pull/78)) by @[object]
- Release v0.6.71 by @[object]

### Fixed

- Vendor the engine at v0.6.71 ([#80](https://github.com/leptris/yeptris-rs/pull/80)) by @[object]

### Other

- Release v0.6.71 by @[object]

### Other

- Release v0.6.71 by @[object]
- Release v0.6.70 by @[object]

### Other

- Release v0.6.70 by @[object]

### Other

- Release v0.6.70 by @[object]
- Release v0.6.69 by @[object]

### Other

- Release v0.6.69 by @[object]

### Other

- Release v0.6.69 by @[object]
- Release v0.6.68 by @[object]

### Other

- Release v0.6.68 by @[object]

### Other

- Release v0.6.68 by @[object]
- Release v0.6.67 by @[object]

### Other

- Release v0.6.67 by @[object]

### Other

- Release v0.6.67 by @[object]
- Release v0.6.66 by @[object]

### Other

- Release v0.6.66 by @[object]

### Fixed

- Keep the source text of explicit !!str scalars by @[object]

### Other

- Release v0.6.66 by @[object]
- Explicit !!str scalars keep their source text by @[object]

### Fixed

- Keep the source text of explicit !!str scalars by @[object]

### Other

- Explicit !!str scalars keep their source text by @[object]

### Other

- The engine at v0.6.65 by @[object]

### Added

- Support vendored YAML in Rust browser modules ([#55](https://github.com/leptris/yeptris-rs/pull/55)) by @[object]

### Fixed

- Build on Rust 1.86 and tidy emitter clippy findings by @[object]
- Keep float fidelity and expose explicit emitter options by @[object]

### Other

- The vendored engine snapshot rides v0.6.64 by @[object]
- Type-check the workspace for riscv64gc (Tier 2, std) by @[object]
- Test the vendored build on Rust 1.86 by @[object]
- Merge remote-tracking branch 'origin/main' into fix/ukiryu-yaml-fidelity-options by @[object]

### Other

- The vendored engine snapshot rides v0.6.63 by @[object]

### Other

- The vendored engine snapshot rides v0.6.62 by @[object]

### Other

- Release v0.6.60 by @[object]

### Added

- The tolerant each_document walk over the engine iterator ([#921](https://github.com/leptris/yeptris-rs/pull/921)) by @[object]
- The vendored cargo feature — cc-crate engine build (yeptris-rs#40) by @[object]

### Other

- Release v0.6.60 by @[object]
- The vendored engine snapshot rides v0.6.60 by @[object]
- Clippy-clean the #41 tree — unused Error import, unit_arg in the bench loop by @[object]
- The deserializer drives the engine's DOM directly (yeptris-rs#41) by @[object]
- Release v0.6.59 by @[object]

### Added

- The tolerant each_document walk over the engine iterator ([#921](https://github.com/leptris/yeptris-rs/pull/921)) by @[object]
- The vendored cargo feature — cc-crate engine build (yeptris-rs#40) by @[object]

### Other

- The vendored engine snapshot rides v0.6.60 by @[object]
- Clippy-clean the #41 tree — unused Error import, unit_arg in the bench loop by @[object]
- The deserializer drives the engine's DOM directly (yeptris-rs#41) by @[object]
- Release v0.6.59 by @[object]

### Fixed

- Document::serialize error class + plain_safe mirrors the engine truth table by @[object]

### Other

- Release v0.6.59 by @[object]
- Release v0.6.58 by @[object]

### Fixed

- Document::serialize error class + plain_safe mirrors the engine truth table by @[object]

### Other

- Release v0.6.58 by @[object]

### Other

- Release v0.6.58 by @[object]
- Stream faces: parse_stream + the pull-model event iterator (yeptris#886) by @[object]

### Other

- Stream faces: parse_stream + the pull-model event iterator (yeptris#886) by @[object]

### Other

- Serialize NULL maps to NotRepresentable; plain_safe quotes bare indicators and controls by @[object]

### Other

- Release 0.6.55 (lockstep with the engine wave) by @[object]

### Added

- The serde_yaml-shaped face — Value, from_str, to_string by @[object]

### Other

- Release v0.6.2 by @[object]

### Other

- Release v0.6.2 by @[object]
- The mission statement in the README by @[object]

### Other

- The mission statement in the README by @[object]

### Added

- Bind the compiled-plan columnar walk by @[object]

### Fixed

- The default token for the release PR by @[object]
- Build the engine outside the checkout by @[object]
- Null slots carry undefined values — assert the bitmap only by @[object]

### Other

- Ignore the engine checkout and target by @[object]
- The leptris-rs release-plz train by @[object]
- The crates.io Trusted Publishing train by @[object]
- 0.6.0 — the engine-0.6 lockstep line (engine v0.6.30) by @[object]
- Cargo fmt by @[object]
- The crates.io Trusted Publishing train by @[object]
- The Rust binding, after the leptris-rs pattern by @[object]
