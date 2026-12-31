//! The event face: events.h's three host-facing models over the one
//! parse engine — identical event streams, proven by the cross-model
//! corpus check on the engine side (test_events_cross) and mirrored
//! here (`tests/events.rs`):
//!
//! * **pull** ([`Puller`]) — the StAX-style cursor, host-driven, zero
//!   C->host callbacks. One `next_event()` is one `yeptris_pull_next`
//!   call; the [`Events`] iterator and [`Puller::next_batch`] ride
//!   `yeptris_pull_next_batch` (one crossing per batch).
//! * **push** ([`push`]) — one callback per event (`yeptris_push_parse`);
//!   the callback aborts the parse by returning `false`.
//! * **recorder** ([`Recorder`]) — chunked feed plus a bulk drain:
//!   fixed-size records and one string arena, reset at every feed
//!   (`yeptris_recorder_new/feed/records/arena/free`).
//!
//! ```
//! use yeptris::event::Puller;
//!
//! let mut puller = Puller::new(b"---\nfoo\n---\nbar\n").unwrap();
//! let kinds: Vec<_> = puller
//!     .events()
//!     .map(|ev| ev.unwrap().kind())
//!     .collect();
//! assert_eq!(kinds.len(), 8); // STREAM/DOC pair per document, framed
//! ```
//!
//! The engine frames the stream exactly once (`StreamStart` /
//! `StreamEnd`) and every document with a `DocumentStart` /
//! `DocumentEnd` pair — marker-less input frames too. Event strings
//! are owned by the model and follow the C validity window: valid
//! until the next call (pull: until the next pull call; push: during
//! the callback; recorder: until the next feed), so copy anything that
//! must outlive the step. The idiomatic `for` loop respects the window
//! by construction.

use crate::ffi;
use crate::{Error, ErrorKind, Result, Style};
use std::marker::PhantomData;

/// The kind of an event — mirrors `YeptrisEventType` (events.h).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum EventKind {
    StreamStart,
    StreamEnd,
    DocumentStart,
    DocumentEnd,
    SequenceStart,
    SequenceEnd,
    MappingStart,
    MappingEnd,
    Scalar,
    Alias,
}

impl EventKind {
    fn from_raw(raw: ffi::YeptrisEventType) -> EventKind {
        match raw {
            ffi::YEPTRIS_EV_STREAM_END => EventKind::StreamEnd,
            ffi::YEPTRIS_EV_DOCUMENT_START => EventKind::DocumentStart,
            ffi::YEPTRIS_EV_DOCUMENT_END => EventKind::DocumentEnd,
            ffi::YEPTRIS_EV_SEQUENCE_START => EventKind::SequenceStart,
            ffi::YEPTRIS_EV_SEQUENCE_END => EventKind::SequenceEnd,
            ffi::YEPTRIS_EV_MAPPING_START => EventKind::MappingStart,
            ffi::YEPTRIS_EV_MAPPING_END => EventKind::MappingEnd,
            ffi::YEPTRIS_EV_SCALAR => EventKind::Scalar,
            ffi::YEPTRIS_EV_ALIAS => EventKind::Alias,
            _ => EventKind::StreamStart,
        }
    }
}

/// The resolved implicit tag a node or recorder record carries —
/// mirrors `YeptrisTagId` (resolve.h), the engine's typing SSOT (hosts
/// never re-scan a scalar to type it). Events carry it on the
/// recorder's records only: the pull and push models carry the
/// explicit `tag` string, not the resolved id.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum TagId {
    Str,
    Int,
    Float,
    Bool,
    Null,
    Timestamp,
    Seq,
    Map,
    Binary,
    Merge,
    Value,
    Custom,
}

impl TagId {
    pub(crate) fn from_raw(raw: ffi::YeptrisTagId) -> TagId {
        match raw {
            ffi::YEPTRIS_TAG_INT => TagId::Int,
            ffi::YEPTRIS_TAG_FLOAT => TagId::Float,
            ffi::YEPTRIS_TAG_BOOL => TagId::Bool,
            ffi::YEPTRIS_TAG_NULL => TagId::Null,
            ffi::YEPTRIS_TAG_TIMESTAMP => TagId::Timestamp,
            ffi::YEPTRIS_TAG_SEQ => TagId::Seq,
            ffi::YEPTRIS_TAG_MAP => TagId::Map,
            ffi::YEPTRIS_TAG_BINARY => TagId::Binary,
            ffi::YEPTRIS_TAG_MERGE => TagId::Merge,
            ffi::YEPTRIS_TAG_VALUE => TagId::Value,
            ffi::YEPTRIS_TAG_CUSTOM => TagId::Custom,
            _ => TagId::Str,
        }
    }
}

