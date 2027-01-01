//! The ONE unsafe boundary of the crate (yeptris-rs#229): hand-rolled
//! FFI declarations for libyeptris — no bindgen, the signatures mirror
//! src/include/yeptris/*.h in the yeptris engine. Field order is the
//! ABI; opaque handles are pointer-sized.
//!
//! The crate root carries `#![deny(unsafe_code)]`; THIS module (`src/ffi.rs`,
//! including its private `wasm_alloc` child under `src/ffi/` — the Rust
//! side of the same boundary, the C allocator ABI the engine calls under
//! wasm) is the only place `unsafe` is allowed. Every other module reaches
//! the engine through the `pub(crate)` wrappers below, which encapsulate
//! the whole audit:
//!
//! * **handles** — raw pointers are only ever HELD outside this module
//!   (a `YeptrisDocument` field, passed back in); dereferencing them
//!   happens here, behind the `Document`/`Node`/... owners' lifetimes.
//! * **spans** — a (ptr, len) the engine returns for a live handle is
//!   turned into `&'a [u8]` here; the CALLER picks `'a` from the handle
//!   it borrowed (`Node<'doc>`, `Tape<'input>`, ...), which is exactly
//!   the C contract ("valid until the handle is freed / the next call")
//!   expressed as a borrow. A NULL span reads as `None` (or empty where
//!   the contract says "NULL means empty").
//! * **buffers** — a buffer the engine allocates and the caller owns
//!   (`yeptris_free`) is copied into a `Vec` and released here, in one
//!   place, so no caller can forget the free or read past the length.
//! * **callbacks** — `yeptris_push_parse`'s C callback is a private
//!   trampoline that forwards to a Rust closure through its `ctx`;
//!   the event it hands out borrows the callback's window only.
//! * **validated text** — [`validated_utf8`] is the one
//!   `from_utf8_unchecked`: its input must be a span of a STRICT-route
//!   tape (see its contract); nothing else may skip validation.
//!
//! `tests/forbid_unsafe.rs` pins the fence: no `unsafe` token in any
//! other `src/**/*.rs` (Rust's `forbid` level cannot be lifted in a
//! child module — E0453 — so the root's `deny` plus the scan is the
//! enforceable single-crate form of `#![forbid(unsafe_code)]`).

#![allow(unsafe_code)]
#![allow(non_camel_case_types, dead_code)]

use std::ffi::{c_char, c_void, CStr};
use std::os::raw::c_int;

pub type YeptrisDocument = *mut c_void;
pub type YeptrisNode = *mut c_void;
pub type YeptrisPlan = *mut c_void;
pub type YeptrisPlanResult = *mut c_void;
pub type YeptrisPullParser = *mut c_void;
pub type YeptrisRecorder = *mut c_void;
/// The tolerant stream iterator (parse.h, engine #921); opaque.
pub type YeptrisStreamIter = *mut c_void;
/// The compiled JMESPath expression (jmespath.h `yeptris_jmespath`);
/// opaque, immutable after compile.
pub type YeptrisJmesPath = *mut c_void;
/// The JMESPath result (jmespath.h `yeptris_jmes_result`); opaque.
pub type YeptrisJmesResult = *mut c_void;
/// A value handle inside one JMESPath result; 0 is the result root.
pub type YeptrisJmesHandle = u32;
/// The no-handle sentinel (`YEPTRIS_JMES_NONE`).
pub const YEPTRIS_JMES_NONE: YeptrisJmesHandle = u32::MAX;

/* plan.h column kinds */
pub type YeptrisPlanKind = c_int;
pub const YEP_PLAN_INT: YeptrisPlanKind = 0;
pub const YEP_PLAN_FLOAT: YeptrisPlanKind = 1;
pub const YEP_PLAN_STR: YeptrisPlanKind = 2;
pub const YEP_PLAN_BOOL: YeptrisPlanKind = 3;

/* plan.h: the DOM leg's string column rows — (ptr,len) views into
 * the document; the result borrows the document. */
#[repr(C)]
#[derive(Clone, Copy)]
pub struct YeptrisPlanStr {
    pub p: *const c_char,
    pub len: usize,
}

/* yeptris_emit_options (emit.h): size-versioned — the engine reads
 * each field only when `size` covers it, so `size` is always the
 * full sizeof of THIS mirror (every field declared present). Field
 * order and widths mirror the header exactly (each field at its
 * offsetof; the engine's per-field gates never read past size);
 * tests/abi.rs pins the 52-byte layout of the v0.6.130 header. */
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct YeptrisEmitOptions {
    pub size: u32,
    pub canonical: c_int,
    pub best_width: c_int,
    pub explicit_doc_start: c_int,
    pub best_indent: c_int,
    pub block_fold: c_int,
    pub prefer_single_quotes: c_int,
    /* appended engine fields the binding does not expose individually:
     * declared present at their default values so the fields after them
     * land at the header's offsets */
    pub encoding: c_int,          /* YeptrisEmitEncoding: 0 = UTF-8 */
    pub preserve_comments: c_int, /* 0 = off */
    pub explicit_doc_end: c_int,  /* 0 = off */
    /* v0.6.130 additions (yeptris-rs#269) */
    pub yaml_version: c_int,     /* 0 = none; 11 / 12 = %YAML directive */
    pub psych_yaml: c_int,       /* nonzero: Psych YAMLTree styles */
    pub psych_line_width: c_int, /* implicit Psych line_width (< -1 unset) */
}

const _: () = assert!(std::mem::size_of::<YeptrisEmitOptions>() == 52);

/* YeptrisStatus (error.h) */
pub type YeptrisStatus = c_int;
pub const YEPTRIS_OK: YeptrisStatus = 0;
pub const YEPTRIS_ERROR_PARSE: YeptrisStatus = 1;
pub const YEPTRIS_ERROR_MEMORY: YeptrisStatus = 2;
pub const YEPTRIS_ERROR_DEPTH: YeptrisStatus = 3;
pub const YEPTRIS_ERROR_ENCODING: YeptrisStatus = 4;
pub const YEPTRIS_ERROR_IO: YeptrisStatus = 5;
pub const YEPTRIS_ERROR_ARG: YeptrisStatus = 6;
pub const YEPTRIS_ERROR_UNSUPPORTED: YeptrisStatus = 7;
pub const YEPTRIS_ERROR_INTERNAL: YeptrisStatus = 8;
pub const YEPTRIS_ERROR_SCHEMA: YeptrisStatus = 9;
pub const YEPTRIS_ERROR_JMESPATH_SYNTAX: YeptrisStatus = 12;
pub const YEPTRIS_ERROR_JMESPATH_UNKNOWN_FUNCTION: YeptrisStatus = 13;
pub const YEPTRIS_ERROR_JMESPATH_ARITY: YeptrisStatus = 14;
pub const YEPTRIS_ERROR_JMESPATH_TYPE: YeptrisStatus = 15;
pub const YEPTRIS_ERROR_JMESPATH_VALUE: YeptrisStatus = 16;

/* YeptrisNodeKind (dom.h) */
pub type YeptrisNodeKind = c_int;
pub const YEPTRIS_NODE_SCALAR: YeptrisNodeKind = 0;
pub const YEPTRIS_NODE_SEQUENCE: YeptrisNodeKind = 1;
pub const YEPTRIS_NODE_MAPPING: YeptrisNodeKind = 2;
pub const YEPTRIS_NODE_ALIAS: YeptrisNodeKind = 3;

/* YeptrisScalarStyle (dom.h) */
pub type YeptrisScalarStyle = c_int;
pub const YEPTRIS_STYLE_ANY: YeptrisScalarStyle = 0;
pub const YEPTRIS_STYLE_PLAIN: YeptrisScalarStyle = 1;
pub const YEPTRIS_STYLE_SINGLE_QUOTED: YeptrisScalarStyle = 2;
pub const YEPTRIS_STYLE_DOUBLE_QUOTED: YeptrisScalarStyle = 3;
pub const YEPTRIS_STYLE_LITERAL: YeptrisScalarStyle = 4;
pub const YEPTRIS_STYLE_FOLDED: YeptrisScalarStyle = 5;

/* dom.h: bulk build (12-byte entries, ABI-pinned) */
pub const YEPTRIS_BUILD_SCALAR: u8 = 1;
pub const YEPTRIS_BUILD_SEQ: u8 = 2;
pub const YEPTRIS_BUILD_MAP: u8 = 3;
pub const YEPTRIS_BUILD_END: u8 = 4;
pub const YEPTRIS_BUILD_TAG: u8 = 5;

/* tape.h record kinds (the kinds column; ABI-pinned order). */
pub const YEP_T_DOC: u8 = 0;
pub const YEP_T_NULL: u8 = 1;
pub const YEP_T_TRUE: u8 = 2;
pub const YEP_T_FALSE: u8 = 3;
pub const YEP_T_INT: u8 = 4;
pub const YEP_T_FLOAT: u8 = 5;
pub const YEP_T_STR: u8 = 6;
pub const YEP_T_SEQ_OPEN: u8 = 7;
pub const YEP_T_MAP_OPEN: u8 = 8;
pub const YEP_T_CLOSE: u8 = 9;
/* YEP_T_NUM (10) is the lenient route's deferred record — never on a
 * strict-route tape; undeclared here so a strict-tape consumer cannot
 * match it accidentally. */

#[repr(C)]
#[derive(Clone, Copy)]
pub struct YeptrisJsonTape {
    pub count: usize,
    pub kinds: *mut u8,
    pub offs: *mut u32,
    pub lens: *mut u32,
    pub recs: *mut u64, /* yeptris_tape_rec */
    pub cols_ready: c_int,
    pub rec_primary: c_int,
    pub int_min: i64,
    pub src: *const c_void,
    pub srclen: usize,
    pub block: *mut c_void,
    pub long_key_known: u8,
    pub long_key: u8,
}

