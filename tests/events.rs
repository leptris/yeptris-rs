//! The events surfaces (yeptris-rs#229): the pull cursor (single-step,
//! batch, iterator), the push callback, and the recorder's chunked
//! bulk drain — events.h's three host-facing models over one engine.
//! The models' event streams are identical (the engine's cross-model
//! identity law); the recorder additionally carries the resolved
//! implicit `TagId` per record.

use yeptris::event::{push, Event, EventKind, Puller, Recorder, TagId};
use yeptris::{ErrorKind, Style};

/// A comparable projection of an `Event` (the record's `tag_id` is
/// asserted separately — it is the one field only the recorder fills).
#[derive(Debug, PartialEq)]
struct Shape {
    kind: EventKind,
    style: Style,
    flow: bool,
    explicit_marker: bool,
    implicit: bool,
    value: Option<Vec<u8>>,
    anchor: Option<Vec<u8>>,
    tag: Option<Vec<u8>>,
    line: u32,
    col: u32,
    end_line: u32,
    end_col: u32,
}

fn shape(ev: &Event<'_>) -> Shape {
    Shape {
        kind: ev.kind(),
        style: ev.style(),
        flow: ev.flow(),
        explicit_marker: ev.explicit_marker(),
        implicit: ev.implicit(),
        value: ev.value().map(|v| v.to_vec()),
        anchor: ev.anchor().map(|v| v.to_vec()),
        tag: ev.tag().map(|v| v.to_vec()),
        line: ev.line(),
        col: ev.col(),
        end_line: ev.end_line(),
        end_col: ev.end_col(),
    }
}

fn pull_shapes(src: &[u8]) -> Vec<Shape> {
    let mut puller = Puller::new(src).unwrap();
    let shapes: Vec<Shape> = puller
        .events()
        .map(|ev| shape(&ev.expect("clean pull")))
        .collect();
    puller.status().expect("clean pull status");
    shapes
}

fn push_shapes(src: &[u8]) -> Vec<Shape> {
    let mut shapes = Vec::new();
    push(src, |ev| {
        shapes.push(shape(ev));
        true
    })
    .expect("clean push");
    shapes
}

fn recorder_shapes(src: &[u8]) -> Vec<Shape> {
    let mut rec = Recorder::new().unwrap();
    rec.feed(src, true).expect("clean feed");
    rec.records().map(|ev| shape(&ev)).collect()
}

const CROSS_MODEL_DOCS: &[&[u8]] = &[
    b"",
    b"# only a comment\n",
    b"foo\n",
    b"a: 1\n",
    b"---\na: 1\n---\nb: [2, 3]\n",
    b"k: &y v\nr: *y\n",
    b"!T {k: 'v'}\n",
    b"- 1\n- {a: b}\n",
    b"a: |\n  block\n  text\n",
    b"unicode: 'h\xc3\xa9llo \xe2\x80\x94 \xe2\x9c\x93'\n",
    b"? [a, b]\n: v\n",
    b"x: \"tab\\there\"\n",
];

#[test]
fn cross_model_identity() {
    for src in CROSS_MODEL_DOCS {
        let pull = pull_shapes(src);
        let pushed = push_shapes(src);
        let recorded = recorder_shapes(src);
        assert_eq!(pull, pushed, "pull vs push diverges for {src:?}");
        assert_eq!(pull, recorded, "pull vs recorder diverges for {src:?}");
    }
}

#[test]
fn cross_model_identity_over_the_parse_failure_prefix() {
    // a failing document drains the same events before the failure in
    // all three models, and all three report the failure
    let src = b"a: 1\nb: [2,\n";
    let mut puller = Puller::new(src).unwrap();
    let mut pull = Vec::new();
    let mut pull_err = None;
    for ev in puller.events() {
        match ev {
            Ok(ev) => pull.push(shape(&ev)),
            Err(e) => pull_err = Some(e),
        }
    }
    let pull_err = pull_err.expect("pull failure");
    assert_eq!(pull_err.kind(), ErrorKind::Parse);

    let mut pushed = Vec::new();
    let push_err = push(src, |ev| {
        pushed.push(shape(ev));
        true
    })
    .unwrap_err();
    assert_eq!(push_err.kind(), ErrorKind::Parse);

    let mut rec = Recorder::new().unwrap();
    let feed_err = rec.feed(src, true).unwrap_err();
    assert_eq!(feed_err.kind(), ErrorKind::Parse);
    let recorded: Vec<Shape> = rec.records().map(|ev| shape(&ev)).collect();

    assert!(!pull.is_empty());
    assert_eq!(pull, pushed, "pull vs push prefix diverges");
    assert_eq!(pull, recorded, "pull vs recorder prefix diverges");
}

