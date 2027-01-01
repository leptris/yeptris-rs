//! Idiomatic Rust bindings for [libyeptris](https://github.com/leptris/yeptris),
//! a pure-C11 YAML 1.2 parser with a document arena, zero-copy value
//! views, and a byte-stable emitter.
//!
//! ```no_run
//! use yeptris::Document;
//!
//! let doc = Document::parse(b"name: yeptris\nlangs: [c, rust]\n").unwrap();
//! let root = doc.first_root().unwrap();
//! assert_eq!(root.get("name").unwrap().str(), Some("yeptris"));
//! assert_eq!(doc.serialize_string().unwrap(), "name: yeptris\nlangs:\n- c\n- rust\n");
//! ```
//!
//! The C library is resolved at link time: set `YEPTRIS_LIB_PATH`
//! (see `build.rs`) or install libyeptris on the library path.
//!
//! # Safety fence (yeptris-rs#229)
//!
//! `unsafe` lives in exactly one place — the `src/ffi.rs` module (the
//! audited engine boundary; its private `wasm_alloc` child
//! `src/ffi/wasm_alloc.rs` is the Rust side of the same boundary). The
//! crate root denies it everywhere else. Rust's `forbid` level cannot be
//! lifted inside the crate (E0453), so the root carries `deny` and
//! `tests/forbid_unsafe.rs` pins the fence by scanning the sources: the
//! two together are the single-crate form of `#![forbid(unsafe_code)]`
//! outside the boundary module.

#![deny(unsafe_code)]

mod ffi;

mod emit_options;
pub use emit_options::{EmitOptions, LineWidth};

#[cfg(feature = "serde")]
mod de;
#[cfg(feature = "serde")]
mod de_node;
#[cfg(feature = "serde")]
mod emit;
#[cfg(feature = "serde")]
mod ser;
#[cfg(feature = "serde")]
mod value;

/// The event face: an `Iterator` over the engine's pull model
/// (StAX-style), the push (callback) model, and the recorder's bulk
/// drain — events.h's three host-facing models over one engine.
pub mod event;

/// The schema-validation face: a compiled JSON Schema
/// (draft 2020-12 subset) validated against instance documents —
/// validate.h's compile-once/validate-many handle.
pub mod schema;

// The TOML 1.0.0 face (toml.h, engine #1950 parse and #1997 emit) and
// the JMESPath query face (jmespath.h, engine #1945): the module docs
// live in src/toml.rs and src/jmespath.rs (an outer doc here would
// move their link-resolution scope to the crate root).
pub mod jmespath;
pub mod toml;

use std::fmt;
use std::marker::PhantomData;

#[cfg(feature = "serde")]
pub use de::{from_slice, from_str, from_value, DeserError};
#[cfg(feature = "serde")]
pub use emit::{to_string, to_string_with};
#[cfg(feature = "serde")]
pub use ser::{to_value, ToValueError};
#[cfg(feature = "serde")]
pub use value::{
    each_document, parse_stream, BorrowedTagged, BorrowedValue, EachDocument, Mapping, Number,
    StreamDocError, Tagged, Value,
};

/// The failure KIND surfaced by every fallible binding call.
/// Mirrors the `YeptrisStatus` codes from the C API. A kind without
/// a message is the whole story for binding-side constructions
/// (argument checks, host allocation); engine failures carry the
/// engine's text — see [`Error`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ErrorKind {
    Parse,
    Memory,
    Depth,
    Encoding,
    Io,
    Arg,
    Unsupported,
    Internal,
    Schema,
    /// A JMESPath expression failed to compile: a lexical or syntax
    /// error (jmespath.h's `YEPTRIS_ERROR_JMESPATH_SYNTAX`).
    JmespathSyntax,
    /// A JMESPath function name outside the built-in table
    /// (`YEPTRIS_ERROR_JMESPATH_UNKNOWN_FUNCTION`).
    JmespathUnknownFunction,
    /// A wrong argument count for a JMESPath built-in
    /// (`YEPTRIS_ERROR_JMESPATH_ARITY`).
    JmespathArity,
    /// A JMESPath function argument's type disagrees with its signature
    /// (`YEPTRIS_ERROR_JMESPATH_TYPE`).
    JmespathType,
    /// A semantically invalid JMESPath value — a slice step of zero
    /// (`YEPTRIS_ERROR_JMESPATH_VALUE`).
    JmespathValue,
    /// The document has no representation in the target format. The
    /// serialize calls return NULL with no status to convert (the
    /// json.h contract: NULL document / allocation failure / zero
    /// documents / unserializable) — under normal memory a NULL is
    /// the no-spelling verdict, not an allocation failure.
    NotRepresentable,
    Unknown(i32),
}

