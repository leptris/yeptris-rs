//! The JMESPath query face (jmespath.h; engine #1945).
//!
//! One compiled expression ([`Expression`]) evaluates in ONE C pass
//! over either a strict-JSON parse's lazy tape (the records walked in
//! place — no tree, no re-parse) or a parsed document's DOM; both
//! routes answer the same value (jmespath.h's route law). [`search`]
//! is the one-call form: compile the expression, evaluate over data
//! text, materialize the result as a [`Value`]; [`search_json`] answers
//! the engine's compact strict-JSON result image, and [`search_value`]
//! takes a [`Value`] input through the JSON face's emit route.
//!
//! Data text is strict JSON first (the lazy-tape route), otherwise
//! YAML 1.2 core (the DOM route, the stream's first document); an
//! empty YAML stream evaluates the null data. A text that parses as
//! neither fails with the YAML parse's diagnostic.
//!
//! The five JMESPath error classes are their own [`ErrorKind`]
//! variants — [`ErrorKind::JmespathSyntax`] (with its 1-based byte
//! column in [`Error::col`], line 1),
//! [`ErrorKind::JmespathUnknownFunction`] and
//! [`ErrorKind::JmespathArity`] at compile, [`ErrorKind::JmespathType`]
//! and [`ErrorKind::JmespathValue`] at evaluation — every error
//! carrying the engine's message and raw status ([`Error::status`]).
//!
//! ```
//! use yeptris::jmespath;
//! use yeptris::{Number, Value};
//!
//! let v = jmespath::search(
//!     "items[?price > `10`].name",
//!     r#"{"items":[{"name":"a","price":5},{"name":"b","price":12}]}"#,
//! )
//! .unwrap();
//! assert_eq!(v, Value::Sequence(vec![Value::String("b".into())]));
//!
//! let expr = jmespath::Expression::compile("foo.bar").unwrap();
//! assert_eq!(
//!     expr.search(r#"{"foo":{"bar":7}}"#).unwrap(),
//!     Value::Number(Number::I64(7))
//! );
//! assert_eq!(
//!     jmespath::search_json("foo", r#"{"foo":[1,2]}"#).unwrap(),
//!     "[1,2]"
//! );
//! ```

use std::fmt;
use std::marker::PhantomData;

use crate::ffi;
use crate::json::Tape;
use crate::value::{Mapping, Number, Value};
use crate::{Document, Error, ErrorKind, Result};

/// The engine release that introduced the JMESPath face (jmespath.h;
/// engine #1945).
const FACE_VERSION: (u32, u32, u32) = (0, 6, 126);

/// Whether the linked libyeptris carries the JMESPath face
/// (`yeptris_jmespath_compile` and the eval entry points; engine
/// 0.6.126+). An older linked engine lacks the entry points;
/// [`Expression::compile`] answers [`ErrorKind::Unsupported`] there.
pub fn available() -> bool {
    ffi::engine_at_least(FACE_VERSION.0, FACE_VERSION.1, FACE_VERSION.2)
}

/// Compile `expr` and evaluate it over data text (strict JSON first,
/// else YAML — see [`Expression::search`]).
pub fn search(expr: &str, input: &str) -> Result<Value> {
    Expression::compile(expr)?.search(input)
}

/// Compile `expr` and evaluate it over a [`Value`] (the JSON dump
/// route — see [`Expression::search_value`]).
pub fn search_value(expr: &str, input: &Value) -> Result<Value> {
    Expression::compile(expr)?.search_value(input)
}

/// Compile `expr` and evaluate it over data text, answering the
/// result's compact strict-JSON text (see [`Expression::search_json`]).
pub fn search_json(expr: &str, input: &str) -> Result<String> {
    Expression::compile(expr)?.search_json(input)
}

/// A compiled JMESPath expression: the engine's flat IR behind one
/// opaque handle, compiled once and evaluated many times. Immutable
/// after compile and safe to share read-only across threads
/// (jmespath.h's thread law); freed on drop.
pub struct Expression {
    raw: ffi::JmesExpr,
}

impl fmt::Debug for Expression {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("Expression(compiled)")
    }
}

impl Drop for Expression {
    fn drop(&mut self) {
        ffi::jmespath_free(self.raw);
    }
}

/// An evaluated result handle plus the borrow of the document/tape it
/// was computed from (the result borrows unconstructed string bytes
/// from its source; jmespath.h's free ordering). Freed on drop.
struct EvalGuard<'src> {
    raw: ffi::YeptrisJmesResult,
    _src: PhantomData<&'src [u8]>,
}

impl Drop for EvalGuard<'_> {
    fn drop(&mut self) {
        ffi::jmes_result_free(self.raw);
    }
}

impl EvalGuard<'_> {
    /// The result's compact strict-JSON image (the engine's
    /// `yeptris_jmes_result_json`).
    fn json(self) -> Result<String> {
        match ffi::jmes_result_json(self.raw) {
            Some(bytes) => String::from_utf8(bytes).map_err(|_| Error::from(ErrorKind::Internal)),
            // the engine's NULL for a live result is an allocation
            // failure (jmespath.h)
            None => Err(Error::from(ErrorKind::Memory)),
        }
    }
}