/// One event, borrowed from the owning model: scalar/alias content,
/// anchors, tags, and the 1-based start/end marks (the `end_*` col is
/// one past the node's end token — the engine's #179 libyaml-mark
/// law). The lifetime rides the model's borrow; the strings are valid
/// for that model's C window (see the module docs).
///
/// The same value shape carries all three models' events (the engine's
/// cross-model identity law), so a pull stream, a push stream, and a
/// recorder drain compare equal field for field — `tag_id` is the one
/// field only the recorder fills (its record carries the resolved
/// implicit tag; pull/push report `None`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Event<'p> {
    kind: EventKind,
    style: Style,
    flow: bool,
    explicit_marker: bool,
    implicit: bool,
    value: Option<&'p [u8]>,
    anchor: Option<&'p [u8]>,
    tag: Option<&'p [u8]>,
    tag_id: Option<TagId>,
    line: u32,
    col: u32,
    end_line: u32,
    end_col: u32,
}

impl<'p> Event<'p> {
    fn from_view(view: ffi::EventView<'p>) -> Event<'p> {
        Event {
            kind: EventKind::from_raw(view.kind),
            style: Style::from_raw(view.style),
            flow: view.flow,
            explicit_marker: view.explicit_marker,
            implicit: view.implicit,
            value: view.value,
            anchor: view.anchor,
            tag: view.tag,
            tag_id: None,
            line: view.line,
            col: view.col,
            end_line: view.end_line,
            end_col: view.end_col,
        }
    }

    /// The event's kind.
    pub fn kind(&self) -> EventKind {
        self.kind
    }

    /// The scalar's presentation style (ANY for non-scalars).
    pub fn style(&self) -> Style {
        self.style
    }

    /// Scalar content or alias name, as raw bytes. `None` when the
    /// engine recorded no value (the empty scalar reads as NULL — the
    /// event face mirrors the C contract, unlike the DOM face's
    /// `Some(&[])` for empty).
    pub fn value(&self) -> Option<&'p [u8]> {
        self.value
    }

    /// Scalar content or alias name as UTF-8.
    pub fn value_str(&self) -> Option<&'p str> {
        self.value.and_then(|b| std::str::from_utf8(b).ok())
    }

    /// The node's anchor, when one was present.
    pub fn anchor(&self) -> Option<&'p [u8]> {
        self.anchor
    }

    /// The node's resolved tag, when one was present.
    pub fn tag(&self) -> Option<&'p [u8]> {
        self.tag
    }

    /// The recorder's resolved implicit tag id (`None` on the pull and
    /// push models — their records do not carry it).
    pub fn tag_id(&self) -> Option<TagId> {
        self.tag_id
    }

    /// Collection in flow style (`{}` / `[]`).
    pub fn flow(&self) -> bool {
        self.flow
    }

    /// Document framed by an explicit `---` / `...` marker.
    pub fn explicit_marker(&self) -> bool {
        self.explicit_marker
    }

    /// Plain-style scalar, as the engine records the flag — set for
    /// PLAIN scalars even when a tag is present (the tag rides
    /// [`Event::tag`]); quoting is the escape hatch.
    pub fn implicit(&self) -> bool {
        self.implicit
    }

    /// 1-based start mark.
    pub fn line(&self) -> u32 {
        self.line
    }

    /// 1-based start column.
    pub fn col(&self) -> u32 {
        self.col
    }

    /// 1-based end line.
    pub fn end_line(&self) -> u32 {
        self.end_line
    }

    /// 1-based end column, one past the node's end token.
    pub fn end_col(&self) -> u32 {
        self.end_col
    }
}

/// The batch size the [`Events`] iterator pulls per FFI crossing.
const BATCH: usize = 64;

/// A pull cursor over one input. Owns the engine's puller (the whole
/// parse runs into its event store at construction; `next_event()` /
/// `next_batch()` / `events()` hand out the stored events); freed on
/// drop.
pub struct Puller<'input> {
    raw: ffi::YeptrisPullParser,
    _input: PhantomData<&'input [u8]>,
}

impl Drop for Puller<'_> {
    fn drop(&mut self) {
        ffi::pull_free(self.raw);
    }
}

impl<'input> Puller<'input> {
    /// Start a pull cursor over `input` (UTF-8; the engine validates).
    /// The only construction failure is the host allocation behind the
    /// puller; parse failures surface at the drain.
    pub fn new(input: &'input [u8]) -> Result<Puller<'input>> {
        let raw = ffi::pull_new(input).ok_or(ErrorKind::Memory)?;
        Ok(Puller {
            raw,
            _input: PhantomData,
        })
    }

    /// The single-step StAX cursor: one `yeptris_pull_next` call per
    /// event. `None` at stream end; a failure is reported by
    /// [`Puller::status`] (as `yeptris_pull_status` states it). The
    /// event's strings are valid until the next pull call.
    pub fn next_event(&mut self) -> Option<Event<'_>> {
        ffi::pull_next(self.raw).map(Event::from_view)
    }

