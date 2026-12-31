//! The TOML 1.0.0 face (toml.h; engine #1950 parse, #1997 emit).
//!
//! TOML is the config-format third beside YAML and JSON: [`parse`]
//! builds the same document model the YAML and JSON faces build — a
//! [`Value`] tree of mappings, sequences and typed scalars — and
//! [`Document::serialize_toml`] writes a document back out as TOML
//! 1.0.0 text. The emit face is document-level by design: the engine's
//! TOML emitter reads each scalar's resolved tag (`YEPTRIS_TAG_*`),
//! which a parsed document carries and the public builder cannot set —
//! so the exact TOML round trip is `Document::parse_toml` →
//! [`Document::serialize_toml`] (a TOML file, or a YAML document whose
//! values have TOML forms).
//!
//! The scalar ledger is the engine's (toml.h):
//!
//! * strings decode to [`Value::String`]; escapes are processed, CRLF
//!   newlines in multiline strings normalize to LF, the first newline
//!   after an opening fence is trimmed; mapping keys are strings;
//! * integers are [`Number::I64`] (canonical decimal text, the 64-bit
//!   signed range enforced); floats are [`Number::F64`] (the shortest
//!   round-trip text — `inf` / `-inf` / `nan` included); booleans are
//!   [`Value::Bool`];
//! * the four TOML date/time kinds — offset date-time, local
//!   date-time, local date, local time — are NOT coerced: each stays
//!   the source text verbatim, carried as [`Value::Tagged`] with the
//!   engine's tag text `toml:offset-datetime` / `toml:local-datetime`
//!   / `toml:local-date` / `toml:local-time`, so a round trip through
//!   [`Document::serialize_toml`] writes it bare again;
//! * tables are mappings, arrays are sequences, arrays of tables are
//!   sequences of mappings; inline tables are mappings.
//!
//! Errors carry the engine's message, status and 1-based line:col
//! ([`Error::line`], [`Error::col`]; the message itself spells the
//! position — "at line 2, column 5").
//!
//! ```
//! use yeptris::toml;
//! use yeptris::{Document, Number, Value};
//!
//! let v = toml::parse("port = 8080\nrate = 0.5\nwhen = 1979-05-27T07:32:00Z\n").unwrap();
//! if let Value::Mapping(m) = &v {
//!     assert_eq!(
//!         m.get(&Value::String("port".into())),
//!         Some(&Value::Number(Number::I64(8080)))
//!     );
//!     assert_eq!(
//!         m.get(&Value::String("when".into())),
//!         Some(&Value::Tagged(Box::new(yeptris::Tagged {
//!             tag: "toml:offset-datetime".into(),
//!             value: Value::String("1979-05-27T07:32:00Z".into()),
//!         })))
//!     );
//! }
//! // the emit face is document-level and keeps the date-time bare
//! let doc = Document::parse_toml(b"port = 8080\nwhen = 1979-05-27T07:32:00Z\n").unwrap();
//! let text = doc.serialize_toml().unwrap();
//! assert!(text.contains("when = 1979-05-27T07:32:00Z"), "got: {text}");
//! assert_eq!(toml::parse(&text).unwrap(), toml::parse("port = 8080\nwhen = 1979-05-27T07:32:00Z\n").unwrap());
//! ```

use crate::event::TagId;
use crate::ffi;
use crate::value::{Mapping, Number, Tagged, Value};
use crate::{Document, Error, ErrorKind, Node, NodeKind, Result};

/// The engine release that introduced the TOML face (toml.h; engine
/// #1950 parse, #1997 emit).
const FACE_VERSION: (u32, u32, u32) = (0, 6, 126);

/// Whether the linked libyeptris carries the TOML face
/// (`yeptris_toml_parse` / `yeptris_toml_emit`; engine 0.6.126+).
/// An older linked engine lacks the entry points; [`parse`] and the
/// [`Document`] methods answer [`ErrorKind::Unsupported`] there.
pub fn available() -> bool {
    ffi::engine_at_least(FACE_VERSION.0, FACE_VERSION.1, FACE_VERSION.2)
}

/// Parse a TOML 1.0.0 document into a [`Value`] (mappings, sequences,
/// typed scalars; the four date/time kinds are [`Value::Tagged`]
/// strings — see the module docs).
///
/// The error carries the engine's message, status and 1-based line:col
/// ([`Error::line`], [`Error::col`]).
pub fn parse(source: &str) -> Result<Value> {
    let doc = Document::parse_toml(source.as_bytes())?;
    from_document(&doc)
}