/// The error type: the kind plus the engine's message CAPTURED AT
/// CONSTRUCTION (yeptris-rs#24). `yeptris_last_error` is
/// thread-global and valid only immediately after a failure — an
/// `Error` that stored nothing would display whichever call failed
/// LAST on the thread. Every conversion from a status therefore
/// snapshots the message here; binding-side constructions carry no
/// message and Display falls back to the kind's name.
///
/// Engine failures also snapshot the raw status code and the 1-based
/// position the engine reported ([`Error::status`], [`Error::line`],
/// [`Error::col`]); a binding-side construction (a host argument
/// check) carries `0` for all three.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Error {
    kind: ErrorKind,
    message: Option<String>,
    status: i32,
    line: u32,
    col: u32,
}

impl Error {
    pub fn kind(&self) -> ErrorKind {
        self.kind
    }

    /// The raw engine status code (`YeptrisStatus`) the failure came
    /// from; `0` when the error is a binding-side construction.
    pub fn status(&self) -> i32 {
        self.status
    }

    /// The 1-based line the engine reported; `0` when none (or a
    /// binding-side construction). Compile diagnostics of the JMESPath
    /// face report line 1 with the expression's byte column.
    pub fn line(&self) -> u32 {
        self.line
    }

    /// The 1-based column the engine reported; `0` when none.
    pub fn col(&self) -> u32 {
        self.col
    }

    /// The serialize-NULL verdict: the engine's serialize returns NULL
    /// with no status (json.h's contract), and under normal memory the
    /// NULL means the document has no spelling in the target format —
    /// an unspellable flow anchor has no JSON spelling, CBOR rejects
    /// alias nodes. The message names the format (`what`).
    pub(crate) fn not_representable(what: &str) -> Error {
        Error {
            kind: ErrorKind::NotRepresentable,
            message: Some(format!("document is not representable as {}", what)),
            status: 0,
            line: 0,
            col: 0,
        }
    }

    /// A binding-side construction carrying a message (the Ruby-parity
    /// JSON option verdicts: duplicate key, nesting cap, non-finite
    /// literal). No engine status backs it.
    pub(crate) fn with_message(kind: ErrorKind, message: impl Into<String>) -> Error {
        Error {
            kind,
            message: Some(message.into()),
            status: 0,
            line: 0,
            col: 0,
        }
    }

    /// The face-absent verdict: the linked libyeptris predates the
    /// format or query face (toml.h / jmespath.h; engine 0.6.126+).
    /// Not a parse failure — the loaded engine carries no such entry
    /// point.
    pub(crate) fn face_unavailable(what: &str) -> Error {
        Error {
            kind: ErrorKind::Unsupported,
            message: Some(format!("libyeptris has no {} support", what)),
            status: 0,
            line: 0,
            col: 0,
        }
    }

    /// The engine's message for this failure, captured when the
    /// Error was built (with its line/column folded in when the
    /// engine reported one). `None` for binding-side constructions.
    pub fn message(&self) -> Option<&str> {
        self.message.as_deref()
    }

