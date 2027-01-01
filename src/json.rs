//! The engine's JSON face (yeptris-rs#17): the same document model the
//! YAML face wraps. Parsing rides the engine's compact JSON tape
//! (yeptris/tape.h) — one engine pass records the token columns, then
//! a tight host walk builds the [`Value`] tree straight off them (the
//! numbers convert host-side from their spans, yeptris-rs#189): one
//! engine call to parse and one to free the tape, no per-node and no
//! per-record crossing, where the old DOM route paid a handful of
//! round-trips per node (yeptris-rs#104 — the binding layer was ~97% of
//! `json::parse`'s wall time).
//! Serialization rides a direct host writer that emits the engine's
//! canonical JSON byte-for-byte (differentially pinned; the one
//! exception is a float's DIGIT RUN — see
//! `float_windows_match_the_engine_save_the_digit_run`), with the
//! engine route kept for the corners JSON cannot spell (tagged values)
//! — see [`serialize`].
//!
//! Output is BYTE-MINIMAL by default (`{"k":1,"k2":[1,2]}` — RFC 8259's
//! canonical shape, what serde_json and the json gem write); the padded
//! `": "` / `", "` form the crate wrote through 0.6.110 is
//! [`Spacing::Spaced`] (yeptris-rs#189).
//!
//! The raw faces behind the tree routes are exposed too (yeptris-rs#135,
//! the C/Ruby/Python/JS parity set): [`Tape::parse`] + [`Tape::columns`]
//! price the tape without any tree, and [`Plan::compile`] + [`Plan::walk`]
//! price the compiled-descriptor walk — typed columns in one C pass.

use std::fmt::Write as _;

use serde::de::DeserializeOwned;
use serde::Serialize;

use crate::value::{Mapping, Number, Value};
use crate::{Document, Error, ErrorKind, Result};

use crate::emit;
use crate::ffi;

mod plan;
mod tape;

pub use self::plan::{Plan, WalkResult};
pub use self::tape::{record, Tape, TapeColumns};

/// JSON collection separators — the one output knob the face carries.
///
/// [`Spacing::Compact`] (the default) is byte-minimal: `,` between
/// members, `:` after keys — RFC 8259's canonical shape and what
/// serde_json / the json gem / the engine's compact face write.
/// [`Spacing::Spaced`] is the padded form the crate wrote through
/// 0.6.110 (json-c's `to_json_string`): `", "` and `": "`, about +9.6%
/// bytes on a record-shaped document (yeptris-rs#189).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
pub enum Spacing {
    /// Byte-minimal: `{"k":1,"k2":[1,2]}`.
    #[default]
    Compact,
    /// Padded: `{"k": 1, "k2": [1, 2]}` (the 0.6.110-and-earlier shape).
    Spaced,
}

/// JSON serializer settings for [`serialize_with`] and [`to_string_with`].
///
/// ```
/// use yeptris::json::{self, SerializeOptions, Spacing};
/// use yeptris::Value;
///
/// let v = json::parse(r#"{"k": [1, 2]}"#).unwrap();
/// assert_eq!(json::serialize(&v).unwrap(), "{\"k\":[1,2]}\n");
/// let padded = SerializeOptions::new().spacing(Spacing::Spaced);
/// assert_eq!(json::serialize_with(&v, &padded).unwrap(), "{\"k\": [1, 2]}\n");
/// ```
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct SerializeOptions {
    spacing: Spacing,
}

impl Default for SerializeOptions {
    fn default() -> Self {
        SerializeOptions::new()
    }
}

impl SerializeOptions {
    /// The defaults: byte-minimal separators ([`Spacing::Compact`]).
    pub const fn new() -> Self {
        SerializeOptions {
            spacing: Spacing::Compact,
        }
    }

    /// The collection separators.
    pub const fn spacing(mut self, spacing: Spacing) -> Self {
        self.spacing = spacing;
        self
    }

    pub const fn get_spacing(&self) -> Spacing {
        self.spacing
    }
}

/// The JSON parser option surface (Ruby json gem 3.3.2 `JSON.parse`
/// parity, yeptris-rs#267).
///
/// The defaults are Ruby's: duplicate object keys are REJECTED
/// (`allow_duplicate_key: false`), the non-finite literals `NaN`,
/// `Infinity`, `-Infinity` are rejected (`allow_nan: false`), and
/// container nesting is capped at Ruby's 100 — which accepts 101
/// nested containers (Ruby's own off-by-one, pinned against json
/// 3.3.2).
///
/// [`parse`] and [`from_slice`] keep the crate's historical lenient
/// behaviour (duplicate keys fold last-value-wins, no nesting cap);
/// [`parse_with`] is the Ruby-parity door.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct ParseOptions {
    allow_duplicate_key: bool,
    allow_nan: bool,
    max_nesting: usize,
}

impl Default for ParseOptions {
    fn default() -> Self {
        ParseOptions::new()
    }
}

impl ParseOptions {
    /// The Ruby `JSON.parse` defaults: reject duplicate keys, reject
    /// `NaN`/`Infinity`/`-Infinity`, nesting cap 100.
    pub const fn new() -> Self {
        ParseOptions {
            allow_duplicate_key: false,
            allow_nan: false,
            max_nesting: 100,
        }
    }

    /// Ruby `allow_duplicate_key`: `false` (the default) rejects a
    /// duplicate object key as a parse error; `true` keeps the
    /// historical last-value-wins fold.
    pub const fn allow_duplicate_key(mut self, on: bool) -> Self {
        self.allow_duplicate_key = on;
        self
    }

    /// Ruby `allow_nan`: `false` (the default) rejects the bare
    /// `NaN`, `Infinity`, `-Infinity` literals; `true` accepts exactly
    /// those three (Ruby takes no other spelling) and types them as
    /// `f64` NaN / ±INFINITY.
    pub const fn allow_nan(mut self, on: bool) -> Self {
        self.allow_nan = on;
        self
    }

    /// Ruby `max_nesting`: the container nesting cap; `0` disables the
    /// check. Like Ruby, the cap accepts `max_nesting + 1` nested
    /// containers (`max_nesting: 2` accepts `[1,[2,[3]]]`).
    pub const fn max_nesting(mut self, depth: usize) -> Self {
        self.max_nesting = depth;
        self
    }

    pub const fn get_allow_duplicate_key(&self) -> bool {
        self.allow_duplicate_key
    }

    pub const fn get_allow_nan(&self) -> bool {
        self.allow_nan
    }

    pub const fn get_max_nesting(&self) -> usize {
        self.max_nesting
    }
}

/// The JSON generator option surface (Ruby json gem 3.3.2
/// `JSON.generate` parity, yeptris-rs#267): the formatting knobs
/// `indent`, `space`, `space_before`, `object_nl`, `array_nl`, the
/// escaping switches `ascii_only` / `script_safe`, the non-finite
/// policy `allow_nan` and the `max_nesting` guard.
///
/// The defaults are Ruby's `JSON.generate` defaults: every formatting
/// string empty (byte-minimal compact output), `allow_nan` false (a
/// non-finite float is an error, never `.nan`), `max_nesting` 100.
/// [`GenerateOptions::pretty`] is Ruby `JSON.pretty_generate`'s
/// preset. Unlike [`serialize`], the output carries NO trailing
/// newline (Ruby's `JSON.generate` writes none; the crate's
/// [`serialize`] root newline is its own historical law).
///
/// ```
/// use yeptris::json::{self, GenerateOptions};
/// use yeptris::Value;
///
/// let v = json::parse(r#"{"k": [1, 2]}"#).unwrap();
/// assert_eq!(json::generate(&v).unwrap(), "{\"k\":[1,2]}");
/// let pretty = GenerateOptions::pretty();
/// assert_eq!(
///     json::generate_with(&v, &pretty).unwrap(),
///     "{\n  \"k\": [\n    1,\n    2\n  ]\n}"
/// );
/// ```
#[derive(Debug, Clone, PartialEq, Eq, Hash)]
pub struct GenerateOptions {
    indent: String,
    space: String,
    space_before: String,
    object_nl: String,
    array_nl: String,
    ascii_only: bool,
    script_safe: bool,
    allow_nan: bool,
    max_nesting: usize,
}

impl Default for GenerateOptions {
    fn default() -> Self {
        GenerateOptions::new()
    }
}

impl GenerateOptions {
    /// The Ruby `JSON.generate` defaults: compact output (every
    /// formatting string empty), `allow_nan` false, `max_nesting` 100.
    pub fn new() -> Self {
        GenerateOptions {
            indent: String::new(),
            space: String::new(),
            space_before: String::new(),
            object_nl: String::new(),
            array_nl: String::new(),
            ascii_only: false,
            script_safe: false,
            allow_nan: false,
            max_nesting: 100,
        }
    }

    /// Ruby `JSON.pretty_generate`'s defaults: `indent: "  "`,
    /// `space: " "`, `object_nl: "\n"`, `array_nl: "\n"`.
    pub fn pretty() -> Self {
        GenerateOptions::new()
            .indent("  ")
            .space(" ")
            .object_nl("\n")
            .array_nl("\n")
    }

    /// Ruby `indent`: the per-level indent unit (applies only when
    /// `object_nl` / `array_nl` is non-empty).
    pub fn indent(mut self, s: impl Into<String>) -> Self {
        self.indent = s.into();
        self
    }

    /// Ruby `space`: written after each `:` (Ruby writes none between
    /// members).
    pub fn space(mut self, s: impl Into<String>) -> Self {
        self.space = s.into();
        self
    }

    /// Ruby `space_before`: written between the key and its `:`.
    pub fn space_before(mut self, s: impl Into<String>) -> Self {
        self.space_before = s.into();
        self
    }

    /// Ruby `object_nl`: written before every member and before the
    /// closing `}` of a non-empty object.
    pub fn object_nl(mut self, s: impl Into<String>) -> Self {
        self.object_nl = s.into();
        self
    }

    /// Ruby `array_nl`: written after `[`, after every `,` and before
    /// the closing `]` of a non-empty array.
    pub fn array_nl(mut self, s: impl Into<String>) -> Self {
        self.array_nl = s.into();
        self
    }

    /// Ruby `ascii_only`: escape every non-ASCII code point as
    /// `\uXXXX` (lowercase hex, surrogate pairs above U+FFFF).
    pub fn ascii_only(mut self, on: bool) -> Self {
        self.ascii_only = on;
        self
    }

    /// Ruby `script_safe`: escape `<` as `\u003c` when it opens an
    /// unsafe HTML sequence (`<!--`, `<script`, `</script`,
    /// case-insensitive on the tag names) — json 3.3.2's rule.
    pub fn script_safe(mut self, on: bool) -> Self {
        self.script_safe = on;
        self
    }

    /// Ruby `allow_nan`: `false` (the default) makes a NaN / ±Infinity
    /// float an error; `true` writes the bare `NaN` / `Infinity` /
    /// `-Infinity` literals.
    pub fn allow_nan(mut self, on: bool) -> Self {
        self.allow_nan = on;
        self
    }

    /// Ruby `max_nesting` (generator): the container nesting cap;
    /// `0` disables it. The cap accepts `max_nesting` nested
    /// containers (`max_nesting: 2` accepts two nested arrays, the
    /// third errors).
    pub fn max_nesting(mut self, depth: usize) -> Self {
        self.max_nesting = depth;
        self
    }

    pub fn get_indent(&self) -> &str {
        &self.indent
    }

    pub fn get_space(&self) -> &str {
        &self.space
    }

    pub fn get_space_before(&self) -> &str {
        &self.space_before
    }

    pub fn get_object_nl(&self) -> &str {
        &self.object_nl
    }

    pub fn get_array_nl(&self) -> &str {
        &self.array_nl
    }

    pub fn get_ascii_only(&self) -> bool {
        self.ascii_only
    }

    pub fn get_script_safe(&self) -> bool {
        self.script_safe
    }

    pub fn get_allow_nan(&self) -> bool {
        self.allow_nan
    }

    pub fn get_max_nesting(&self) -> usize {
        self.max_nesting
    }
}

impl Document<'_> {
    /// Parse JSON from bytes. The engine borrows the buffer — hold it
    /// while the [`Document`] lives.
    pub fn parse_json<'a>(input: &'a [u8]) -> Result<Document<'a>> {
        let mut status: ffi::YeptrisStatus = ffi::YEPTRIS_OK;
        let raw = ffi::parse_json(input, &mut status);
        if raw.is_null() {
            return Err(Error::from_status(status));
        }
        Ok(Document {
            raw,
            _input: core::marker::PhantomData,
        })
    }

    /// Serialize the whole stream to canonical JSON bytes —
    /// byte-minimal separators ([`Spacing::Compact`], yeptris-rs#189);
    /// [`Document::serialize_json_with`] selects the padded form.
    ///
    /// Memory: the engine's buffer is copied before the free; the
    /// returned `Vec` owns its bytes.
    ///
    /// NULL here is json.h's no-spelling verdict (a document with an
    /// unspellable flow anchor has no JSON representation) — not an
    /// allocation failure, so it maps to
    /// [`ErrorKind::NotRepresentable`], never [`ErrorKind::Memory`].
    pub fn serialize_json(&self) -> Result<Vec<u8>> {
        self.serialize_json_with(&SerializeOptions::new())
    }

    /// [`Document::serialize_json`] with explicit separators: the
    /// engine's own faces, `yeptris_serialize_json_ex` (compact) and
    /// `yeptris_serialize_json` (spaced).
    pub fn serialize_json_with(&self, options: &SerializeOptions) -> Result<Vec<u8>> {
        let compact = options.spacing == Spacing::Compact;
        ffi::serialize_json(self.raw, compact).ok_or_else(|| Error::not_representable("JSON"))
    }

    /// Serialize to canonical JSON as an owned UTF-8 string.
    pub fn serialize_json_string(&self) -> Result<String> {
        self.serialize_json_string_with(&SerializeOptions::new())
    }

    /// [`Document::serialize_json_string`] with explicit separators.
    pub fn serialize_json_string_with(&self, options: &SerializeOptions) -> Result<String> {
        let bytes = self.serialize_json_with(options)?;
        String::from_utf8(bytes).map_err(|_| Error::from(ErrorKind::Internal))
    }

    /// Parse JSON with the Ruby [`ParseOptions`] surface
    /// (yeptris-rs#267): the options are enforced by the JSON fast
    /// route, then the document is built from the parsed value. The
    /// returned document owns its storage (the caller's bytes are not
    /// borrowed).
    pub fn parse_json_with<'a>(input: &'a [u8], options: &ParseOptions) -> Result<Document<'a>> {
        let value = parse_bytes_with(input, options)?;
        emit::build_document(&value)
    }

    /// Serialize the document as Ruby `JSON.generate` would, with the
    /// default [`GenerateOptions`] (compact, no trailing newline, the
    /// non-finite and nesting rules applied).
    pub fn generate_json(&self) -> Result<String> {
        self.generate_json_with(&GenerateOptions::new())
    }

    /// [`Document::generate_json`] with explicit [`GenerateOptions`].
    pub fn generate_json_with(&self, options: &GenerateOptions) -> Result<String> {
        let value = Value::from_document(self)?;
        generate_with(&value, options)
    }
}

