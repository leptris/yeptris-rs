#!/usr/bin/env bash
# Print the engine pin, Rust toolchain and lib-path env var from
# leptris-runtime.toml as GITHUB_OUTPUT key=value lines. The SSOT is
# the only source (docs/runtime-native-release.md §1): the supplemental
# riscv64gc type-check lane in ci.yml reads the same pins the shared
# workflows derive through the plan job — never a literal in the YAML.
set -euo pipefail

python3 - <<'PY'
import tomllib

with open("leptris-runtime.toml", "rb") as fh:
    ssot = tomllib.load(fh)
rust = ssot["rust"]
print(f"engine_repo={ssot['engine_repo']}")
print(f"engine_tag=v{ssot['engine_version']}")
print(f"rust_toolchain={rust['toolchain']}")
print(f"lib_path_env={rust.get('lib_path_env', 'YEPTRIS_LIB_PATH')}")
PY