    /// Snapshot the thread-global engine error NOW — the one moment
    /// it is valid. Called on every status conversion.
    fn from_status(status: i32) -> Error {
        let mut line: u32 = 0;
        let mut col: u32 = 0;
        let text = ffi::last_error(&mut line, &mut col).map(|text| {
            // The TOML face's message already spells the position
            // ("… at line 2, column 5", toml.h); append the crate's
            // suffix only when the engine text does not carry it.
            if line == 0 || text.contains(&format!("line {}, column {}", line, col)) {
                text
            } else {
                format!("{} (line {}, column {})", text, line, col)
            }
        });
        let kind = match status {
            ffi::YEPTRIS_ERROR_PARSE => ErrorKind::Parse,
            ffi::YEPTRIS_ERROR_MEMORY => ErrorKind::Memory,
            ffi::YEPTRIS_ERROR_DEPTH => ErrorKind::Depth,
            ffi::YEPTRIS_ERROR_ENCODING => ErrorKind::Encoding,
            ffi::YEPTRIS_ERROR_IO => ErrorKind::Io,
            ffi::YEPTRIS_ERROR_ARG => ErrorKind::Arg,
            ffi::YEPTRIS_ERROR_UNSUPPORTED => ErrorKind::Unsupported,
            ffi::YEPTRIS_ERROR_INTERNAL => ErrorKind::Internal,
            ffi::YEPTRIS_ERROR_SCHEMA => ErrorKind::Schema,
            ffi::YEPTRIS_ERROR_JMESPATH_SYNTAX => ErrorKind::JmespathSyntax,
            ffi::YEPTRIS_ERROR_JMESPATH_UNKNOWN_FUNCTION => ErrorKind::JmespathUnknownFunction,
            ffi::YEPTRIS_ERROR_JMESPATH_ARITY => ErrorKind::JmespathArity,
            ffi::YEPTRIS_ERROR_JMESPATH_TYPE => ErrorKind::JmespathType,
            ffi::YEPTRIS_ERROR_JMESPATH_VALUE => ErrorKind::JmespathValue,
            other => ErrorKind::Unknown(other),
        };
        Error {
            kind,
            message: text,
            status,
            line,
            col,
        }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match &self.message {
            Some(text) => f.write_str(text),
            None => write!(f, "{:?}", self.kind),
        }
    }
}

impl std::error::Error for Error {}

impl From<ErrorKind> for Error {
    fn from(kind: ErrorKind) -> Error {
        Error {
            kind,
            message: None,
            status: 0,
            line: 0,
            col: 0,
        }
    }
}

pub type Result<T> = std::result::Result<T, Error>;

/// The engine version string (`yeptris_version()`).
pub fn version() -> &'static str {
    ffi::version()
}

/// The engine revision the vendored snapshot was cut from, as recorded
/// in `vendor/yeptris/ENGINE_REF` (yeptris-rs#40) — e.g.
/// `refs/tags/v0.6.59 (636d0329…)` for the pinned release plus commit.
///
/// `Some` only under the `vendored` feature: without it the crate
/// links whatever libyeptris the build machine provides
/// (`YEPTRIS_LIB_PATH` or the system search path), and the build
/// script honestly reports that it does not know the revision.
/// Cross-check it against [`version()`] — the vendored snapshot and
/// the compiled engine must always agree (pinned by build.rs).
pub const ENGINE_REV: Option<&'static str> = option_env!("YEPTRIS_ENGINE_REV");

/// A parsed YAML stream. Owns the C document set; freed on drop.
///
/// One `Document` may hold several documents from a `---` stream —
/// see [`Document::document_count`] and [`Document::root`].
///
/// The `'input` parameter is the contract the engine's zero-copy
/// design imposes: value views point INTO the caller's buffer, so a
/// `Document` cannot outlive the bytes it parsed.
pub struct Document<'input> {
    raw: ffi::YeptrisDocument,
    _input: PhantomData<&'input [u8]>,
}

impl Document<'static> {
    /// An empty document for the dump lane ([`to_string`] builds into
    /// one and serializes it through the engine emitter).
    pub fn new() -> Result<Document<'static>> {
        let raw = ffi::document_new();
        if raw.is_null() {
            return Err(ErrorKind::Memory.into());
        }
        Ok(Document {
            raw,
            _input: PhantomData,
        })
    }
}