impl YeptrisJsonTape {
    /// The all-zero handle `yeptris_parse_json_tape` expects (it
    /// memsets the struct itself; zeroed is the pre-call state).
    pub const ZEROED: YeptrisJsonTape = YeptrisJsonTape {
        count: 0,
        kinds: std::ptr::null_mut(),
        offs: std::ptr::null_mut(),
        lens: std::ptr::null_mut(),
        recs: std::ptr::null_mut(),
        cols_ready: 0,
        rec_primary: 0,
        int_min: 0,
        src: std::ptr::null(),
        srclen: 0,
        block: std::ptr::null_mut(),
        long_key_known: 0,
        long_key: 0,
    };
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct YeptrisBuildEntry {
    pub op: u8,
    pub style: u8,
    pub reserved: u16,
    pub off: u32,
    pub len: u32,
}

/* events.h — the pull model (StAX-style). */
/* YeptrisEventType (events.h), ABI-pinned order */
pub type YeptrisEventType = c_int;
pub const YEPTRIS_EV_STREAM_START: YeptrisEventType = 1;
pub const YEPTRIS_EV_STREAM_END: YeptrisEventType = 2;
pub const YEPTRIS_EV_DOCUMENT_START: YeptrisEventType = 3;
pub const YEPTRIS_EV_DOCUMENT_END: YeptrisEventType = 4;
pub const YEPTRIS_EV_SEQUENCE_START: YeptrisEventType = 5;
pub const YEPTRIS_EV_SEQUENCE_END: YeptrisEventType = 6;
pub const YEPTRIS_EV_MAPPING_START: YeptrisEventType = 7;
pub const YEPTRIS_EV_MAPPING_END: YeptrisEventType = 8;
pub const YEPTRIS_EV_SCALAR: YeptrisEventType = 9;
pub const YEPTRIS_EV_ALIAS: YeptrisEventType = 10;

/* YeptrisEvent (events.h): one event, string fields pointing into
 * the owning model's storage (valid until the next pull call). The C
 * `type` field is `kind` here — `type` is a Rust keyword; field names
 * carry no ABI weight under repr(C). */
#[repr(C)]
#[derive(Clone, Copy)]
pub struct YeptrisEvent {
    pub kind: YeptrisEventType,
    pub style: c_int,
    pub flow: c_int,
    pub explicit_marker: c_int,
    pub implicit: c_int,
    pub value: *const c_char,
    pub value_len: usize,
    pub anchor: *const c_char,
    pub anchor_len: usize,
    pub tag: *const c_char,
    pub tag_len: usize,
    pub line: u32,
    pub col: u32,
    pub end_line: u32,
    pub end_col: u32,
}

impl YeptrisEvent {
    /// The zeroed scratch state the bulk cursor fills from.
    pub const ZEROED: YeptrisEvent = YeptrisEvent {
        kind: 0,
        style: 0,
        flow: 0,
        explicit_marker: 0,
        implicit: 0,
        value: std::ptr::null(),
        value_len: 0,
        anchor: std::ptr::null(),
        anchor_len: 0,
        tag: std::ptr::null(),
        tag_len: 0,
        line: 0,
        col: 0,
        end_line: 0,
        end_col: 0,
    };
}

/* events.h — the recorder's fixed-size record (44B, ABI-pinned; the
 * bindings mirror the layout in the same lockstep window — the 0.6.9
 * law). The `*_off` / `*_len` pairs are BYTE offsets+lengths into the
 * arena (UTF-8 bytes, no trailing NUL): hosts slice BYTES. */
#[repr(C)]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct YeptrisEventRecord {
    pub type_: u8, /* YeptrisEventType */
    pub style: u8,
    pub flags: u8,  /* YEPTRIS_EF_* */
    pub tag_id: u8, /* resolved implicit tag (YeptrisTagId, resolve.h) */
    pub line: u32,
    pub col: u32,
    pub end_line: u32,
    pub end_col: u32,
    pub value_off: u32,
    pub value_len: u32,
    pub anchor_off: u32,
    pub anchor_len: u32,
    pub tag_off: u32,
    pub tag_len: u32,
}

const _: () = assert!(std::mem::size_of::<YeptrisEventRecord>() == 44);
/* The pull/push record the bulk cursor hands the engine a buffer of:
 * 5 ints + 4 (padding) + 3 (pointer, usize) pairs + 4 u32 marks.
 * The pairs carry the target's pointer width — 88 B on 64-bit hosts,
 * 60 B on wasm32 (the browser lane compiles this module for
 * wasm32-unknown-unknown; the C struct shrinks the same way). */
#[cfg(target_pointer_width = "64")]
const _: () = assert!(std::mem::size_of::<YeptrisEvent>() == 88);
#[cfg(target_pointer_width = "32")]
const _: () = assert!(std::mem::size_of::<YeptrisEvent>() == 60);

/* Flag bits in YeptrisEventRecord.flags (events.h) */
pub const YEPTRIS_EF_FLOW: u8 = 1 << 0;
pub const YEPTRIS_EF_EXPLICIT: u8 = 1 << 1;
pub const YEPTRIS_EF_IMPLICIT: u8 = 1 << 2;

/* YeptrisTagId (resolve.h) — the resolved implicit tag, ABI-pinned. */
pub type YeptrisTagId = u8;
pub const YEPTRIS_TAG_STR: YeptrisTagId = 0;
pub const YEPTRIS_TAG_INT: YeptrisTagId = 1;
pub const YEPTRIS_TAG_FLOAT: YeptrisTagId = 2;
pub const YEPTRIS_TAG_BOOL: YeptrisTagId = 3;
pub const YEPTRIS_TAG_NULL: YeptrisTagId = 4;
pub const YEPTRIS_TAG_TIMESTAMP: YeptrisTagId = 5;
pub const YEPTRIS_TAG_SEQ: YeptrisTagId = 6;
pub const YEPTRIS_TAG_MAP: YeptrisTagId = 7;
pub const YEPTRIS_TAG_BINARY: YeptrisTagId = 8;
pub const YEPTRIS_TAG_MERGE: YeptrisTagId = 9;
pub const YEPTRIS_TAG_VALUE: YeptrisTagId = 10;
pub const YEPTRIS_TAG_CUSTOM: YeptrisTagId = 11;

/* YeptrisJmesKind (jmespath.h): the value view's `kind` byte — the
 * JSON six, appending only (pinned by the engine's test_abi). */
pub const YEPTRIS_JMES_NULL: u8 = 0;
pub const YEPTRIS_JMES_BOOL: u8 = 1;
pub const YEPTRIS_JMES_NUMBER: u8 = 2;
pub const YEPTRIS_JMES_STRING: u8 = 3;
pub const YEPTRIS_JMES_ARRAY: u8 = 4;
pub const YEPTRIS_JMES_OBJECT: u8 = 5;

/* yeptris_jmes_value (jmespath.h): one value's view, borrowed from the
 * result until yeptris_jmes_result_free. Layout pinned by the engine's
 * test_abi (i64 at 8, f64 at 16, str at 24) and mirrored here; field
 * names carry no ABI weight under repr(C). */
#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct YeptrisJmesValue {
    pub kind: u8,     /* YeptrisJmesKind */
    pub b: u8,        /* BOOL: 0 or 1 */
    pub is_int: u8,   /* NUMBER: 1 = i64 is exact, 0 = f64 only */
    pub reserved: u8, /* 0 — never read */
    pub i64_: i64,
    pub f64_: f64,
    pub str_: *const c_char,
    pub str_len: usize,
    pub count: usize,
}

impl YeptrisJmesValue {
    /// The zeroed scratch view a read fills in.
    pub const ZEROED: YeptrisJmesValue = YeptrisJmesValue {
        kind: 0,
        b: 0,
        is_int: 0,
        reserved: 0,
        i64_: 0,
        f64_: 0.0,
        str_: std::ptr::null(),
        str_len: 0,
        count: 0,
    };
}

// The offset relations hold on every target (repr(C) lays the fields
// out back to back). The absolute offsets the engine's test_abi pins
// (i64 at 8, f64 at 16, str at 24) are the 64-bit-ABI layout: on
// 32-bit x86 Linux i64 aligns to 4, so the fields sit at 4/12/20.
// Pin the absolute offsets where that ABI applies.
const _: () = assert!(
    std::mem::offset_of!(YeptrisJmesValue, f64_)
        == std::mem::offset_of!(YeptrisJmesValue, i64_) + std::mem::size_of::<i64>()
);
const _: () = assert!(
    std::mem::offset_of!(YeptrisJmesValue, str_)
        == std::mem::offset_of!(YeptrisJmesValue, f64_) + std::mem::size_of::<f64>()
);
#[cfg(target_pointer_width = "64")]
const _: () = assert!(std::mem::offset_of!(YeptrisJmesValue, i64_) == 8);
#[cfg(target_pointer_width = "64")]
const _: () = assert!(std::mem::offset_of!(YeptrisJmesValue, f64_) == 16);
#[cfg(target_pointer_width = "64")]
const _: () = assert!(std::mem::offset_of!(YeptrisJmesValue, str_) == 24);
#[cfg(target_pointer_width = "64")]
const _: () = assert!(std::mem::size_of::<YeptrisJmesValue>() == 48);

/* YeptrisSchema (resolve.h): appending only — bindings hard-code the
 * values (test_abi). */
pub type YeptrisSchema = c_int;
pub const YEPTRIS_SCHEMA_12_CORE: YeptrisSchema = 0;
pub const YEPTRIS_SCHEMA_11_COMPAT: YeptrisSchema = 1;
pub const YEPTRIS_SCHEMA_12_JSON: YeptrisSchema = 2;
pub const YEPTRIS_SCHEMA_12_FULL: YeptrisSchema = 3;

/* validate.h — the compiled JSON-schema face (yeptris-rs#231). The
 * compiled handle is C's `yeptris_schema` (opaque; named apart from
 * the resolve.h family enum `YeptrisSchema` above). */

/// The compiled JSON-schema handle (validate.h `yeptris_schema`).
pub type YeptrisCompiledSchema = *mut c_void;
/// The diagnostics report (validate.h `yeptris_validate_report`).
pub type YeptrisValidateReport = *mut c_void;

/* YeptrisDiagCode (validate.h), appending only — bindings hard-code
 * the values (the report's code rail). */
