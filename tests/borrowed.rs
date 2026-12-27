//! The borrowed serde mode (yeptris-rs#229): `Document::deserialize`
//! ties `'de` to the document borrow so `&'de str` / `&'de [u8]`
//! scalars view the engine's storage with no per-scalar copies, and
//! `Document::borrowed_value` builds the zero-copy `Value` tree. Both
//! are swept against the owned routes over the shared corpus.

mod common;

use std::collections::{BTreeMap, HashMap};

use common::corpus;
use serde::Deserialize;
use yeptris::{from_str, BorrowedValue, Document, Number, Value};

#[derive(Debug, PartialEq, Deserialize)]
struct ConfigRef<'a> {
    name: &'a str,
    port: u16,
    debug: bool,
    #[serde(borrow)]
    tags: Vec<&'a str>,
    #[serde(borrow)]
    tls: Option<TlsRef<'a>>,
}

#[derive(Debug, PartialEq, Deserialize)]
struct TlsRef<'a> {
    cert: &'a str,
    #[serde(default)]
    alpn: Vec<String>,
}

const CONFIG_SRC: &str = "\
name: engine
port: 8080
debug: true
tags: [fast, safe]
tls:
  cert: /etc/cert.pem
  alpn: [h2]
";

#[test]
fn borrowed_struct_fields_view_the_document() {
    let doc = Document::parse(CONFIG_SRC.as_bytes()).unwrap();
    let cfg: ConfigRef<'_> = doc.deserialize().unwrap();
    assert_eq!(
        cfg,
        ConfigRef {
            name: "engine",
            port: 8080,
            debug: true,
            tags: vec!["fast", "safe"],
            tls: Some(TlsRef {
                cert: "/etc/cert.pem",
                alpn: vec!["h2".into()],
            }),
        }
    );
    // the plain scalar really is a view into the parsed buffer — the
    // engine's zero-copy span, not a copy
    let base = CONFIG_SRC.as_bytes().as_ptr() as usize;
    let name = cfg.name.as_ptr() as usize;
    assert!(
        (base..base + CONFIG_SRC.len()).contains(&name),
        "a plain scalar must borrow the input buffer"
    );
}

#[test]
fn quoted_escaped_block_and_unicode_scalars_borrow_too() {
    #[derive(Debug, PartialEq, Deserialize)]
    struct Doc<'a> {
        sq: &'a str,
        dq: &'a str,
        esc: &'a str,
        block: &'a str,
        folded: &'a str,
        unicode: &'a str,
        plain: &'a str,
    }
    let src = "\
sq: 'single'
dq: \"double\"
esc: \"tab\\there\"
block: |
  line1
  line2
folded: >
  fold1
  fold2
unicode: 'héllo — ünïcode ✓'
plain: ünïcode
";
    let doc = Document::parse(src.as_bytes()).unwrap();
    let d: Doc<'_> = doc.deserialize().unwrap();
    assert_eq!(d.sq, "single");
    assert_eq!(d.dq, "double");
    assert_eq!(d.esc, "tab\there");
    assert_eq!(d.block, "line1\nline2\n");
    assert_eq!(d.folded, "fold1 fold2\n");
    assert_eq!(d.unicode, "héllo — ünïcode ✓");
    assert_eq!(d.plain, "ünïcode");
}