impl Document<'_> {
    pub(crate) fn raw(&self) -> ffi::YeptrisDocument {
        self.raw
    }

    /// Adopt a raw engine document (the stream face's constructor:
    /// `yeptris_parse` hands back the whole forest; the NULL-and-OK
    /// empty-stream verdict never reaches here).
    pub(crate) fn from_raw<'a>(raw: ffi::YeptrisDocument, _input: &'a [u8]) -> Document<'a> {
        Document {
            raw,
            _input: PhantomData::<&'a [u8]>,
        }
    }

    /// Parse YAML from bytes. Input must be UTF-8 (the engine
    /// validates and rejects ill-formed input with [`ErrorKind::Encoding`]).
    /// The engine borrows the buffer — hold it while the `Document`
    /// lives.
    pub fn parse<'a>(input: &'a [u8]) -> Result<Document<'a>> {
        let mut status: ffi::YeptrisStatus = ffi::YEPTRIS_OK;
        let raw = ffi::parse(input, &mut status);
        if raw.is_null() {
            return Err(Error::from_status(status));
        }
        Ok(Document {
            raw,
            _input: PhantomData,
        })
    }

    /// Number of documents in the parsed stream.
    pub fn document_count(&self) -> usize {
        ffi::document_count(self.raw)
    }

    /// Root node of document `index` (0-based).
    pub fn root(&self, index: usize) -> Option<Node<'_>> {
        let raw = ffi::document_root(self.raw, index)?;
        Some(Node {
            raw,
            _doc: PhantomData,
        })
    }

    /// Root node of the first document.
    pub fn first_root(&self) -> Option<Node<'_>> {
        self.root(0)
    }

    /// Serialize the whole stream to owned bytes (the emitter's
    /// canonical, byte-stable form).
    ///
    /// NULL here is the engine's no-spelling verdict (a document the
    /// emitter cannot spell — e.g. a flow-context anchor whose name
    /// carries an indicator byte, writer.c's unserializable mark —
    /// fails the serialize rather than emitting a form that can never
    /// re-parse; the NULL arrives with no status to convert), so it
    /// maps to [`ErrorKind::NotRepresentable`], never
    /// [`ErrorKind::Memory`].
    pub fn serialize(&self) -> Result<Vec<u8>> {
        ffi::serialize(self.raw).ok_or_else(|| Error::not_representable("YAML"))
    }

    /// Serialize to an owned UTF-8 string.
    pub fn serialize_string(&self) -> Result<String> {
        let bytes = self.serialize()?;
        String::from_utf8(bytes).map_err(|_| Error::from(ErrorKind::Internal))
    }

    /// Serialize the whole stream with explicit emitter settings (the
    /// engine's `yeptris_serialize_ex`). `EmitOptions::new()` writes
    /// the same bytes as [`Document::serialize`].
    ///
    /// Settings outside the engine's accepted ranges fail with
    /// [`ErrorKind::Arg`] (the engine would silently clamp them); the
    /// NULL verdict maps to [`ErrorKind::NotRepresentable`] exactly as
    /// in [`Document::serialize`].
    pub fn serialize_with(&self, options: &EmitOptions) -> Result<Vec<u8>> {
        let opts = options.ffi()?;
        ffi::serialize_ex(self.raw, &opts).ok_or_else(|| Error::not_representable("YAML"))
    }

    /// [`Document::serialize_with`] to an owned UTF-8 string.
    pub fn serialize_string_with(&self, options: &EmitOptions) -> Result<String> {
        let bytes = self.serialize_with(options)?;
        String::from_utf8(bytes).map_err(|_| Error::from(ErrorKind::Internal))
    }
}

impl Drop for Document<'_> {
    fn drop(&mut self) {
        ffi::document_free(self.raw);
    }
}

impl fmt::Debug for Document<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "Document({} docs)", self.document_count())
    }
}

/// The kind of a node.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NodeKind {
    Scalar,
    Sequence,
    Mapping,
    Alias,
}

/// A scalar's recorded presentation style.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Style {
    Any,
    Plain,
    SingleQuoted,
    DoubleQuoted,
    Literal,
    Folded,
}

impl Style {
    pub(crate) fn from_raw(raw: ffi::YeptrisScalarStyle) -> Style {
        match raw {
            ffi::YEPTRIS_STYLE_PLAIN => Style::Plain,
            ffi::YEPTRIS_STYLE_SINGLE_QUOTED => Style::SingleQuoted,
            ffi::YEPTRIS_STYLE_DOUBLE_QUOTED => Style::DoubleQuoted,
            ffi::YEPTRIS_STYLE_LITERAL => Style::Literal,
            ffi::YEPTRIS_STYLE_FOLDED => Style::Folded,
            _ => Style::Any,
        }
    }
}

/// A node, borrowed from its document for its whole lifetime.
///
/// Value bytes are zero-copy views into the document's arena — the
/// lifetime parameter enforces what the C contract states (valid
/// until `yeptris_document_free`).
#[derive(Clone, Copy)]
pub struct Node<'doc> {
    raw: ffi::YeptrisNode,
    _doc: PhantomData<&'doc Document<'doc>>,
}