/// Parse JSON text into a [`Value`].
///
/// The tape route: one strict engine walk records the token tape and
/// the host builds the tree straight from the columns. Every
/// tape-route failure defers to the DOM face
/// ([`Document::parse_json`]), which owns the exact acceptance and
/// error contracts — including the >1024-character simple-key law the
/// tape walk itself does not enforce (yeptris-rs#104).
pub fn parse(s: &str) -> Result<Value> {
    parse_bytes(s.as_bytes())
}

/// [`parse`] with the Ruby `JSON.parse` option surface
/// ([`ParseOptions`], yeptris-rs#267).
pub fn parse_with(s: &str, options: &ParseOptions) -> Result<Value> {
    parse_bytes_with(s.as_bytes(), options)
}

/// The byte form of [`parse_with`].
///
/// The option verdicts ride the fast tape walk: duplicate keys are
/// refused while the mapping folds (`allow_duplicate_key: false`), the
/// nesting cap is checked at every container open, and
/// `allow_nan: true` rewrites the bare `NaN` / `Infinity` /
/// `-Infinity` literals to sentinel strings the strict tape parses
/// (the builder puts the non-finite value back; no other lenient
/// spelling is admitted).
///
/// A shape the tape route declines (the >1022-character simple-key law
/// or a tape-external corner) falls to the engine DOM route, which
/// owns the grammar verdict; the nesting cap is re-checked on its
/// value, while duplicate-key rejection is the fast route's alone on
/// that corner (the DOM parse folds before the binding sees it).
pub fn parse_bytes_with(src: &[u8], options: &ParseOptions) -> Result<Value> {
    let rewritten;
    let (parse_src, specials): (&[u8], &[Special]) = if options.allow_nan {
        rewritten = rewrite_nonfinite(src);
        (&rewritten.buf, &rewritten.spans)
    } else {
        (src, &[])
    };
    let tape_result = if options.allow_duplicate_key {
        parse_tape_ex::<false>(parse_src, options.max_nesting, specials)
    } else {
        parse_tape_ex::<true>(parse_src, options.max_nesting, specials)
    };
    match tape_result {
        Ok(v) => Ok(v),
        Err(TapeErr::Definitive(e)) => Err(e),
        Err(TapeErr::Fallback(_)) => {
            let doc = Document::parse_json(src)?;
            let value = Value::from_document(&doc)?;
            if options.max_nesting != 0 {
                check_nesting(&value, options.max_nesting)?;
            }
            Ok(value)
        }
    }
}

/// The byte-level entry ([`from_slice`]): the engine validates the
/// UTF-8 either way, so bytes pass through untouched.
fn parse_bytes(src: &[u8]) -> Result<Value> {
    match parse_tape(src) {
        Ok(v) => Ok(v),
        // The DOM route decides: its Value (when the tape route hit
        // the key law or a shape it does not carry) or its verbatim
        // error.
        Err(_) => {
            let doc = Document::parse_json(src)?;
            Value::from_document(&doc)
        }
    }
}

/// The fast route's failure classes: `Fallback` hands the bytes to the
/// engine DOM route (its verdicts are the authority on grammar and the
/// long-key law); `Definitive` is an option verdict the DOM route
/// could not re-derive (duplicate key, nesting cap).
enum TapeErr {
    Fallback(Error),
    Definitive(Error),
}

/// One strict tape parse plus the bulk host build. `Err` here is the
/// FALLBACK signal — never surfaced directly ([`parse`]).
fn parse_tape(src: &[u8]) -> Result<Value> {
    parse_tape_ex::<false>(src, 0, &[]).map_err(|e| match e {
        TapeErr::Fallback(err) | TapeErr::Definitive(err) => err,
    })
}

/// [`parse_tape`] with the option checks: `REJECT_DUP` refuses a
/// duplicate object key while the mapping folds; `max_nesting`
/// (0 = off) caps container nesting; `specials` maps the rewritten
/// non-finite sentinel spans back to their `f64` values.
fn parse_tape_ex<const REJECT_DUP: bool>(
    src: &[u8],
    max_nesting: usize,
    specials: &[Special],
) -> std::result::Result<Value, TapeErr> {
    let mut tape = ffi::YeptrisJsonTape::ZEROED;
    let st = ffi::parse_json_tape(src, &mut tape);
    if st != ffi::YEPTRIS_OK {
        return Err(TapeErr::Fallback(Error::from_status(st)));
    }
    let out = build_value::<REJECT_DUP>(src, &tape, max_nesting, specials);
    ffi::tape_free(&mut tape);
    out
}

/// One replaced non-finite literal in the rewritten strict-JSON buffer:
/// the span the sentinel token occupies and the value it stands for.
struct Special {
    off: u32,
    len: u32,
    value: f64,
}

struct Rewritten {
    buf: Vec<u8>,
    spans: Vec<Special>,
}

/// The strict-JSON string literal the non-finite rewrite substitutes;
/// it parses as an ordinary STR record whose span the builder maps
/// back through `specials` (a real string cannot collide: the mapping
/// keys on the recorded source offset).
const NONFINITE_SENTINEL: &[u8] = b"\"__yeptris_nonfinite__\"";

/// Rewrites the bare Ruby `JSON.parse(allow_nan: true)` literals —
/// `NaN`, `Infinity`, `-Infinity` — outside strings into
/// [`NONFINITE_SENTINEL`], recording each sentinel's span. Every other
/// byte is copied verbatim, so the strict tape stays the only grammar
/// validator: `+Infinity`, `nan`, `Inf` and every other spelling still
/// fail. Ruby takes no `-NaN`.
fn rewrite_nonfinite(src: &[u8]) -> Rewritten {
    let mut buf = Vec::with_capacity(src.len());
    let mut spans = Vec::new();
    let mut i = 0usize;
    let mut in_str = false;
    let mut esc = false;
    while i < src.len() {
        let c = src[i];
        if in_str {
            buf.push(c);
            if esc {
                esc = false;
            } else if c == b'\\' {
                esc = true;
            } else if c == b'"' {
                in_str = false;
            }
            i += 1;
            continue;
        }
        if c == b'"' {
            in_str = true;
            buf.push(c);
            i += 1;
            continue;
        }
        let rest = &src[i..];
        let (tok_len, value) = if rest.starts_with(b"-Infinity") {
            (9usize, f64::NEG_INFINITY)
        } else if rest.starts_with(b"Infinity") {
            (8usize, f64::INFINITY)
        } else if rest.starts_with(b"NaN") {
            (3usize, f64::NAN)
        } else {
            buf.push(c);
            i += 1;
            continue;
        };
        spans.push(Special {
            // the tape's STR span is the content WITHOUT its quotes
            off: (buf.len() + 1) as u32,
            len: (NONFINITE_SENTINEL.len() - 2) as u32,
            value,
        });
        buf.extend_from_slice(NONFINITE_SENTINEL);
        i += tok_len;
    }
    Rewritten { buf, spans }
}

/// The nesting cap over an already-built value (the DOM fallback's
/// re-check): a container at level `max_nesting + 1` still passes,
/// the next one fails — the parser cap's own boundary.
fn check_nesting(value: &Value, max_nesting: usize) -> Result<()> {
    let mut stack: Vec<(&Value, usize)> = vec![(value, 0)];
    while let Some((v, depth)) = stack.pop() {
        match v {
            Value::Sequence(items) => {
                let d = depth + 1;
                if d > max_nesting + 1 {
                    return Err(Error::with_message(
                        ErrorKind::Depth,
                        format!("nesting of {} is too deep", d),
                    ));
                }
                for item in items {
                    stack.push((item, d));
                }
            }
            Value::Mapping(map) => {
                let d = depth + 1;
                if d > max_nesting + 1 {
                    return Err(Error::with_message(
                        ErrorKind::Depth,
                        format!("nesting of {} is too deep", d),
                    ));
                }
                for (k, val) in &map.0 {
                    stack.push((k, d));
                    stack.push((val, d));
                }
            }
            _ => {}
        }
    }
    Ok(())
}

/// One builder frame. The pending key rides the map frame (a string
/// record lands in it; the next value closes the pair).
enum Frame {
    Seq(Vec<Value>),
    Map(Mapping, Option<Value>),
}

/// The bulk tape → Value builder (the ruby binding's #81 walk, host
/// edition): reads the three columns as slices and places records with
/// an explicit frame stack — no recursion, no per-node FFI, and no
/// number scratch (the spans convert host-side, yeptris-rs#189: the
/// engine's bulk `yeptris_tape_convert` pass plus its two 8-byte-per-
/// record output buffers were 8% of `json::parse` on the 2.3 MB
/// record corpus, for numbers the walk already has in hand).
fn build_value<const REJECT_DUP: bool>(
    src: &[u8],
    t: &ffi::YeptrisJsonTape,
    max_nesting: usize,
    specials: &[Special],
) -> std::result::Result<Value, TapeErr> {
    debug_assert_eq!(t.rec_primary, 0); // the strict route is column-primary
    let n = t.count;
    let (kinds, offs, lens) = ffi::tape_cols(t);

    let mut root: Option<Value> = None;
    let mut stack: Vec<Frame> = Vec::new();
    // record 0 is the DOC boundary; the records start at 1. The three
    // columns walk zipped (index `i` is the record's own position):
    // the per-record column loads carry no bounds checks (yeptris-rs#256).
    let records = kinds[..n]
        .iter()
        .zip(&offs[..n])
        .zip(&lens[..n])
        .enumerate()
        .skip(1);
    for (i, ((&kind, &off), &len)) in records {
        match kind {
            ffi::YEP_T_SEQ_OPEN => {
                // Ruby's parser cap: `max_nesting + 1` nested containers
                // pass, the next open fails (json 3.3.2's own boundary)
                if max_nesting != 0 && stack.len() > max_nesting {
                    return Err(TapeErr::Definitive(Error::with_message(
                        ErrorKind::Depth,
                        format!("nesting of {} is too deep", stack.len() + 1),
                    )));
                }
                // the matching CLOSE links from the off column; the
                // record delta bounds the item count (upper), the hint
                // stays small — amortized growth is cheaper than the
                // over-reservation a nested-heavy document would pay
                let hint = ((off as usize) - i).min(16);
                stack.push(Frame::Seq(Vec::with_capacity(hint)));
            }
            ffi::YEP_T_MAP_OPEN => {
                if max_nesting != 0 && stack.len() > max_nesting {
                    return Err(TapeErr::Definitive(Error::with_message(
                        ErrorKind::Depth,
                        format!("nesting of {} is too deep", stack.len() + 1),
                    )));
                }
                // the matching CLOSE bounds the pair count (every pair
                // occupies at least two records). A small bound means
                // the map is flat enough for the bound to be the count
                // (the dominant few-key record map): reserve it exactly
                // and skip the growth realloc. A large bound is a map
                // wrapping nested containers — keep the default initial
                // capacity (4) so nothing over-reserves.
                let bound = (off as usize).saturating_sub(i + 1) / 2;
                let hint = if bound <= 8 { bound } else { 4 };
                stack.push(Frame::Map(Mapping(Vec::with_capacity(hint)), None));
            }
            ffi::YEP_T_CLOSE => {
                let frame = stack
                    .pop()
                    .ok_or_else(|| TapeErr::Fallback(ErrorKind::Internal.into()))?;
                let v = match frame {
                    Frame::Seq(items) => Value::Sequence(items),
                    // a pending key without its value cannot survive a
                    // strict tape (the walk's key/value alternation)
                    Frame::Map(map, pending) => {
                        debug_assert!(pending.is_none());
                        Value::Mapping(map)
                    }
                };
                place::<REJECT_DUP>(&mut root, &mut stack, v)?;
            }
            ffi::YEP_T_STR => {
                let raw = &src[off as usize..off as usize + len as usize];
                // a rewritten non-finite literal (Ruby allow_nan): the
                // sentinel span maps back to its f64 value; it is a
                // VALUE only (Ruby rejects NaN where a key belongs)
                if !specials.is_empty() {
                    if let Ok(si) = specials.binary_search_by_key(&off, |s| s.off) {
                        let sp = &specials[si];
                        if sp.len == len && sp.off == off {
                            if let Some(Frame::Map(_, None)) = stack.last() {
                                return Err(TapeErr::Fallback(ErrorKind::Parse.into()));
                            }
                            place::<REJECT_DUP>(
                                &mut root,
                                &mut stack,
                                Value::Number(Number::F64(sp.value)),
                            )?;
                            continue;
                        }
                    }
                }
                // the key slot: the top frame is a map without a
                // pending key (the walk's alternation guarantees it)
                if let Some(Frame::Map(_, slot @ None)) = stack.last_mut() {
                    // the simple-key law (libyaml's 1024-character
                    // budget): the tape walk does not enforce it, the
                    // DOM face does — a violation defers the whole
                    // value to the DOM route, which owns the error
                    if raw.len() > 1022 && long_key_violates(raw) {
                        return Err(TapeErr::Fallback(ErrorKind::Parse.into()));
                    }
                    *slot = Some(Value::String(decode_json_str(raw)));
                    continue;
                }
                place::<REJECT_DUP>(&mut root, &mut stack, Value::String(decode_json_str(raw)))?;
            }
            ffi::YEP_T_INT => {
                match int_span_value(&src[off as usize..off as usize + len as usize]) {
                    Some(v) => place::<REJECT_DUP>(&mut root, &mut stack, v)?,
                    // a strict INT span is `-?[0-9]+` and always types
                    None => return Err(TapeErr::Fallback(ErrorKind::Internal.into())),
                }
            }
            ffi::YEP_T_FLOAT => {
                match float_span_value(&src[off as usize..off as usize + len as usize]) {
                    Some(v) => place::<REJECT_DUP>(&mut root, &mut stack, v)?,
                    None => return Err(TapeErr::Fallback(ErrorKind::Internal.into())),
                }
            }
            ffi::YEP_T_TRUE => place::<REJECT_DUP>(&mut root, &mut stack, Value::Bool(true))?,
            ffi::YEP_T_FALSE => place::<REJECT_DUP>(&mut root, &mut stack, Value::Bool(false))?,
            ffi::YEP_T_NULL => place::<REJECT_DUP>(&mut root, &mut stack, Value::Null)?,
            // NUM (lenient) and CONT (>16 MiB spans) never reach a
            // strict-route tape; the DOM fallback re-decides
            _ => return Err(TapeErr::Fallback(ErrorKind::Internal.into())),
        }
    }
    if !stack.is_empty() {
        return Err(TapeErr::Fallback(ErrorKind::Internal.into())); // unbalanced: impossible; defer
    }
    root.ok_or_else(|| TapeErr::Fallback(ErrorKind::Internal.into()))
}