#[test]
fn borrowed_bytes_slice_the_document() {
    #[derive(Debug, PartialEq, Deserialize)]
    struct Blob<'a> {
        #[serde(borrow)]
        data: &'a [u8],
        #[serde(borrow)]
        more: Option<&'a [u8]>,
        #[serde(borrow)]
        all: Vec<&'a [u8]>,
        n: i64,
    }
    let src = "data: abcdef\nmore: \"x\\ny\"\nall: [one, 'two', \"three\"]\nn: 7\n";
    let doc = Document::parse(src.as_bytes()).unwrap();
    let b: Blob<'_> = doc.deserialize().unwrap();
    assert_eq!(b.data, b"abcdef");
    assert_eq!(b.more.unwrap(), b"x\ny");
    assert_eq!(b.all, vec![&b"one"[..], b"two", b"three"]);
    assert_eq!(b.n, 7);

    // `deserialize_byte_buf` (serde's owned-bytes door) and the owned
    // `Value` route's twin answer identically
    #[derive(Debug, PartialEq)]
    struct Bytes(Vec<u8>);
    impl<'de> Deserialize<'de> for Bytes {
        fn deserialize<D: serde::Deserializer<'de>>(d: D) -> Result<Bytes, D::Error> {
            struct BytesVisitor;
            impl<'de> serde::de::Visitor<'de> for BytesVisitor {
                type Value = Bytes;
                fn expecting(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
                    f.write_str("bytes")
                }
                fn visit_borrowed_bytes<E>(self, v: &'de [u8]) -> Result<Bytes, E> {
                    Ok(Bytes(v.to_vec()))
                }
                fn visit_bytes<E>(self, v: &[u8]) -> Result<Bytes, E> {
                    Ok(Bytes(v.to_vec()))
                }
            }
            d.deserialize_byte_buf(BytesVisitor)
        }
    }
    let doc = Document::parse(b"hi\n").unwrap();
    let v: Bytes = doc.deserialize().unwrap();
    assert_eq!(v, Bytes(b"hi".to_vec()));
    let owned = yeptris::Value::from_document(&doc).unwrap();
    let v2: Bytes = yeptris::from_value(&owned).unwrap();
    assert_eq!(v, v2);
    // a non-string scalar is rejected through the same any-dispatch as
    // the owned route (identical message)
    let doc = Document::parse(b"7\n").unwrap();
    let err = doc.deserialize::<Bytes>().unwrap_err().to_string();
    let owned = yeptris::Value::from_document(&doc).unwrap();
    let err2 = yeptris::from_value::<Bytes>(&owned)
        .unwrap_err()
        .to_string();
    assert_eq!(err, err2);
}

#[test]
fn borrowed_maps_enums_aliases_and_sequences() {
    let doc = Document::parse(b"a: alpha\nb: beta\nc: gamma\n").unwrap();
    let m: HashMap<&str, &str> = doc.deserialize().unwrap();
    assert_eq!(m["a"], "alpha");
    assert_eq!(m["c"], "gamma");
    let doc = Document::parse(b"z: last\na: first\n").unwrap();
    let m: BTreeMap<&str, &str> = doc.deserialize().unwrap();
    assert_eq!(
        m.into_iter().collect::<Vec<_>>(),
        vec![("a", "first"), ("z", "last")]
    );

    #[derive(Debug, PartialEq, Deserialize)]
    enum Mode<'a> {
        Fast,
        Custom { level: u8, note: &'a str },
        Named(&'a str),
    }
    let doc = Document::parse(b"Named: lz4\n").unwrap();
    assert_eq!(doc.deserialize::<Mode>().unwrap(), Mode::Named("lz4"));
    let doc = Document::parse(b"Custom:\n  level: 3\n  note: borrowed\n").unwrap();
    assert_eq!(
        doc.deserialize::<Mode>().unwrap(),
        Mode::Custom {
            level: 3,
            note: "borrowed"
        }
    );
    let doc = Document::parse(b"Fast\n").unwrap();
    assert_eq!(doc.deserialize::<Mode>().unwrap(), Mode::Fast);

    // aliases resolve to the anchor's borrowed scalar
    let doc = Document::parse(b"base: &x hello\ncopy: *x\n").unwrap();
    #[derive(Debug, PartialEq, Deserialize)]
    struct Aliased<'a> {
        base: &'a str,
        copy: &'a str,
    }
    let a: Aliased<'_> = doc.deserialize().unwrap();
    assert_eq!(a.base, "hello");
    assert_eq!(a.copy, "hello");

    // a tagged scalar rides the enum path; the tag's text is the
    // variant name the engine reports
    let doc = Document::parse(b"!Named thing\n").unwrap();
    let tagged = doc.deserialize::<BorrowedValue>().unwrap();
    let BorrowedValue::Tagged(t) = &tagged else {
        panic!("expected a tagged value, got {tagged:?}")
    };
    assert!(t.tag.contains("Named"), "tag {:?}", t.tag);
    assert_eq!(t.value.as_str(), Some("thing"));

    // sequences of borrowed scalars
    let doc = Document::parse(b"- one\n- 'two'\n- \"three\"\n").unwrap();
    let v: Vec<&str> = doc.deserialize().unwrap();
    assert_eq!(v, vec!["one", "two", "three"]);
}

