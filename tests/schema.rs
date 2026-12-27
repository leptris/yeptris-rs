//! The schema-validation face (yeptris-rs#231): compile-once /
//! validate-many, typed violations over the engine's diagnostic report,
//! the compile-failure channel, `validate_doc`, and the handle's thread
//! law. Semantics are owned by the engine's unit suite
//! (test_validate.cpp) and its JSON-Schema-Test-Suite conformance
//! driver; this file keeps the binding honest.

use std::sync::Arc;

use yeptris::schema::{Schema, SchemaCompileError, Violation};
use yeptris::{Document, ErrorKind};

const SCHEMA: &str = r#"{
  "type": "object",
  "properties": {
    "name": {"type": "string", "minLength": 1},
    "port": {"type": "integer", "minimum": 1}
  },
  "required": ["name", "port"]
}"#;

#[test]
fn compiles_and_validates() {
    let schema = Schema::compile(SCHEMA).unwrap();
    assert!(schema
        .validate(b"name: srv\nport: 8080\n")
        .unwrap()
        .is_empty());

    let bad = schema.validate(b"name: ''\nport: 0\n").unwrap();
    assert_eq!(bad.len(), 2);
    assert_eq!(bad[0].path, "/name");
    assert_eq!(bad[0].keyword, "minLength");
    assert_eq!(bad[0].schema_path, "/minLength");
    assert_eq!(bad[0].code, 14); // YEPTRIS_DIAG_MIN_LENGTH
    assert!(bad[0].message.contains("shorter"), "{}", bad[0].message);
    assert_eq!(bad[1].path, "/port");
    assert_eq!(bad[1].keyword, "minimum");
    assert_eq!(bad[1].schema_path, "/minimum");
    assert!(
        bad[1].message.contains("less than the minimum"),
        "{}",
        bad[1].message
    );
    // Display reads the instance path and the engine's explanation
    let shown = bad[1].to_string();
    assert!(shown.starts_with("/port: "), "{shown}");

    // a required miss points at the MISSING leaf's pointer
    let missing = schema.validate(b"port: 1\n").unwrap();
    assert_eq!(missing.len(), 1);
    assert_eq!(missing[0].path, "/name");
    assert_eq!(missing[0].keyword, "required");
    assert!(
        missing[0].message.contains("name"),
        "{}",
        missing[0].message
    );

    assert!(schema.is_valid("name: a\nport: 1\n"));
    assert!(!schema.is_valid("port: 1\n"));
}

#[test]
fn compile_errors_carry_the_engine_diagnostics() {
    // the schema bytes hold no document
    let err: SchemaCompileError = Schema::compile("").unwrap_err();
    assert!(err.diag.contains("hold no document"), "{}", err.diag);
    assert!(
        err.to_string().starts_with("schema compile failed: "),
        "{}",
        err
    );

    // the schema bytes do not parse: the engine's parse error (with
    // its line/column) rides the same channel
    let err = Schema::compile("{unbalanced").unwrap_err();
    assert!(!err.diag.is_empty());
    let _box: Box<dyn std::error::Error> = Box::new(err);
}

