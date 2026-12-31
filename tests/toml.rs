//! The TOML 1.0.0 face (yeptris-rs#237): toml.h's parse and emit
//! faces at C/Ruby/Python/JS parity — the parse ledger's scalar
//! typing and date/time tags, the table/array model, the emit writer
//! and its round trip, and the error classes with their 1-based
//! line:col. Semantics are owned by the engine's unit suites
//! (test_toml.cpp, test_toml_emit.cpp); this file keeps the binding
//! honest.

use yeptris::toml;
use yeptris::{Document, ErrorKind, Mapping, Number, Tagged, Value};

fn get<'a>(v: &'a Value, key: &str) -> &'a Value {
    let k = Value::String(key.to_owned());
    match v {
        Value::Mapping(m) => m
            .get(&k)
            .unwrap_or_else(|| panic!("missing key {key:?} in {v:?}")),
        other => panic!("not a mapping: {other:?}"),
    }
}

fn tagged(tag: &str, text: &str) -> Value {
    Value::Tagged(Box::new(Tagged {
        tag: tag.to_owned(),
        value: Value::String(text.to_owned()),
    }))
}

#[test]
fn the_face_is_available_on_the_pinned_engine() {
    assert!(toml::available());
}

#[test]
fn parses_the_representation_ledger() {
    let src = r#"
title = "TOML Example"
literal = 'C:\Users'
flag = true
count = 1_000
neg = -17
hex = 0x10
oct = 0o17
bin = 0b101
ratio = 0.5
tiny = 1e-3
"#;
    let v = toml::parse(src).unwrap();
    assert_eq!(get(&v, "title"), &Value::String("TOML Example".into()));
    assert_eq!(get(&v, "literal"), &Value::String("C:\\Users".into()));
    assert_eq!(get(&v, "flag"), &Value::Bool(true));
    assert_eq!(get(&v, "count"), &Value::Number(Number::I64(1000)));
    assert_eq!(get(&v, "neg"), &Value::Number(Number::I64(-17)));
    // base-prefixed integers normalize to canonical decimal text
    assert_eq!(get(&v, "hex"), &Value::Number(Number::I64(16)));
    assert_eq!(get(&v, "oct"), &Value::Number(Number::I64(15)));
    assert_eq!(get(&v, "bin"), &Value::Number(Number::I64(5)));
    assert_eq!(get(&v, "ratio"), &Value::Number(Number::F64(0.5)));
    assert_eq!(get(&v, "tiny"), &Value::Number(Number::F64(1e-3)));
}

#[test]
fn special_toml_floats_stay_numbers() {
    let v = toml::parse("pos = inf\nneg = -inf\nnotn = nan\n").unwrap();
    assert_eq!(get(&v, "pos"), &Value::Number(Number::F64(f64::INFINITY)));
    assert_eq!(
        get(&v, "neg"),
        &Value::Number(Number::F64(f64::NEG_INFINITY))
    );
    match get(&v, "notn") {
        Value::Number(Number::F64(x)) => assert!(x.is_nan(), "not NaN: {x}"),
        other => panic!("nan became {other:?}"),
    }
}

#[test]
fn date_times_stay_tagged_verbatim_strings() {
    let v = toml::parse(
        "odt = 1979-05-27T07:32:00Z\n\
         ldt = 1979-05-27T07:32:00\n\
         ld = 1979-05-27\n\
         lt = 07:32:00\n",
    )
    .unwrap();
    assert_eq!(
        get(&v, "odt"),
        &tagged("toml:offset-datetime", "1979-05-27T07:32:00Z")
    );
    assert_eq!(
        get(&v, "ldt"),
        &tagged("toml:local-datetime", "1979-05-27T07:32:00")
    );
    assert_eq!(get(&v, "ld"), &tagged("toml:local-date", "1979-05-27"));
    assert_eq!(get(&v, "lt"), &tagged("toml:local-time", "07:32:00"));
}

#[test]
fn multiline_strings_normalize_and_decode_escapes() {
    let src = "basic = \"\"\"\r\nline1\nline2\"\"\"\n\
               lit = '''\nraw\\n'''\n\
               esc = \"a\\tb\\u0041\"\n";
    let v = toml::parse(src).unwrap();
    assert_eq!(get(&v, "basic"), &Value::String("line1\nline2".into()));
    // a literal string keeps its backslash verbatim
    assert_eq!(get(&v, "lit"), &Value::String("raw\\n".into()));
    assert_eq!(get(&v, "esc"), &Value::String("a\tbA".into()));
}

#[test]
fn tables_arrays_and_arrays_of_tables() {
    let src = r#"
[server]
host = "localhost"
ports = [8000, 8001]

[db]
enabled = true
opts = { timeout = 5, tags = ["a", "b"] }

[[products]]
name = "hammer"

[[products]]
name = "nail"
"#;
    let v = toml::parse(src).unwrap();
    let server = get(&v, "server");
    assert_eq!(get(server, "host"), &Value::String("localhost".into()));
    assert_eq!(
        get(server, "ports"),
        &Value::Sequence(vec![
            Value::Number(Number::I64(8000)),
            Value::Number(Number::I64(8001)),
        ])
    );
    let db = get(&v, "db");
    assert_eq!(get(db, "enabled"), &Value::Bool(true));
    let opts = get(db, "opts");
    assert_eq!(get(opts, "timeout"), &Value::Number(Number::I64(5)));
    assert_eq!(
        get(opts, "tags"),
        &Value::Sequence(vec![Value::String("a".into()), Value::String("b".into()),])
    );
    let products = match get(&v, "products") {
        Value::Sequence(items) => items,
        other => panic!("products became {other:?}"),
    };
    assert_eq!(products.len(), 2);
    assert_eq!(get(&products[0], "name"), &Value::String("hammer".into()));
    assert_eq!(get(&products[1], "name"), &Value::String("nail".into()));
}