impl<'doc> Node<'doc> {
    /// The node's kind.
    pub fn kind(&self) -> NodeKind {
        match ffi::node_kind(self.raw) {
            ffi::YEPTRIS_NODE_SEQUENCE => NodeKind::Sequence,
            ffi::YEPTRIS_NODE_MAPPING => NodeKind::Mapping,
            ffi::YEPTRIS_NODE_ALIAS => NodeKind::Alias,
            _ => NodeKind::Scalar,
        }
    }

    /// Stable identity within the document (equality only — not an
    /// index into any structure).
    pub fn id(&self) -> u32 {
        ffi::node_id(self.raw)
    }

    /// Scalar content or alias name, as raw bytes. `None` for
    /// collections; an empty scalar reads as an empty slice (the
    /// engine stores its empty value slot as NULL).
    pub fn value(&self) -> Option<&'doc [u8]> {
        match self.kind() {
            NodeKind::Sequence | NodeKind::Mapping => return None,
            _ => {}
        }
        // the engine's NULL empty-scalar slot reads as the empty slice
        Some(ffi::node_value(self.raw).unwrap_or(&[]))
    }

    /// Scalar content or alias name as UTF-8. `None` for collections.
    pub fn str(&self) -> Option<&'doc str> {
        self.value().and_then(|b| std::str::from_utf8(b).ok())
    }

    /// The scalar's recorded presentation style.
    pub fn style(&self) -> Style {
        Style::from_raw(ffi::node_style(self.raw))
    }

    /// The node's tag, when one was present.
    pub fn tag(&self) -> Option<&'doc [u8]> {
        ffi::node_tag(self.raw)
    }

    /// The resolved implicit tag (resolve.h's `yeptris_node_tag_id`) —
    /// the engine's typing SSOT for the node (the same [`event::TagId`]
    /// the recorder's records carry). Crate-internal: the TOML face's
    /// materializer reads it to type scalars without re-scanning text.
    pub(crate) fn tag_id(&self) -> event::TagId {
        event::TagId::from_raw(ffi::node_tag_id(self.raw))
    }

    /// The node's anchor, when one was present.
    pub fn anchor(&self) -> Option<&'doc [u8]> {
        ffi::node_anchor(self.raw)
    }

    /// The node this alias resolves to, if it resolved.
    pub fn alias_target(&self) -> Option<Node<'doc>> {
        let raw = ffi::node_alias_target(self.raw)?;
        Some(Node {
            raw,
            _doc: PhantomData,
        })
    }

    /// Number of items in a sequence.
    pub fn seq_count(&self) -> usize {
        ffi::node_seq_count(self.raw)
    }

    /// Item `index` of a sequence.
    pub fn seq_at(&self, index: usize) -> Option<Node<'doc>> {
        let raw = ffi::node_seq_at(self.raw, index)?;
        Some(Node {
            raw,
            _doc: PhantomData,
        })
    }

    /// Iterate a sequence's items.
    pub fn items(&self) -> NodeChildren<'doc> {
        NodeChildren {
            parent: *self,
            index: 0,
            count: self.seq_count(),
        }
    }

    /// Number of entries in a mapping.
    pub fn map_count(&self) -> usize {
        ffi::node_map_count(self.raw)
    }

    /// Value for string key `key` in a mapping.
    pub fn get(&self, key: &str) -> Option<Node<'doc>> {
        let raw = ffi::node_map_get(self.raw, key)?;
        Some(Node {
            raw,
            _doc: PhantomData,
        })
    }

    /// Key/value pair `index` of a mapping.
    pub fn map_at(&self, index: usize) -> Option<(Node<'doc>, Node<'doc>)> {
        let (key, value) = ffi::node_map_at(self.raw, index)?;
        Some((
            Node {
                raw: key,
                _doc: PhantomData,
            },
            Node {
                raw: value,
                _doc: PhantomData,
            },
        ))
    }

    /// Iterate a mapping's (key, value) entries.
    pub fn entries(&self) -> MapEntries<'doc> {
        MapEntries {
            parent: *self,
            index: 0,
            count: self.map_count(),
        }
    }

    /// Bulk children drain (dom.h, crate-internal): sequence items in
    /// order; mapping KEY,VALUE pairs interleaved. ONE sibling-chain
    /// walk — the O(n) primitive. The per-index accessors
    /// (`seq_at`/`map_at`) thrash the engine's last-container child
    /// cache when a walk alternates between containers: every return
    /// to the big parent rebuilds it, O(n) a time — quadratic overall
    /// (engine #377 / ruby #168). Bulk walkers must use this.
    pub(crate) fn children(&self) -> Vec<Node<'doc>> {
        let count = match self.kind() {
            NodeKind::Sequence => self.seq_count(),
            NodeKind::Mapping => self.map_count() * 2,
            _ => return Vec::new(),
        };
        if count == 0 {
            return Vec::new();
        }
        let raws = ffi::node_children(self.raw, count);
        raws.into_iter()
            .map(|raw| Node {
                raw,
                _doc: PhantomData,
            })
            .collect()
    }
}

