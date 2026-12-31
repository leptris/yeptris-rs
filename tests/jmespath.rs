//! The JMESPath query face (yeptris-rs#237): jmespath.h at C/Ruby/
//! Python/JS parity — the one-pass evaluation over the strict-JSON
//! tape and DOM routes, the result value graph, the five typed error
//! classes, and the data-text / `Value` input routes.

use yeptris::jmespath::{self, Expression};
use yeptris::json::Tape;
use yeptris::{Document, ErrorKind, Mapping, Number, Value};

const DOC: &str = r#"{"foo":{"bar":[1,2,3],"baz":"qux"},
  "list":[{"a":1,"b":"x"},{"a":4,"b":"y"},{"a":10,"b":"z"}],"n":-3,"s":"héllo"}"#;

fn key(name: &str) -> Value {
    Value::String(name.to_owned())
}

fn seq_ints(xs: &[i64]) -> Value {
    Value::Sequence(xs.iter().map(|&v| Value::Number(Number::I64(v))).collect())
}

fn seq_strings(xs: &[&str]) -> Value {
    Value::Sequence(xs.iter().map(|s| key(s)).collect())
}

#[test]
fn the_face_is_available_on_the_pinned_engine() {
    assert!(jmespath::available());
}

#[test]
fn field_paths_missing_and_literals() {
    assert_eq!(
        jmespath::search("foo.bar", DOC).unwrap(),
        seq_ints(&[1, 2, 3])
    );
    assert_eq!(
        jmespath::search("foo.bar[0]", DOC).unwrap(),
        Value::Number(Number::I64(1))
    );
    assert_eq!(
        jmespath::search("foo.bar[-1]", DOC).unwrap(),
        Value::Number(Number::I64(3))
    );
    assert_eq!(jmespath::search("foo.nope", DOC).unwrap(), Value::Null);
    assert_eq!(
        jmespath::search("foo.nope.deeper", DOC).unwrap(),
        Value::Null
    );
    assert_eq!(
        jmespath::search("list[1].b", DOC).unwrap(),
        Value::String("y".into())
    );
    assert_eq!(
        jmespath::search("@.foo.baz", DOC).unwrap(),
        Value::String("qux".into())
    );
    assert_eq!(
        jmespath::search("n", DOC).unwrap(),
        Value::Number(Number::I64(-3))
    );
    assert_eq!(
        jmespath::search("s", DOC).unwrap(),
        Value::String("héllo".into())
    );
    // a JSON literal expression builds its own value
    assert_eq!(
        jmespath::search("`{\"a\": [1, true, null]}`.a[1]", "{}").unwrap(),
        Value::Bool(true)
    );
}

#[test]
fn projections_filters_and_functions() {
    assert_eq!(
        jmespath::search("list[*].a", DOC).unwrap(),
        seq_ints(&[1, 4, 10])
    );
    assert_eq!(
        jmespath::search("list[?a > `2`].b", DOC).unwrap(),
        seq_strings(&["y", "z"])
    );
    assert_eq!(
        jmespath::search("list[?a >= `4` && b != 'z'].a", DOC).unwrap(),
        seq_ints(&[4])
    );
    assert_eq!(
        jmespath::search("list[*].a | [1]", DOC).unwrap(),
        Value::Number(Number::I64(4))
    );
    assert_eq!(
        jmespath::search("length(foo.bar)", DOC).unwrap(),
        Value::Number(Number::I64(3))
    );
    assert_eq!(
        jmespath::search("keys(foo) | sort(@)", DOC).unwrap(),
        seq_strings(&["bar", "baz"])
    );
    assert_eq!(
        jmespath::search("type(foo)", DOC).unwrap(),
        Value::String("object".into())
    );
    assert_eq!(
        jmespath::search("join('-', ['a','b','c'])", "{}").unwrap(),
        Value::String("a-b-c".into())
    );
    assert_eq!(
        jmespath::search("sum(`[1,2,3]`)", "{}").unwrap(),
        Value::Number(Number::I64(6))
    );
}