/// Place one value into its parent (or the root slot). Under
/// `REJECT_DUP` a duplicate object key is a definitive parse error
/// (Ruby `allow_duplicate_key: false`); the default fold is the
/// historical last-value-wins insert.
#[inline]
fn place<const REJECT_DUP: bool>(
    root: &mut Option<Value>,
    stack: &mut [Frame],
    v: Value,
) -> std::result::Result<(), TapeErr> {
    match stack.last_mut() {
        None => {
            if root.replace(v).is_some() {
                // two roots: impossible
                return Err(TapeErr::Fallback(ErrorKind::Internal.into()));
            }
        }
        Some(Frame::Seq(items)) => items.push(v),
        Some(Frame::Map(map, pending)) => match pending.take() {
            Some(k) => {
                if REJECT_DUP {
                    if let Err(k) = map.insert_checked(k, v) {
                        let msg = match &k {
                            Value::String(s) => format!("duplicate key \"{}\"", s),
                            other => format!("duplicate key {:?}", other),
                        };
                        return Err(TapeErr::Definitive(Error::with_message(
                            ErrorKind::Parse,
                            msg,
                        )));
                    }
                } else {
                    map.insert(k, v);
                }
            }
            None => *pending = Some(v),
        },
    }
    Ok(())
}

/// The strict tape's INT spans are `-?[0-9]+` (scan/json.c's
/// `yep_json_number_scan` settles digits-only text as an INT record):
/// the DOM route's typing is i64, then u64's positive window, else the
/// literal text rides as a string (`None` — invalid UTF-8 — cannot
/// happen on a validated span; it defers to the DOM fallback).
///
/// Digits accumulate in a u64 with an overflow flag — the engine's own
/// promotion contract (`is_float == 2`: "integer text beyond int64") —
/// so a 19+ digit span types per-span instead of the old whole-tape
/// `int_min` rebuild (yeptris-rs#189).
fn int_span_value(raw: &[u8]) -> Option<Value> {
    if raw.is_empty() {
        return None; // unreachable: the strict grammar needs a digit
    }
    let (neg, digits) = match raw.first() {
        Some(b'-') => (true, &raw[1..]),
        _ => (false, raw),
    };
    // an 18-digit magnitude always fits i64 (its floor is below
    // i64::MAX): the common shape accumulates without the per-digit
    // overflow guard
    if digits.len() <= 18 {
        let mut mag: u64 = 0;
        for &b in digits {
            // the strict grammar admits digits only here
            debug_assert!(b.is_ascii_digit());
            mag = mag * 10 + u64::from(b.wrapping_sub(b'0'));
        }
        let v = if neg { -(mag as i64) } else { mag as i64 };
        return Some(Value::Number(Number::I64(v)));
    }
    let mut mag: u64 = 0;
    let mut overflow = false;
    for &b in digits {
        // the strict grammar admits digits only here
        debug_assert!(b.is_ascii_digit());
        let d = u64::from(b.wrapping_sub(b'0'));
        if mag > (u64::MAX - d) / 10 {
            overflow = true; // keep walking: the length decides the typing
        } else {
            mag = mag * 10 + d;
        }
    }
    if !overflow {
        if neg {
            // INT64_MIN's magnitude is 2^63, one past i64::MAX
            if mag <= 1 << 63 {
                return Some(Value::Number(Number::I64((mag as i64).wrapping_neg())));
            }
        } else if mag <= i64::MAX as u64 {
            return Some(Value::Number(Number::I64(mag as i64)));
        } else {
            return Some(Value::Number(Number::U64(mag)));
        }
    }
    // past the exact windows: the DOM route's literal-string typing
    let text = std::str::from_utf8(raw).ok()?;
    if let Ok(v) = text.parse::<i64>() {
        return Some(Value::Number(Number::I64(v)));
    }
    if let Ok(v) = text.parse::<u64>() {
        return Some(Value::Number(Number::U64(v)));
    }
    Some(Value::String(text.to_owned()))
}

/// A strict FLOAT record's span is `-?digits[.digits][e[+-]digits]`
/// with at least one of `.`/`e` — exactly the shape Rust's `f64::from_str`
/// and the engine's `yep_num_f64` (fast integer path, else `strtod`)
/// both round correctly, so the host converts it and the two stay
/// pinned by the differential test in this module.
fn float_span_value(raw: &[u8]) -> Option<Value> {
    let text = std::str::from_utf8(raw).ok()?;
    text.parse::<f64>()
        .ok()
        .map(|f| Value::Number(Number::F64(f)))
}

/// The simple-key law's long-span half: bytes minus continuation bytes
/// (characters) plus the two quotes over 1024. Out of line and cold:
/// left inline, LLVM hoists the continuation-count loop (a NEON sweep)
/// above the length test, so every short key pays it (yeptris-rs#256).
#[cold]
#[inline(never)]
fn long_key_violates(raw: &[u8]) -> bool {
    raw.len() - cont_bytes(raw) + 2 > 1024
}

/// Continuation-byte count (bytes with `10xxxxxx`): the simple-key
/// budget counts characters, not bytes (libyaml's law).
fn cont_bytes(raw: &[u8]) -> usize {
    raw.iter().filter(|b| (*b & 0xC0) == 0x80).count()
}

fn hex4(raw: &[u8]) -> Option<u32> {
    if raw.len() < 4 {
        return None;
    }
    let mut cp: u32 = 0;
    for b in &raw[..4] {
        let d = match b {
            b'0'..=b'9' => u32::from(b - b'0'),
            b'a'..=b'f' => u32::from(b - b'a') + 10,
            b'A'..=b'F' => u32::from(b - b'A') + 10,
            _ => return None,
        };
        cp = (cp << 4) | d;
    }
    Some(cp)
}

/// The tape keeps RAW string spans (escapes untouched); decode the
/// JSON escape set into an owned `String`. The strict route has
/// already validated the grammar — only the eight simple escapes plus
/// `\uXXXX` with mandatory surrogate pairing — and the UTF-8 (the
/// strict face rejects ill-formed UTF-8 with its byte offset, pinned by
/// `strict_face_rejects_ill_formed_utf8` below), so the no-escape fast
/// path is a copy, not a re-validation: the validation pass was 17% of
/// the tree build on the 2.3 MB corpus (yeptris-rs#189).
fn decode_json_str(raw: &[u8]) -> String {
    if !raw.contains(&b'\\') {
        debug_assert!(std::str::from_utf8(raw).is_ok());
        // the strict-route tape validated the input's UTF-8 before any
        // record existed: the boundary's one unchecked conversion (its
        // contract is in ffi::validated_utf8) — a span that reaches
        // here is valid UTF-8 by construction. The debug_assert above
        // re-checks it on every debug-build parse.
        return ffi::validated_utf8(raw).to_owned();
    }
    let mut out = String::with_capacity(raw.len());
    let mut i = 0;
    while i < raw.len() {
        if raw[i] == b'\\' {
            i += 1;
            match raw.get(i) {
                Some(b'"') => out.push('"'),
                Some(b'\\') => out.push('\\'),
                Some(b'/') => out.push('/'),
                Some(b'b') => out.push('\u{8}'),
                Some(b'f') => out.push('\u{c}'),
                Some(b'n') => out.push('\n'),
                Some(b'r') => out.push('\r'),
                Some(b't') => out.push('\t'),
                Some(b'u') => match hex4(&raw[i + 1..]) {
                    Some(cp) => {
                        i += 4;
                        let cp = if (0xD800..=0xDBFF).contains(&cp) {
                            // the scanner guarantees a paired low
                            // surrogate; read it, defensively degrade
                            // to U+FFFD exactly like the engine
                            match raw.get(i + 1..i + 4) {
                                Some([b'\\', b'u', ..]) => match hex4(&raw[i + 3..]) {
                                    Some(lo) if (0xDC00..=0xDFFF).contains(&lo) => {
                                        i += 6;
                                        0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00)
                                    }
                                    _ => 0xFFFD,
                                },
                                _ => 0xFFFD,
                            }
                        } else if (0xDC00..=0xDFFF).contains(&cp) {
                            0xFFFD // lone low: unreachable on strict input
                        } else {
                            cp
                        };
                        out.push(char::from_u32(cp).unwrap_or('\u{FFFD}'));
                    }
                    None => return String::from_utf8_lossy(raw).into_owned(),
                },
                // the strict grammar admits nothing else
                _ => return String::from_utf8_lossy(raw).into_owned(),
            }
            i += 1;
            continue;
        }
        // copy the run to the next escape (or the end)
        let start = i;
        while i < raw.len() && raw[i] != b'\\' {
            i += 1;
        }
        match std::str::from_utf8(&raw[start..i]) {
            Ok(s) => out.push_str(s),
            Err(_) => out.push_str(&String::from_utf8_lossy(&raw[start..i])),
        }
    }
    out
}

/// Serialize a [`Value`] to canonical JSON: byte-minimal separators,
/// byte-stable, the engine's own spelling.
///
/// The writer route (yeptris-rs#104): a direct host walk emits the
/// engine's canonical JSON shape — always-quoted strings, the json-gem
/// float spell, `,`/`:` separators (the engine's compact face,
/// [`Spacing::Compact`]) — differentially pinned byte-for-byte against
/// that engine face in this module's tests, float digit runs excepted
/// (see [`write_json_float`]). The padded `", "`/`": "`
/// form the crate wrote through 0.6.110 is
/// [`serialize_with`]`(…, Spacing::Spaced)`.
///
/// The engine route stays for the corners JSON cannot spell: a
/// [`Value::Tagged`] anywhere (the engine quotes a tagged scalar's text
/// and refuses a tagged container), and a mapping key that is a
/// sequence or mapping (the engine refuses those too). Container trees
/// past the engine's 1000-frame build cap fail with
/// [`ErrorKind::Depth`], exactly as the engine route does.
///
/// A non-scalar root closes with one newline — the engine's root law
/// (writer.c), and the one byte serde_json's `to_string` does not
/// write: `serialize(&v) == serde_json::to_string(&v) + "\n"` for a
/// container root, byte-identical otherwise.
pub fn serialize(value: &Value) -> Result<String> {
    serialize_with(value, &SerializeOptions::new())
}

/// [`serialize`] with explicit separators.
pub fn serialize_with(value: &Value, options: &SerializeOptions) -> Result<String> {
    let mut out = Vec::with_capacity(256);
    // ONE walk (yeptris-rs#189): the tagged-value routing used to be a
    // separate full tree pass before this one — 11% of the dump on the
    // 2.3 MB corpus and, on a 21-node document, larger than the write
    // itself. The walk now reports the tagged value it trips over and
    // the engine route re-decides.
    // the separator setting dispatches ONCE, here: inside the walk it
    // is a const, so the compact form's one-byte push costs no branch
    let mut scratch = [0u8; SCRATCH_LEN];
    let walk = match options.spacing {
        Spacing::Compact => write_value::<false>(&mut out, value, 0, &mut scratch),
        Spacing::Spaced => write_value::<true>(&mut out, value, 0, &mut scratch),
    };
    match walk {
        Ok(()) => {}
        Err(Halt::Tagged) => return engine_serialize(value, options),
        // a tree deeper than the writer's cap: the tagged check runs
        // HERE, on the rare path only — a tagged value below the cap
        // hands the tree to the engine route exactly as before
        Err(Halt::Depth) if has_tagged(value) => return engine_serialize(value, options),
        Err(halt) => return Err(halt.into_error()),
    }
    // the engine's root law (writer.c): a non-scalar ROOT closes with
    // one newline; a scalar root rides bare
    if matches!(value, Value::Sequence(_) | Value::Mapping(_)) {
        out.push(b'\n');
    }
    String::from_utf8(out).map_err(|_| Error::from(ErrorKind::Internal))
}

/// The engine route: build the tree into a document, let the C writer
/// spell it. Owns every corner the host writer refuses.
fn engine_serialize(value: &Value, options: &SerializeOptions) -> Result<String> {
    let doc = emit::build_document(value)?;
    doc.serialize_json_string_with(options)
}

/// Serialize a [`Value`] as Ruby `JSON.generate` would with the default
/// [`GenerateOptions`]: compact bytes, NO trailing newline, non-finite
/// floats refused, nesting capped at Ruby's 100 (yeptris-rs#267).
pub fn generate(value: &Value) -> Result<String> {
    generate_with(value, &GenerateOptions::new())
}

/// [`generate`] with explicit [`GenerateOptions`] — Ruby
/// `JSON.generate(obj, opts)` parity (json gem 3.3.2): the formatting
/// strings (`indent`, `space`, `space_before`, `object_nl`,
/// `array_nl`), `ascii_only`, `script_safe`, `allow_nan` and
/// `max_nesting`.
///
/// One writer for every setting (the GemFmt context rides the
/// recursion); the byte output matches json gem 3.3.2 case for case
/// (pinned in the module tests against the gem's own outputs).
pub fn generate_with(value: &Value, options: &GenerateOptions) -> Result<String> {
    let fmt = GenFmt {
        indent: options.indent.as_bytes(),
        space: options.space.as_bytes(),
        space_before: options.space_before.as_bytes(),
        object_nl: options.object_nl.as_bytes(),
        array_nl: options.array_nl.as_bytes(),
        ascii_only: options.ascii_only,
        script_safe: options.script_safe,
        allow_nan: options.allow_nan,
        max_nesting: options.max_nesting,
    };
    let mut out = Vec::with_capacity(256);
    match write_value_gen(&mut out, value, 0, &fmt) {
        Ok(()) => {}
        Err(Halt::Tagged) => return Err(Error::not_representable("JSON")),
        Err(halt) => return Err(halt.into_error()),
    }
    // Ruby JSON.generate writes no trailing newline (the crate's
    // `serialize` root newline is its own historical law)
    String::from_utf8(out).map_err(|_| Error::from(ErrorKind::Internal))
}

/// The Ruby-parity generator's formatting context, borrowed from
/// [`GenerateOptions`].
struct GenFmt<'a> {
    indent: &'a [u8],
    space: &'a [u8],
    space_before: &'a [u8],
    object_nl: &'a [u8],
    array_nl: &'a [u8],
    ascii_only: bool,
    script_safe: bool,
    allow_nan: bool,
    max_nesting: usize,
}

impl GenFmt<'_> {
    fn indent_at(&self, out: &mut Vec<u8>, level: usize) {
        for _ in 0..level {
            out.extend_from_slice(self.indent);
        }
    }
}