impl PartialEq for Node<'_> {
    fn eq(&self, other: &Self) -> bool {
        self.id() == other.id()
    }
}

impl fmt::Debug for Node<'_> {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self.kind() {
            NodeKind::Scalar => write!(f, "Scalar({:?})", self.str().unwrap_or("")),
            NodeKind::Sequence => write!(f, "Sequence({} items)", self.seq_count()),
            NodeKind::Mapping => write!(f, "Mapping({} entries)", self.map_count()),
            NodeKind::Alias => write!(f, "Alias({:?})", self.str().unwrap_or("")),
        }
    }
}

/// Iterator over a sequence's items.
pub struct NodeChildren<'doc> {
    parent: Node<'doc>,
    index: usize,
    count: usize,
}

impl<'doc> Iterator for NodeChildren<'doc> {
    type Item = Node<'doc>;

    fn next(&mut self) -> Option<Node<'doc>> {
        if self.index >= self.count {
            return None;
        }
        let item = self.parent.seq_at(self.index);
        self.index += 1;
        item
    }
}

/// Iterator over a mapping's (key, value) entries.
pub struct MapEntries<'doc> {
    parent: Node<'doc>,
    index: usize,
    count: usize,
}

impl<'doc> Iterator for MapEntries<'doc> {
    type Item = (Node<'doc>, Node<'doc>);

    fn next(&mut self) -> Option<Self::Item> {
        if self.index >= self.count {
            return None;
        }
        let entry = self.parent.map_at(self.index);
        self.index += 1;
        entry
    }
}

/// The compiled-plan columnar walk (yeptris/plan.h).
///
/// A plan is compiled once from a strict-JSON spec and applied to a
/// [`Document`] in a single C pass, producing typed columns:
///
/// ```
/// use yeptris::plan::Plan;
///
/// let doc = yeptris::Document::parse(b"items:\n  - {id: 7, tag: x}\n").unwrap();
/// let plan = Plan::compile(
///     r#"{"kind":"map","path":"items","children":[
///         {"name":"id","kind":"int"},{"name":"tag","kind":"str"}]}"#,
/// ).unwrap();
/// let cols = doc.plan_walk(&plan).unwrap();
/// assert_eq!(cols.ints(0).unwrap(), &[7]);
/// ```
///
/// The spec's leaf kinds are `int`, `float`, `str`, `bool`; `kind`
/// is `"seq"` or `"map"` and `path` selects the rows container (a
/// string, or an array of strings for a segmented path). Explicit
/// null and missing leaves mark the slot null. BOOL columns read
/// through [`PlanColumns::ints`] as 0/1, matching the engine's
/// columnar contract.
pub mod cbor;
pub mod json;
pub mod plan {
    use super::ErrorKind;
    use crate::ffi;
    use crate::{Document, Error};

    /// A compiled plan. Owns the engine's plan handle; freed on drop.
    pub struct Plan {
        raw: ffi::YeptrisPlan,
    }

    impl Drop for Plan {
        fn drop(&mut self) {
            ffi::plan_free(self.raw);
        }
    }

    impl Plan {
        /// Compile from a strict-JSON spec document.
        pub fn compile(spec: &str) -> Result<Plan, Error> {
            let mut st = ffi::YEPTRIS_OK;
            let raw = ffi::plan_compile(spec, &mut st).ok_or_else(|| Error::from_status(st))?;
            Ok(Plan { raw })
        }

        pub fn column_count(&self) -> usize {
            ffi::plan_column_count(self.raw)
        }