impl Expression {
    /// Compile a JMESPath expression (the specification surface
    /// jmespath.h lists). Compile-time failures carry their class:
    /// [`ErrorKind::JmespathSyntax`] (the 1-based expression column in
    /// [`Error::col`], line 1), [`ErrorKind::JmespathUnknownFunction`]
    /// or [`ErrorKind::JmespathArity`].
    pub fn compile(expr: &str) -> Result<Expression> {
        if !available() {
            return Err(Error::face_unavailable("JMESPath"));
        }
        let mut status: ffi::YeptrisStatus = ffi::YEPTRIS_OK;
        let raw =
            ffi::jmespath_compile(expr, &mut status).ok_or_else(|| Error::from_status(status))?;
        Ok(Expression { raw })
    }

    fn eval_document_handle<'src>(&self, doc: &'src Document<'_>) -> Result<EvalGuard<'src>> {
        let (status, raw) = ffi::document_jmespath_eval(doc.raw(), self.raw);
        let raw = raw.ok_or_else(|| Error::from_status(status))?;
        Ok(EvalGuard {
            raw,
            _src: PhantomData,
        })
    }

    fn eval_tape_handle<'src>(&self, tape: &'src Tape<'_>) -> Result<EvalGuard<'src>> {
        let (status, raw) = ffi::tape_jmespath_eval(tape.handle(), self.raw);
        let raw = raw.ok_or_else(|| Error::from_status(status))?;
        Ok(EvalGuard {
            raw,
            _src: PhantomData,
        })
    }

    /// Evaluate over a parsed or built document (the YAML leg). A
    /// strict-JSON document still carrying its lazy tape evaluates on
    /// that tape with no materialization; every other document
    /// evaluates over the DOM — both routes answer the same value
    /// (jmespath.h's route law).
    pub fn eval_document(&self, doc: &Document<'_>) -> Result<Value> {
        let guard = self.eval_document_handle(doc)?;
        materialize(guard.raw)
    }

    /// [`Expression::eval_document`] as the result's compact strict
    /// JSON text (the engine's `yeptris_jmes_result_json` image, no
    /// trailing newline).
    pub fn eval_document_json(&self, doc: &Document<'_>) -> Result<String> {
        self.eval_document_handle(doc)?.json()
    }

    /// Evaluate over a strict or lenient JSON tape (`json::Tape`): the
    /// records are walked in place — no tree, no re-parse, no column
    /// materialization. The result borrows the tape's source buffer.
    pub fn eval_tape(&self, tape: &Tape<'_>) -> Result<Value> {
        let guard = self.eval_tape_handle(tape)?;
        materialize(guard.raw)
    }

    /// [`Expression::eval_tape`] as the result's compact strict JSON
    /// text.
    pub fn eval_tape_json(&self, tape: &Tape<'_>) -> Result<String> {
        self.eval_tape_handle(tape)?.json()
    }

    /// Evaluate over data TEXT: strict JSON first (the lazy-tape route
    /// — no tree materialized), otherwise YAML 1.2 core (the DOM
    /// route, the stream's first document). An empty YAML stream
    /// evaluates the null data. A text that parses as neither fails
    /// with the YAML parse's diagnostic.
    pub fn search(&self, input: &str) -> Result<Value> {
        let bytes = input.as_bytes();
        match Document::parse_json(bytes) {
            Ok(doc) => self.eval_document(&doc),
            Err(err) if err.kind() != ErrorKind::Parse => Err(err),
            Err(_) => match yaml_document(bytes)? {
                Some(doc) => self.eval_document(&doc),
                None => self.eval_null(),
            },
        }
    }

    /// [`Expression::search`] as the result's compact strict JSON text.
    pub fn search_json(&self, input: &str) -> Result<String> {
        let bytes = input.as_bytes();
        match Document::parse_json(bytes) {
            Ok(doc) => self.eval_document_json(&doc),
            Err(err) if err.kind() != ErrorKind::Parse => Err(err),
            Err(_) => match yaml_document(bytes)? {
                Some(doc) => self.eval_document_json(&doc),
                None => {
                    let null = Document::parse_json(b"null")?;
                    self.eval_document_json(&null)
                }
            },
        }
    }

    /// Evaluate over a [`Value`]: the value is dumped through the JSON
    /// face (`json::serialize`, the crate's JSON emit route) and
    /// evaluated on the strict-JSON tape route. The value must be
    /// JSON-representable: non-string mapping keys and the corners the
    /// JSON face refuses fail here.
    pub fn search_value(&self, input: &Value) -> Result<Value> {
        let text = crate::json::serialize(input)?;
        let doc = Document::parse_json(text.as_bytes())?;
        self.eval_document(&doc)
    }

    fn eval_null(&self) -> Result<Value> {
        let null = Document::parse_json(b"null")?;
        self.eval_document(&null)
    }
}