/// The Ruby `JSON.generate` walk (json gem 3.3.2 generator.c emission
/// rules): object members carry `object_nl` + `indent * depth` before
/// every member and before the closing `}`; arrays carry `array_nl`
/// after `[`, after every `,` and before `]`; empty containers stay
/// `{}` / `[]`; `space_before` sits between key and `:`; `space` after
/// `:`.
fn write_value_gen(
    out: &mut Vec<u8>,
    v: &Value,
    depth: usize,
    fmt: &GenFmt<'_>,
) -> std::result::Result<(), Halt> {
    match v {
        Value::Null => out.extend_from_slice(b"null"),
        Value::Bool(true) => out.extend_from_slice(b"true"),
        Value::Bool(false) => out.extend_from_slice(b"false"),
        Value::Number(n) => write_number_gen(out, *n, fmt)?,
        Value::String(s) => write_json_str_gen(out, s, fmt),
        Value::Sequence(items) => {
            if depth >= WRITER_MAX_DEPTH {
                return Err(Halt::Depth);
            }
            // Ruby's generator cap: opening a container at level
            // depth + 1 fails when depth >= max_nesting
            if fmt.max_nesting != 0 && depth >= fmt.max_nesting {
                return Err(Halt::Nesting(depth + 1));
            }
            if items.is_empty() {
                out.extend_from_slice(b"[]");
                return Ok(());
            }
            out.push(b'[');
            if !fmt.array_nl.is_empty() {
                out.extend_from_slice(fmt.array_nl);
            }
            let child = depth + 1;
            for (i, item) in items.iter().enumerate() {
                if i > 0 {
                    out.push(b',');
                    if !fmt.array_nl.is_empty() {
                        out.extend_from_slice(fmt.array_nl);
                    }
                }
                if !fmt.array_nl.is_empty() && !fmt.indent.is_empty() {
                    fmt.indent_at(out, child);
                }
                write_value_gen(out, item, child, fmt)?;
            }
            if !fmt.array_nl.is_empty() {
                out.extend_from_slice(fmt.array_nl);
                if !fmt.indent.is_empty() {
                    fmt.indent_at(out, depth);
                }
            }
            out.push(b']');
        }
        Value::Mapping(map) => {
            if depth >= WRITER_MAX_DEPTH {
                return Err(Halt::Depth);
            }
            if fmt.max_nesting != 0 && depth >= fmt.max_nesting {
                return Err(Halt::Nesting(depth + 1));
            }
            if map.0.is_empty() {
                out.extend_from_slice(b"{}");
                return Ok(());
            }
            out.push(b'{');
            let child = depth + 1;
            for (i, (k, val)) in map.0.iter().enumerate() {
                if i > 0 {
                    out.push(b',');
                }
                if !fmt.object_nl.is_empty() {
                    out.extend_from_slice(fmt.object_nl);
                    if !fmt.indent.is_empty() {
                        fmt.indent_at(out, child);
                    }
                }
                match k {
                    Value::String(s) => write_json_str_gen(out, s, fmt),
                    Value::Number(n) => write_number_gen(out, *n, fmt)?,
                    Value::Null => out.extend_from_slice(b"null"),
                    Value::Bool(true) => out.extend_from_slice(b"true"),
                    Value::Bool(false) => out.extend_from_slice(b"false"),
                    // non-scalar keys have no JSON spelling (the
                    // engine build refuses them with a bare PARSE)
                    Value::Sequence(_) | Value::Mapping(_) => return Err(Halt::Parse),
                    Value::Tagged(_) => return Err(Halt::Tagged),
                }
                if !fmt.space_before.is_empty() {
                    out.extend_from_slice(fmt.space_before);
                }
                out.push(b':');
                if !fmt.space.is_empty() {
                    out.extend_from_slice(fmt.space);
                }
                write_value_gen(out, val, child, fmt)?;
            }
            if !fmt.object_nl.is_empty() {
                out.extend_from_slice(fmt.object_nl);
                if !fmt.indent.is_empty() {
                    fmt.indent_at(out, depth);
                }
            }
            out.push(b'}');
        }
        Value::Tagged(_) => return Err(Halt::Tagged),
    }
    Ok(())
}

/// One number under the Ruby generator's non-finite policy.
fn write_number_gen(
    out: &mut Vec<u8>,
    n: Number,
    fmt: &GenFmt<'_>,
) -> std::result::Result<(), Halt> {
    match n {
        Number::F64(x) if !x.is_finite() => {
            if !fmt.allow_nan {
                let word = if x.is_nan() {
                    "NaN"
                } else if x > 0.0 {
                    "Infinity"
                } else {
                    "-Infinity"
                };
                return Err(Halt::NonFinite(word));
            }
            if x.is_nan() {
                out.extend_from_slice(b"NaN");
            } else if x > 0.0 {
                out.extend_from_slice(b"Infinity");
            } else {
                out.extend_from_slice(b"-Infinity");
            }
            Ok(())
        }
        // finite numbers: the crate's one spelling (ints straight
        // digits, floats through the short float writer)
        _ => {
            write_number(out, n);
            Ok(())
        }
    }
}

/// The Ruby-parity string writer: the crate's JSON escapes plus
/// `ascii_only` (every non-ASCII code point as lowercase `\uXXXX`,
/// surrogate pairs above U+FFFF) and `script_safe` (a `<` opening an
/// unsafe HTML sequence — `<!--`, `<script`, `</script`, the tag names
/// case-insensitive — as `\u003c`, json 3.3.2's own rule).
fn write_json_str_gen(out: &mut Vec<u8>, s: &str, fmt: &GenFmt<'_>) {
    out.push(b'"');
    write_str_body_gen(out, s, fmt);
    out.push(b'"');
}

fn write_str_body_gen(out: &mut Vec<u8>, s: &str, fmt: &GenFmt<'_>) {
    let b = s.as_bytes();
    let n = b.len();
    let mut i = 0usize;
    let mut start = 0usize;
    while i < n {
        let c = b[i];
        let escape = c < 0x20
            || c == b'"'
            || c == b'\\'
            || (fmt.ascii_only && c >= 0x80)
            || (fmt.script_safe && c == b'<');
        if !escape {
            i += 1;
            continue;
        }
        if start < i {
            out.extend_from_slice(&b[start..i]);
        }
        match c {
            b'"' => {
                out.extend_from_slice(b"\\\"");
                i += 1;
            }
            b'\\' => {
                out.extend_from_slice(b"\\\\");
                i += 1;
            }
            0x08 => {
                out.extend_from_slice(b"\\b");
                i += 1;
            }
            0x09 => {
                out.extend_from_slice(b"\\t");
                i += 1;
            }
            0x0a => {
                out.extend_from_slice(b"\\n");
                i += 1;
            }
            0x0c => {
                out.extend_from_slice(b"\\f");
                i += 1;
            }
            0x0d => {
                out.extend_from_slice(b"\\r");
                i += 1;
            }
            c if c < 0x20 => {
                push_u_escape(out, u32::from(c));
                i += 1;
            }
            b'<' if fmt.script_safe => {
                if unsafe_html_tag(&b[i..]) {
                    out.extend_from_slice(b"\\u003c");
                } else {
                    out.push(b'<');
                }
                i += 1;
            }
            _ => {
                // a non-ASCII code point under ascii_only (the input
                // is a valid UTF-8 &str, so the char decodes)
                let ch = s[i..].chars().next().expect("a char starts here");
                let cp = u32::from(ch);
                if cp <= 0xFFFF {
                    push_u_escape(out, cp);
                } else {
                    let x = cp - 0x10000;
                    push_u_escape(out, 0xD800 + (x >> 10));
                    push_u_escape(out, 0xDC00 + (x & 0x3FF));
                }
                i += ch.len_utf8();
            }
        }
        start = i;
    }
    if start < n {
        out.extend_from_slice(&b[start..]);
    }
}

/// `\uXXXX`, lowercase hex (Ruby's escape spelling).
fn push_u_escape(out: &mut Vec<u8>, cp: u32) {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    out.extend_from_slice(b"\\u");
    out.push(HEX[((cp >> 12) & 0xF) as usize]);
    out.push(HEX[((cp >> 8) & 0xF) as usize]);
    out.push(HEX[((cp >> 4) & 0xF) as usize]);
    out.push(HEX[(cp & 0xF) as usize]);
}

/// json 3.3.2's `script_safe` trigger at a string's `<`: an unsafe HTML
/// opening — `<!--`, or `</script`, or `<script` (the tag names
/// compared case-insensitively; the `<!--` marker case-exact, as in
/// generator.c).
fn unsafe_html_tag(rest: &[u8]) -> bool {
    if rest.len() < 4 {
        return false;
    }
    if rest.starts_with(b"<!--") {
        return true;
    }
    let lower = |b: u8| b.to_ascii_lowercase();
    if rest.len() >= 8
        && rest[..8]
            .iter()
            .map(|&b| lower(b))
            .eq(b"</script".iter().copied())
    {
        return true;
    }
    if rest.len() >= 7
        && rest[..7]
            .iter()
            .map(|&b| lower(b))
            .eq(b"<script".iter().copied())
    {
        return true;
    }
    false
}