pub const YEPTRIS_DIAG_NONE: u32 = 0;
pub const YEPTRIS_DIAG_TAG_MISMATCH: u32 = 1;
pub const YEPTRIS_DIAG_KEY_NOT_STRING: u32 = 2;
pub const YEPTRIS_DIAG_NON_JSON_TYPE: u32 = 3;
pub const YEPTRIS_DIAG_DUPLICATE_KEY: u32 = 4;
pub const YEPTRIS_DIAG_TYPE: u32 = 5;
pub const YEPTRIS_DIAG_REQUIRED: u32 = 6;
pub const YEPTRIS_DIAG_ENUM: u32 = 7;
pub const YEPTRIS_DIAG_CONST: u32 = 8;
pub const YEPTRIS_DIAG_PATTERN: u32 = 9;
pub const YEPTRIS_DIAG_MINIMUM: u32 = 10;
pub const YEPTRIS_DIAG_MAXIMUM: u32 = 11;
pub const YEPTRIS_DIAG_EXCLUSIVE_MINIMUM: u32 = 12;
pub const YEPTRIS_DIAG_EXCLUSIVE_MAXIMUM: u32 = 13;
pub const YEPTRIS_DIAG_MIN_LENGTH: u32 = 14;
pub const YEPTRIS_DIAG_MAX_LENGTH: u32 = 15;
pub const YEPTRIS_DIAG_MIN_ITEMS: u32 = 16;
pub const YEPTRIS_DIAG_MAX_ITEMS: u32 = 17;
pub const YEPTRIS_DIAG_UNIQUE_ITEMS: u32 = 18;
pub const YEPTRIS_DIAG_ADDITIONAL_PROPERTY: u32 = 19;
pub const YEPTRIS_DIAG_ANY_OF: u32 = 20;
pub const YEPTRIS_DIAG_ONE_OF: u32 = 21;
pub const YEPTRIS_DIAG_NOT: u32 = 22;
pub const YEPTRIS_DIAG_REF: u32 = 23;
pub const YEPTRIS_DIAG_FALSE_SCHEMA: u32 = 24;
pub const YEPTRIS_DIAG_DEPTH: u32 = 25;
pub const YEPTRIS_DIAG_LIMIT: u32 = 26;
pub const YEPTRIS_DIAG_MULTIPLE_OF: u32 = 27;
pub const YEPTRIS_DIAG_MIN_PROPERTIES: u32 = 28;
pub const YEPTRIS_DIAG_MAX_PROPERTIES: u32 = 29;
pub const YEPTRIS_DIAG_CONTAINS: u32 = 30;
pub const YEPTRIS_DIAG_MIN_CONTAINS: u32 = 31;
pub const YEPTRIS_DIAG_MAX_CONTAINS: u32 = 32;
pub const YEPTRIS_DIAG_DEPENDENT_REQUIRED: u32 = 33;
pub const YEPTRIS_DIAG_UNEVALUATED_PROPERTY: u32 = 34;
pub const YEPTRIS_DIAG_UNEVALUATED_ITEM: u32 = 35;

/* The diagnostic text slots (validate.h): bounded, always
 * NUL-terminated (over-long text truncates). */
pub const YEPTRIS_DIAG_PATH_MAX: usize = 256;
pub const YEPTRIS_DIAG_DETAIL_MAX: usize = 128;

/* yeptris_diagnostic (validate.h): ABI-pinned (the header's CT_ASSERT
 * is 16 + 256 + 128 = 400 bytes). */
#[repr(C)]
#[derive(Clone, Copy)]
pub struct YeptrisDiagnostic {
    pub code: u32,
    pub line: u32,
    pub col: u32,
    pub offset: u32,
    pub path: [c_char; YEPTRIS_DIAG_PATH_MAX],
    pub detail: [c_char; YEPTRIS_DIAG_DETAIL_MAX],
}

const _: () = assert!(
    std::mem::size_of::<YeptrisDiagnostic>()
        == 16 + YEPTRIS_DIAG_PATH_MAX + YEPTRIS_DIAG_DETAIL_MAX
);

/// The compiled-schema handle with the engine's thread law asserted:
/// the handle is immutable after compile (the pattern programs are
/// built at compile time; `yeptris_schema_validate` is a pure reader
/// with a per-call caller-owned report), so read-only sharing across
/// threads is safe (validate.h). The newtype keeps the `unsafe impl`
/// inside this audited boundary module — the crate root's
/// `deny(unsafe_code)` leaves no other place for it.
#[derive(Clone, Copy)]
pub(crate) struct SchemaHandle(pub YeptrisCompiledSchema);
// SAFETY: validate.h's thread law (see the type docs).
unsafe impl Send for SchemaHandle {}
unsafe impl Sync for SchemaHandle {}

/// The compiled JMESPath expression handle with the engine's thread
/// law asserted: a compiled expression is immutable after compile and
/// safe to share read-only across threads (jmespath.h). The newtype
/// keeps the `unsafe impl` inside this audited boundary module — the
/// crate root's `deny(unsafe_code)` leaves no other place for it.
#[derive(Clone, Copy)]
pub(crate) struct JmesExpr(pub YeptrisJmesPath);
// SAFETY: jmespath.h's thread law (see the type docs).
unsafe impl Send for JmesExpr {}
unsafe impl Sync for JmesExpr {}

/// A status with the 1-based position the failure carried (0/0 when
/// the failure has none) — the events faces' status accessor shape.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) struct StatusAt {
    pub status: YeptrisStatus,
    pub line: u32,
    pub col: u32,
}

/// One pull/push event DECODED from the C `YeptrisEvent`: the value
/// fields copied, the string fields as spans into the owning model's
/// storage for the C validity window (pull: until the next pull call;
/// push: during the callback). The window is the caller's borrow.
#[derive(Clone, Copy, Debug)]
pub(crate) struct EventView<'a> {
    pub kind: YeptrisEventType,
    pub style: YeptrisScalarStyle,
    pub flow: bool,
    pub explicit_marker: bool,
    pub implicit: bool,
    pub value: Option<&'a [u8]>,
    pub anchor: Option<&'a [u8]>,
    pub tag: Option<&'a [u8]>,
    pub line: u32,
    pub col: u32,
    pub end_line: u32,
    pub end_col: u32,
}