#[test]
fn empty_document_parses_to_an_empty_mapping() {
    assert_eq!(toml::parse("").unwrap(), Value::Mapping(Mapping::new()));
    assert_eq!(
        toml::parse("# comment\n\t \n").unwrap(),
        Value::Mapping(Mapping::new())
    );
}

#[test]
fn parse_errors_carry_line_col_and_status() {
    let err = toml::parse("a = 1\nb = @\n").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert_eq!(err.status(), 1); // YEPTRIS_ERROR_PARSE
    assert_eq!(err.line(), 2);
    assert_eq!(err.col(), 5);
    let msg = err.message().unwrap_or_default().to_owned();
    assert!(msg.contains("line 2, column 5"), "got: {msg}");
    // the engine's text already spells the position: no second suffix
    assert!(!msg.contains("(line "), "got: {msg}");

    // a redefined table header points at the header's own position
    let err = toml::parse("a = 1\n\n[t]\nx = 1\n[t]\n").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert_eq!(err.line(), 5);
    assert_eq!(err.col(), 4);

    // a value missing at end of input points at the value's first byte
    let err = toml::parse("a = 1\nb = ").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert_eq!((err.line(), err.col()), (2, 5));

    // a malformed date points at the token's first byte
    let err = toml::parse("a = 1\nb = 1979-13-01\n").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert_eq!((err.line(), err.col()), (2, 5));
}

#[test]
fn invalid_utf8_is_an_encoding_error_with_position() {
    // bytes go through the document entry: &str input is UTF-8 by type
    let err = Document::parse_toml(b"a = 1\nb = \"\xff\"").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Encoding);
    assert_eq!(err.status(), 4); // YEPTRIS_ERROR_ENCODING
    assert_eq!((err.line(), err.col()), (2, 6));
    let msg = err.message().unwrap_or_default().to_owned();
    assert!(msg.contains("line 2, column 6"), "got: {msg}");
}

#[test]
fn nesting_past_the_guard_is_a_depth_error() {
    let mut src = String::from("a = ");
    src.push_str(&"[".repeat(300));
    src.push('1');
    src.push_str(&"]".repeat(300));
    let err = toml::parse(&src).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Depth);
    assert_eq!(err.status(), 3); // YEPTRIS_ERROR_DEPTH
    assert!(err.line() >= 1 && err.col() >= 1);
    assert!(err.message().unwrap_or_default().contains("line "));
}

#[test]
fn from_document_matches_parse() {
    let src = "a = 1\nx = inf\nwhen = 1979-05-27\nt = 07:32:00\n";
    let doc = Document::parse_toml(src.as_bytes()).unwrap();
    let v = toml::from_document(&doc).unwrap();
    assert_eq!(v, toml::parse(src).unwrap());
}

#[test]
fn serialize_toml_round_trips_parsed_documents() {
    let src = "\
title = \"TOML\"\n\
flag = true\n\
count = 3\n\
ratio = 1.5\n\
when = 1979-05-27T07:32:00Z\n\
\n\
[server]\n\
host = \"localhost\"\n\
ports = [8000, 8001]\n\
\n\
[[products]]\n\
name = \"hammer\"\n\
\n\
[[products]]\n\
name = \"nail\"\n";
    let doc = Document::parse_toml(src.as_bytes()).unwrap();
    let text = doc.serialize_toml().unwrap();
    // every parsed scalar survives, the date-time bare (not quoted)
    assert!(text.contains("when = 1979-05-27T07:32:00Z"), "got: {text}");
    assert_eq!(toml::parse(&text).unwrap(), toml::parse(src).unwrap());
    // emit is byte-stable on its own output
    let doc2 = Document::parse_toml(text.as_bytes()).unwrap();
    assert_eq!(doc2.serialize_toml().unwrap(), text);

    // all four date/time kinds stay bare through the emit
    let dates = "odt = 1979-05-27T07:32:00Z\n\
                 ldt = 1979-05-27T07:32:00\n\
                 ld = 1979-05-27\n\
                 lt = 07:32:00\n";
    let doc = Document::parse_toml(dates.as_bytes()).unwrap();
    let text = doc.serialize_toml().unwrap();
    assert_eq!(text, dates);
}

#[test]
fn serialize_toml_rejects_what_toml_cannot_spell() {
    // TOML has no null value
    let doc = Document::parse(b"k: null\n").unwrap();
    let err = doc.serialize_toml().unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Unsupported);
    assert!(err.message().unwrap_or_default().contains("null"));

    // a TOML document is a table: a sequence root has no TOML form
    let doc = Document::parse(b"- 1\n- 2\n").unwrap();
    let err = doc.serialize_toml().unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Unsupported);
}

#[test]
fn document_level_apis() {
    let doc = Document::parse_toml(b"a = 1\n[b]\nc = \"x\"\n").unwrap();
    assert_eq!(doc.first_root().unwrap().get("a").unwrap().str(), Some("1"));
    assert_eq!(doc.serialize_toml().unwrap(), "a = 1\n\n[b]\nc = \"x\"\n");

    // a YAML document serializes through the same emit face
    let yaml = Document::parse(b"name: yeptris\nport: 8080\n").unwrap();
    assert_eq!(
        yaml.serialize_toml().unwrap(),
        "name = \"yeptris\"\nport = 8080\n"
    );
}

#[test]
fn binding_side_errors_carry_zero_status_and_position() {
    let err: yeptris::Error = ErrorKind::Arg.into();
    assert_eq!(err.status(), 0);
    assert_eq!(err.line(), 0);
    assert_eq!(err.col(), 0);
}