/// The walk's halt, as a CODE: a tagged value is not an error at all,
/// it is the hand-off to the engine route (which owns its spelling), and
/// the two real refusals are kinds. An [`Error`] is 32 bytes (an
/// `Option<String>` message rides in it) — returning one through every
/// frame of the recursion made the walk's `Result` an out-param, which
/// was 10% of the dump on the 185 KB corpus (yeptris-rs#189); the
/// boundary builds the error once instead.
enum Halt {
    Depth,
    Parse,
    Tagged,
    /// The Ruby generator `max_nesting` cap: the container's level
    /// (1-based) that crossed the cap.
    Nesting(usize),
    /// A non-finite float under `allow_nan: false`: the literal spelling
    /// Ruby names in its message (`NaN`, `Infinity`, `-Infinity`).
    NonFinite(&'static str),
}

impl Halt {
    fn into_error(self) -> Error {
        match self {
            Halt::Depth => ErrorKind::Depth.into(),
            Halt::Parse => ErrorKind::Parse.into(),
            // the hand-off is consumed by `serialize_with`
            Halt::Tagged => ErrorKind::Internal.into(),
            Halt::Nesting(level) => Error::with_message(
                ErrorKind::Depth,
                format!(
                    "nesting of {} is too deep. Did you try to serialize objects with circular references?",
                    level
                ),
            ),
            Halt::NonFinite(word) => Error::with_message(
                ErrorKind::NotRepresentable,
                format!("{} not allowed in JSON", word),
            ),
        }
    }
}

/// Any [`Value::Tagged`] anywhere in the tree (iterative: the check
/// must survive host-built trees deeper than the writer's cap). Only
/// the writer's Depth path calls it — the common case tripped over the
/// tag inside the write walk itself.
fn has_tagged(value: &Value) -> bool {
    let mut stack = vec![value];
    while let Some(v) = stack.pop() {
        match v {
            Value::Tagged(_) => return true,
            Value::Sequence(items) => stack.extend(items.iter()),
            Value::Mapping(map) => {
                for (k, v) in &map.0 {
                    stack.push(k);
                    stack.push(v);
                }
            }
            _ => {}
        }
    }
    false
}

/// The engine build's frame cap (dom.h YEP_DOM_MAX_DEPTH): entering
/// container level 1000 fails the build with DEPTH, message-less.
const WRITER_MAX_DEPTH: usize = 999;

/// `SPACED` is the separator setting, folded in at the single dispatch
/// in [`serialize_with`]: the compact form stays a one-byte push and the
/// padded form a two-byte copy, neither costing a branch per node.
///
/// `scratch` is the one per-call stack buffer the fused piece writes
/// share (see [`write_pair_fast`]): a short escape-free piece lands in
/// it whole and reaches the output in a single append.
fn write_value<const SPACED: bool>(
    out: &mut Vec<u8>,
    v: &Value,
    depth: usize,
    scratch: &mut [u8; SCRATCH_LEN],
) -> std::result::Result<(), Halt> {
    macro_rules! item_sep {
        () => {
            if SPACED {
                out.extend_from_slice(b", ");
            } else {
                out.push(b',');
            }
        };
    }
    macro_rules! key_sep {
        () => {
            if SPACED {
                out.extend_from_slice(b": ");
            } else {
                out.push(b':');
            }
        };
    }
    match v {
        Value::Null => out.extend_from_slice(b"null"),
        Value::Bool(true) => out.extend_from_slice(b"true"),
        Value::Bool(false) => out.extend_from_slice(b"false"),
        Value::Number(n) => write_number(out, *n),
        Value::String(s) => write_json_str(out, s),
        Value::Sequence(items) => {
            if depth >= WRITER_MAX_DEPTH {
                return Err(Halt::Depth);
            }
            out.push(b'[');
            for (i, item) in items.iter().enumerate() {
                // an escape-free short string lands with its separator
                // in one append
                if let Value::String(s) = item {
                    if write_str_item_fast::<SPACED>(out, i > 0, s, scratch) {
                        continue;
                    }
                }
                if i > 0 {
                    item_sep!();
                }
                write_value::<SPACED>(out, item, depth + 1, scratch)?;
            }
            out.push(b']');
        }
        Value::Mapping(map) => {
            if depth >= WRITER_MAX_DEPTH {
                return Err(Halt::Depth);
            }
            out.push(b'{');
            for (i, (k, val)) in map.0.iter().enumerate() {
                // the dominant JSON shape rides fused delimiters: a
                // string key against a string value writes its
                // punctuation in the same copies as its content, three
                // writes instead of six per pair (yeptris-rs#189 — the
                // per-string write overhead was the medium dump's whole
                // remaining gap)
                if let (Value::String(key), Value::String(text)) = (k, val) {
                    if !write_pair_fast::<SPACED>(out, i > 0, key, text, scratch) {
                        if i > 0 {
                            if SPACED {
                                out.extend_from_slice(b", \"");
                            } else {
                                out.extend_from_slice(b",\"");
                            }
                        } else {
                            out.push(b'"');
                        }
                        write_str_body(out, key);
                        if SPACED {
                            out.extend_from_slice(b"\": \"");
                        } else {
                            out.extend_from_slice(b"\":\"");
                        }
                        write_str_body(out, text);
                        out.push(b'"');
                    }
                    continue;
                }
                // string key against an integer, or any other value:
                // the key (and its separator) rides the scratch buffer
                if let Value::String(key) = k {
                    if let Value::Number(n) = val {
                        if write_key_number_fast::<SPACED>(out, i > 0, key, *n, scratch) {
                            continue;
                        }
                    }
                    if write_key_only_fast::<SPACED>(out, i > 0, key, scratch) {
                        write_value::<SPACED>(out, val, depth + 1, scratch)?;
                        continue;
                    }
                }
                if i > 0 {
                    item_sep!();
                }
                match k {
                    Value::String(s) => write_json_str(out, s),
                    Value::Number(n) => write_number(out, *n),
                    Value::Null => out.extend_from_slice(b"null"),
                    Value::Bool(true) => out.extend_from_slice(b"true"),
                    Value::Bool(false) => out.extend_from_slice(b"false"),
                    // non-scalar keys have no JSON spelling (the
                    // engine build refuses them with a bare PARSE)
                    Value::Sequence(_) | Value::Mapping(_) => return Err(Halt::Parse),
                    Value::Tagged(_) => return Err(Halt::Tagged),
                }
                key_sep!();
                write_value::<SPACED>(out, val, depth + 1, scratch)?;
            }
            out.push(b'}');
        }
        // the engine route owns a tagged value's spelling
        Value::Tagged(_) => return Err(Halt::Tagged),
    }
    Ok(())
}

/// Scratch capacity for the fused piece writes: a string–string pair, a
/// quoted string item, or a leading `"key":` that fits is spelled whole
/// in this buffer and reaches the output in ONE append instead of the
/// three-to-five writes a piece-per-append walk paid (yeptris-rs#256).
const SCRATCH_LEN: usize = 128;

/// Append `src` to the scratch buffer when it holds no JSON escape
/// (control byte, `"` or `\`). `false` leaves `*at` untouched and the
/// caller's escaping writer owns the piece.
#[inline(always)]
fn copy_clean(scratch: &mut [u8; SCRATCH_LEN], at: &mut usize, src: &[u8]) -> bool {
    let n = src.len();
    let mut i = 0usize;
    let mut o = *at;
    if o + n > SCRATCH_LEN {
        return false;
    }
    while i + 8 <= n {
        let w = u64::from_le_bytes(src[i..i + 8].try_into().expect("8 bytes"));
        if word_needs_escape(w) {
            break;
        }
        scratch[o..o + 8].copy_from_slice(&src[i..i + 8]);
        i += 8;
        o += 8;
    }
    while i < n {
        let c = src[i];
        if c < 0x20 || c == b'"' || c == b'\\' {
            return false;
        }
        scratch[o] = c;
        i += 1;
        o += 1;
    }
    *at = o;
    true
}

/// The mapping prefix (separator + `"key":`) in the scratch buffer;
/// `None` when the key is not escape-free or does not fit (nothing
/// reaches `out`). Shared by the pair, integer and plain-key paths.
#[inline(always)]
fn scratch_key_prefix<const SPACED: bool>(
    scratch: &mut [u8; SCRATCH_LEN],
    not_first: bool,
    key: &str,
) -> Option<usize> {
    let need = key.len() + 6; // sep ≤2, two quotes, colon, ≤1 space
    if need > SCRATCH_LEN {
        return None;
    }
    let mut n = 0usize;
    if not_first {
        scratch[n] = b',';
        n += 1;
        if SPACED {
            scratch[n] = b' ';
            n += 1;
        }
    }
    scratch[n] = b'"';
    n += 1;
    if !copy_clean(scratch, &mut n, key.as_bytes()) {
        return None;
    }
    scratch[n] = b'"';
    scratch[n + 1] = b':';
    n += 2;
    if SPACED {
        scratch[n] = b' ';
        n += 1;
    }
    Some(n)
}

/// The mapping pair's leading separator + `"key":` in one append.
/// `false` (nothing written) when the key is not escape-free or does
/// not fit — the general path writes it instead.
#[inline]
fn write_key_only_fast<const SPACED: bool>(
    out: &mut Vec<u8>,
    not_first: bool,
    key: &str,
    scratch: &mut [u8; SCRATCH_LEN],
) -> bool {
    let Some(n) = scratch_key_prefix::<SPACED>(scratch, not_first, key) else {
        return false;
    };
    out.extend_from_slice(&scratch[..n]);
    true
}

/// A whole string–string mapping pair (`,"k":"v"`) in one append when
/// both strings are escape-free and the pair fits the scratch buffer.
#[inline]
fn write_pair_fast<const SPACED: bool>(
    out: &mut Vec<u8>,
    not_first: bool,
    key: &str,
    text: &str,
    scratch: &mut [u8; SCRATCH_LEN],
) -> bool {
    let need = key.len() + text.len() + 8; // sep ≤2, 4 quotes, colon, ≤1 space
    if need > SCRATCH_LEN {
        return false;
    }
    let Some(mut n) = scratch_key_prefix::<SPACED>(scratch, not_first, key) else {
        return false;
    };
    scratch[n] = b'"';
    n += 1;
    if !copy_clean(scratch, &mut n, text.as_bytes()) {
        return false;
    }
    scratch[n] = b'"';
    n += 1;
    out.extend_from_slice(&scratch[..n]);
    true
}

/// A string key against an integer value (`,"k":42`) in one append.
/// Floats decline (the scratch path has no float spelling).
#[inline]
fn write_key_number_fast<const SPACED: bool>(
    out: &mut Vec<u8>,
    not_first: bool,
    key: &str,
    num: Number,
    scratch: &mut [u8; SCRATCH_LEN],
) -> bool {
    let need = key.len() + 32; // sep ≤2, 2 quotes, colon, ≤1 space, ≤21 digits
    if need > SCRATCH_LEN {
        return false;
    }
    let mut digits = [0u8; 24];
    let dstart = match num {
        Number::I64(v) => {
            if v < 0 {
                let s = 24 - write_u64(&mut digits, v.unsigned_abs()).len();
                digits[s - 1] = b'-';
                s - 1
            } else {
                24 - write_u64(&mut digits, v as u64).len()
            }
        }
        Number::U64(v) => 24 - write_u64(&mut digits, v).len(),
        Number::F64(_) => return false,
    };
    let Some(mut n) = scratch_key_prefix::<SPACED>(scratch, not_first, key) else {
        return false;
    };
    let digits = &digits[dstart..];
    scratch[n..n + digits.len()].copy_from_slice(digits);
    n += digits.len();
    out.extend_from_slice(&scratch[..n]);
    true
}

/// A sequence's string item (`,"s"`) in one append when escape-free and
/// short enough for the scratch buffer.
#[inline]
fn write_str_item_fast<const SPACED: bool>(
    out: &mut Vec<u8>,
    not_first: bool,
    s: &str,
    scratch: &mut [u8; SCRATCH_LEN],
) -> bool {
    let need = s.len() + 4; // sep ≤2, two quotes
    if need > SCRATCH_LEN {
        return false;
    }
    let mut n = 0usize;
    if not_first {
        scratch[n] = b',';
        n += 1;
        if SPACED {
            scratch[n] = b' ';
            n += 1;
        }
    }
    scratch[n] = b'"';
    n += 1;
    if !copy_clean(scratch, &mut n, s.as_bytes()) {
        return false;
    }
    scratch[n] = b'"';
    n += 1;
    out.extend_from_slice(&scratch[..n]);
    true
}

/// Integers write their digits straight into a stack buffer: `write!`
/// reaches them through `io::Write`'s adapter and `Display`'s formatter
/// per value, which was 2x the cost of the digits themselves
/// (yeptris-rs#189: 0.28 ms -> 0.14 ms over the corpus's 20 001 ints).
fn write_number(out: &mut Vec<u8>, n: Number) {
    let mut buf = [0u8; 24]; // 20 digits + sign, i64::MIN's width
    match n {
        Number::I64(v) => {
            if v < 0 {
                // the digits land at the buffer's end; one slot in front
                // of them takes the sign (20 digits max, 24 available)
                let start = 24 - write_u64(&mut buf, v.unsigned_abs()).len();
                buf[start - 1] = b'-';
                out.extend_from_slice(&buf[start - 1..]);
            } else {
                out.extend_from_slice(write_u64(&mut buf, v as u64));
            }
        }
        Number::U64(v) => {
            let digits = write_u64(&mut buf, v);
            out.extend_from_slice(digits);
        }
        Number::F64(x) => write_json_float(out, x),
    }
}

/// The two-digit table: one `% 100` / `/ 100` step spills two decimal
/// digits, halving the divide chain of the one-digit loop.
const DIGIT_PAIRS: &[u8; 200] = b"0001020304050607080910111213141516171819\
2021222324252627282930313233343536373839\
4041424344454647484950515253545556575859\
6061626364656667686970717273747576777879\
8081828384858687888990919293949596979899";

/// `v`'s decimal digits, written at the END of `buf`; returns the slice
/// they occupy (little-endian-free, no heap).
fn write_u64(buf: &mut [u8; 24], mut v: u64) -> &[u8] {
    let mut i = buf.len();
    while v >= 100 {
        let pair = usize::from((v % 100) as u8) * 2;
        v /= 100;
        i -= 2;
        buf[i] = DIGIT_PAIRS[pair];
        buf[i + 1] = DIGIT_PAIRS[pair + 1];
    }
    if v < 10 {
        i -= 1;
        buf[i] = b'0' + v as u8;
    } else {
        let pair = (v as usize) * 2;
        i -= 2;
        buf[i] = DIGIT_PAIRS[pair];
        buf[i + 1] = DIGIT_PAIRS[pair + 1];
    }
    &buf[i..]
}

/// The engine's canonical JSON escaping (emit_dq_json): the named
/// controls, `\"`, `\\`, `\u00xx` for the other C0 bytes, raw UTF-8
/// through untouched.
fn write_json_str(out: &mut Vec<u8>, s: &str) {
    out.push(b'"');
    write_str_body(out, s);
    out.push(b'"');
}

/// A JSON string's escaped CONTENT, without its quotes — the fused
/// mapping-pair path writes the quotes with the surrounding punctuation.
///
/// The scan proves 8 bytes at a time escape-free (SWAR): a C0 control
/// (`< 0x20`), `"` or `\` in the word drops it to the byte loop, which
/// also copies the running slice. On the 2.3 MB corpus this scan was the
/// dump's largest leaf before the word-at-a-time pass (yeptris-rs#256).
fn write_str_body(out: &mut Vec<u8>, s: &str) {
    let b = s.as_bytes();
    let n = b.len();
    let mut start = 0usize;
    let mut i = 0usize;
    loop {
        // word-at-a-time: skip whole 8-byte chunks with no escape
        while i + 8 <= n {
            let w = u64::from_le_bytes(b[i..i + 8].try_into().expect("8 bytes"));
            if word_needs_escape(w) {
                break;
            }
            i += 8;
        }
        // byte scan to the next escape (or the end)
        let mut escaped = false;
        while i < n {
            let c = b[i];
            if c >= 0x20 && c != b'"' && c != b'\\' {
                i += 1;
                continue;
            }
            if start < i {
                out.extend_from_slice(&b[start..i]);
            }
            match c {
                b'"' => out.extend_from_slice(b"\\\""),
                b'\\' => out.extend_from_slice(b"\\\\"),
                0x08 => out.extend_from_slice(b"\\b"),
                0x09 => out.extend_from_slice(b"\\t"),
                0x0a => out.extend_from_slice(b"\\n"),
                0x0c => out.extend_from_slice(b"\\f"),
                0x0d => out.extend_from_slice(b"\\r"),
                _ => {
                    // the other C0 controls ride \u00xx
                    const HEX: &[u8; 16] = b"0123456789abcdef";
                    out.extend_from_slice(b"\\u00");
                    out.push(HEX[usize::from(c >> 4)]);
                    out.push(HEX[usize::from(c & 0xf)]);
                }
            }
            i += 1;
            start = i;
            escaped = true;
            break;
        }
        if !escaped {
            break;
        }
    }
    if start < n {
        out.extend_from_slice(&b[start..]);
    }
}

/// Whether a little-endian 8-byte word holds a byte JSON must escape:
/// a C0 control (`b & 0xE0 == 0`), `"` or `\`. A UTF-8 high byte keeps
/// bit 7 set, so the control mask never matches one. The zero-byte
/// trick can only over-report (a borrow out of a zero byte), which
/// merely sends the word down the byte loop — never a missed escape.
#[inline(always)]
fn word_needs_escape(w: u64) -> bool {
    const LO: u64 = 0x0101_0101_0101_0101;
    const HI: u64 = 0x8080_8080_8080_8080;
    let ctrl = w & 0xE0E0_E0E0_E0E0_E0E0;
    let quote = w ^ 0x2222_2222_2222_2222;
    let back = w ^ 0x5C5C_5C5C_5C5C_5C5C;
    let zero = (ctrl.wrapping_sub(LO) & !ctrl)
        | (quote.wrapping_sub(LO) & !quote)
        | (back.wrapping_sub(LO) & !back);
    (zero & HI) != 0
}

/// A `fmt::Write` over a stack buffer: `{:e}`'s digits with no heap in
/// the loop (the float spell used to pay a `String` per float plus a
/// `Vec` for the digit collect).
struct DigitsFmt<'a> {
    buf: &'a mut [u8; 40],
    len: usize,
}

impl std::fmt::Write for DigitsFmt<'_> {
    fn write_str(&mut self, s: &str) -> std::fmt::Result {
        let end = self.len + s.len();
        self.buf[self.len..end].copy_from_slice(s.as_bytes());
        self.len = end;
        Ok(())
    }
}