/// The YAML leg of the text route: `Ok(None)` is the engine's
/// empty-stream verdict (NULL document + OK — a stream with no
/// documents, evaluated as the null data); every failure is an
/// [`Error`] carrying the YAML parse's diagnostic.
fn yaml_document(input: &[u8]) -> Result<Option<Document<'_>>> {
    let mut status: ffi::YeptrisStatus = ffi::YEPTRIS_OK;
    let raw = ffi::parse(input, &mut status);
    if raw.is_null() {
        if status == ffi::YEPTRIS_OK {
            return Ok(None); // the engine's empty-stream verdict
        }
        return Err(Error::from_status(status));
    }
    Ok(Some(Document::from_raw(raw, input)))
}

/// One open container of the iterative result walk.
enum Frame {
    Array {
        items: Vec<Value>,
        next: usize,
        count: usize,
        parent: ffi::YeptrisJmesHandle,
    },
    Object {
        map: Mapping,
        key: Option<String>,
        next: usize,
        count: usize,
        parent: ffi::YeptrisJmesHandle,
    },
}

/// The engine result → owned [`Value`]: an explicit frame stack (the
/// engine's eval depth guard admits 4096 nested values — no host
/// recursion to overflow), every leaf copied out while the result (and
/// the document/tape it borrows) is alive.
fn materialize(r: ffi::YeptrisJmesResult) -> Result<Value> {
    let root = ffi::jmes_result_root(r);
    if root == ffi::YEPTRIS_JMES_NONE {
        return Err(Error::from(ErrorKind::Internal));
    }
    let mut frames: Vec<Frame> = Vec::new();
    let mut handle = root;
    loop {
        let (status, view) = ffi::jmes_value(r, handle);
        let view = view.ok_or_else(|| Error::from_status(status))?;
        let mut value = match view.kind {
            ffi::YEPTRIS_JMES_NULL => Value::Null,
            ffi::YEPTRIS_JMES_BOOL => Value::Bool(view.b != 0),
            ffi::YEPTRIS_JMES_NUMBER => {
                if view.is_int != 0 {
                    Value::Number(Number::I64(view.i64_))
                } else {
                    Value::Number(Number::F64(view.f64_))
                }
            }
            ffi::YEPTRIS_JMES_STRING => Value::String(
                String::from_utf8_lossy(ffi::span(view.str_, view.str_len).unwrap_or(&[]))
                    .into_owned(),
            ),
            ffi::YEPTRIS_JMES_ARRAY => {
                if view.count > 0 {
                    let child = ffi::jmes_array_at(r, handle, 0)
                        .ok_or_else(|| Error::from(ErrorKind::Internal))?;
                    frames.push(Frame::Array {
                        items: Vec::with_capacity(view.count),
                        next: 1,
                        count: view.count,
                        parent: handle,
                    });
                    handle = child;
                    continue;
                }
                Value::Sequence(Vec::new())
            }
            ffi::YEPTRIS_JMES_OBJECT => {
                if view.count > 0 {
                    let (key, child) = ffi::jmes_object_at(r, handle, 0)
                        .ok_or_else(|| Error::from(ErrorKind::Internal))?;
                    frames.push(Frame::Object {
                        map: Mapping::new(),
                        key: Some(String::from_utf8_lossy(key).into_owned()),
                        next: 1,
                        count: view.count,
                        parent: handle,
                    });
                    handle = child;
                    continue;
                }
                Value::Mapping(Mapping::new())
            }
            _ => return Err(Error::from(ErrorKind::Internal)),
        };
        // Attach the finished value to the open containers; when a
        // frame still has children, descend into its next child, else
        // close the frame and carry its container value up.
        loop {
            let Some(frame) = frames.last_mut() else {
                return Ok(value);
            };
            let next_child = match frame {
                Frame::Array {
                    items,
                    next,
                    count,
                    parent,
                } => {
                    items.push(value);
                    if *next < *count {
                        let index = *next;
                        *next += 1;
                        Some((*parent, index, false))
                    } else {
                        None
                    }
                }
                Frame::Object {
                    map,
                    key,
                    next,
                    count,
                    parent,
                } => {
                    let name = key.take().unwrap_or_default();
                    map.insert(Value::String(name), value);
                    if *next < *count {
                        let index = *next;
                        *next += 1;
                        Some((*parent, index, true))
                    } else {
                        None
                    }
                }
            };
            match next_child {
                Some((parent, index, is_object)) => {
                    if is_object {
                        let (name, child) = ffi::jmes_object_at(r, parent, index)
                            .ok_or_else(|| Error::from(ErrorKind::Internal))?;
                        if let Some(Frame::Object { key, .. }) = frames.last_mut() {
                            *key = Some(String::from_utf8_lossy(name).into_owned());
                        }
                        handle = child;
                    } else {
                        handle = ffi::jmes_array_at(r, parent, index)
                            .ok_or_else(|| Error::from(ErrorKind::Internal))?;
                    }
                    break;
                }
                None => {
                    value = match frames.pop() {
                        Some(Frame::Array { items, .. }) => Value::Sequence(items),
                        Some(Frame::Object { map, .. }) => Value::Mapping(map),
                        None => return Err(Error::from(ErrorKind::Internal)),
                    };
                }
            }
        }
    }
}