        /// The raw handle (crate-internal): the json face's tape leg
        /// walks the SAME compiled plan (plan.h — one handle, two
        /// walk doors: `Document::plan_walk` and `json::Plan::walk`).
        pub(crate) fn raw(&self) -> ffi::YeptrisPlan {
            self.raw
        }
    }

    /// A column's leaf kind.
    #[derive(Debug, Clone, Copy, PartialEq, Eq)]
    pub enum PlanColumnKind {
        Int,
        Float,
        Str,
        Bool,
    }

    impl PlanColumnKind {
        pub(crate) fn from_raw(k: std::os::raw::c_int) -> Option<PlanColumnKind> {
            match k {
                ffi::YEP_PLAN_INT => Some(PlanColumnKind::Int),
                ffi::YEP_PLAN_FLOAT => Some(PlanColumnKind::Float),
                ffi::YEP_PLAN_STR => Some(PlanColumnKind::Str),
                ffi::YEP_PLAN_BOOL => Some(PlanColumnKind::Bool),
                _ => None,
            }
        }
    }

    /// A string cell: a (ptr, len) view into the walked document.
    /// The borrow lasts as long as the [`PlanColumns`] that produced
    /// it (which borrows the document).
    #[derive(Clone, Copy)]
    pub struct PlanStr<'a> {
        bytes: &'a [u8],
    }

    impl PlanStr<'_> {
        pub fn as_bytes(&self) -> &[u8] {
            self.bytes
        }

        pub fn as_str(&self) -> &str {
            std::str::from_utf8(self.bytes).unwrap_or_default()
        }
    }

    /// The columnar result of one walk. Borrowed from the document
    /// (string cells view into it); freed on drop.
    pub struct PlanColumns<'doc> {
        raw: ffi::YeptrisPlanResult,
        _doc: &'doc Document<'doc>,
    }

    impl Drop for PlanColumns<'_> {
        fn drop(&mut self) {
            ffi::plan_result_free(self.raw);
        }
    }

    impl PlanColumns<'_> {
        pub fn rows(&self) -> usize {
            ffi::plan_result_rows(self.raw)
        }

        pub fn column_kind(&self, col: usize) -> Result<PlanColumnKind, Error> {
            let k = ffi::plan_result_kind(self.raw, col);
            PlanColumnKind::from_raw(k)
                .ok_or(ErrorKind::Arg)
                .map_err(crate::Error::from)
        }

        /// INT and BOOL columns (bools read as 0/1).
        pub fn ints(&self, col: usize) -> Result<&[i64], Error> {
            self.column_kind(col)?;
            ffi::plan_result_ints(self.raw, col, self.rows()).ok_or(ErrorKind::Arg.into())
        }

        pub fn floats(&self, col: usize) -> Result<&[f64], Error> {
            self.column_kind(col)?;
            ffi::plan_result_floats(self.raw, col, self.rows()).ok_or(ErrorKind::Arg.into())
        }

        /// STR columns: (ptr, len) views into the document.
        pub fn strs(&self, col: usize) -> Result<Vec<PlanStr<'_>>, Error> {
            if self.column_kind(col)? != PlanColumnKind::Str {
                return Err(ErrorKind::Arg.into());
            }
            let raw = ffi::plan_result_strs(self.raw, col, self.rows()).ok_or(ErrorKind::Arg)?;
            Ok(raw
                .iter()
                .map(|s| PlanStr {
                    bytes: ffi::span(s.p, s.len).unwrap_or(&[]),
                })
                .collect())
        }

        /// Per-column null markers: 1 = the row's leaf was null or
        /// missing. Length equals `rows()`.
        pub fn nulls(&self, col: usize) -> &[u8] {
            if self.rows() == 0 {
                return &[];
            }
            ffi::plan_result_nulls(self.raw, col, self.rows()).unwrap_or(&[])
        }
    }

    impl Document<'_> {
        /// Apply a compiled plan to this document: typed columns,
        /// one C pass, no per-node host dispatch. The result borrows
        /// the document.
        pub fn plan_walk(&self, plan: &Plan) -> Result<PlanColumns<'_>, Error> {
            let mut st = ffi::YEPTRIS_OK;
            let raw = ffi::document_plan_walk(self.raw, plan.raw, &mut st)
                .ok_or_else(|| Error::from_status(st))?;
            Ok(PlanColumns { raw, _doc: self })
        }
    }
}