/// Materialize a parsed TOML document ([`Document::parse_toml`]) into
/// a [`Value`] over the engine's resolved tags — the TOML typing
/// ledger ([`parse`]'s second half).
pub fn from_document(doc: &Document<'_>) -> Result<Value> {
    let root = doc
        .first_root()
        .ok_or_else(|| Error::from(ErrorKind::Internal))?;
    materialize(root)
}

impl Document<'_> {
    /// Parse TOML 1.0.0 from bytes. The input must be valid UTF-8
    /// ([`ErrorKind::Encoding`] otherwise, with the bad byte's
    /// position). The engine copies scalars into the document arena;
    /// the returned handle still borrows `input` for the face's
    /// lifetime contract (the sibling parse faces' shape).
    pub fn parse_toml<'a>(input: &'a [u8]) -> Result<Document<'a>> {
        if !available() {
            return Err(Error::face_unavailable("TOML"));
        }
        let mut status: ffi::YeptrisStatus = ffi::YEPTRIS_OK;
        let raw = ffi::toml_parse(input, &mut status);
        if raw.is_null() {
            return Err(Error::from_status(status));
        }
        Ok(Document {
            raw,
            _input: std::marker::PhantomData,
        })
    }

    /// Serialize the document's first root as TOML 1.0.0 text (the
    /// engine's TOML emitter, toml.h).
    ///
    /// The root must be a mapping; `null` scalars, aliases, non-scalar
    /// keys, duplicate keys and a malformed `toml:*` date-time fail
    /// with [`ErrorKind::Unsupported`]. A document parsed from TOML
    /// round-trips byte-stably, its `toml:*` date/time scalars written
    /// bare; a YAML document writes each value TOML can spell.
    pub fn serialize_toml(&self) -> Result<String> {
        if !available() {
            return Err(Error::face_unavailable("TOML"));
        }
        let (status, bytes) = ffi::toml_emit(self.raw());
        match bytes {
            Some(bytes) => String::from_utf8(bytes).map_err(|_| Error::from(ErrorKind::Internal)),
            None => Err(Error::from_status(status)),
        }
    }
}

/// DOM → [`Value`] over the engine's resolved tags (resolve.h's
/// `yeptris_node_tag_id`, the typing SSOT): the TOML representation
/// ledger, not YAML re-typing — TOML's typed scalars already carry
/// their tags, and a date/time kind stays its verbatim text wrapped in
/// the engine's `toml:*` tag.
fn materialize(node: Node<'_>) -> Result<Value> {
    match node.kind() {
        NodeKind::Mapping => {
            let children = node.children();
            let mut map = Mapping(Vec::with_capacity(children.len() / 2));
            for pair in children.chunks(2) {
                if pair.len() != 2 {
                    break; // unreachable per the engine ABI
                }
                let key = materialize(pair[0])?;
                let value = materialize(pair[1])?;
                map.insert(key, value);
            }
            Ok(Value::Mapping(map))
        }
        NodeKind::Sequence => {
            let children = node.children();
            let mut items = Vec::with_capacity(children.len());
            for child in children {
                items.push(materialize(child)?);
            }
            Ok(Value::Sequence(items))
        }
        NodeKind::Scalar => materialize_scalar(node),
        // TOML has no aliases: the parser never produces one
        NodeKind::Alias => Err(Error::from(ErrorKind::Internal)),
    }
}

fn materialize_scalar(node: Node<'_>) -> Result<Value> {
    let text = node.str().unwrap_or_default();
    match node.tag_id() {
        TagId::Str => Ok(Value::String(text.to_owned())),
        TagId::Int => text
            .parse::<i64>()
            .map(|v| Value::Number(Number::I64(v)))
            .map_err(|_| Error::from(ErrorKind::Internal)),
        // `Infinity` / `-Infinity` / `NaN` are Rust's own float words
        // too: the engine's normalized text parses as-is
        TagId::Float => text
            .parse::<f64>()
            .map(|v| Value::Number(Number::F64(v)))
            .map_err(|_| Error::from(ErrorKind::Internal)),
        TagId::Bool => match text {
            "true" => Ok(Value::Bool(true)),
            "false" => Ok(Value::Bool(false)),
            _ => Err(Error::from(ErrorKind::Internal)),
        },
        TagId::Null => Ok(Value::Null),
        TagId::Timestamp => Ok(match node.tag().and_then(|b| std::str::from_utf8(b).ok()) {
            Some(tag) => Value::Tagged(Box::new(Tagged {
                tag: tag.to_owned(),
                value: Value::String(text.to_owned()),
            })),
            // the TOML parse face always tags its date/time scalars;
            // an untagged timestamp degrades to its text
            None => Value::String(text.to_owned()),
        }),
        _ => Ok(Value::String(text.to_owned())),
    }
}