#[test]
fn pull_single_step_batch_and_iterator_agree() {
    // enough events to cross several 64-event batches
    let mut src = String::from("items:\n");
    for i in 0..200 {
        src.push_str(&format!("  - {i}\n"));
    }
    let full = pull_shapes(src.as_bytes());
    assert!(
        full.len() > 128,
        "expected several batches, got {}",
        full.len()
    );

    // the single-step StAX cursor
    let mut puller = Puller::new(src.as_bytes()).unwrap();
    let mut single = Vec::new();
    while let Some(ev) = puller.next_event() {
        single.push(shape(&ev));
    }
    assert_eq!(single, full);
    puller.status().unwrap();

    // the batch cursor: every batch is at most `max` events, the
    // concatenation is the whole stream, and the drain ends empty
    let mut puller = Puller::new(src.as_bytes()).unwrap();
    let mut batched = Vec::new();
    loop {
        let batch = puller.next_batch(7);
        assert!(batch.len() <= 7);
        if batch.is_empty() {
            break;
        }
        batched.extend(batch.iter().map(shape));
    }
    assert_eq!(batched, full);
    puller.status().unwrap();

    // next_batch(0) is the empty batch
    assert!(puller.next_batch(0).is_empty());
}

#[test]
fn pull_status_carries_the_error_position() {
    let mut puller = Puller::new(b"a: [1,\n").unwrap();
    let mut events = puller.events();
    let mut last = Ok(());
    for ev in events.by_ref() {
        last = ev.map(|_| ());
    }
    let err = last.unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert!(err.message().unwrap().contains("(line "), "got: {err}");
    // the same verdict through status()
    let status_err = puller.status().unwrap_err();
    assert_eq!(status_err.kind(), ErrorKind::Parse);
    assert!(
        status_err.message().unwrap().contains("(line "),
        "got: {status_err}"
    );
    // a clean run reports Ok
    let mut clean = Puller::new(b"a: 1\n").unwrap();
    while clean.next_event().is_some() {}
    clean.status().unwrap();
}

#[test]
fn push_visits_every_event_in_order() {
    let src = b"a: 1\nb: [two, three]\n";
    let mut kinds = Vec::new();
    let mut values = Vec::new();
    push(src, |ev| {
        kinds.push(ev.kind());
        if let Some(v) = ev.value_str() {
            values.push(v.to_owned());
        }
        true
    })
    .unwrap();
    use EventKind::*;
    assert_eq!(
        kinds,
        vec![
            StreamStart,
            DocumentStart,
            MappingStart,
            Scalar,
            Scalar,
            Scalar,
            SequenceStart,
            Scalar,
            Scalar,
            SequenceEnd,
            MappingEnd,
            DocumentEnd,
            StreamEnd,
        ]
    );
    assert_eq!(values, ["a", "1", "b", "two", "three"]);
}

#[test]
fn push_callback_false_aborts_at_the_event() {
    let mut seen = 0;
    let err = push(b"a: 1\nb: 2\nc: 3\n", |_| {
        seen += 1;
        seen < 4
    })
    .unwrap_err();
    assert_eq!(seen, 4, "the aborting event was delivered");
    assert_eq!(err.kind(), ErrorKind::Parse);
    let msg = err.message().unwrap_or_default();
    assert!(msg.contains("aborted"), "got: {msg:?}");
    assert!(
        msg.contains("(line "),
        "the abort carries its position: {msg:?}"
    );
}

#[test]
fn push_reports_parse_failures_with_position() {
    let err = push(b"a: [1,\n", |_| true).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert!(err.message().unwrap().contains("(line "), "got: {err}");
}

