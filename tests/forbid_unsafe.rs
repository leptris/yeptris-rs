//! The safety fence gate (yeptris-rs#229): `unsafe` lives only in the
//! `src/ffi.rs` boundary module (and its private `wasm_alloc` child
//! under `src/ffi/` — the Rust side of the same boundary).
//!
//! Rust's `forbid` lint level cannot be lifted inside the crate (a
//! child module's `allow` is E0453 — "allow(unsafe_code) incompatible
//! with previous forbid"), so the crate root carries `#![deny(unsafe_code)]`
//! and this scan adds the non-overridable half: no `unsafe` token, no
//! `allow(unsafe_code)`, anywhere outside `src/ffi.rs` / `src/ffi/`.

use std::fs;
use std::path::{Path, PathBuf};

fn rs_files(dir: &Path, out: &mut Vec<PathBuf>) {
    let mut entries: Vec<_> = fs::read_dir(dir)
        .expect("read_dir")
        .map(|e| e.expect("dir entry").path())
        .collect();
    entries.sort();
    for p in entries {
        if p.is_dir() {
            rs_files(&p, out);
        } else if p.extension().is_some_and(|e| e == "rs") {
            out.push(p);
        }
    }
}

fn is_ident_byte(b: u8) -> bool {
    b == b'_' || b.is_ascii_alphanumeric()
}

/// Whether the code view carries the `unsafe` KEYWORD (not the
/// `unsafe_code` lint name, and not an identifier fragment).
fn has_unsafe_token(code: &str) -> bool {
    let bytes = code.as_bytes();
    let mut from = 0;
    while let Some(pos) = code[from..].find("unsafe") {
        let s = from + pos;
        let e = s + "unsafe".len();
        let before_ok = s == 0 || !is_ident_byte(bytes[s - 1]);
        let after_ok = e == bytes.len() || !is_ident_byte(bytes[e]);
        if before_ok && after_ok {
            return true;
        }
        from = e;
    }
    false
}

/// The code-only view of a source file: `//` line comments and
/// `/* ... */` block comments dropped (the crate's non-ffi sources
/// carry no `//` inside string literals).
fn code_lines(text: &str) -> Vec<(usize, String)> {
    let mut out = Vec::new();
    let mut in_block = false;
    for (i, line) in text.lines().enumerate() {
        let mut view = String::new();
        let rest = if in_block {
            match line.find("*/") {
                Some(p) => {
                    in_block = false;
                    &line[p + 2..]
                }
                None => continue,
            }
        } else {
            line
        };
        if let Some(p) = rest.find("/*") {
            view.push_str(&rest[..p]);
            if !rest[p + 2..].contains("*/") {
                in_block = true;
            }
        } else {
            view.push_str(rest);
        }
        let code = match view.find("//") {
            Some(p) => &view[..p],
            None => &view[..],
        };
        out.push((i + 1, code.to_owned()));
    }
    out
}

#[test]
fn unsafe_lives_only_in_the_ffi_boundary_module() {
    let root = Path::new(env!("CARGO_MANIFEST_DIR"));
    let src = root.join("src");
    let mut files = Vec::new();
    rs_files(&src, &mut files);
    assert!(
        files.iter().any(|p| p.ends_with("src/ffi.rs")),
        "the one boundary module src/ffi.rs must exist"
    );
    assert!(
        files.iter().any(|p| p.ends_with("src/ffi/wasm_alloc.rs")),
        "the wasm allocator half of the boundary must live under src/ffi/"
    );
    let mut offenders = Vec::new();
    for path in &files {
        let rel = path
            .strip_prefix(root)
            .expect("under the crate root")
            .to_string_lossy()
            .replace('\\', "/");
        if rel == "src/ffi.rs" || rel.starts_with("src/ffi/") {
            continue;
        }
        let text = fs::read_to_string(path).expect("utf-8 source");
        for (line, code) in code_lines(&text) {
            if has_unsafe_token(&code) {
                offenders.push(format!("{rel}:{line}: unsafe token"));
            }
            if code.contains("allow(unsafe_code)") {
                offenders.push(format!("{rel}:{line}: allow(unsafe_code)"));
            }
        }
    }
    assert!(
        offenders.is_empty(),
        "unsafe must stay inside src/ffi.rs / src/ffi/: {offenders:#?}"
    );
}

#[test]
fn the_fence_is_declared_where_it_says() {
    let root = Path::new(env!("CARGO_MANIFEST_DIR"));
    let lib = fs::read_to_string(root.join("src/lib.rs")).expect("lib.rs");
    assert!(
        lib.contains("#![deny(unsafe_code)]"),
        "the crate root must deny unsafe_code"
    );
    // the boundary module is the ONE place the lint is relaxed, and it
    // does carry the unsafe it guards
    let ffi = fs::read_to_string(root.join("src/ffi.rs")).expect("ffi.rs");
    assert!(ffi.contains("#![allow(unsafe_code)]"));
    assert!(ffi.contains("unsafe {"));
    // the wasm half is a child of the boundary, not a sibling module
    let wasm = fs::read_to_string(root.join("src/ffi/wasm_alloc.rs")).expect("wasm_alloc.rs");
    assert!(wasm.contains("unsafe"));
    assert!(
        !lib.contains("mod wasm_runtime") && !lib.contains("mod wasm_alloc"),
        "the wasm allocator must stay under the ffi boundary"
    );
}