    /// The bulk cursor (the FFI shape): up to `max` events in ONE
    /// `yeptris_pull_next_batch` crossing. `Ok(events)` returns the
    /// batch — empty at stream end; the run's verdict (a parse failure
    /// captured before the failure) is [`Puller::status`], exactly the
    /// C contract (drain until empty, then check the status).
    pub fn next_batch(&mut self, max: usize) -> Vec<Event<'_>> {
        if max == 0 {
            return Vec::new();
        }
        let mut scratch = vec![ffi::YeptrisEvent::ZEROED; max];
        let n = ffi::pull_next_batch(self.raw, &mut scratch);
        scratch[..n]
            .iter()
            .map(|ev| Event::from_view(ffi::event_view(ev)))
            .collect()
    }

    /// The run's verdict so far: `Ok(())` when clean (including a
    /// finished stream), `Err` with the engine's message and position
    /// when the parse failed.
    pub fn status(&self) -> Result<()> {
        let at = ffi::pull_status(self.raw);
        if at.status == ffi::YEPTRIS_OK {
            Ok(())
        } else {
            Err(Error::from_status(at.status))
        }
    }

    /// The StAX cursor as an iterator: each [`Events::next`] yields the
    /// next event, pulling one batch per FFI crossing, and the yielded
    /// [`Event`] views the puller's storage for as long as this
    /// borrowing iterator does.
    pub fn events(&mut self) -> Events<'_, 'input> {
        Events {
            puller: self,
            batch: Vec::new(),
            pos: 0,
            len: 0,
            failed: false,
        }
    }
}

/// The iterator form of [`Puller`]: `Item = Result<Event, Error>`.
/// A `None` ends the stream; a `Some(Err)` reports a parse failure —
/// the error is the engine's message with its line/column folded in
/// (captured at construction, yeptris-rs#24's law). The iterator
/// fuses after the failure (the engine's puller stays in the failed
/// state, so an un-fused cursor would yield the error forever).
pub struct Events<'p, 'input> {
    puller: &'p mut Puller<'input>,
    batch: Vec<ffi::YeptrisEvent>,
    pos: usize,
    len: usize,
    failed: bool,
}

impl<'p, 'input> Iterator for Events<'p, 'input> {
    type Item = Result<Event<'p>>;

    fn next(&mut self) -> Option<Self::Item> {
        if self.failed {
            return None;
        }
        if self.pos == self.len {
            if self.batch.is_empty() {
                self.batch = vec![ffi::YeptrisEvent::ZEROED; BATCH];
            }
            self.len = ffi::pull_next_batch(self.puller.raw, &mut self.batch);
            self.pos = 0;
            if self.len == 0 {
                // exhausted, or failed — yeptris_pull_status tells which
                let at = ffi::pull_status(self.puller.raw);
                if at.status != ffi::YEPTRIS_OK {
                    self.failed = true;
                    return Some(Err(Error::from_status(at.status)));
                }
                return None;
            }
        }
        let ev = &self.batch[self.pos];
        self.pos += 1;
        // The record's strings live in the puller's arena; the event
        // views them through this iterator's borrow and stays valid
        // until the next pull call (the C window the module docs pin).
        Some(Ok(Event::from_view(ffi::event_view(ev))))
    }
}