#[test]
fn recorder_drains_per_chunk_and_flushes_final() {
    let mut rec = Recorder::new().unwrap();
    // chunk 1 closes the first document (its `---` closes doc 1)
    rec.feed(b"a: 1\n---\n", false).unwrap();
    let first: Vec<Option<String>> = rec
        .records()
        .filter(|ev| ev.kind() == EventKind::Scalar)
        .map(|ev| ev.value_str().map(str::to_owned))
        .collect();
    assert_eq!(first, [Some("a".into()), Some("1".into())]);
    assert_eq!(rec.record_count(), rec.records().len());

    // chunk 2 with the final flag flushes the trailing document
    rec.feed(b"b: 2\n", true).unwrap();
    let second: Vec<Option<String>> = rec
        .records()
        .filter(|ev| ev.kind() == EventKind::Scalar)
        .map(|ev| ev.value_str().map(str::to_owned))
        .collect();
    assert_eq!(second, [Some("b".into()), Some("2".into())]);

    // one stream per recorder: a feed after the final is an argument error
    let err = rec.feed(b"c: 3\n", true).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Arg);
}

#[test]
fn recorder_arena_spans_are_byte_offsets() {
    // multibyte UTF-8: the span lengths are BYTES, not characters (the
    // yeptris#1362 byte-offset law the bindings mirror)
    let mut rec = Recorder::new().unwrap();
    rec.feed("k: r\u{e9}\u{2014}x\n".as_bytes(), true).unwrap();
    let scalars: Vec<&str> = rec
        .records()
        .filter(|ev| ev.kind() == EventKind::Scalar)
        .map(|ev| ev.value_str().expect("utf-8 scalar"))
        .collect();
    assert_eq!(scalars, ["k", "r\u{e9}\u{2014}x"]);
    assert_eq!("r\u{e9}\u{2014}x".len(), 7);
    // the arena holds the concatenated bytes the records index (the
    // multibyte scalar's span is its full 7 bytes, contiguous)
    let needle = "r\u{e9}".as_bytes();
    assert!(rec.arena().windows(needle.len()).any(|w| w == needle));
    assert!(rec
        .arena()
        .windows("r\u{e9}\u{2014}x".len())
        .any(|w| w == "r\u{e9}\u{2014}x".as_bytes()));
}

#[test]
fn recorder_record_tag_ids_are_the_typing_ssot() {
    let mut rec = Recorder::new().unwrap();
    rec.feed(b"i: 7\nb: true\nn: ~\ns: str\nq: '7'\n", true)
        .unwrap();
    let by_value = |v: &[u8]| -> Vec<TagId> {
        rec.records()
            .filter(|ev| ev.value() == Some(v))
            .filter_map(|ev| ev.tag_id())
            .collect()
    };
    assert_eq!(by_value(b"7"), vec![TagId::Int, TagId::Str]); // int 7 and quoted '7'
    assert_eq!(by_value(b"true"), vec![TagId::Bool]);
    assert_eq!(by_value(b"~"), vec![TagId::Null]);
    assert_eq!(by_value(b"str"), vec![TagId::Str]);
    // pull/push events do not carry the resolved id
    let mut puller = Puller::new(b"i: 7\n").unwrap();
    for ev in puller.events() {
        assert_eq!(ev.unwrap().tag_id(), None);
    }
}

#[test]
fn recorder_compat_11_reproduces_psych_typing() {
    // `on` is a string under YAML 1.2 core (the default recorder) and
    // a bool under the libyaml/Psych 1.1 schema (compat_11)
    let mut core = Recorder::new().unwrap();
    core.feed(b"on: x\n", true).unwrap();
    let core_key_all = core
        .records()
        .filter(|ev| ev.value() == Some(&b"on"[..]))
        .find_map(|ev| ev.tag_id())
        .unwrap();
    assert_eq!(core_key_all, TagId::Str);

    let mut compat = Recorder::compat_11().unwrap();
    compat.feed(b"on: x\n", true).unwrap();
    let compat_key = compat
        .records()
        .filter(|ev| ev.value() == Some(&b"on"[..]))
        .find_map(|ev| ev.tag_id())
        .unwrap();
    assert_eq!(compat_key, TagId::Bool);
}

#[test]
fn recorder_parse_failure_still_drains_the_prefix() {
    let mut rec = Recorder::new().unwrap();
    let err = rec.feed(b"a: 1\nb: [2,\n", true).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    let values: Vec<&str> = rec
        .records()
        .filter(|ev| ev.kind() == EventKind::Scalar)
        .filter_map(|ev| ev.value_str())
        .collect();
    assert_eq!(values, ["a", "1", "b", "2"]);
}