#[test]
fn result_value_kinds() {
    let got = jmespath::search(
        "@",
        r#"{"i":7,"f":2.5,"s":"x","b":true,"n":null,"a":[1,"two"],"o":{"k":false}}"#,
    )
    .unwrap();
    let mut inner = Mapping::new();
    inner.insert(key("k"), Value::Bool(false));
    let mut expected = Mapping::new();
    expected.insert(key("i"), Value::Number(Number::I64(7)));
    expected.insert(key("f"), Value::Number(Number::F64(2.5)));
    expected.insert(key("s"), Value::String("x".into()));
    expected.insert(key("b"), Value::Bool(true));
    expected.insert(key("n"), Value::Null);
    expected.insert(
        key("a"),
        Value::Sequence(vec![
            Value::Number(Number::I64(1)),
            Value::String("two".into()),
        ]),
    );
    expected.insert(key("o"), Value::Mapping(inner));
    assert_eq!(got, Value::Mapping(expected));

    // an empty array and an empty object materialize empty
    assert_eq!(
        jmespath::search("a", r#"{"a":[]}"#).unwrap(),
        Value::Sequence(vec![])
    );
    assert_eq!(
        jmespath::search("o", r#"{"o":{}}"#).unwrap(),
        Value::Mapping(Mapping::new())
    );
}

#[test]
fn yaml_text_uses_the_dom_route() {
    assert_eq!(
        jmespath::search("a.b", "a:\n  b: hello\n").unwrap(),
        Value::String("hello".into())
    );
    assert_eq!(
        jmespath::search("a", "a: 1\n").unwrap(),
        Value::Number(Number::I64(1))
    );
    // strict JSON wins when the text parses as JSON
    assert_eq!(
        jmespath::search("a", r#"{"a":1}"#).unwrap(),
        Value::Number(Number::I64(1))
    );
    // a text neither format parses reports the YAML diagnostic
    let err = jmespath::search("@", "a: [1,\n").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::Parse);
    assert!(err.line() >= 1);
}

#[test]
fn empty_yaml_stream_evaluates_null_data() {
    assert_eq!(jmespath::search("@", "").unwrap(), Value::Null);
    assert_eq!(
        jmespath::search("@", "# just a comment\n").unwrap(),
        Value::Null
    );
    assert_eq!(jmespath::search_json("@", "").unwrap(), "null");
    // null data still evaluates expressions against it
    assert_eq!(
        jmespath::search("length(@)", "").unwrap_err().kind(),
        ErrorKind::JmespathType
    );
}

#[test]
fn value_input_round_trips_through_the_json_emit_route() {
    let mut item_a = Mapping::new();
    item_a.insert(key("name"), Value::String("a".into()));
    item_a.insert(key("price"), Value::Number(Number::I64(5)));
    let mut item_b = Mapping::new();
    item_b.insert(key("name"), Value::String("b".into()));
    item_b.insert(key("price"), Value::Number(Number::I64(12)));
    let mut root = Mapping::new();
    root.insert(
        key("items"),
        Value::Sequence(vec![Value::Mapping(item_a), Value::Mapping(item_b)]),
    );
    let value = Value::Mapping(root);
    assert_eq!(
        jmespath::search_value("items[?price > `10`].name", &value).unwrap(),
        seq_strings(&["b"])
    );
    // a scalar root rides the same dump route
    assert_eq!(
        jmespath::search_value("@", &Value::Number(Number::I64(7))).unwrap(),
        Value::Number(Number::I64(7))
    );
}

#[test]
fn expression_evaluates_documents_and_tapes() {
    let expr = Expression::compile("foo.bar").unwrap();
    // DOM route: YAML parse builds the tree
    let yaml = Document::parse(b"foo:\n  bar: [1, 2]\n").unwrap();
    assert_eq!(expr.eval_document(&yaml).unwrap(), seq_ints(&[1, 2]));
    // lazy-tape route: a strict JSON parse evaluates without materializing
    let json = Document::parse_json(br#"{"foo":{"bar":[1,2]}}"#).unwrap();
    assert_eq!(expr.eval_document(&json).unwrap(), seq_ints(&[1, 2]));
    // raw tape route
    let tape = Tape::parse(r#"{"foo":{"bar":[1,2]}}"#).unwrap();
    assert_eq!(expr.eval_tape(&tape).unwrap(), seq_ints(&[1, 2]));
    assert_eq!(expr.eval_tape_json(&tape).unwrap(), "[1,2]");
    assert_eq!(expr.eval_document_json(&json).unwrap(), "[1,2]");
    // the compiled expression is shareable across threads (jmespath.h)
    fn assert_send_sync<T: Send + Sync>() {}
    assert_send_sync::<Expression>();
}

#[test]
fn compile_errors_carry_their_class_and_column() {
    let err = Expression::compile("foo.").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathSyntax);
    assert_eq!(err.status(), 12);
    assert_eq!(err.line(), 1);
    assert!(err.col() > 1, "col {}", err.col());
    let msg = err.message().unwrap_or_default().to_owned();
    assert!(msg.contains("syntax error"), "got: {msg}");
    assert!(msg.contains("(line 1, column "), "got: {msg}");

    let err = Expression::compile("").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathSyntax);
    assert_eq!((err.line(), err.col()), (1, 1));

    let err = Expression::compile("unknown_function(`1`)").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathUnknownFunction);
    assert_eq!(err.status(), 13);

    let err = Expression::compile("abs()").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathArity);
    assert_eq!(err.status(), 14);

    let err = Expression::compile("merge()").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathArity);

    // the one-call search surfaces the same compile failure
    let err = jmespath::search("foo..bar", "{}").unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathSyntax);
}

#[test]
fn eval_errors_carry_their_class() {
    let err = jmespath::search("abs(s)", DOC).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathType);
    assert_eq!(err.status(), 15);
    assert!(err.message().is_some());

    let err = jmespath::search("length(n)", DOC).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathType);

    let err = jmespath::search("foo.bar[8:2:0]", DOC).unwrap_err();
    assert_eq!(err.kind(), ErrorKind::JmespathValue);
    assert_eq!(err.status(), 16);

    // a non-array slice is null before the step is consulted
    assert_eq!(jmespath::search("foo[8:2:0]", DOC).unwrap(), Value::Null);

    // an evaluation error carries no source position (line/col are 0)
    let err = jmespath::search("abs(s)", DOC).unwrap_err();
    assert_eq!((err.line(), err.col()), (0, 0));
}

#[test]
fn search_json_returns_the_compact_result_image() {
    assert_eq!(jmespath::search_json("foo.bar", DOC).unwrap(), "[1,2,3]");
    assert_eq!(
        jmespath::search_json("foo", r#"{"foo":{"k":"v"}}"#).unwrap(),
        r#"{"k":"v"}"#
    );
    assert_eq!(jmespath::search_json("nope", "{}").unwrap(), "null");
    assert_eq!(
        jmespath::search_json("s", r#"{"s":"a\"b\n"}"#).unwrap(),
        r#""a\"b\n""#
    );
    // non-finite floats ride the quoted engine word (strict JSON)
    assert_eq!(
        jmespath::search_json("a", r#"{"a":1e400}"#).unwrap(),
        r#"".inf""#
    );
    // escape-image of a control character
    let ctrl = jmespath::search_json("a", r#"{"a":"\u0001x"}"#).unwrap();
    assert_eq!(ctrl, r#""\u0001x""#);
}