/// The engine's JSON float spell (`yep_d2s_json`, the json-gem fpconv
/// shape — yeptris#651), over Rust's shortest round-trip digits:
///
/// - non-finite values ride QUOTED as the core-schema words (no JSON
///   infinity), exactly as the emitter's float arm spells them;
/// - zero is `0.0` / `-0.0` (the sign survives);
/// - integral magnitudes under 1e15 are plain digits + `.0`;
/// - magnitudes down to 1e-7-scale plain decimals stay decimal;
/// - everything else is `d.ddde±XX`, two exponent digits minimum
///   (`1e-15`, `1.5e+15`, `1e+100`).
///
/// The digits are Rust's shortest round-trip run; the engine's
/// `yep_d2s_json` writes grisu2's, which is one digit longer on a small
/// fraction of doubles. Same window, same value, occasionally a
/// different digit count — pinned by
/// `float_windows_match_the_engine_save_the_digit_run`.
fn write_json_float(out: &mut Vec<u8>, x: f64) {
    if x.is_nan() {
        out.extend_from_slice(b"\".nan\"");
        return;
    }
    if x.is_infinite() {
        out.extend_from_slice(if x > 0.0 { b"\".inf\"" } else { b"\"-.inf\"" });
        return;
    }
    if x.is_sign_negative() {
        out.push(b'-');
    }
    let ax = x.abs();
    if ax == 0.0 {
        out.extend_from_slice(b"0.0");
        return;
    }
    // "d[.ddd]e<exp>": the shortest round-trip digits, exponent unpadded.
    // value = 0.digits × 10^k; the fpconv branches key on its own
    // K = k - ndigits and |exp| = |k - 1|
    let mut buf = [0u8; 40];
    let mut fmt_buf = DigitsFmt {
        buf: &mut buf,
        len: 0,
    };
    let _ = write!(&mut fmt_buf, "{:e}", ax); // LowerExp: always "d.ddde<exp>"
    let sci = &fmt_buf.buf[..fmt_buf.len];
    let e_at = sci
        .iter()
        .position(|&c| c == b'e')
        .expect("LowerExp writes an exponent");
    let exp: i32 = std::str::from_utf8(&sci[e_at + 1..])
        .expect("the exponent is ASCII")
        .parse()
        .expect("LowerExp exponent is an integer");
    // the mantissa's digits, the dot dropped
    let mut digits = [0u8; 24];
    let mut nd = 0usize;
    for &c in &sci[..e_at] {
        if c != b'.' {
            digits[nd] = c;
            nd += 1;
        }
    }
    let ndigits = nd as i32;
    let k = exp + 1; // the decimal point sits after k digits
    let fp_k = k - ndigits;
    if fp_k >= 0 && exp.abs() < 15 {
        out.extend_from_slice(&digits[..nd]);
        for _ in 0..fp_k {
            out.push(b'0');
        }
        out.extend_from_slice(b".0");
        return;
    }
    if fp_k < 0 && (fp_k > -7 || exp.abs() < 10) {
        // the decimal point sits exactly k digits in
        if k <= 0 {
            out.extend_from_slice(b"0.");
            for _ in 0..(-k) {
                out.push(b'0');
            }
            out.extend_from_slice(&digits[..nd]);
        } else {
            out.extend_from_slice(&digits[..k as usize]);
            out.push(b'.');
            out.extend_from_slice(&digits[k as usize..nd]);
        }
        return;
    }
    // scientific: d[.ddd]e±XX, two exponent digits minimum
    out.push(digits[0]);
    if ndigits > 1 {
        out.push(b'.');
        out.extend_from_slice(&digits[1..nd]);
    }
    out.push(b'e');
    out.push(if exp < 0 { b'-' } else { b'+' });
    let mut e = exp.unsigned_abs();
    let mut wrote_cent = false;
    if e > 99 {
        let cent = e / 100;
        out.push(b'0' + cent as u8);
        e -= cent * 100;
        wrote_cent = true;
    }
    if e > 9 {
        let dec = e / 10;
        out.push(b'0' + dec as u8);
        e -= dec * 10;
    } else if wrote_cent {
        out.push(b'0');
    }
    out.push(b'0' + (e % 10) as u8);
}

/// Deserialize `T` from JSON text (serde over the engine's JSON face).
pub fn from_str<T: DeserializeOwned>(s: &str) -> std::result::Result<T, crate::DeserError> {
    from_slice(s.as_bytes())
}

/// Byte form of [`from_str`].
pub fn from_slice<T: DeserializeOwned>(s: &[u8]) -> std::result::Result<T, crate::DeserError> {
    let value = parse_bytes(s)?;
    crate::de::from_value(&value)
}

/// Serialize `T` to canonical JSON text (byte-minimal separators).
pub fn to_string<T: Serialize + ?Sized>(value: &T) -> Result<String> {
    serialize(&crate::ser::to_value(value).map_err(|_| ErrorKind::Arg)?)
}

/// [`to_string`] with explicit separators.
pub fn to_string_with<T: Serialize + ?Sized>(
    value: &T,
    options: &SerializeOptions,
) -> Result<String> {
    serialize_with(
        &crate::ser::to_value(value).map_err(|_| ErrorKind::Arg)?,
        options,
    )
}

/// [`from_str`] with the Ruby [`ParseOptions`] surface
/// (yeptris-rs#267).
pub fn from_str_with<T: DeserializeOwned>(
    s: &str,
    options: &ParseOptions,
) -> std::result::Result<T, crate::DeserError> {
    from_slice_with(s.as_bytes(), options)
}

/// The byte form of [`from_str_with`].
pub fn from_slice_with<T: DeserializeOwned>(
    s: &[u8],
    options: &ParseOptions,
) -> std::result::Result<T, crate::DeserError> {
    let value = parse_bytes_with(s, options)?;
    crate::de::from_value(&value)
}