extern "C" {
    /* version.h */
    pub fn yeptris_version() -> *const c_char;

    /* parse.h */
    pub fn yeptris_parse(
        buf: *const c_char,
        len: usize,
        status: *mut YeptrisStatus,
    ) -> YeptrisDocument;

    /* error.h */
    pub fn yeptris_last_error(line: *mut u32, col: *mut u32) -> *const c_char;

    /* events.h — the pull model */
    pub fn yeptris_pull_new(buf: *const c_char, len: usize) -> YeptrisPullParser;
    pub fn yeptris_pull_next(pull: YeptrisPullParser) -> *const YeptrisEvent;
    pub fn yeptris_pull_next_batch(
        pull: YeptrisPullParser,
        out: *mut YeptrisEvent,
        max: usize,
    ) -> usize;
    pub fn yeptris_pull_status(
        pull: YeptrisPullParser,
        line: *mut u32,
        col: *mut u32,
    ) -> YeptrisStatus;
    pub fn yeptris_pull_free(pull: YeptrisPullParser);

    /* events.h — the push model (the callback returns nonzero to abort) */
    pub fn yeptris_push_parse(
        buf: *const c_char,
        len: usize,
        on_event: yeptris_event_fn,
        ctx: *mut c_void,
    ) -> YeptrisStatus;

    /* events.h — the recorder */
    pub fn yeptris_recorder_new() -> YeptrisRecorder;
    pub fn yeptris_recorder_new_ex(schema: YeptrisSchema) -> YeptrisRecorder;
    pub fn yeptris_recorder_feed(
        rec: YeptrisRecorder,
        chunk: *const c_char,
        len: usize,
        final_: c_int,
    ) -> YeptrisStatus;
    pub fn yeptris_recorder_records(
        rec: YeptrisRecorder,
        count: *mut usize,
    ) -> *const YeptrisEventRecord;
    pub fn yeptris_recorder_arena(rec: YeptrisRecorder, len: *mut usize) -> *const c_char;
    pub fn yeptris_recorder_status(
        rec: YeptrisRecorder,
        line: *mut u32,
        col: *mut u32,
    ) -> YeptrisStatus;
    pub fn yeptris_recorder_free(rec: YeptrisRecorder);

    /* dom.h */
    pub fn yeptris_document_free(doc: YeptrisDocument);
    pub fn yeptris_document_new() -> YeptrisDocument;
    pub fn yeptris_document_build(
        doc: YeptrisDocument,
        entries: *const YeptrisBuildEntry,
        count: usize,
        blob: *const c_char,
        blob_len: usize,
    ) -> YeptrisStatus;
    pub fn yeptris_document_count(doc: YeptrisDocument) -> usize;
    pub fn yeptris_document_root(doc: YeptrisDocument, index: usize) -> YeptrisNode;
    pub fn yeptris_node_kind(node: YeptrisNode) -> YeptrisNodeKind;
    pub fn yeptris_node_id(node: YeptrisNode) -> u32;
    pub fn yeptris_node_value(node: YeptrisNode, len: *mut usize) -> *const c_char;
    pub fn yeptris_node_style(node: YeptrisNode) -> YeptrisScalarStyle;
    pub fn yeptris_node_tag(node: YeptrisNode, len: *mut usize) -> *const c_char;
    pub fn yeptris_node_anchor(node: YeptrisNode, len: *mut usize) -> *const c_char;
    pub fn yeptris_node_alias_target(node: YeptrisNode) -> YeptrisNode;
    pub fn yeptris_node_seq_count(node: YeptrisNode) -> usize;
    pub fn yeptris_node_seq_at(node: YeptrisNode, index: usize) -> YeptrisNode;
    pub fn yeptris_node_map_count(node: YeptrisNode) -> usize;
    pub fn yeptris_node_map_get(
        node: YeptrisNode,
        key: *const c_char,
        key_len: usize,
    ) -> YeptrisNode;
    pub fn yeptris_node_map_at(
        node: YeptrisNode,
        index: usize,
        key: *mut YeptrisNode,
        value: *mut YeptrisNode,
    ) -> c_int;
    /* dom.h: the bulk children drain — sequence items in order;
     * mapping KEY,VALUE pairs interleaved. One sibling-chain walk;
     * handles come from the document's pool (document_free reclaims
     * them). out==NULL or cap==0 returns the count without filling. */
    pub fn yeptris_node_children(node: YeptrisNode, out: *mut YeptrisNode, cap: usize) -> usize;

    /* json.h */
    pub fn yeptris_parse_json(
        buf: *const c_char,
        len: usize,
        status: *mut YeptrisStatus,
    ) -> YeptrisDocument;
    pub fn yeptris_serialize_json(doc: YeptrisDocument, len: *mut usize) -> *mut c_char;
    /* The compact variant (json.h, engine 0.2.5+): `compact != 0` writes
     * JSON.generate's byte-minimal shape — no padding after `,` and `:`.
     * `compact == 0` is byte-identical to yeptris_serialize_json. */
    pub fn yeptris_serialize_json_ex(
        doc: YeptrisDocument,
        len: *mut usize,
        compact: c_int,
    ) -> *mut c_char;

    /* tape.h — the compact JSON tape (yeptris-rs#104). CALLER-OWNED
     * handle: parse zeroes it, yeptris_tape_free releases the block.
     * The strict route (`yeptris_parse_json_tape`) builds the three
     * columns directly — recs stays NULL and both private flags stay
     * zero, so the binding reads only count/kinds/offs/lens/int_min;
     * the private fields ride along so the mirror stays
     * struct-for-struct with the header (field order IS the ABI). */
    pub fn yeptris_parse_json_tape(
        source: *const c_char,
        len: usize,
        tape: *mut YeptrisJsonTape,
    ) -> YeptrisStatus;
    pub fn yeptris_tape_free(tape: *mut YeptrisJsonTape);
    /* Materializes the kinds/offs/lens columns from the interleaved
     * records (a no-op when the tape was built column-primary — the
     * strict route — or the columns are already materialized). FFI
     * consumers reading the column pointers directly must call this
     * once first; 0 on success, nonzero on allocation failure. */
    pub fn yeptris_tape_columns(tape: *mut YeptrisJsonTape) -> c_int;
    /* Converts the INT/FLOAT/NUM records in [from, to): the outputs
     * are parallel to the RECORD indices. Returns the records
     * converted, or SIZE_MAX when a span does not re-scan as a number
     * (impossible for a strict-route tape). Sets tape.int_min when an
     * INT span exceeds int64. */
    pub fn yeptris_tape_convert(
        tape: *mut YeptrisJsonTape,
        from: usize,
        to: usize,
        ivals: *mut i64,
        dvals: *mut f64,
    ) -> usize;

    /* cbor.h */
    pub fn yeptris_cbor_decode(
        buf: *const c_void,
        len: usize,
        opts: u32,
        status: *mut YeptrisStatus,
    ) -> YeptrisDocument;
    pub fn yeptris_cbor_encode(doc: YeptrisDocument, opts: u32, len: *mut usize) -> *mut c_void;

    /* emit.h */
    pub fn yeptris_serialize(doc: YeptrisDocument, len: *mut usize) -> *mut c_char;
    pub fn yeptris_serialize_ex(
        doc: YeptrisDocument,
        opts: *const YeptrisEmitOptions,
        len: *mut usize,
    ) -> *mut c_char;
    pub fn yeptris_serialize_into(doc: YeptrisDocument, buf: *mut c_char, cap: usize) -> usize;

    /* parse.h — the tolerant per-document stream iterator (#921). The
     * handle is opaque; opts NULL rides the parse defaults (the
     * parse_stream contract). Frames are YeptrisDocuments the caller
     * frees; failures carry the failed document's own line/col via
     * _status and consume an index. */
    pub fn yeptris_stream_iter_new(
        buf: *const c_char,
        len: usize,
        opts: *const c_void,
    ) -> YeptrisStreamIter;
    pub fn yeptris_stream_iter_next(
        it: YeptrisStreamIter,
        out: *mut YeptrisDocument,
        index: *mut usize,
    ) -> YeptrisStatus;
    pub fn yeptris_stream_iter_status(
        it: *const c_void,
        line: *mut u32,
        col: *mut u32,
    ) -> YeptrisStatus;
    pub fn yeptris_stream_iter_free(it: YeptrisStreamIter);

    /* plan.h — the compiled-plan columnar walk */
    pub fn yeptris_plan_compile(
        spec: *const c_char,
        len: usize,
        status: *mut YeptrisStatus,
    ) -> YeptrisPlan;
    pub fn yeptris_plan_free(plan: YeptrisPlan);
    pub fn yeptris_plan_column_count(plan: YeptrisPlan) -> usize;
    pub fn yeptris_document_plan_walk(
        doc: YeptrisDocument,
        plan: YeptrisPlan,
        status: *mut YeptrisStatus,
    ) -> YeptrisPlanResult;
    pub fn yeptris_plan_result_free(r: YeptrisPlanResult);
    pub fn yeptris_plan_result_rows(r: YeptrisPlanResult) -> usize;
    pub fn yeptris_plan_result_kind(r: YeptrisPlanResult, col: usize) -> c_int;
    pub fn yeptris_plan_result_ints(r: YeptrisPlanResult, col: usize) -> *const i64;
    pub fn yeptris_plan_result_floats(r: YeptrisPlanResult, col: usize) -> *const f64;
    pub fn yeptris_plan_result_strs(r: YeptrisPlanResult, col: usize) -> *const YeptrisPlanStr;
    pub fn yeptris_plan_result_nulls(r: YeptrisPlanResult, col: usize) -> *const u8;
    /* plan.h — the TAPE leg: the same result contract, but string
     * columns carry (off,len) spans into the tape's SOURCE (the
     * (ptr,len) `strs` accessor answers NULL here); the result must
     * be freed before the source it borrows. */
    pub fn yeptris_tape_plan_walk(
        tape: *const YeptrisJsonTape,
        plan: YeptrisPlan,
        status: *mut YeptrisStatus,
    ) -> YeptrisPlanResult;
    pub fn yeptris_plan_result_str_offs(r: YeptrisPlanResult, col: usize) -> *const u32;
    pub fn yeptris_plan_result_str_lens(r: YeptrisPlanResult, col: usize) -> *const u32;

    /* validate.h — the compiled JSON-schema face (yeptris-rs#231) */
    pub fn yeptris_schema_compile(bytes: *const c_char, n: usize) -> YeptrisCompiledSchema;
    pub fn yeptris_schema_validate(
        s: YeptrisCompiledSchema,
        buf: *const c_char,
        len: usize,
        out: *mut YeptrisValidateReport,
    ) -> YeptrisStatus;
    pub fn yeptris_schema_free(s: YeptrisCompiledSchema);
    /* `const yeptris_validate_report*` — the struct pointer itself
     * (the alias above is already the pointer), not a pointer to it. */
    pub fn yeptris_validate_report_count(report: *const c_void) -> usize;
    pub fn yeptris_validate_report_at(
        report: *const c_void,
        index: usize,
    ) -> *const YeptrisDiagnostic;
    pub fn yeptris_validate_report_free(report: YeptrisValidateReport);

    /* resolve.h — the resolved implicit tag (the typing SSOT) */
    pub fn yeptris_node_tag_id(node: YeptrisNode) -> YeptrisTagId;

    /* toml.h — the TOML 1.0.0 face (#1950 parse, #1997 emit) */
    pub fn yeptris_toml_parse(
        buf: *const c_void,
        len: usize,
        opts: u32,
        status: *mut YeptrisStatus,
    ) -> YeptrisDocument;
    pub fn yeptris_toml_emit(
        doc: YeptrisDocument,
        out: *mut *mut c_char,
        out_len: *mut usize,
    ) -> YeptrisStatus;

    /* jmespath.h — the JMESPath query face (#1945). `const
     * yeptris_jmes_result*` / `const yeptris_jmespath*` parameters are
     * the opaque handle pointer itself, typed as a const void pointer
     * here (the alias above is already the pointer). */
    pub fn yeptris_jmespath_compile(
        expr: *const c_char,
        len: usize,
        st: *mut YeptrisStatus,
    ) -> YeptrisJmesPath;
    pub fn yeptris_jmespath_free(expr: YeptrisJmesPath);
    pub fn yeptris_tape_jmespath_eval(
        tape: *const YeptrisJsonTape,
        expr: *const c_void,
        out: *mut YeptrisJmesResult,
    ) -> YeptrisStatus;
    pub fn yeptris_document_jmespath_eval(
        doc: YeptrisDocument,
        expr: *const c_void,
        out: *mut YeptrisJmesResult,
    ) -> YeptrisStatus;
    pub fn yeptris_jmes_result_free(r: YeptrisJmesResult);
    pub fn yeptris_jmes_result_root(r: *const c_void) -> YeptrisJmesHandle;
    pub fn yeptris_jmes_value(
        r: *const c_void,
        h: YeptrisJmesHandle,
        out: *mut YeptrisJmesValue,
    ) -> YeptrisStatus;
    pub fn yeptris_jmes_array_at(
        r: *const c_void,
        h: YeptrisJmesHandle,
        index: usize,
    ) -> YeptrisJmesHandle;
    pub fn yeptris_jmes_object_at(
        r: *const c_void,
        h: YeptrisJmesHandle,
        index: usize,
        key: *mut *const c_char,
        key_len: *mut usize,
        value: *mut YeptrisJmesHandle,
    ) -> c_int;
    pub fn yeptris_jmes_result_json(r: *const c_void, len: *mut usize) -> *mut c_char;

    /* memory */
    pub fn yeptris_free(p: *mut c_void);
}

/* ==== the safe surface ================================================== */

/// `yeptris_version()` as `&'static str` (the engine's static string;
/// NULL — never in practice — reads empty).
pub(crate) fn version() -> &'static str {
    // SAFETY: yeptris_version takes no arguments and returns a static
    // NUL-terminated string (version.h); CStr::from_ptr reads it.
    unsafe {
        let v = yeptris_version();
        if v.is_null() {
            ""
        } else {
            CStr::from_ptr(v).to_str().unwrap_or("")
        }
    }
}

/// Whether the linked engine's version is at least `major.minor.patch`
/// — the capability gate for faces an older engine predates (toml.h,
/// jmespath.h: engine 0.6.126+). The crate links whichever libyeptris
/// the build machine provides, so an older engine simply lacks the
/// entry point; the faces answer [`crate::ErrorKind::Unsupported`]
/// there instead of calling an unresolved symbol.
pub(crate) fn engine_at_least(major: u32, minor: u32, patch: u32) -> bool {
    version_at_least(version(), major, minor, patch)
}