#[test]
fn type_required_properties() {
    let schema = Schema::compile(
        r#"{"type":"object","required":["name"],"properties":{"name":{"type":"string"}}}"#,
    )
    .unwrap();
    assert!(schema.is_valid("name: yeptris\n"));

    let d = schema.validate(b"other: 1\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "required");
    assert_eq!(d[0].path, "/name");

    let d = schema.validate(b"name: [x]\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "type");
    assert_eq!(d[0].schema_path, "/type");
    assert_eq!(d[0].path, "/name");
    assert_eq!(d[0].code, 5); // YEPTRIS_DIAG_TYPE
                              // the engine names both sides of the miss
    assert!(d[0].message.contains("array"), "{}", d[0].message);
    assert!(d[0].message.contains("string"), "{}", d[0].message);

    // the core data model rides the walk: 1.0 IS an integer, "y" is a
    // boolean, and a plain word is a string
    let int = Schema::compile(r#"{"type":"integer"}"#).unwrap();
    assert!(int.is_valid("1.0\n"));
    assert!(!int.is_valid("y\n"));
    let num = Schema::compile(r#"{"type":"number"}"#).unwrap();
    let d = num.validate(b"y\n").unwrap();
    assert_eq!(d[0].keyword, "type");
}

#[test]
fn items_and_prefix_items() {
    let schema = Schema::compile(r#"{"type":"array","items":{"type":"integer"}}"#).unwrap();
    assert!(schema.is_valid("- 1\n- 2\n"));
    let d = schema.validate(b"- 1\n- x\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "/1");
    assert_eq!(d[0].keyword, "type");

    // prefixItems: the first slot is a string, the tail is integers
    let tuple = Schema::compile(
        r#"{"type":"array","prefixItems":[{"type":"string"}],"items":{"type":"integer"}}"#,
    )
    .unwrap();
    assert!(tuple.is_valid("- ok\n- 2\n"));
    let d = tuple.validate(b"- 1\n- 2\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "/0");
    assert_eq!(d[0].keyword, "type");
}

#[test]
fn numeric_bounds() {
    let min = Schema::compile(r#"{"minimum":3}"#).unwrap();
    assert!(min.is_valid("3\n"));
    let d = min.validate(b"2\n").unwrap();
    assert_eq!(d[0].keyword, "minimum");
    assert_eq!(d[0].schema_path, "/minimum");
    assert_eq!(d[0].path, ""); // the root instance
    assert_eq!(d[0].line, 1);
    assert_eq!(d[0].col, 1);

    let max = Schema::compile(r#"{"maximum":10}"#).unwrap();
    assert!(max.is_valid("10\n"));
    let d = max.validate(b"10.5\n").unwrap();
    assert_eq!(d[0].keyword, "maximum");
    assert_eq!(d[0].schema_path, "/maximum");

    let ex = Schema::compile(r#"{"exclusiveMinimum":3,"exclusiveMaximum":10}"#).unwrap();
    let d = ex.validate(b"3\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "exclusiveMinimum");
    let d = ex.validate(b"10\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "exclusiveMaximum");
    assert_eq!(d[0].schema_path, "/exclusiveMaximum");

    // the engine's libm-free quotient test (its own pinned rows):
    // 4.5 is a multiple of 1.5, 0.0075 of 0.0001 — 0.00751 is not
    let mult = Schema::compile(r#"{"multipleOf":1.5}"#).unwrap();
    assert!(mult.is_valid("4.5\n"));
    let mult = Schema::compile(r#"{"multipleOf":0.0001}"#).unwrap();
    assert!(mult.is_valid("0.0075\n"));
    let d = mult.validate(b"0.00751\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "multipleOf");
    assert_eq!(d[0].schema_path, "/multipleOf");
    // non-numeric instances ignore the keyword (2020-12)
    assert!(Schema::compile(r#"{"multipleOf":2}"#)
        .unwrap()
        .is_valid("text\n"));
}

#[test]
fn pattern_uses_the_bounded_kernel() {
    let schema = Schema::compile(r#"{"type":"string","pattern":"^[a-z]+$"}"#).unwrap();
    assert!(schema.is_valid("abc\n"));
    let d = schema.validate(b"\"ABC\"\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "");
    assert_eq!(d[0].keyword, "pattern");
    assert_eq!(d[0].schema_path, "/pattern");
}

#[test]
fn enum_and_const() {
    let e = Schema::compile(r#"{"enum":[1, 2.5, "a", null, true]}"#).unwrap();
    assert!(e.is_valid("'a'\n"));
    assert!(e.is_valid("null\n"));
    assert!(e.is_valid("true\n"));
    let d = e.validate(b"3\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "enum");
    assert_eq!(d[0].schema_path, "/enum");
    assert!(d[0].message.contains("enum"), "{}", d[0].message);

    let c = Schema::compile(r#"{"const":"x"}"#).unwrap();
    assert!(c.is_valid("x\n"));
    let d = c.validate(b"y\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "const");
    assert_eq!(d[0].schema_path, "/const");
    assert_eq!(d[0].message, "value is not the constant");
}

#[test]
fn combinators_any_of_one_of_all_of_not() {
    let any = Schema::compile(r#"{"anyOf":[{"type":"integer"},{"type":"string"}]}"#).unwrap();
    assert!(any.is_valid("'s'\n"));
    assert!(any.is_valid("7\n"));
    let d = any.validate(b"[1]\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "anyOf");
    assert_eq!(d[0].schema_path, "/anyOf");

    let one = Schema::compile(r#"{"oneOf":[{"type":"integer"},{"minimum":5}]}"#).unwrap();
    assert!(one.is_valid("1\n")); // integer only
    assert!(one.is_valid("5.5\n")); // minimum only
    let d = one.validate(b"7\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "oneOf");
    assert!(d[0].message.contains('2'), "{}", d[0].message);

    let all =
        Schema::compile(r#"{"allOf":[{"type":"object"},{"properties":{"a":{"type":"integer"}}}]}"#)
            .unwrap();
    assert!(all.is_valid("a: 1\n"));
    let d = all.validate(b"a: x\n").unwrap();
    assert_eq!(d[0].keyword, "type");
    assert_eq!(d[0].path, "/a");

    let not = Schema::compile(r#"{"not":{"type":"integer"}}"#).unwrap();
    assert!(not.is_valid("'x'\n"));
    let d = not.validate(b"1\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "not");
    assert_eq!(d[0].schema_path, "/not");
}

#[test]
fn additional_properties_bool_and_schema() {
    let schema =
        Schema::compile(r#"{"type":"object","properties":{"a":{}},"additionalProperties":false}"#)
            .unwrap();
    assert!(schema.is_valid("a: 1\n"));
    let d = schema.validate(b"a: 1\nextra: 2\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "additionalProperties");
    assert_eq!(d[0].schema_path, "/additionalProperties");
    assert_eq!(d[0].path, ""); // the OBJECT carries the extra key
    assert!(d[0].message.contains("extra"), "{}", d[0].message);

    let typed = Schema::compile(r#"{"additionalProperties":{"type":"string"}}"#).unwrap();
    assert!(typed.is_valid("any: text\n"));
    let d = typed.validate(b"any: [1]\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "type");
    assert_eq!(d[0].path, "/any");
}

#[test]
fn diagnostic_paths_are_json_pointers() {
    // ~0/~1 escaping of the key tokens
    let schema =
        Schema::compile(r#"{"properties":{"a/b":{"type":"integer"},"k~":{"type":"integer"}}}"#)
            .unwrap();
    let d = schema.validate(b"'a/b': x\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "/a~1b");
    let d = schema.validate(b"'k~': x\n").unwrap();
    assert_eq!(d[0].path, "/k~0");

    // nested pointers are the instance path
    let nested = Schema::compile(
        r#"{"properties":{"resources":{"properties":{"andale32":{"properties":{
            "sha256":{"type":"string"}}}}}}}"#,
    )
    .unwrap();
    let d = nested
        .validate(b"resources:\n  andale32:\n    sha256: 6\n")
        .unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "/resources/andale32/sha256");
    assert_eq!(d[0].keyword, "type");
}

#[test]
fn local_refs_resolve_and_carry_paths() {
    let schema = Schema::compile(
        r##"{"$defs":{"int":{"type":"integer"}},"properties":{"n":{"$ref":"#/$defs/int"}}}"##,
    )
    .unwrap();
    assert!(schema.is_valid("n: 4\n"));
    let d = schema.validate(b"n: \"x\"\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].keyword, "type");
    assert_eq!(d[0].path, "/n");
}

#[test]
fn boolean_schemas_and_unknown_keywords() {
    let always = Schema::compile("true").unwrap();
    assert!(always.is_valid("anything: [1, 2]\n"));

    let never = Schema::compile("false").unwrap();
    let d = never.validate(b"anything: 1\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].code, 24); // YEPTRIS_DIAG_FALSE_SCHEMA
    assert_eq!(d[0].keyword, ""); // no JSON Schema keyword: the root location
    assert_eq!(d[0].schema_path, "");
    assert_eq!(d[0].message, "the schema is false here");

    let open =
        Schema::compile(r#"{"x-vendor":true,"type":5,"properties":{"k":{"type":"integer"}}}"#)
            .unwrap();
    assert!(open.is_valid("k: 1\n"));
    assert!(!open.is_valid("k: s\n"));

    assert!(Schema::compile("{}").unwrap().is_valid("[1, 2]\n"));
}

#[test]
fn multi_document_streams_attribute_diagnostics() {
    let schema =
        Schema::compile(r#"{"properties":{"name":{"type":"string","pattern":"^[a-z]+$"}}}"#)
            .unwrap();
    let d = schema.validate(b"name: ok\n---\nname: Nope\n").unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "/1/name"); // document 1 of the stream
    assert_eq!(d[0].keyword, "pattern");

    // an empty instance stream is valid
    assert!(schema.validate(b"").unwrap().is_empty());
}

#[test]
fn syntax_errors_are_statuses_not_violations() {
    let schema = Schema::compile("{}").unwrap();
    let err = schema.validate(b"a: [1, 2\n").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert!(err.message().is_some(), "{err}");
    // the boolean form answers false, never a panic
    assert!(!schema.is_valid("a: [1, 2\n"));
    // ill-formed UTF-8 is the encoding status
    let err = schema.validate(b"a: \xff\xfe\n").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Encoding);
}

#[test]
fn validate_doc_reuses_a_parse() {
    let schema = Schema::compile(SCHEMA).unwrap();
    let doc = Document::parse(b"name: a\nport: 1\n").unwrap();
    assert!(schema.validate_doc(&doc).unwrap().is_empty());

    // same verdicts as the bytes door on the same input (the positions
    // name the canonical re-spelling, so compare the verdict fields)
    let input = b"name: ''\nport: x\n";
    let doc = Document::parse(input).unwrap();
    let via_doc = schema.validate_doc(&doc).unwrap();
    let via_bytes = schema.validate(input).unwrap();
    let key = |v: &Violation| (v.code, v.keyword, v.path.clone(), v.message.clone());
    let doc_sides: Vec<_> = via_doc.iter().map(key).collect();
    let byte_sides: Vec<_> = via_bytes.iter().map(key).collect();
    assert_eq!(doc_sides, byte_sides);
    assert_eq!(via_doc.len(), 2);

    // a multi-document document set rides the stream attribution too
    // (the second document misses minLength)
    let doc = Document::parse(b"name: ok\nport: 1\n---\nname: ''\nport: 1\n").unwrap();
    assert_eq!(doc.document_count(), 2);
    let d = schema.validate_doc(&doc).unwrap();
    assert_eq!(d.len(), 1);
    assert_eq!(d[0].path, "/1/name");
    assert_eq!(d[0].keyword, "minLength");
}

#[test]
fn handle_is_send_and_sync_and_drops_cleanly() {
    fn assert_send_sync<T: Send + Sync>() {}
    assert_send_sync::<Schema>();

    // the engine's thread law: one immutable handle, many threads, a
    // caller-owned report per call
    let schema = Arc::new(
        Schema::compile(r#"{"properties":{"port":{"type":"integer","minimum":1}}}"#).unwrap(),
    );
    let handles: Vec<_> = (0..4)
        .map(|i| {
            let s = Arc::clone(&schema);
            std::thread::spawn(move || {
                let doc = format!("port: {}\n", 1000 + i);
                assert!(s.validate(doc.as_bytes()).unwrap().is_empty());
                let bad = s.validate(b"port: 0\n").unwrap();
                assert_eq!(bad.len(), 1);
            })
        })
        .collect();
    for h in handles {
        h.join().unwrap();
    }

    // an unvalidated handle drops clean (the engine's freed-handle
    // contract); Debug names the face, never a pointer
    let untouched = Schema::compile("{}").unwrap();
    assert_eq!(format!("{untouched:?}"), "Schema(compiled)");
    drop(untouched);
}