#[test]
fn borrowed_value_equals_owned_value_over_corpus() {
    for src in corpus() {
        let owned: Result<Value, String> = from_str::<Value>(src).map_err(|e| e.to_string());
        let borrowed = match Document::parse(src.as_bytes()) {
            Ok(doc) => doc
                .deserialize::<BorrowedValue>()
                .map(|v| v.to_value())
                .map_err(|e| e.to_string()),
            Err(e) => Err(e.to_string()),
        };
        let walked = match Document::parse(src.as_bytes()) {
            Ok(doc) => doc
                .borrowed_value()
                .map(|v| v.to_value())
                .map_err(|e| e.to_string()),
            Err(e) => Err(e.to_string()),
        };
        match (&owned, &borrowed, &walked) {
            (Ok(a), Ok(b), Ok(c)) => {
                assert_eq!(
                    canon(a),
                    canon(b),
                    "borrowed serde value diverges for {src:?}"
                );
                assert_eq!(
                    canon(a),
                    canon(c),
                    "borrowed DOM value diverges for {src:?}"
                );
            }
            (Err(a), Err(b), Err(c)) => {
                assert_eq!(a, b, "borrowed serde error diverges for {src:?}");
                assert_eq!(a, c, "borrowed DOM error diverges for {src:?}");
            }
            (a, b, c) => {
                panic!("borrowed verdict diverges for {src:?}: owned={a:?} serde={b:?} dom={c:?}")
            }
        }
    }
}

#[test]
fn borrowed_typed_values_match_the_owned_route() {
    // the two structs carry the same NAME (serde's expecting messages
    // embed the type name) — in modules, so the error strings compare
    // byte-for-byte
    mod owned {
        use serde::Deserialize;
        #[derive(Debug, PartialEq, Deserialize)]
        pub struct Config {
            pub name: String,
            pub port: u16,
            pub debug: bool,
            pub tags: Vec<String>,
            pub tls: Option<Tls>,
        }
        #[derive(Debug, PartialEq, Deserialize)]
        pub struct Tls {
            pub cert: String,
            #[serde(default)]
            pub alpn: Vec<String>,
        }
    }
    mod borrowed {
        use serde::Deserialize;
        #[derive(Debug, PartialEq, Deserialize)]
        pub struct Config<'a> {
            pub name: &'a str,
            pub port: u16,
            pub debug: bool,
            #[serde(borrow)]
            pub tags: Vec<&'a str>,
            #[serde(borrow)]
            pub tls: Option<Tls<'a>>,
        }
        #[derive(Debug, PartialEq, Deserialize)]
        pub struct Tls<'a> {
            pub cert: &'a str,
            #[serde(default)]
            pub alpn: Vec<String>,
        }
    }
    let rows: &[&str] = &[
        CONFIG_SRC,
        "name: n\nport: 1\ndebug: false\ntags: []\ntls: null\n",
        "name: n\nport: 1\ndebug: false\ntags: []\n",
        "name: \"q\\u00e9\"\nport: 2\ndebug: TRUE\ntags: [a, 'b', \"c\"]\n",
        "name: n\nport: notnum\ndebug: false\ntags: []\n",
        "name: n\nport: 1\ndebug: false\ntags: []\nunknown: ignored\n",
        "!Config {name: n, port: 1, debug: false, tags: []}\n",
        "---\na: 1\n---\nb: 2\n",
        "name: n\nport: 1\ndebug: false\ntags: [fast, fast]\n",
        "name: n\nport: 1\ndebug: false\ntags: [a]\ntls: {cert: c, alpn: 7}\n",
    ];
    for src in rows {
        let owned = from_str::<owned::Config>(src).map_err(|e| e.to_string());
        let borrowed = match Document::parse(src.as_bytes()) {
            Ok(doc) => doc
                .deserialize::<borrowed::Config>()
                .map(|c| owned::Config {
                    name: c.name.to_owned(),
                    port: c.port,
                    debug: c.debug,
                    tags: c.tags.iter().map(|s| s.to_string()).collect(),
                    tls: c.tls.map(|t| owned::Tls {
                        cert: t.cert.to_owned(),
                        alpn: t.alpn,
                    }),
                })
                .map_err(|e| e.to_string()),
            Err(e) => Err(e.to_string()),
        };
        match (owned, borrowed) {
            (Ok(a), Ok(b)) => assert_eq!(a, b, "typed value diverges for {src:?}"),
            (Err(a), Err(b)) => assert_eq!(a, b, "typed error diverges for {src:?}"),
            (a, b) => panic!("typed verdict diverges for {src:?}: owned={a:?} borrowed={b:?}"),
        }
    }
}