/// The comparison half of [`engine_at_least`]: reads `"major.minor.patch"`
/// (a `-suffix`/`+build` on a component is ignored). A missing or
/// non-numeric component reads as 0 — the probe says "older".
fn version_at_least(v: &str, major: u32, minor: u32, patch: u32) -> bool {
    let mut parts = v.split('.');
    let num = |s: Option<&str>| -> u32 {
        s.map(|s| {
            s.bytes()
                .take_while(|b| b.is_ascii_digit())
                .fold(0u32, |acc, b| {
                    acc.saturating_mul(10)
                        .saturating_add(u32::from(b.wrapping_sub(b'0')))
                })
        })
        .unwrap_or(0)
    };
    let got = (num(parts.next()), num(parts.next()), num(parts.next()));
    got >= (major, minor, patch)
}

/// `yeptris_last_error`: the thread-global message snapshot (an owned
/// `String` — the channel is valid only immediately after a failure,
/// yeptris-rs#24) plus the 1-based position it carried.
pub(crate) fn last_error(line: &mut u32, col: &mut u32) -> Option<String> {
    // SAFETY: both out-pointers are live locals of the caller; the
    // returned string is read before anything else runs on the thread.
    unsafe {
        let msg = yeptris_last_error(line, col);
        if msg.is_null() {
            return None;
        }
        let text = CStr::from_ptr(msg).to_string_lossy().into_owned();
        if text.is_empty() {
            None
        } else {
            Some(text)
        }
    }
}

/// A (ptr, len) the engine returned for a live handle as a byte span
/// for `'a` — the caller names `'a` from the handle's borrow (the C
/// "valid until" contract). NULL reads as `None`.
pub(crate) fn span<'a>(p: *const c_char, len: usize) -> Option<&'a [u8]> {
    if p.is_null() {
        return None;
    }
    // SAFETY: non-NULL engine span of `len` bytes, alive for the
    // handle's validity window the caller's `'a` was derived from.
    Some(unsafe { std::slice::from_raw_parts(p as *const u8, len) })
}

/// [`span`] for a pointer the engine documents as always valid for
/// `n` elements (a column the engine carved for the result handle).
pub(crate) fn column<'a, T>(p: *const T, n: usize) -> Option<&'a [T]> {
    if p.is_null() {
        return None;
    }
    // a carved column with zero elements reads as the empty slice
    // (the found-but-empty rows container — the C contract's zero-row
    // result, tests/json_plan_tape.rs); only NULL is the Arg verdict
    if n == 0 {
        return Some(&[]);
    }
    // SAFETY: same contract as `span`, element-typed.
    Some(unsafe { std::slice::from_raw_parts(p, n) })
}

/// Copy an engine-allocated buffer (`yeptris_free`-owned) into an
/// owned `Vec` and release it; NULL is the engine's verdict, read as
/// `None` (the caller decides what the NULL means for its face).
pub(crate) fn take_buffer(raw: *mut c_char, len: usize) -> Option<Vec<u8>> {
    if raw.is_null() {
        return None;
    }
    // SAFETY: the engine returned `len` readable bytes at `raw` and
    // ownership to the caller; the copy happens before the free.
    let out = unsafe { std::slice::from_raw_parts(raw as *const u8, len) }.to_vec();
    // SAFETY: `raw` is the pointer the engine just handed out.
    unsafe { yeptris_free(raw.cast()) };
    Some(out)
}

/// The crate's one `from_utf8_unchecked`: `raw` MUST be a string span
/// of a STRICT-route tape (`yeptris_parse_json_tape` validates the
/// whole input's UTF-8 before any record exists — the strict face
/// rejects ill-formed UTF-8 with its byte offset), so the span is
/// valid UTF-8 by construction and the per-span validation pass is
/// redundant (17% of the tree build on the 2.3 MB corpus,
/// yeptris-rs#189). Callers re-check it under debug_assert.
pub(crate) fn validated_utf8(raw: &[u8]) -> &str {
    // SAFETY: the strict tape entry validated the source's UTF-8; see
    // the contract above — never call this on any other bytes.
    unsafe { std::str::from_utf8_unchecked(raw) }
}

/* ---- parse.h ---- */

/// `yeptris_parse`: a document forest over `input` (NULL + status).
pub(crate) fn parse(input: &[u8], status: &mut YeptrisStatus) -> YeptrisDocument {
    // SAFETY: `input` is live for the call; the engine copies what it
    // must and borrows the rest for the returned document's life (the
    // `Document<'input>` lifetime parameter enforces that borrow).
    unsafe { yeptris_parse(input.as_ptr() as *const c_char, input.len(), status) }
}

/// `yeptris_parse_json` (json.h): the DOM route over strict JSON.
pub(crate) fn parse_json(input: &[u8], status: &mut YeptrisStatus) -> YeptrisDocument {
    // SAFETY: as `parse`.
    unsafe { yeptris_parse_json(input.as_ptr() as *const c_char, input.len(), status) }
}

/// `yeptris_cbor_decode` (cbor.h): the DOM route over CBOR.
pub(crate) fn parse_cbor(input: &[u8], status: &mut YeptrisStatus) -> YeptrisDocument {
    // SAFETY: as `parse`.
    unsafe { yeptris_cbor_decode(input.as_ptr() as *const c_void, input.len(), 0, status) }
}

/// `yeptris_stream_iter_new`: the tolerant per-document iterator.
pub(crate) fn stream_iter_new(input: &[u8]) -> YeptrisStreamIter {
    // SAFETY: `input` is live for the call and for every `next` the
    // caller makes (the `EachDocument<'a>` input borrow enforces it).
    unsafe {
        yeptris_stream_iter_new(
            input.as_ptr() as *const c_char,
            input.len(),
            std::ptr::null(),
        )
    }
}

/// `yeptris_stream_iter_next`: the next frame's document (owned by
/// the caller, freed through `document_free`) and its stream index.
pub(crate) fn stream_iter_next(
    it: YeptrisStreamIter,
    doc: &mut YeptrisDocument,
    index: &mut usize,
) -> YeptrisStatus {
    // SAFETY: `it` is a live iterator the caller owns; the
    // out-pointers are live locals.
    unsafe { yeptris_stream_iter_next(it, doc, index) }
}

/// `yeptris_stream_iter_status`: the last verdict with its position.
pub(crate) fn stream_iter_status(it: YeptrisStreamIter) -> StatusAt {
    let mut line = 0u32;
    let mut col = 0u32;
    // SAFETY: live iterator; the out-pointers are locals.
    let status = unsafe { yeptris_stream_iter_status(it, &mut line, &mut col) };
    StatusAt { status, line, col }
}

/// `yeptris_stream_iter_free`.
pub(crate) fn stream_iter_free(it: YeptrisStreamIter) {
    // SAFETY: `it` came from `stream_iter_new` and is freed once, by
    // the owner's Drop.
    unsafe { yeptris_stream_iter_free(it) }
}

/* ---- dom.h ---- */

/// `yeptris_document_new` (the dump lane's empty document).
pub(crate) fn document_new() -> YeptrisDocument {
    // SAFETY: no arguments; the caller owns the (possibly NULL)
    // handle and frees it exactly once through `document_free`.
    unsafe { yeptris_document_new() }
}

/// `yeptris_document_free` — the one free for the whole arena.
pub(crate) fn document_free(doc: YeptrisDocument) {
    // SAFETY: `doc` is a live handle the owner is dropping; the
    // owner's `Node<'doc>` borrows prove nothing references it after.
    unsafe { yeptris_document_free(doc) }
}

/// `yeptris_document_build` (dom.h): the bulk build.
pub(crate) fn document_build(
    doc: YeptrisDocument,
    entries: &[YeptrisBuildEntry],
    blob: &[u8],
) -> YeptrisStatus {
    // SAFETY: live `doc`; the entry/blob slices are read for the call.
    unsafe {
        yeptris_document_build(
            doc,
            entries.as_ptr(),
            entries.len(),
            blob.as_ptr() as *const c_char,
            blob.len(),
        )
    }
}

/// `yeptris_document_count`.
pub(crate) fn document_count(doc: YeptrisDocument) -> usize {
    // SAFETY: live handle.
    unsafe { yeptris_document_count(doc) }
}