/// Serialize a serde value as Ruby `JSON.generate` would with explicit
/// [`GenerateOptions`] (yeptris-rs#267).
pub fn to_string_generate_with<T: Serialize + ?Sized>(
    value: &T,
    options: &GenerateOptions,
) -> Result<String> {
    generate_with(
        &crate::ser::to_value(value).map_err(|_| ErrorKind::Arg)?,
        options,
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    /// The engine route (the DOM build + the engine's JSON emit) —
    /// the differential reference the writer is pinned against, at BOTH
    /// separator settings: the compact face (`yeptris_serialize_json_ex`,
    /// the default) and the padded one (`yeptris_serialize_json`).
    fn engine_serialize(value: &Value, spacing: Spacing) -> Result<String> {
        let doc = emit::build_document(value)?;
        doc.serialize_json_string_with(&SerializeOptions::new().spacing(spacing))
    }

    /// Byte equality of the writer route against the engine route:
    /// every accepted shape spells identically, every refusal carries
    /// the same kind.
    fn pin(value: Value) {
        for spacing in [Spacing::Compact, Spacing::Spaced] {
            let mine = serialize_with(&value, &SerializeOptions::new().spacing(spacing));
            let engine = engine_serialize(&value, spacing);
            match (mine, engine) {
                (Ok(a), Ok(b)) => assert_eq!(a, b, "writer drift on {value:?} ({spacing:?})"),
                (Err(a), Err(b)) => {
                    assert_eq!(a.kind(), b.kind(), "error drift on {value:?} ({spacing:?})")
                }
                (a, b) => panic!(
                    "verdict drift on {value:?} ({spacing:?}): writer {a:?} vs engine {:?}",
                    b.map(|_| "ok".to_owned())
                ),
            }
        }
    }

    #[test]
    fn writer_matches_engine_on_scalars_and_edges() {
        pin(Value::Null);
        pin(Value::Bool(true));
        pin(Value::Bool(false));
        pin(Value::Number(Number::I64(0)));
        pin(Value::Number(Number::I64(i64::MIN)));
        pin(Value::Number(Number::U64(u64::MAX)));
        pin(Value::String(String::new()));
        pin(Value::String("null".into()));
        pin(Value::String("a\"b\\c\n\t\u{1}\u{1f}".into()));
        pin(Value::String("héllo wörld ✓ 日本語 🎉".into()));
        pin(Value::Sequence(vec![]));
        pin(Value::Mapping(Mapping::new()));
        pin(Value::Sequence(vec![
            Value::Sequence(vec![]),
            Value::Mapping(Mapping::new()),
            Value::Number(Number::I64(-42)),
            Value::String("tab\tstr".into()),
        ]));
    }

    /// The escape scanner's word-at-a-time fast path against the engine
    /// route (yeptris-rs#256): every length through the 8-byte word
    /// boundary with a `"`, `\`, C0 control, newline, or multi-byte
    /// scalar inserted at every position must spell byte-identically —
    /// a missed escape at a word edge would print the raw byte here.
    #[test]
    fn writer_matches_engine_on_escape_positions() {
        let nasties = ["\"", "\\", "\u{1f}", "\n", "é", "🎉"];
        for len in 0..=33usize {
            let base = "a".repeat(len);
            pin(Value::String(base.clone()));
            for nasty in nasties {
                for pos in 0..=len {
                    let mut s = base.clone();
                    s.insert_str(pos, nasty);
                    pin(Value::String(s));
                }
            }
        }
        // the long-string lane: escapes deep inside, on and off the
        // word grid
        let long = "x".repeat(100);
        for pos in [0usize, 7, 8, 9, 63, 64, 65, 99, 100] {
            let mut s = long.clone();
            s.insert_str(pos, "\u{1}\"\\");
            pin(Value::String(s));
        }
        // a value whose escape sits in the mapping-pair fused path
        let mut m = Mapping::new();
        m.insert(
            Value::String("ke\"y".into()),
            Value::String("va\nlue\\tail".into()),
        );
        pin(Value::Mapping(m));
    }

    /// The two-digit digit table against the engine's printer at every
    /// boundary the table steps over (99/100, the pair carries, the
    /// signed and unsigned limits).
    #[test]
    fn writer_matches_engine_on_integer_digits() {
        for v in [
            0i64,
            1,
            9,
            10,
            99,
            100,
            101,
            999,
            1000,
            1001,
            9999,
            10000,
            99_999,
            100_000,
            9_999_999_999_999_999,
            1_000_000_000_000_000_000,
            i64::MAX,
            i64::MIN,
            -1,
            -9,
            -10,
            -99,
            -100,
            -1001,
            -99_999,
            -1_000_000_000_000_000_000,
        ] {
            pin(Value::Number(Number::I64(v)));
        }
        for v in [
            0u64,
            99,
            100,
            101,
            9_999_999_999_999_999_999,
            10_000_000_000_000_000_000,
            u64::MAX - 1,
            u64::MAX,
        ] {
            pin(Value::Number(Number::U64(v)));
        }
    }

    /// The duplicate-key fold with the string fast path and the derived
    /// equality fallback: the first position holds the last value.
    #[test]
    fn mapping_insert_folds_duplicate_keys_by_type() {
        let mut m = Mapping::new();
        m.insert(Value::String("k".into()), Value::Number(Number::I64(1)));
        m.insert(Value::String("k".into()), Value::Number(Number::I64(2)));
        m.insert(Value::Number(Number::I64(7)), Value::Bool(true));
        m.insert(Value::Number(Number::I64(7)), Value::Bool(false));
        m.insert(Value::Bool(true), Value::Null);
        m.insert(Value::Bool(true), Value::Number(Number::I64(3)));
        m.insert(Value::Null, Value::String("x".into()));
        m.insert(Value::Null, Value::String("y".into()));
        m.insert(Value::String("z".into()), Value::Bool(true));
        assert_eq!(m.0.len(), 5);
        assert_eq!(m.0[0].0, Value::String("k".into()));
        assert_eq!(m.0[0].1, Value::Number(Number::I64(2)));
        assert_eq!(m.0[1].0, Value::Number(Number::I64(7)));
        assert_eq!(m.0[1].1, Value::Bool(false));
        assert_eq!(m.0[2].0, Value::Bool(true));
        assert_eq!(m.0[2].1, Value::Number(Number::I64(3)));
        assert_eq!(m.0[3].0, Value::Null);
        assert_eq!(m.0[3].1, Value::String("y".into()));
        assert_eq!(m.0[4].0, Value::String("z".into()));
        assert_eq!(
            m.get(&Value::String("k".into())),
            Some(&Value::Number(Number::I64(2)))
        );
    }

    /// The JSON parse route's duplicate-key fold through the tape
    /// builder: first position, last value.
    #[test]
    fn json_parse_folds_duplicate_keys() {
        let v = parse(r#"{"a":1,"b":2,"a":3}"#).expect("parse");
        let Value::Mapping(m) = v else {
            panic!("expected a mapping, got {v:?}");
        };
        assert_eq!(m.0.len(), 2);
        assert_eq!(m.0[0].0, Value::String("a".into()));
        assert_eq!(m.0[0].1, Value::Number(Number::I64(3)));
        assert_eq!(m.0[1].0, Value::String("b".into()));
        assert_eq!(m.0[1].1, Value::Number(Number::I64(2)));
    }

    #[test]
    fn writer_matches_engine_on_floats() {
        // the fpconv shape's branch points, plus a shortest-digit
        // sample of common magnitudes
        let floats = [
            0.0,
            -0.0,
            1.0,
            -1.5,
            0.1,
            0.001,
            1e-5,
            1e-7,
            1e-8,
            1e-10,
            1e-14,
            1e-15,
            1e-16,
            1e14,
            1e15,
            1500000000000000.0,
            999999999999999.9,
            1e16,
            1e100,
            1e300,
            f64::MAX,
            f64::MIN_POSITIVE,
            f64::MIN_POSITIVE * 0.5,
            std::f64::consts::PI,
            -123456.789,
        ];
        for f in floats {
            pin(Value::Number(Number::F64(f)));
        }
        pin(Value::Number(Number::F64(f64::INFINITY)));
        pin(Value::Number(Number::F64(f64::NEG_INFINITY)));
        pin(Value::Number(Number::F64(f64::NAN)));
    }

    /// The DOCUMENTED float divergence (found by #189's sweep): the host
    /// writer spells a float from Rust's shortest round-trip digits,
    /// the engine's `yep_d2s_json` from grisu2's, so a small fraction of
    /// arbitrary doubles carry one digit more on the engine side
    /// (`3.1722300588172752e+16` vs `3.172230058817275e+16`). Both
    /// round-trip exactly and both land in the same fpconv WINDOW —
    /// plain vs exponent, the `.0` rule, the two-digit exponent — which
    /// is what this pins, over every exponent range. The engine exports
    /// its printer for exactly this case (`yeptris_d2s_json`, engine
    /// 0.6.107+); adopting it is a link-floor decision, not a fix to
    /// sneak in here.
    #[test]
    fn float_windows_match_the_engine_save_the_digit_run() {
        let mut x: u64 = 0x9E3779B97F4A7C15;
        let mut divergent = 0usize;
        for _ in 0..2000 {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            let f = f64::from_bits(x);
            if !f.is_finite() {
                continue;
            }
            let v = Value::Number(Number::F64(f));
            let mine = serialize(&v).expect("the writer accepts every float");
            let engine = engine_serialize(&v, Spacing::Compact).expect("so does the engine");
            if mine == engine {
                continue;
            }
            divergent += 1;
            // the same window: both plain or both exponent-notation
            assert_eq!(
                mine.contains('e'),
                engine.contains('e'),
                "window drift on {v:?}: {mine:?} vs {engine:?}"
            );
            // and both spell the SAME double
            let a: f64 = mine
                .trim_matches('"')
                .parse()
                .expect("the writer's text parses");
            let b: f64 = engine
                .trim_matches('"')
                .parse()
                .expect("the engine's text parses");
            assert_eq!(a.to_bits(), f.to_bits(), "{mine:?} lost bits");
            assert_eq!(b.to_bits(), f.to_bits(), "{engine:?} lost bits");
        }
        // the divergence is real but rare (about 4 in 1000 doubles)
        assert!(
            divergent < 100,
            "{divergent} of 2000 swept doubles diverged: the engine's printer changed?"
        );
    }

    #[test]
    fn writer_matches_engine_on_keys() {
        let mut m = Mapping::new();
        m.insert(Value::String("k".into()), Value::Bool(true));
        m.insert(Value::Number(Number::I64(1)), Value::Bool(true));
        m.insert(Value::Number(Number::U64(7)), Value::Bool(true));
        m.insert(Value::Number(Number::F64(1.5)), Value::Bool(true));
        m.insert(Value::Null, Value::Bool(true));
        m.insert(Value::Bool(true), Value::Bool(true));
        m.insert(Value::String("a\"b".into()), Value::Bool(false));
        pin(Value::Mapping(m));
        // non-scalar keys: both routes refuse
        let mut bad = Mapping::new();
        bad.insert(
            Value::Sequence(vec![Value::Number(Number::I64(1))]),
            Value::Bool(true),
        );
        pin(Value::Mapping(bad));
        let mut bad2 = Mapping::new();
        bad2.insert(Value::Mapping(Mapping::new()), Value::Bool(true));
        pin(Value::Mapping(bad2));
    }

    #[test]
    fn writer_matches_engine_on_tagged() {
        pin(Value::Tagged(Box::new(crate::value::Tagged {
            tag: "tag:yaml.org,2002:int".into(),
            value: Value::Number(Number::I64(7)),
        })));
        pin(Value::Tagged(Box::new(crate::value::Tagged {
            tag: "x".into(),
            value: Value::Sequence(vec![Value::Number(Number::I64(1))]),
        })));
        pin(Value::Sequence(vec![Value::Tagged(Box::new(
            crate::value::Tagged {
                tag: "x".into(),
                value: Value::Number(Number::I64(1)),
            },
        ))]));
    }

    #[test]
    fn writer_matches_engine_on_depth() {
        let nest = |depth: usize| {
            let mut v = Value::Null;
            for _ in 0..depth {
                v = Value::Sequence(vec![v]);
            }
            v
        };
        pin(nest(4));
        pin(nest(999));
        pin(nest(1000));
        pin(nest(1500));
    }

    /// The canonical shape the face pins (tests/faces.rs carries the
    /// public twin of this): byte-minimal by default, the padded form
    /// behind `Spacing::Spaced` (yeptris-rs#189).
    #[test]
    fn canonical_shape_holds() {
        let v = parse(r#"{"b": [1, 2], "a": null}"#).unwrap();
        assert_eq!(serialize(&v).unwrap(), "{\"b\":[1,2],\"a\":null}\n");
        let padded = SerializeOptions::new().spacing(Spacing::Spaced);
        assert_eq!(
            serialize_with(&v, &padded).unwrap(),
            "{\"b\": [1, 2], \"a\": null}\n"
        );
        // the byte-minimal claim: serde_json's own bytes (plus the
        // engine's root newline) on a real tree
        // (serde_json's Map is a BTreeMap: keys arrive sorted, so the
        // input carries them sorted to keep this a byte comparison)
        let text = r#"{"users":[{"id":1,"name":"ada","score":1.5,"tags":["a","b"]}]}"#;
        let mine = serialize(&parse(text).unwrap()).unwrap();
        let theirs =
            serde_json::to_string(&serde_json::from_str::<serde_json::Value>(text).unwrap())
                .unwrap();
        assert_eq!(mine, format!("{theirs}\n"));
    }

    /// The strict face rejects ill-formed UTF-8 with its byte offset —
    /// the engine guarantee `decode_json_str`'s unchecked fast path
    /// rests on (a tape span that reaches the walk is valid UTF-8 by
    /// construction, so the walk copies it instead of re-validating).
    #[test]
    fn strict_face_rejects_ill_formed_utf8() {
        let mut long = b"[\"".to_vec();
        let pad = [b'x'; 2000]; // past the 1024-character simple-key gate
        long.extend_from_slice(&pad);
        long.push(0xff);
        long.extend_from_slice(b"\"]");
        for input in [
            &b"{\"a\":\"\xff\"}"[..],
            b"{\"a\":\"\xc3\"}",
            b"[\"\xe2\x82\"]",
            b"{\"\xff\":1}",
            // a UTF-8-encoded surrogate, an overlong form, a 5-byte one
            b"[\"\xed\xa0\x80\"]",
            b"[\"\xc0\xaf\"]",
            b"[\"\xf8\x88\x80\x80\x80\"]",
            b"[\"\x80\"]",
            b"[\"\\n\xff\"]",
            b"{\"a\":{\"b\":\"\xff\"}}",
            &long[..],
        ] {
            let err = parse_bytes(input).expect_err("ill-formed UTF-8 must not parse");
            assert_eq!(err.kind(), ErrorKind::Encoding, "{input:?}");
            // and the public byte face agrees
            assert!(Document::parse_json(input).is_err(), "{input:?}");
        }
    }

    /// Host-side number conversion is pinned against the engine's own
    /// (`yeptris_tape_convert` is the authority the walk used to call):
    /// every INT/FLOAT span of a broad literal corpus must type and
    /// value identically on both sides.
    #[test]
    fn host_numbers_match_the_engine_convert() {
        let mut literals: Vec<String> = [
            "0",
            "-0",
            "1",
            "-1",
            "7",
            "42",
            "-42",
            "1000",
            "9223372036854775807",
            "-9223372036854775808",
            "9223372036854775808",
            "-9223372036854775809",
            "18446744073709551615",
            "18446744073709551616",
            "99999999999999999999",
            "-99999999999999999999",
            "123456789012345678901234567890",
            "0.0",
            "-0.0",
            "1.0",
            "-1.0",
            "0.1",
            "0.5",
            "1.5",
            "-1.5",
            "3.141592653589793",
            "1e5",
            "1E5",
            "1e+5",
            "1e-5",
            "1e15",
            "1e16",
            "1e-15",
            "1e300",
            "1e-300",
            "1e308",
            "1e309",
            "-1e309",
            "1e-323",
            "5e-324",
            "2.2250738585072014e-308",
            "0.30000000000000004",
            "9007199254740993",
            "1.7976931348623157e308",
            "123456789012345678901234567890.1234567890123456789",
            "1.0000000000000002",
            "0.000001",
            "0.0000001",
            "0.00000001",
        ]
        .iter()
        .map(|s| (*s).to_owned())
        .collect();
        // plus a deterministic pseudo-random sweep of both shapes
        let mut x: u64 = 0x9E3779B97F4A7C15;
        for _ in 0..4000 {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            let digits = (x % 24 + 1) as usize;
            let mut text = String::new();
            if x & 1 == 0 {
                text.push('-');
            }
            for i in 0..digits {
                // the integer part may not open with '0' (strict JSON)
                let d = if i == 0 {
                    1 + (x >> 17) % 9
                } else {
                    (x >> (i % 60)) % 10
                };
                text.push((b'0' + d as u8) as char);
            }
            if x & 2 != 0 {
                text.push('.');
                let frac = (x >> 8) % 20 + 1;
                for i in 0..frac {
                    text.push((b'0' + ((x >> (i % 55)) % 10) as u8) as char);
                }
            }
            if x & 4 != 0 {
                text.push('e');
                if x & 8 != 0 {
                    text.push('-');
                }
                text.push_str(&((x >> 12) % 400).to_string());
            }
            literals.push(text);
        }
        let corpus = format!("[{}]", literals.join(","));
        let src = corpus.as_bytes();
        // the engine's verdict: the tape + its bulk convert
        let mut tape = ffi::YeptrisJsonTape::ZEROED;
        let st = ffi::parse_json_tape(src, &mut tape);
        assert_eq!(st, ffi::YEPTRIS_OK, "the corpus must be strict JSON");
        let n = tape.count;
        let mut ivals = vec![0i64; n];
        let mut dvals = vec![0.0f64; n];
        // the bulk convert runs before the columns are read (it takes
        // the handle mutably)
        let converted = ffi::tape_convert(&mut tape, 0, n, &mut ivals, &mut dvals);
        assert_ne!(converted, usize::MAX);
        let (kinds, offs, lens) = ffi::tape_cols(&tape);
        let int_min = tape.int_min != 0;
        for i in 1..n {
            let (off, len) = (offs[i] as usize, lens[i] as usize);
            let raw = &src[off..off + len];
            let text = std::str::from_utf8(raw).unwrap();
            match kinds[i] {
                ffi::YEP_T_INT => {
                    // the engine's value: exact while the tape is int-exact
                    let engine = if int_min {
                        int_span_value(raw)
                    } else {
                        Some(Value::Number(Number::I64(ivals[i])))
                    };
                    let host = int_span_value(raw).unwrap();
                    assert_eq!(engine, Some(host.clone()), "INT {text:?} drifted");
                }
                ffi::YEP_T_FLOAT => {
                    let host = float_span_value(raw).unwrap();
                    // bit-for-bit: the engine's double is the reference
                    let Value::Number(Number::F64(f)) = host else {
                        panic!("FLOAT {text:?} typed as {host:?}")
                    };
                    assert_eq!(
                        f.to_bits(),
                        dvals[i].to_bits(),
                        "FLOAT {text:?}: host {f} vs engine {}",
                        dvals[i]
                    );
                }
                _ => {}
            }
        }
        ffi::tape_free(&mut tape);
        // and the public face agrees with the DOM route on the corpus
        let dom = Document::parse_json(src).and_then(|d| Value::from_document(&d));
        assert_eq!(parse(&corpus).unwrap(), dom.unwrap(), "corpus route drift");
    }

    /// The tagged hand-off is fused into the write walk: a tagged value
    /// anywhere — above OR below the writer's depth cap — still reaches
    /// the engine route, and a non-scalar key still refuses.
    #[test]
    fn fused_tagged_hand_off_holds() {
        let tag = |v: Value| {
            Value::Tagged(Box::new(crate::value::Tagged {
                tag: "x".into(),
                value: v,
            }))
        };
        pin(tag(Value::Number(Number::I64(1))));
        pin(Value::Sequence(vec![Value::Null, tag(Value::Bool(true))]));
        let mut m = Mapping::new();
        m.insert(Value::String("k".into()), tag(Value::Bool(true)));
        pin(Value::Mapping(m));
        // tagged below the cap: the Depth path still finds it
        let mut deep = tag(Value::Number(Number::I64(7)));
        for _ in 0..1500 {
            deep = Value::Sequence(vec![deep]);
        }
        assert_eq!(serialize(&deep).unwrap_err().kind(), ErrorKind::Depth);
        // a tagged value next to a non-scalar key: both routes refuse
        let mut bad = Mapping::new();
        bad.insert(
            Value::Sequence(vec![Value::Number(Number::I64(1))]),
            tag(Value::Bool(true)),
        );
        pin(Value::Mapping(bad));
    }

    /// Route equality over the edge corpus: the tape route's Value
    /// and the DOM route's Value agree, and the failures agree too
    /// (the fallback makes this near-tautological for errors, but the
    /// accepted set MUST go through the tape — assert the fast route
    /// is what answered by parsing the tape directly).
    #[test]
    fn tape_route_matches_dom_route() {
        let corpus = [
            r#"{"b": [1, 2], "a": null}"#,
            "42",
            "\"s\"",
            "true",
            "null",
            "1.5",
            "-0",
            "1e5",
            "18446744073709551615",
            "18446744073709551616",
            "[]",
            "{}",
            r#""Aé😀""#,
            r#""\/\b\f\n\r\t""#,
            r#""\ud800""#,
            r#""\udc00""#,
            r#""😀""#,
            "\"\"",
            r#"" ""#,
            r#""a
b""#,
            "[0.1, 1e999, -1e999, 1E+2, 0.0, -0.0, 123456789012345678901234567890]",
            "[\"héllo\", \"日本語\", \"emoji 🎉\", \"\\u65e5\"]",
            r#"{"a": 1, "a": 2}"#,
            "[NaN, Infinity, .inf]",
            "\u{feff}{\"a\": 1}",
            "",
            "  \n\t ",
            r#"{"k": [1,}"#,
            r#"{"users":[{"id":1,"name":"U","prefs":{"dark":true,"n":0.5}}]}"#,
        ];
        for input in corpus {
            let dom = Document::parse_json(input.as_bytes()).and_then(|d| Value::from_document(&d));
            // every input the DOM face accepts must ride the TAPE
            // itself — a tape rejection here would mean the fast
            // route silently demoted to the fallback
            if dom.is_ok() && !input.contains('\u{feff}') {
                let fast = parse_tape(input.as_bytes());
                assert!(
                    fast.is_ok(),
                    "the tape route should carry {input:?}: {:?}",
                    fast.as_ref().map_err(|e| e.to_string())
                );
            }
            match parse(input) {
                Ok(v) => assert_eq!(
                    Some(v),
                    dom.ok(),
                    "tape route drifted from the DOM route on {input:?}"
                ),
                Err(e) => {
                    let err = dom.expect_err("tape refused what the DOM face accepts");
                    assert_eq!(e.kind(), err.kind(), "kind drift on {input:?}");
                    assert_eq!(e.message(), err.message(), "message drift on {input:?}");
                }
            }
        }
    }

    /// The deep shapes: 256 rides the tape, 257+ both refuse (the DOM
    /// face carries the same walk cap).
    #[test]
    fn depth_parity_holds() {
        for depth in [255usize, 256, 257, 1000] {
            let deep = format!("{}{}", "[".repeat(depth), "]".repeat(depth));
            let dom = Document::parse_json(deep.as_bytes()).and_then(|d| Value::from_document(&d));
            match parse(&deep) {
                Ok(v) => assert_eq!(Some(v), dom.ok(), "depth {depth} drifted"),
                Err(e) => {
                    let err = dom.expect_err("tape refused what the DOM face accepts");
                    assert_eq!(e.kind(), err.kind(), "depth {depth} kind drift");
                    assert_eq!(e.message(), err.message(), "depth {depth} message drift");
                }
            }
        }
    }

    /// The simple-key law rides the fallback: >1024-character keys
    /// carry the DOM face's exact error, at and past the boundary.
    #[test]
    fn simple_key_law_rides_the_fallback() {
        for key_len in [1022usize, 1023, 2000] {
            let input = format!("{{\"{}\": 1}}", "k".repeat(key_len));
            let dom = Document::parse_json(input.as_bytes()).and_then(|d| Value::from_document(&d));
            match parse(&input) {
                Ok(v) => assert_eq!(Some(v), dom.ok(), "key{key_len} drifted"),
                Err(e) => {
                    let err = dom.expect_err("tape refused what the DOM face accepts");
                    assert_eq!(e.kind(), err.kind());
                    assert_eq!(e.message(), err.message());
                }
            }
        }
    }

    /// A multibyte key at the byte gate: the law counts characters,
    /// not bytes (the round-108 fuzz shape).
    #[test]
    fn key_law_counts_chars_not_bytes() {
        // 400 × 'é' = 400 chars / 800 bytes: over the byte gate,
        // under the char budget — both faces accept
        let input = format!("{{\"{}\": 1}}", "é".repeat(400));
        let dom = Document::parse_json(input.as_bytes()).and_then(|d| Value::from_document(&d));
        assert!(dom.is_ok(), "both faces accept a 400-char multibyte key");
        assert_eq!(parse(&input).unwrap(), dom.unwrap());
        // 1100 × 'é' = 1100 chars / 2200 bytes: over both — refused
        let input = format!("{{\"{}\": 1}}", "é".repeat(1100));
        let dom = Document::parse_json(input.as_bytes());
        assert!(dom.is_err());
        assert!(parse(&input).is_err());
    }

    // ---- yeptris-rs#267: Ruby JSON.parse / JSON.generate options ----

    /// The LutaML "main" fixture document (tests/fixtures/
    /// json_generator_options/generate.rb): non-ASCII, script tags,
    /// control escapes, empty containers.
    fn options_main_json() -> &'static str {
        r##"{"b":"café <x>/y","a":[1,true,null,1.5],"nested":{"z":"<>&","a":"line\nbreak"},"empty_obj":{},"empty_arr":[],"script":"a/b</script><!--x--><script>t</script>","unicode":"é<>&/\u2028\u2029\u0001\b\f"}"##
    }

    fn options_one_json() -> &'static str {
        r#"{"a":[1,2],"b":{"c":3}}"#
    }

    #[test]
    fn parse_options_duplicate_keys_follow_ruby() {
        let dup = r#"{"a":1,"b":2,"a":3}"#;
        // Ruby json 3.x default: duplicate object keys reject
        let err = parse_with(dup, &ParseOptions::new()).unwrap_err();
        assert_eq!(err.kind(), ErrorKind::Parse);
        assert!(err.to_string().contains("duplicate key \"a\""), "{}", err);
        assert_eq!(
            parse_with(r#"{"a":{"x":1,"x":2},"b":"3"}"#, &ParseOptions::new())
                .unwrap_err()
                .kind(),
            ErrorKind::Parse
        );
        // allow_duplicate_key: true -> last value wins, first position kept
        let v = parse_with(dup, &ParseOptions::new().allow_duplicate_key(true)).unwrap();
        assert_eq!(generate(&v).unwrap(), r#"{"a":3,"b":2}"#);
        assert_eq!(
            generate(
                &parse_with(
                    r#"{"a":{"x":1,"y":2,"x":3},"b":"4"}"#,
                    &ParseOptions::new().allow_duplicate_key(true),
                )
                .unwrap()
            )
            .unwrap(),
            r#"{"a":{"x":3,"y":2},"b":"4"}"#
        );
        // the historical lenient parse still folds
        assert_eq!(generate(&parse(dup).unwrap()).unwrap(), r#"{"a":3,"b":2}"#);
        // a scalar-array document has nothing to reject
        assert_eq!(
            generate(&parse_with("[1,2,3]", &ParseOptions::new()).unwrap()).unwrap(),
            "[1,2,3]"
        );
    }

    #[test]
    fn parse_options_nonfinite_follow_ruby() {
        // default: NaN/Infinity/-Infinity rejected
        for src in ["[NaN]", "[Infinity]", "[-Infinity]"] {
            assert!(parse_with(src, &ParseOptions::new()).is_err(), "{src}");
        }
        // allow_nan: true accepts exactly the three Ruby literals
        let opts = ParseOptions::new().allow_nan(true);
        let v = parse_with("[NaN, Infinity, -Infinity]", &opts).unwrap();
        let items = match &v {
            Value::Sequence(s) => s,
            other => panic!("{:?}", other),
        };
        match items[0] {
            Value::Number(Number::F64(x)) => assert!(x.is_nan()),
            ref other => panic!("{:?}", other),
        }
        match items[1] {
            Value::Number(Number::F64(x)) => assert!(x.is_infinite() && x > 0.0),
            ref other => panic!("{:?}", other),
        }
        match items[2] {
            Value::Number(Number::F64(x)) => assert!(x.is_infinite() && x < 0.0),
            ref other => panic!("{:?}", other),
        }
        // no other spelling is admitted
        for bad in ["[+Infinity]", "[nan]", "[infinity]", "[Inf]", "[-NaN]"] {
            assert!(parse_with(bad, &opts).is_err(), "{bad}");
        }
        // NaN inside a string is just text
        assert_eq!(
            generate(&parse_with(r#"["NaN","Infinity"]"#, &opts).unwrap()).unwrap(),
            r#"["NaN","Infinity"]"#
        );
        // Ruby rejects NaN where a key belongs
        assert!(parse_with("{NaN: 1}", &opts).is_err());
        // allow_nan + allow_duplicate_key together
        let both = ParseOptions::new()
            .allow_nan(true)
            .allow_duplicate_key(true);
        assert_eq!(
            generate_with(
                &parse_with(r#"{"a":NaN,"a":1}"#, &both).unwrap(),
                &GenerateOptions::new().allow_nan(true)
            )
            .unwrap(),
            r#"{"a":1}"#
        );
        // parse_with(allow_nan) -> generate(allow_nan) round-trips the literals
        let back = parse_with("[NaN, Infinity, -Infinity]", &opts).unwrap();
        assert_eq!(
            generate_with(&back, &GenerateOptions::new().allow_nan(true)).unwrap(),
            "[NaN,Infinity,-Infinity]"
        );
    }

    #[test]
    fn parse_options_max_nesting_follows_ruby() {
        let nest = |n: usize| format!("{}{}", "[".repeat(n), "]".repeat(n));
        let opts = ParseOptions::new();
        assert!(parse_with(&nest(100), &opts).is_ok());
        // Ruby json 3.3.2 accepts max_nesting + 1 nested containers
        assert!(parse_with(&nest(101), &opts).is_ok());
        assert_eq!(
            parse_with(&nest(102), &opts).unwrap_err().kind(),
            ErrorKind::Depth
        );
        let two = ParseOptions::new().max_nesting(2);
        assert!(parse_with("[1,[2,[3]]]", &two).is_ok());
        assert_eq!(
            parse_with("[1,[2,[3,[4]]]]", &two).unwrap_err().kind(),
            ErrorKind::Depth
        );
        // 0 disables Ruby's cap (the engine's own bound still applies)
        assert!(parse_with(&nest(50), &ParseOptions::new().max_nesting(0)).is_ok());
    }

    #[test]
    fn generate_options_match_ruby_json_gem() {
        let main = parse(options_main_json()).unwrap();
        // Ruby JSON.generate defaults: compact, raw UTF-8, no trailing newline
        assert_eq!(
            generate(&main).unwrap(),
            "{\"b\":\"café <x>/y\",\"a\":[1,true,null,1.5],\"nested\":{\"z\":\"<>&\",\"a\":\"line\\nbreak\"},\"empty_obj\":{},\"empty_arr\":[],\"script\":\"a/b</script><!--x--><script>t</script>\",\"unicode\":\"é<>&/\u{2028}\u{2029}\\u0001\\b\\f\"}"
        );
        // ascii_only: every non-ASCII code point as lowercase \uXXXX
        assert_eq!(
            generate_with(&main, &GenerateOptions::new().ascii_only(true)).unwrap(),
            "{\"b\":\"caf\\u00e9 <x>/y\",\"a\":[1,true,null,1.5],\"nested\":{\"z\":\"<>&\",\"a\":\"line\\nbreak\"},\"empty_obj\":{},\"empty_arr\":[],\"script\":\"a/b</script><!--x--><script>t</script>\",\"unicode\":\"\\u00e9<>&/\\u2028\\u2029\\u0001\\b\\f\"}"
        );
        // script_safe: only the unsafe HTML openings' `<` escape
        assert_eq!(
            generate_with(&main, &GenerateOptions::new().script_safe(true)).unwrap(),
            "{\"b\":\"café <x>/y\",\"a\":[1,true,null,1.5],\"nested\":{\"z\":\"<>&\",\"a\":\"line\\nbreak\"},\"empty_obj\":{},\"empty_arr\":[],\"script\":\"a/b\\u003c/script>\\u003c!--x-->\\u003cscript>t\\u003c/script>\",\"unicode\":\"é<>&/\u{2028}\u{2029}\\u0001\\b\\f\"}"
        );
        // both switches compose (json 3.3.2's own bytes)
        let both = GenerateOptions::new().script_safe(true).ascii_only(true);
        assert_eq!(
            generate_with(&main, &both).unwrap(),
            "{\"b\":\"caf\\u00e9 <x>/y\",\"a\":[1,true,null,1.5],\"nested\":{\"z\":\"<>&\",\"a\":\"line\\nbreak\"},\"empty_obj\":{},\"empty_arr\":[],\"script\":\"a/b\\u003c/script>\\u003c!--x-->\\u003cscript>t\\u003c/script>\",\"unicode\":\"\\u00e9<>&/\\u2028\\u2029\\u0001\\b\\f\"}"
        );

        let one = parse(options_one_json()).unwrap();
        assert_eq!(generate(&one).unwrap(), "{\"a\":[1,2],\"b\":{\"c\":3}}");
        // indent alone (no object_nl/array_nl) does not format
        assert_eq!(
            generate_with(&one, &GenerateOptions::new().indent("  ")).unwrap(),
            "{\"a\":[1,2],\"b\":{\"c\":3}}"
        );
        // space only: after each colon, never after a comma
        assert_eq!(
            generate_with(&one, &GenerateOptions::new().space(" ")).unwrap(),
            "{\"a\": [1,2],\"b\": {\"c\": 3}}"
        );
        // pretty_generate's preset
        assert_eq!(
            generate_with(&one, &GenerateOptions::pretty()).unwrap(),
            "{\n  \"a\": [\n    1,\n    2\n  ],\n  \"b\": {\n    \"c\": 3\n  }\n}"
        );
        assert_eq!(
            generate_with(&main, &GenerateOptions::pretty()).unwrap(),
            "{\n  \"b\": \"café <x>/y\",\n  \"a\": [\n    1,\n    true,\n    null,\n    1.5\n  ],\n  \"nested\": {\n    \"z\": \"<>&\",\n    \"a\": \"line\\nbreak\"\n  },\n  \"empty_obj\": {},\n  \"empty_arr\": [],\n  \"script\": \"a/b</script><!--x--><script>t</script>\",\n  \"unicode\": \"é<>&/\u{2028}\u{2029}\\u0001\\b\\f\"\n}"
        );
        // the separated knobs
        assert_eq!(
            generate_with(&one, &GenerateOptions::new().array_nl("\n")).unwrap(),
            "{\"a\":[\n1,\n2\n],\"b\":{\"c\":3}}"
        );
        assert_eq!(
            generate_with(&one, &GenerateOptions::new().object_nl("\n")).unwrap(),
            "{\n\"a\":[1,2],\n\"b\":{\n\"c\":3\n}\n}"
        );
        assert_eq!(
            generate_with(&one, &GenerateOptions::new().indent("  ").object_nl("\n")).unwrap(),
            "{\n  \"a\":[1,2],\n  \"b\":{\n    \"c\":3\n  }\n}"
        );
        assert_eq!(
            generate_with(&one, &GenerateOptions::pretty().object_nl("\n\n")).unwrap(),
            "{\n\n  \"a\": [\n    1,\n    2\n  ],\n\n  \"b\": {\n\n    \"c\": 3\n\n  }\n\n}"
        );
        assert_eq!(
            generate_with(&one, &GenerateOptions::pretty().indent("")).unwrap(),
            "{\n\"a\": [\n1,\n2\n],\n\"b\": {\n\"c\": 3\n}\n}"
        );
        assert_eq!(
            generate_with(&one, &GenerateOptions::pretty().indent("    ")).unwrap(),
            "{\n    \"a\": [\n        1,\n        2\n    ],\n    \"b\": {\n        \"c\": 3\n    }\n}"
        );
        // the custom-format case from the LutaML fixture set
        assert_eq!(
            generate_with(
                &one,
                &GenerateOptions::new()
                    .indent("  ")
                    .object_nl("|")
                    .array_nl("#")
                    .space(" ")
                    .space_before("^")
            )
            .unwrap(),
            "{|  \"a\"^: [#    1,#    2#  ],|  \"b\"^: {|    \"c\"^: 3|  }|}"
        );
    }

    #[test]
    fn generate_options_nonfinite_follow_ruby() {
        let mk = |x: f64| Value::Sequence(vec![Value::Number(Number::F64(x))]);
        let e = generate_with(&mk(f64::NAN), &GenerateOptions::new()).unwrap_err();
        assert_eq!(e.to_string(), "NaN not allowed in JSON");
        let e = generate_with(&mk(f64::INFINITY), &GenerateOptions::new()).unwrap_err();
        assert_eq!(e.to_string(), "Infinity not allowed in JSON");
        let e = generate_with(&mk(f64::NEG_INFINITY), &GenerateOptions::new()).unwrap_err();
        assert_eq!(e.to_string(), "-Infinity not allowed in JSON");
        let v = Value::Sequence(vec![
            Value::Number(Number::F64(f64::NAN)),
            Value::Number(Number::F64(f64::INFINITY)),
            Value::Number(Number::F64(f64::NEG_INFINITY)),
        ]);
        assert_eq!(
            generate_with(&v, &GenerateOptions::new().allow_nan(true)).unwrap(),
            "[NaN,Infinity,-Infinity]"
        );
    }

    #[test]
    fn generate_options_max_nesting_follows_ruby() {
        let nest = |n: usize| {
            let mut v = Value::Number(Number::I64(1));
            for _ in 0..n {
                v = Value::Sequence(vec![v]);
            }
            v
        };
        assert!(generate_with(&nest(100), &GenerateOptions::new()).is_ok());
        let e = generate_with(&nest(101), &GenerateOptions::new()).unwrap_err();
        assert_eq!(e.kind(), ErrorKind::Depth);
        assert!(generate_with(&nest(101), &GenerateOptions::new().max_nesting(0)).is_ok());
        assert!(generate_with(&nest(5), &GenerateOptions::new().max_nesting(5)).is_ok());
        assert_eq!(
            generate_with(&nest(6), &GenerateOptions::new().max_nesting(5))
                .unwrap_err()
                .kind(),
            ErrorKind::Depth
        );
    }

    #[test]
    fn document_and_serde_surfaces_carry_the_options() {
        assert!(Document::parse_json_with(br#"{"a":1,"a":2}"#, &ParseOptions::new()).is_err());
        let doc = Document::parse_json_with(br#"{"a":1,"b":[2,3]}"#, &ParseOptions::new()).unwrap();
        assert_eq!(doc.generate_json().unwrap(), r#"{"a":1,"b":[2,3]}"#);
        assert_eq!(
            doc.generate_json_with(&GenerateOptions::pretty()).unwrap(),
            "{\n  \"a\": 1,\n  \"b\": [\n    2,\n    3\n  ]\n}"
        );

        #[derive(serde::Serialize, serde::Deserialize, Debug, PartialEq)]
        struct P {
            a: i64,
        }
        let v: P = from_str_with(r#"{"a":7}"#, &ParseOptions::new()).unwrap();
        assert_eq!(v, P { a: 7 });
        assert!(from_str_with::<P>(r#"{"a":1,"a":2}"#, &ParseOptions::new()).is_err());
        assert_eq!(
            to_string_generate_with(&v, &GenerateOptions::pretty()).unwrap(),
            "{\n  \"a\": 7\n}"
        );
    }
}