/// The push model (events.h): one callback per event, in stream order,
/// inside ONE `yeptris_push_parse` call. The callback returns `true`
/// to continue, `false` to abort — the abort surfaces as an `Err`
/// whose message carries the abort position (the engine's abort-text
/// law). Event strings are valid only during the callback: copy what
/// must outlive it.
///
/// ```
/// use yeptris::event::{push, EventKind};
///
/// let mut scalars = 0;
/// push(b"a: 1\n", |ev| {
///     if ev.kind() == EventKind::Scalar {
///         scalars += 1;
///     }
///     true
/// })
/// .unwrap();
/// assert_eq!(scalars, 2);
/// ```
pub fn push<F>(input: &[u8], mut on_event: F) -> Result<()>
where
    F: FnMut(&Event<'_>) -> bool,
{
    // the closure sits in argument position so the boundary's
    // `for<'a> FnMut(EventView<'a>)` bound drives its signature
    let status = ffi::push_parse(input, &mut |view| {
        let ev = Event::from_view(view);
        on_event(&ev)
    });
    if status == ffi::YEPTRIS_OK {
        Ok(())
    } else {
        Err(Error::from_status(status))
    }
}

/// The recorder (events.h): feed chunks, drain bulk. Each feed's
/// records — fixed-size entries plus one string arena — hold the
/// documents the chunk closed and are valid until the next feed, so
/// drain ([`Recorder::records`] / [`Recorder::arena`]) before feeding
/// again; the borrow checker enforces that (`feed` takes `&mut self`).
///
/// ```
/// use yeptris::event::Recorder;
///
/// let mut rec = Recorder::new().unwrap();
/// rec.feed(b"a: 1\n", true).unwrap();
/// let values: Vec<_> = rec
///     .records()
///     .filter_map(|ev| ev.value_str().map(str::to_owned))
///     .collect();
/// assert_eq!(values, ["a", "1"]);
/// ```
pub struct Recorder {
    raw: ffi::YeptrisRecorder,
}

impl Drop for Recorder {
    fn drop(&mut self) {
        ffi::recorder_free(self.raw);
    }
}

impl Recorder {
    /// A recorder with the engine's default YAML 1.2 core schema.
    pub fn new() -> Result<Recorder> {
        let raw = ffi::recorder_new().ok_or(ErrorKind::Memory)?;
        Ok(Recorder { raw })
    }

    /// A recorder with the libyaml/Psych 1.1 implicit-typing schema
    /// (`yeptris_recorder_new_ex(SCHEMA_11_COMPAT)` — the binding
    /// parity's safe_load shape).
    pub fn compat_11() -> Result<Recorder> {
        let raw = ffi::recorder_new_ex(ffi::YEPTRIS_SCHEMA_11_COMPAT).ok_or(ErrorKind::Memory)?;
        Ok(Recorder { raw })
    }

    /// Feed one chunk; `last` flushes the trailing document (one
    /// stream per recorder — a feed after the last is [`ErrorKind::Arg`]).
    ///
    /// The parse advances whenever a complete document has arrived
    /// (its closing `---` / `...` marker line) and `last` flushes the
    /// rest. On a parse failure the records captured before the
    /// failure ARE this feed's drain: [`Recorder::records`] still
    /// holds them (the C contract's "drain what this feed recorded");
    /// the returned error carries the engine's message and position.
    pub fn feed(&mut self, chunk: &[u8], last: bool) -> Result<()> {
        let st = ffi::recorder_feed(self.raw, chunk, last);
        if st == ffi::YEPTRIS_OK {
            Ok(())
        } else {
            Err(Error::from_status(st))
        }
    }

    /// The last feed's records, in stream order. Slices into the
    /// recorder's arena; valid until the next feed.
    pub fn records(&self) -> Records<'_> {
        Records {
            recs: ffi::recorder_records(self.raw).iter(),
            arena: ffi::recorder_arena(self.raw),
        }
    }

    /// Number of records the last feed captured.
    pub fn record_count(&self) -> usize {
        ffi::recorder_records(self.raw).len()
    }

    /// The last feed's string arena — the records' spans are BYTE
    /// offsets + lengths into it (UTF-8 bytes, no trailing NUL).
    pub fn arena(&self) -> &[u8] {
        ffi::recorder_arena(self.raw)
    }
}

/// The iterator over a [`Recorder`]'s last feed's records
/// ([`Recorder::records`]): `Event` values with their strings sliced
/// out of the recorder's arena (borrowed from the recorder, valid
/// until the next feed). Every record carries its resolved implicit
/// [`TagId`] (the engine's typing SSOT).
pub struct Records<'r> {
    recs: std::slice::Iter<'r, ffi::YeptrisEventRecord>,
    arena: &'r [u8],
}

impl<'r> Iterator for Records<'r> {
    type Item = Event<'r>;

    fn next(&mut self) -> Option<Event<'r>> {
        let rec = self.recs.next()?;
        let arena = self.arena;
        let span = |off: u32, len: u32| -> Option<&'r [u8]> {
            if len == 0 {
                return None;
            }
            let end = (off as usize).checked_add(len as usize)?;
            arena.get(off as usize..end)
        };
        Some(Event {
            kind: EventKind::from_raw(i32::from(rec.type_)),
            style: Style::from_raw(i32::from(rec.style)),
            flow: rec.flags & ffi::YEPTRIS_EF_FLOW != 0,
            explicit_marker: rec.flags & ffi::YEPTRIS_EF_EXPLICIT != 0,
            implicit: rec.flags & ffi::YEPTRIS_EF_IMPLICIT != 0,
            value: span(rec.value_off, rec.value_len),
            anchor: span(rec.anchor_off, rec.anchor_len),
            tag: span(rec.tag_off, rec.tag_len),
            tag_id: Some(TagId::from_raw(rec.tag_id)),
            line: rec.line,
            col: rec.col,
            end_line: rec.end_line,
            end_col: rec.end_col,
        })
    }

    fn size_hint(&self) -> (usize, Option<usize>) {
        self.recs.size_hint()
    }
}

impl ExactSizeIterator for Records<'_> {}