#[test]
fn multi_document_is_an_error_in_the_borrowed_mode_too() {
    let doc = Document::parse(b"---\na: 1\n---\nb: 2\n").unwrap();
    let err = doc.deserialize::<BorrowedValue>().unwrap_err();
    assert!(err.to_string().contains("more than one document"), "{err}");
}

#[test]
fn borrowed_value_accessors() {
    let doc = Document::parse(b"k: text\nb: 'bytes'\n").unwrap();
    let v = doc.borrowed_value().unwrap();
    let BorrowedValue::Mapping(pairs) = &v else {
        panic!("expected a mapping, got {v:?}")
    };
    let mut by_key = HashMap::new();
    for (k, val) in pairs {
        by_key.insert(k.as_str().unwrap(), val);
    }
    assert_eq!(by_key["k"].as_str(), Some("text"));
    assert_eq!(by_key["b"].as_bytes(), Some(&b"bytes"[..]));
    // non-strings read as None
    let doc = Document::parse(b"7\n").unwrap();
    let v = doc.borrowed_value().unwrap();
    assert_eq!(v, BorrowedValue::Number(Number::I64(7)));
    assert!(v.as_str().is_none());
    assert!(v.as_bytes().is_none());
}

/// A sentinel helper is not needed: the accessor test uses only safe
/// borrows of the document's value.

#[test]
fn json_route_borrows_from_the_json_document() {
    #[derive(Debug, PartialEq, Deserialize)]
    struct Rec<'a> {
        name: &'a str,
        #[serde(borrow)]
        path: &'a [u8],
        n: u64,
    }
    let src = br#"{"name": "engine", "path": "a/b", "n": 7}"#;
    let doc = Document::parse_json(src).unwrap();
    let r: Rec<'_> = doc.deserialize().unwrap();
    assert_eq!(
        r,
        Rec {
            name: "engine",
            path: b"a/b",
            n: 7
        }
    );
    // an escaped JSON string lives in the engine's arena: still
    // borrowed from the document (sound — the arena lives in `doc`)
    let doc = Document::parse_json(br#"{"name": "a\nb", "path": "x", "n": 1}"#).unwrap();
    let r: Rec<'_> = doc.deserialize().unwrap();
    assert_eq!(r.name, "a\nb");

    // the owned JSON serde face agrees
    let owned: Value =
        yeptris::json::parse(r#"{"name": "engine", "path": "a/b", "n": 7}"#).unwrap();
    assert_eq!(
        owned,
        Value::Mapping(yeptris::Mapping(vec![
            (Value::String("name".into()), Value::String("engine".into())),
            (Value::String("path".into()), Value::String("a/b".into())),
            (Value::String("n".into()), Value::Number(Number::I64(7))),
        ]))
    );
}

/// NaN cannot be compared with `==`; canonicalize it (as the
/// differential gate does) so the value sweep stays exact otherwise.
fn canon(v: &Value) -> Value {
    match v {
        Value::Number(Number::F64(f)) if f.is_nan() => Value::String("<nan>".into()),
        Value::Sequence(items) => Value::Sequence(items.iter().map(canon).collect()),
        Value::Mapping(m) => Value::Mapping(yeptris::Mapping(
            m.0.iter().map(|(k, v)| (canon(k), canon(v))).collect(),
        )),
        Value::Tagged(t) => Value::Tagged(Box::new(yeptris::Tagged {
            tag: t.tag.clone(),
            value: canon(&t.value),
        })),
        other => other.clone(),
    }
}
