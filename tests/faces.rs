//! The JSON and CBOR faces (yeptris-rs#17) — parity with the py and
//! Ruby bindings: one document model, three serializations.

use serde::{Deserialize, Serialize};
use yeptris::{Document, ErrorKind};

#[derive(Debug, PartialEq, Serialize, Deserialize)]
struct Repo {
    name: String,
    langs: Vec<String>,
    stars: u64,
    ratio: f64,
    archived: bool,
    parent: Option<String>,
}

fn sample() -> Repo {
    Repo {
        name: "yeptris".into(),
        langs: vec!["c".into(), "rust".into()],
        stars: 42,
        ratio: 3.5,
        archived: false,
        parent: None,
    }
}

#[test]
fn json_struct_round_trip() {
    let r = sample();
    let text = yeptris::json::to_string(&r).unwrap();
    let back: Repo = yeptris::json::from_str(&text).unwrap();
    assert_eq!(back, r);
}

#[test]
fn json_parse_and_serialize_canonical() {
    let v = yeptris::json::parse(r#"{"b": [1, 2], "a": null}"#).unwrap();
    // byte-minimal separators by default (yeptris-rs#189): serde_json's
    // shape, with the engine's root newline after a container root
    let out = yeptris::json::serialize(&v).unwrap();
    assert_eq!(out, "{\"b\":[1,2],\"a\":null}\n");
    // the padded form the crate wrote through 0.6.110, now an option
    let padded = yeptris::json::SerializeOptions::new().spacing(yeptris::json::Spacing::Spaced);
    assert_eq!(
        yeptris::json::serialize_with(&v, &padded).unwrap(),
        "{\"b\": [1, 2], \"a\": null}\n"
    );
    assert_eq!(
        yeptris::json::to_string_with(&v, &padded).unwrap(),
        "{\"b\": [1, 2], \"a\": null}\n"
    );
    assert_eq!(padded.get_spacing(), yeptris::json::Spacing::Spaced);
    assert_eq!(
        yeptris::json::SerializeOptions::new().get_spacing(),
        yeptris::json::Spacing::Compact
    );
}

#[test]
fn json_document_level_apis() {
    let doc = yeptris::Document::parse_json(br#"{"k": [true, 1.5]}"#).unwrap();
    assert_eq!(doc.document_count(), 1);
    // the engine's compact face, byte-minimal (yeptris-rs#189)
    let bytes = doc.serialize_json().unwrap();
    assert_eq!(String::from_utf8(bytes).unwrap(), "{\"k\":[true,1.5]}\n");
    // and the padded face behind the same option
    let padded = yeptris::json::SerializeOptions::new().spacing(yeptris::json::Spacing::Spaced);
    let bytes = doc.serialize_json_with(&padded).unwrap();
    assert_eq!(String::from_utf8(bytes).unwrap(), "{\"k\": [true, 1.5]}\n");
    assert_eq!(
        doc.serialize_json_string_with(&padded).unwrap(),
        "{\"k\": [true, 1.5]}\n"
    );
}

/// The byte-minimal claim on a real tree: `json::serialize` writes
/// serde_json's own bytes plus the engine's root newline, and the two
/// agree semantically on the same parse.
#[test]
fn json_output_is_byte_minimal() {
    // (serde_json's Map is a BTreeMap: it writes keys sorted, so the
    // input carries them sorted and this stays a byte comparison)
    let text =
        r#"{"users":[{"id":1,"n":null,"name":"ada","ok":true,"score":1.5,"tags":["a","b"]}]}"#;
    let mine = yeptris::json::parse(text).unwrap();
    let theirs: serde_json::Value = serde_json::from_str(text).unwrap();
    let mine_text = yeptris::json::serialize(&mine).unwrap();
    let theirs_text = serde_json::to_string(&theirs).unwrap();
    assert_eq!(mine_text, format!("{theirs_text}\n"));
    // a scalar root rides bare — no newline to strip
    let scalar = yeptris::json::parse("\"s\"").unwrap();
    assert_eq!(yeptris::json::serialize(&scalar).unwrap(), "\"s\"");
}

#[test]
fn json_malformed_carries_the_error() {
    assert!(yeptris::Document::parse_json(br#"{"k": [1,}"#).is_err());
}

#[test]
fn cbor_known_encodings() {
    // RFC 8949 appendix A values through the engine face.
    assert_eq!(
        yeptris::cbor::encode(&yeptris::Value::Null).unwrap(),
        vec![0xf6]
    );
    assert_eq!(
        yeptris::cbor::encode(&yeptris::Value::Bool(true)).unwrap(),
        vec![0xf5]
    );
    assert_eq!(
        yeptris::cbor::encode(&yeptris::Value::Number(yeptris::Number::U64(1))).unwrap(),
        vec![0x01]
    );
    assert_eq!(
        yeptris::cbor::encode(&yeptris::Value::Number(yeptris::Number::I64(-5))).unwrap(),
        vec![0x24]
    );
    assert_eq!(
        yeptris::cbor::encode(&yeptris::Value::String("a".into())).unwrap(),
        vec![0x61, b'a']
    );
}

#[test]
fn cbor_struct_round_trip() {
    let r = sample();
    let bytes = yeptris::cbor::to_vec(&r).unwrap();
    let back: Repo = yeptris::cbor::from_slice(&bytes).unwrap();
    assert_eq!(back, r);
}

#[test]
fn cbor_document_level_apis() {
    // [1, 2] = 0x82 0x01 0x02; the document BORROWS the input
    // (zero-copy string views, cbors contract) -- the buffer binds
    // first and outlives the document
    let input = [0x82u8, 0x01, 0x02];
    let doc = yeptris::Document::parse_cbor(&input).unwrap();
    let back = doc.serialize_cbor().unwrap();
    assert_eq!(back, vec![0x82, 0x01, 0x02]);
}

#[test]
fn cbor_malformed_carries_the_error() {
    // a definite-length string header claiming 9 bytes with none
    let bad = [0x69u8];
    assert!(yeptris::Document::parse_cbor(&bad).is_err());
}

// A serialize NULL is the engine's "no representation in this format"
// verdict (yeptris/json.h pins it: NULL document / allocation failure
// / zero documents / unserializable), NOT an allocation failure — the
// old mapping to ErrorKind::Memory misled every caller.
#[test]
fn json_serialize_unrepresentable_maps_to_not_representable() {
    // an anchor name carrying a flow indicator (`"`) has no JSON
    // spelling: anchors cannot be quoted in flow, so the engine marks
    // the document unserializable — under normal memory conditions
    let doc = Document::parse(b"a: &\"x v\n").unwrap();
    let err = doc.serialize_json().unwrap_err();
    assert_eq!(err.kind(), ErrorKind::NotRepresentable);
    let msg = err.message().unwrap_or_default();
    assert!(msg.contains("JSON"), "message {msg:?} should mention JSON");
}

#[test]
fn cbor_encode_unrepresentable_maps_to_not_representable() {
    // an alias node has no canonical CBOR item (the engine fails with
    // UNSUPPORTED and surfaces NULL) — under normal memory conditions
    let doc = Document::parse(b"a: &x 1\nb: *x\n").unwrap();
    let err = doc.serialize_cbor().unwrap_err();
    assert_eq!(err.kind(), ErrorKind::NotRepresentable);
    let msg = err.message().unwrap_or_default();
    assert!(msg.contains("CBOR"), "message {msg:?} should mention CBOR");
}

#[test]
fn yaml_serialize_unrepresentable_maps_to_not_representable() {
    // the YAML face's twin of the two pins above: a FLOW-context
    // anchor whose name carries an indicator byte (`?`) has no YAML
    // spelling (writer.c's wr_anchor_check marks the document
    // unserializable — anchors have no quoting syntax), and the NULL
    // arrives with no status to convert, so the NULL verdict is the
    // only signal
    let doc = Document::parse(b"{k: &a?b v}").unwrap();
    let err = doc.serialize().unwrap_err();
    assert_eq!(err.kind(), ErrorKind::NotRepresentable);
    let msg = err.message().unwrap_or_default();
    assert!(msg.contains("YAML"), "message {msg:?} should mention YAML");
}