/// `yeptris_document_root` (NULL — a document without a root — reads
/// as `None`).
pub(crate) fn document_root(doc: YeptrisDocument, index: usize) -> Option<YeptrisNode> {
    // SAFETY: live handle; `index` below `document_count`.
    let raw = unsafe { yeptris_document_root(doc, index) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_node_kind`.
pub(crate) fn node_kind(node: YeptrisNode) -> YeptrisNodeKind {
    // SAFETY: live node handle.
    unsafe { yeptris_node_kind(node) }
}

/// `yeptris_node_id`.
pub(crate) fn node_id(node: YeptrisNode) -> u32 {
    // SAFETY: live node handle.
    unsafe { yeptris_node_id(node) }
}

/// `yeptris_node_value`: the scalar content / alias name span (NULL —
/// the engine's empty-scalar slot — reads as `None`).
pub(crate) fn node_value<'a>(node: YeptrisNode) -> Option<&'a [u8]> {
    let mut len = 0usize;
    // SAFETY: live node handle; the span outlives the node's borrow.
    let p = unsafe { yeptris_node_value(node, &mut len) };
    span(p, len)
}

/// `yeptris_node_style`.
pub(crate) fn node_style(node: YeptrisNode) -> YeptrisScalarStyle {
    // SAFETY: live node handle.
    unsafe { yeptris_node_style(node) }
}

/// `yeptris_node_tag`: the node's tag span when one was present.
pub(crate) fn node_tag<'a>(node: YeptrisNode) -> Option<&'a [u8]> {
    let mut len = 0usize;
    // SAFETY: live node handle.
    let p = unsafe { yeptris_node_tag(node, &mut len) };
    span(p, len)
}

/// `yeptris_node_anchor`: the node's anchor span when one was present.
pub(crate) fn node_anchor<'a>(node: YeptrisNode) -> Option<&'a [u8]> {
    let mut len = 0usize;
    // SAFETY: live node handle.
    let p = unsafe { yeptris_node_anchor(node, &mut len) };
    span(p, len)
}

/// `yeptris_node_alias_target`: the resolved target, `None` when the
/// alias did not resolve.
pub(crate) fn node_alias_target(node: YeptrisNode) -> Option<YeptrisNode> {
    // SAFETY: live node handle.
    let raw = unsafe { yeptris_node_alias_target(node) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_node_seq_count`.
pub(crate) fn node_seq_count(node: YeptrisNode) -> usize {
    // SAFETY: live node handle.
    unsafe { yeptris_node_seq_count(node) }
}

/// `yeptris_node_seq_at`.
pub(crate) fn node_seq_at(node: YeptrisNode, index: usize) -> Option<YeptrisNode> {
    // SAFETY: live node handle.
    let raw = unsafe { yeptris_node_seq_at(node, index) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_node_map_count`.
pub(crate) fn node_map_count(node: YeptrisNode) -> usize {
    // SAFETY: live node handle.
    unsafe { yeptris_node_map_count(node) }
}

/// `yeptris_node_map_get`: the value under a string key.
pub(crate) fn node_map_get(node: YeptrisNode, key: &str) -> Option<YeptrisNode> {
    // SAFETY: live node handle; the key slice is read for the call.
    let raw = unsafe { yeptris_node_map_get(node, key.as_ptr() as *const c_char, key.len()) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_node_map_at`: the (key, value) pair at `index`; `None`
/// when the engine refused the index.
pub(crate) fn node_map_at(node: YeptrisNode, index: usize) -> Option<(YeptrisNode, YeptrisNode)> {
    let mut key: YeptrisNode = std::ptr::null_mut();
    let mut value: YeptrisNode = std::ptr::null_mut();
    // SAFETY: live node handle; the out-pointers are locals.
    let ok = unsafe { yeptris_node_map_at(node, index, &mut key, &mut value) };
    if ok != 0 || key.is_null() || value.is_null() {
        return None;
    }
    Some((key, value))
}

/// `yeptris_node_children`: the bulk drain — a caller-owned `Vec` of
/// exactly `count` handles (sequence items / mapping KEY,VALUE pairs,
/// document order).
pub(crate) fn node_children(node: YeptrisNode, count: usize) -> Vec<YeptrisNode> {
    let mut raws: Vec<YeptrisNode> = Vec::with_capacity(count);
    // SAFETY: the buffer has `count` spare slots and the engine
    // writes at most `cap` handles; `filled` cannot exceed `count`
    // (both come from the same dnode) — the min only keeps set_len
    // honest. The slots are initialized by the engine itself.
    let filled = unsafe { yeptris_node_children(node, raws.as_mut_ptr(), count) };
    unsafe { raws.set_len(filled.min(count)) };
    raws
}

/* ---- emit.h / json.h / cbor.h serializers ---- */

/// `yeptris_serialize` copied and released; `None` is the NULL verdict.
pub(crate) fn serialize(doc: YeptrisDocument) -> Option<Vec<u8>> {
    let mut len = 0usize;
    // SAFETY: live document handle; `len` is the engine's.
    let raw = unsafe { yeptris_serialize(doc, &mut len) };
    take_buffer(raw, len)
}

/// `yeptris_serialize_ex` with the size-versioned options mirror.
pub(crate) fn serialize_ex(doc: YeptrisDocument, opts: &YeptrisEmitOptions) -> Option<Vec<u8>> {
    let mut len = 0usize;
    // SAFETY: live document handle; `opts` is read for the call.
    let raw = unsafe { yeptris_serialize_ex(doc, opts, &mut len) };
    take_buffer(raw, len)
}

/// `yeptris_serialize_json_ex` (`compact == false` is byte-identical
/// to `yeptris_serialize_json`).
pub(crate) fn serialize_json(doc: YeptrisDocument, compact: bool) -> Option<Vec<u8>> {
    let mut len = 0usize;
    // SAFETY: live document handle.
    let raw = unsafe { yeptris_serialize_json_ex(doc, &mut len, c_int::from(compact)) };
    take_buffer(raw, len)
}

/// `yeptris_cbor_encode` (opts 0 — the canonical form).
pub(crate) fn cbor_encode(doc: YeptrisDocument) -> Option<Vec<u8>> {
    let mut len = 0usize;
    // SAFETY: live document handle.
    let raw = unsafe { yeptris_cbor_encode(doc, 0, &mut len) };
    if raw.is_null() {
        return None;
    }
    // SAFETY: the engine returned `len` readable bytes and ownership.
    let out = unsafe { std::slice::from_raw_parts(raw as *const u8, len) }.to_vec();
    // SAFETY: the pointer the engine just handed out.
    unsafe { yeptris_free(raw) };
    Some(out)
}

/* ---- tape.h ---- */

/// `yeptris_parse_json_tape` into the caller-owned handle.
pub(crate) fn parse_json_tape(input: &[u8], tape: &mut YeptrisJsonTape) -> YeptrisStatus {
    // SAFETY: live `input`; `tape` is a live caller-owned handle.
    unsafe { yeptris_parse_json_tape(input.as_ptr() as *const c_char, input.len(), tape) }
}

/// `yeptris_tape_free`.
pub(crate) fn tape_free(tape: &mut YeptrisJsonTape) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_tape_free(tape) }
}

/// `yeptris_tape_columns` — materializes the columns (a no-op for the
/// strict route, which builds them column-primary; the C contract
/// makes the call mandatory before the pointers are read).
pub(crate) fn tape_columns(tape: &YeptrisJsonTape) -> c_int {
    // SAFETY: the engine may lazily fill the column pointers inside
    // the handle, hence the const→mut cast; a strict-route tape's
    // columns are already built, so the handle's observable state does
    // not change under the shared borrow (the same cast the face
    // carried before the boundary module, yeptris-rs#104).
    unsafe { yeptris_tape_columns(tape as *const YeptrisJsonTape as *mut YeptrisJsonTape) }
}

/// `yeptris_tape_convert` over `[from, to)` into the caller's parallel
/// output buffers.
pub(crate) fn tape_convert(
    tape: &mut YeptrisJsonTape,
    from: usize,
    to: usize,
    ivals: &mut [i64],
    dvals: &mut [f64],
) -> usize {
    // SAFETY: live handle; the slices are at least `to` long (the
    // caller sizes them to the record count).
    unsafe { yeptris_tape_convert(tape, from, to, ivals.as_mut_ptr(), dvals.as_mut_ptr()) }
}

/// The three parallel columns of a tape with `n` records as slices
/// borrowed for the tape's life (NULL / zero-count reads empty).
pub(crate) fn tape_cols(tape: &YeptrisJsonTape) -> (&[u8], &[u32], &[u32]) {
    let n = tape.count;
    (
        column(tape.kinds, n).unwrap_or(&[]),
        column(tape.offs, n).unwrap_or(&[]),
        column(tape.lens, n).unwrap_or(&[]),
    )
}

/* ---- plan.h ---- */

/// `yeptris_plan_compile` (NULL → `None`, the status says why).
pub(crate) fn plan_compile(spec: &str, status: &mut YeptrisStatus) -> Option<YeptrisPlan> {
    // SAFETY: the spec slice is read for the call.
    let raw = unsafe { yeptris_plan_compile(spec.as_ptr() as *const c_char, spec.len(), status) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_plan_free`.
pub(crate) fn plan_free(plan: YeptrisPlan) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_plan_free(plan) }
}

/// `yeptris_plan_column_count`.
pub(crate) fn plan_column_count(plan: YeptrisPlan) -> usize {
    // SAFETY: live plan handle.
    unsafe { yeptris_plan_column_count(plan) }
}

/// `yeptris_document_plan_walk` — the DOM leg.
pub(crate) fn document_plan_walk(
    doc: YeptrisDocument,
    plan: YeptrisPlan,
    status: &mut YeptrisStatus,
) -> Option<YeptrisPlanResult> {
    // SAFETY: live document and plan handles.
    let raw = unsafe { yeptris_document_plan_walk(doc, plan, status) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_tape_plan_walk` — the tape leg.
pub(crate) fn tape_plan_walk(
    tape: &YeptrisJsonTape,
    plan: YeptrisPlan,
    status: &mut YeptrisStatus,
) -> Option<YeptrisPlanResult> {
    // SAFETY: live tape and plan handles.
    let raw = unsafe { yeptris_tape_plan_walk(tape, plan, status) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_plan_result_free`.
pub(crate) fn plan_result_free(r: YeptrisPlanResult) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_plan_result_free(r) }
}

/// `yeptris_plan_result_rows`.
pub(crate) fn plan_result_rows(r: YeptrisPlanResult) -> usize {
    // SAFETY: live result handle.
    unsafe { yeptris_plan_result_rows(r) }
}

/// `yeptris_plan_result_kind`.
pub(crate) fn plan_result_kind(r: YeptrisPlanResult, col: usize) -> c_int {
    // SAFETY: live result handle.
    unsafe { yeptris_plan_result_kind(r, col) }
}

/// `yeptris_plan_result_ints`: the INT/BOOL column (`rows` long).
pub(crate) fn plan_result_ints<'a>(
    r: YeptrisPlanResult,
    col: usize,
    rows: usize,
) -> Option<&'a [i64]> {
    // SAFETY: live result handle.
    column(unsafe { yeptris_plan_result_ints(r, col) }, rows)
}

/// `yeptris_plan_result_floats`: the FLOAT column (`rows` long).
pub(crate) fn plan_result_floats<'a>(
    r: YeptrisPlanResult,
    col: usize,
    rows: usize,
) -> Option<&'a [f64]> {
    // SAFETY: live result handle.
    column(unsafe { yeptris_plan_result_floats(r, col) }, rows)
}

/// `yeptris_plan_result_strs`: the DOM leg's (ptr,len) string cells.
pub(crate) fn plan_result_strs<'a>(
    r: YeptrisPlanResult,
    col: usize,
    rows: usize,
) -> Option<&'a [YeptrisPlanStr]> {
    // SAFETY: live result handle.
    column(unsafe { yeptris_plan_result_strs(r, col) }, rows)
}

/// `yeptris_plan_result_str_offs` + `_lens` as one pair (`rows` long).
pub(crate) fn plan_result_str_spans<'a>(
    r: YeptrisPlanResult,
    col: usize,
    rows: usize,
) -> Option<(&'a [u32], &'a [u32])> {
    // SAFETY: live result handle.
    let offs = unsafe { yeptris_plan_result_str_offs(r, col) };
    let lens = unsafe { yeptris_plan_result_str_lens(r, col) };
    Some((column(offs, rows)?, column(lens, rows)?))
}

/// `yeptris_plan_result_nulls`: the null bitmap (`rows` long).
pub(crate) fn plan_result_nulls<'a>(
    r: YeptrisPlanResult,
    col: usize,
    rows: usize,
) -> Option<&'a [u8]> {
    // SAFETY: live result handle.
    column(unsafe { yeptris_plan_result_nulls(r, col) }, rows)
}

/// `yeptris_plan_result_nulls` where the contract promises a bitmap
/// only for a non-empty result (an empty result reads as the empty
/// slice — the tape leg's shape).
pub(crate) fn plan_result_nulls_or_empty<'a>(
    r: YeptrisPlanResult,
    col: usize,
    rows: usize,
) -> &'a [u8] {
    plan_result_nulls(r, col, rows).unwrap_or(&[])
}

/* ---- events.h: pull ---- */

/// `yeptris_pull_new`: the cursor over `input` (NULL → `None`, the
/// host allocation failed).
pub(crate) fn pull_new(input: &[u8]) -> Option<YeptrisPullParser> {
    // SAFETY: `input` is live for the puller's whole life (the
    // `Puller<'input>` parameter enforces that borrow).
    let raw = unsafe { yeptris_pull_new(input.as_ptr() as *const c_char, input.len()) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// Decode a C `YeptrisEvent` the engine just handed out (its strings
/// are valid for the window the caller's `'a` names).
pub(crate) fn event_view<'a>(ev: &YeptrisEvent) -> EventView<'a> {
    EventView {
        kind: ev.kind,
        style: ev.style,
        flow: ev.flow != 0,
        explicit_marker: ev.explicit_marker != 0,
        implicit: ev.implicit != 0,
        value: span(ev.value, ev.value_len),
        anchor: span(ev.anchor, ev.anchor_len),
        tag: span(ev.tag, ev.tag_len),
        line: ev.line,
        col: ev.col,
        end_line: ev.end_line,
        end_col: ev.end_col,
    }
}

/// `yeptris_pull_next` decoded (NULL — stream end or failure — reads
/// as `None`; `pull_status` tells which).
pub(crate) fn pull_next<'a>(pull: YeptrisPullParser) -> Option<EventView<'a>> {
    // SAFETY: live puller; the returned record is the puller's own
    // `current` slot, readable until the next pull call.
    let raw = unsafe { yeptris_pull_next(pull) };
    if raw.is_null() {
        return None;
    }
    // SAFETY: non-NULL record the engine keeps alive for the window.
    Some(unsafe { event_view(&*raw) })
}

/// `yeptris_pull_next_batch`: fills `out` (sized to the batch the
/// caller wants) with up to its capacity records and returns how many
/// were filled — `out[..n]` is the batch. One crossing per call.
pub(crate) fn pull_next_batch(pull: YeptrisPullParser, out: &mut Vec<YeptrisEvent>) -> usize {
    let max = out.capacity().min(out.len());
    if max == 0 {
        return 0;
    }
    // SAFETY: live puller; `out` holds `max` initialized records and
    // the engine writes at most `max`; the records' strings point into
    // the puller's arena for the window.
    let n = unsafe { yeptris_pull_next_batch(pull, out.as_mut_ptr(), max) };
    n.min(max)
}

/// `yeptris_pull_status`.
pub(crate) fn pull_status(pull: YeptrisPullParser) -> StatusAt {
    let mut line = 0u32;
    let mut col = 0u32;
    // SAFETY: live puller; the out-pointers are locals.
    let status = unsafe { yeptris_pull_status(pull, &mut line, &mut col) };
    StatusAt { status, line, col }
}

/// `yeptris_pull_free`.
pub(crate) fn pull_free(pull: YeptrisPullParser) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_pull_free(pull) }
}

/* ---- events.h: push ---- */

type yeptris_event_fn =
    Option<unsafe extern "C" fn(ctx: *mut c_void, ev: *const YeptrisEvent) -> c_int>;

/// The trampoline: `ctx` points at the `&mut dyn FnMut(EventView) ->
/// bool` the wrapper parked for the duration of the C call (a pointer
/// to the FAT pointer — never the closure itself, whose first bytes
/// would otherwise be re-read as a vtable); a `false` return becomes
/// the C "abort" (nonzero) verdict.
unsafe extern "C" fn push_trampoline(ctx: *mut c_void, ev: *const YeptrisEvent) -> c_int {
    // SAFETY: `push_parse` parked a live `&mut dyn FnMut` behind `ctx`
    // for the duration of the C call, and `ev` is the engine's record
    // for exactly this callback (its strings die when we return).
    let sink = unsafe { &mut *(ctx as *mut &mut dyn FnMut(EventView<'_>) -> bool) };
    c_int::from(!sink(unsafe { event_view(&*ev) }))
}

/// `yeptris_push_parse` over a Rust closure: every event visits
/// `on_event` once, in stream order, with the strings valid for the
/// call only (the C callback window — copy what must outlive it).
/// Returning `false` from the closure aborts the parse (`YEPTRIS_ERROR_PARSE`
/// with the abort position in the error channel, events.h's contract).
pub(crate) fn push_parse(
    input: &[u8],
    on_event: &mut dyn FnMut(EventView<'_>) -> bool,
) -> YeptrisStatus {
    // the parked reference lives on THIS frame and is only read by the
    // trampoline while the C call runs
    let mut sink: &mut dyn FnMut(EventView<'_>) -> bool = on_event;
    // SAFETY: `input` is live for the call; `sink` (and the `&mut dyn`
    // pointing at it) outlives the call; the trampoline is the only
    // reader of the parked reference.
    unsafe {
        yeptris_push_parse(
            input.as_ptr() as *const c_char,
            input.len(),
            Some(push_trampoline),
            &mut sink as *mut &mut dyn FnMut(EventView<'_>) -> bool as *mut c_void,
        )
    }
}

/* ---- events.h: recorder ---- */

/// `yeptris_recorder_new` (core-12 typing); NULL → `None`.
pub(crate) fn recorder_new() -> Option<YeptrisRecorder> {
    // SAFETY: no arguments; the caller owns the handle.
    let raw = unsafe { yeptris_recorder_new() };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_recorder_new_ex` — the implicit-typing schema for the
/// parse (`SCHEMA_11_COMPAT` reproduces Psych's typing).
pub(crate) fn recorder_new_ex(schema: YeptrisSchema) -> Option<YeptrisRecorder> {
    // SAFETY: as `recorder_new`.
    let raw = unsafe { yeptris_recorder_new_ex(schema) };
    if raw.is_null() {
        None
    } else {
        Some(raw)
    }
}

/// `yeptris_recorder_feed`: one chunk; `final_chunk` flushes the
/// trailing document. The records/arena hold the documents this chunk
/// closed and are valid until the next feed.
pub(crate) fn recorder_feed(
    rec: YeptrisRecorder,
    chunk: &[u8],
    final_chunk: bool,
) -> YeptrisStatus {
    // SAFETY: live recorder; `chunk` is read for the call (the engine
    // accumulates input until a complete document has arrived).
    unsafe {
        yeptris_recorder_feed(
            rec,
            chunk.as_ptr() as *const c_char,
            chunk.len(),
            c_int::from(final_chunk),
        )
    }
}

/// `yeptris_recorder_records`: the last feed's fixed-size records
/// (valid until the next feed — the caller's `'a` is the recorder
/// borrow that a `feed(&mut self)` would end).
pub(crate) fn recorder_records<'a>(rec: YeptrisRecorder) -> &'a [YeptrisEventRecord] {
    let mut count = 0usize;
    // SAFETY: live recorder; the record array is the store's own.
    let p = unsafe { yeptris_recorder_records(rec, &mut count) };
    column(p, count).unwrap_or(&[])
}

/// `yeptris_recorder_arena`: the last feed's string arena (the
/// records' `*_off`/`*_len` pairs index it as BYTES).
pub(crate) fn recorder_arena<'a>(rec: YeptrisRecorder) -> &'a [u8] {
    let mut len = 0usize;
    // SAFETY: live recorder; the arena is the store's own.
    let p = unsafe { yeptris_recorder_arena(rec, &mut len) };
    span(p, len).unwrap_or(&[])
}

/// `yeptris_recorder_status`: the last feed's verdict with position.
pub(crate) fn recorder_status(rec: YeptrisRecorder) -> StatusAt {
    let mut line = 0u32;
    let mut col = 0u32;
    // SAFETY: live recorder; the out-pointers are locals.
    let status = unsafe { yeptris_recorder_status(rec, &mut line, &mut col) };
    StatusAt { status, line, col }
}

/// `yeptris_recorder_free`.
pub(crate) fn recorder_free(rec: YeptrisRecorder) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_recorder_free(rec) }
}

/* ---- validate.h ---- */

/// Snapshot the engine's thread-global error message with its 1-based
/// position folded in (the `Error::from_status` rendering). The schema
/// compile's ONLY failure channel: `yeptris_schema_compile` returns
/// NULL with no status (validate.h).
pub(crate) fn last_error_message() -> String {
    let mut line: u32 = 0;
    let mut col: u32 = 0;
    match last_error(&mut line, &mut col) {
        Some(text) if line != 0 => format!("{} (line {}, column {})", text, line, col),
        Some(text) => text,
        None => "schema compile failed".to_string(),
    }
}

/// `yeptris_schema_compile`: parse the schema once and retain it
/// (bytes copied, DOM and compiled patterns owned); NULL on failure
/// (the reason is on the error channel — snapshot it immediately).
pub(crate) fn schema_compile(bytes: &[u8]) -> Option<SchemaHandle> {
    // SAFETY: `bytes` is live for the call; the engine copies what it
    // retains (the compile contract in validate.h).
    let raw = unsafe { yeptris_schema_compile(bytes.as_ptr() as *const c_char, bytes.len()) };
    if raw.is_null() {
        None
    } else {
        Some(SchemaHandle(raw))
    }
}

/// `yeptris_schema_free`: release the compiled handle and everything
/// it owns in one call (NULL is a no-op).
pub(crate) fn schema_free(s: SchemaHandle) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_schema_free(s.0) }
}

/// A diagnostic decoded from the report: the fixed C slots copied out
/// as owned `String`s while the report is still alive.
pub(crate) struct DiagnosticView {
    pub code: u32,
    pub line: u32,
    pub col: u32,
    pub offset: u32,
    pub path: String,
    pub detail: String,
}

/// `yeptris_schema_validate`: validate one instance stream against the
/// compiled schema; the whole report is drained into owned values and
/// freed here, exactly once, on every path. Returns the engine status
/// (OK valid, ERROR_SCHEMA invalid-report, anything else a failure
/// with an empty report).
pub(crate) fn schema_validate(
    schema: SchemaHandle,
    input: &[u8],
) -> (YeptrisStatus, Vec<DiagnosticView>) {
    let mut report: YeptrisValidateReport = std::ptr::null_mut();
    // SAFETY: `schema` is a live handle owned by the caller; `input` is
    // live for the call; the engine writes `report` on success (it
    // stays NULL on a parse-class failure).
    let status = unsafe {
        yeptris_schema_validate(
            schema.0,
            input.as_ptr() as *const c_char,
            input.len(),
            &mut report,
        )
    };
    let diags = drain_report(report);
    if !report.is_null() {
        // SAFETY: the report is the caller-owned one the engine just
        // returned; every diagnostic was copied out before the free.
        unsafe { yeptris_validate_report_free(report) };
    }
    (status, diags)
}

/// `yeptris_validate_report_count` + `_at`: the diagnostics as owned
/// values, copied out while the report is alive.
fn drain_report(report: YeptrisValidateReport) -> Vec<DiagnosticView> {
    if report.is_null() {
        return Vec::new();
    }
    // SAFETY: `report` is the live report the engine just returned.
    let count = unsafe { yeptris_validate_report_count(report) };
    let mut out = Vec::with_capacity(count);
    for i in 0..count {
        // SAFETY: index < count; the diagnostic is borrowed from the
        // report and valid until the free in the caller.
        let d = unsafe { yeptris_validate_report_at(report, i) };
        if d.is_null() {
            continue;
        }
        // SAFETY: non-NULL diagnostic borrowed from the live report.
        let d = unsafe { &*d };
        out.push(DiagnosticView {
            code: d.code,
            line: d.line,
            col: d.col,
            offset: d.offset,
            path: slot_string(&d.path),
            detail: slot_string(&d.detail),
        });
    }
    out
}

/// A bounded C text slot (always NUL-terminated within its capacity)
/// as an owned `String`.
fn slot_string(slot: &[c_char]) -> String {
    let len = slot.iter().position(|&c| c == 0).unwrap_or(slot.len());
    let bytes: Vec<u8> = slot[..len].iter().map(|&c| c as u8).collect();
    String::from_utf8_lossy(&bytes).into_owned()
}

/* ---- resolve.h ---- */

/// `yeptris_node_tag_id`: the resolved implicit tag (the typing SSOT).
pub(crate) fn node_tag_id(node: YeptrisNode) -> YeptrisTagId {
    // SAFETY: live node handle.
    unsafe { yeptris_node_tag_id(node) }
}

/* ---- toml.h ---- */

/// `yeptris_toml_parse` (opts is reserved and must be 0): a document
/// over `input` (NULL + status on failure).
pub(crate) fn toml_parse(input: &[u8], status: &mut YeptrisStatus) -> YeptrisDocument {
    // SAFETY: `input` is live for the call; the engine copies the
    // scalars it keeps into the document arena (the `Document<'input>`
    // borrow still carries the face's lifetime contract).
    unsafe { yeptris_toml_parse(input.as_ptr() as *const c_void, input.len(), 0, status) }
}

/// `yeptris_toml_emit`: the document's first root as TOML 1.0.0 text.
/// Returns the engine status and, on OK, the copied buffer (the
/// engine's malloc'd buffer is released here through `yeptris_free`).
pub(crate) fn toml_emit(doc: YeptrisDocument) -> (YeptrisStatus, Option<Vec<u8>>) {
    let mut out: *mut c_char = std::ptr::null_mut();
    let mut len = 0usize;
    // SAFETY: live document handle; the out-pointers are locals.
    let status = unsafe { yeptris_toml_emit(doc, &mut out, &mut len) };
    (status, take_buffer(out, len))
}

/* ---- jmespath.h ---- */

/// `yeptris_jmespath_compile` (NULL → `None`, `*st` carries why).
pub(crate) fn jmespath_compile(expr: &str, st: &mut YeptrisStatus) -> Option<JmesExpr> {
    // SAFETY: the expression slice is read for the call; the compiled
    // handle owns its own IR.
    let raw = unsafe { yeptris_jmespath_compile(expr.as_ptr() as *const c_char, expr.len(), st) };
    if raw.is_null() {
        None
    } else {
        Some(JmesExpr(raw))
    }
}

/// `yeptris_jmespath_free`.
pub(crate) fn jmespath_free(expr: JmesExpr) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_jmespath_free(expr.0) }
}

/// `yeptris_tape_jmespath_eval`: the JSON tape leg (the records are
/// walked in place; the result borrows the tape's source buffer).
pub(crate) fn tape_jmespath_eval(
    tape: &YeptrisJsonTape,
    expr: JmesExpr,
) -> (YeptrisStatus, Option<YeptrisJmesResult>) {
    let mut out: YeptrisJmesResult = std::ptr::null_mut();
    // SAFETY: live tape and expression handles; `out` is a local.
    let status = unsafe { yeptris_tape_jmespath_eval(tape, expr.0, &mut out) };
    if status != YEPTRIS_OK || out.is_null() {
        (status, None)
    } else {
        (status, Some(out))
    }
}

/// `yeptris_document_jmespath_eval`: the document leg — a document
/// still carrying its lazy strict-JSON tape evaluates on that tape with
/// no materialization; every other document evaluates over the DOM.
pub(crate) fn document_jmespath_eval(
    doc: YeptrisDocument,
    expr: JmesExpr,
) -> (YeptrisStatus, Option<YeptrisJmesResult>) {
    let mut out: YeptrisJmesResult = std::ptr::null_mut();
    // SAFETY: live document and expression handles; `out` is a local.
    let status = unsafe { yeptris_document_jmespath_eval(doc, expr.0, &mut out) };
    if status != YEPTRIS_OK || out.is_null() {
        (status, None)
    } else {
        (status, Some(out))
    }
}

/// `yeptris_jmes_result_free`.
pub(crate) fn jmes_result_free(r: YeptrisJmesResult) {
    // SAFETY: the owner's Drop frees its own handle once.
    unsafe { yeptris_jmes_result_free(r) }
}

/// `yeptris_jmes_result_root` (0 is the root; NONE for a NULL result).
pub(crate) fn jmes_result_root(r: YeptrisJmesResult) -> YeptrisJmesHandle {
    // SAFETY: live result handle.
    unsafe { yeptris_jmes_result_root(r) }
}

/// `yeptris_jmes_value`: the view at handle `h` (`None` + status when
/// the engine refused the handle).
pub(crate) fn jmes_value(
    r: YeptrisJmesResult,
    h: YeptrisJmesHandle,
) -> (YeptrisStatus, Option<YeptrisJmesValue>) {
    let mut v = YeptrisJmesValue::ZEROED;
    // SAFETY: live result handle; `v` is a local.
    let status = unsafe { yeptris_jmes_value(r, h, &mut v) };
    if status == YEPTRIS_OK {
        (status, Some(v))
    } else {
        (status, None)
    }
}

/// `yeptris_jmes_array_at`: the element handle at `index`, `None` when
/// `h` is not an array or the index is out of range.
pub(crate) fn jmes_array_at(
    r: YeptrisJmesResult,
    h: YeptrisJmesHandle,
    index: usize,
) -> Option<YeptrisJmesHandle> {
    // SAFETY: live result handle.
    let child = unsafe { yeptris_jmes_array_at(r, h, index) };
    if child == YEPTRIS_JMES_NONE {
        None
    } else {
        Some(child)
    }
}

/// `yeptris_jmes_object_at`: member `index` as (name bytes, value
/// handle) — the name bytes borrow the result for the caller's `'a`.
pub(crate) fn jmes_object_at<'a>(
    r: YeptrisJmesResult,
    h: YeptrisJmesHandle,
    index: usize,
) -> Option<(&'a [u8], YeptrisJmesHandle)> {
    let mut key: *const c_char = std::ptr::null();
    let mut key_len = 0usize;
    let mut value: YeptrisJmesHandle = YEPTRIS_JMES_NONE;
    // SAFETY: live result handle; the out-pointers are locals.
    let ok = unsafe { yeptris_jmes_object_at(r, h, index, &mut key, &mut key_len, &mut value) };
    if ok == 0 || value == YEPTRIS_JMES_NONE {
        return None;
    }
    Some((span(key, key_len).unwrap_or(&[]), value))
}

/// `yeptris_jmes_result_json`: the compact strict-JSON result image,
/// copied and released (`None` on a NULL result / allocation failure).
pub(crate) fn jmes_result_json(r: YeptrisJmesResult) -> Option<Vec<u8>> {
    let mut len = 0usize;
    // SAFETY: live result handle; `len` is the engine's.
    let raw = unsafe { yeptris_jmes_result_json(r, &mut len) };
    take_buffer(raw, len)
}

/// The Rust half of the FFI boundary under wasm32-unknown-unknown: the
/// C allocator ABI (`malloc`/`calloc`/`realloc`/`free`) and the libc
/// hooks the vendored engine calls, served out of Rust's single linear
/// memory. Compiled only for the `vendored` wasm build (and its unit
/// tests); a child of THIS module (`src/ffi.rs`) so the crate's one
/// `allow(unsafe_code)` covers both directions of the boundary.
#[cfg(all(
    feature = "vendored",
    any(test, all(target_arch = "wasm32", target_os = "unknown"))
))]
mod wasm_alloc;

#[cfg(test)]
mod tests {
    use super::version_at_least;

    #[test]
    fn version_probe_orders_semver() {
        assert!(version_at_least("0.6.127", 0, 6, 126));
        assert!(version_at_least("0.6.126", 0, 6, 126));
        assert!(!version_at_least("0.6.125", 0, 6, 126));
        assert!(version_at_least("0.6.126-rc1", 0, 6, 126));
        assert!(version_at_least("0.7.0", 0, 6, 126));
        assert!(!version_at_least("0.5.99", 0, 6, 126));
        assert!(!version_at_least("", 0, 6, 126));
        assert!(!version_at_least("not-a-version", 0, 6, 126));
    }
}
