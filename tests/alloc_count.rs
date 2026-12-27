//! Load-independent marshaling-cost instrument (yeptris-rs#104):
//! counts HOST-side allocations and bytes for one json::parse versus
//! serde_json::from_slice over the same fixture, plus the C-face DOM
//! parse alone (its engine allocations are invisible here — the
//! engine allocator is C-side; host counts isolate the binding's own
//! share). Allocation counts do not drift with machine load, unlike
//! ips, so this publishes from a loaded box. The instrument test
//! prints only; the borrowed-mode test (yeptris-rs#229) asserts on
//! its THREAD-local counters, so the libtest harness's parallel tests
//! and other threads cannot pollute its windows.
//!
//! Fixture: the same generated corpus as perf_json.rs (the
//! serialbench medium shape) unless YEPTRIS_JSON_BENCH_FIXTURE is set.

use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;
use std::sync::atomic::{AtomicU64, Ordering};

use yeptris::{Document, Value};

static ALLOCS: AtomicU64 = AtomicU64::new(0);
static BYTES: AtomicU64 = AtomicU64::new(0);

thread_local! {
    // per-thread counters (const-init: no lazy allocation, safe to
    // bump from inside the allocator)
    static T_ALLOCS: Cell<u64> = const { Cell::new(0) };
    static T_BYTES: Cell<u64> = const { Cell::new(0) };
}

struct Counting;

impl Counting {
    fn bump(size: u64) {
        ALLOCS.fetch_add(1, Ordering::Relaxed);
        BYTES.fetch_add(size, Ordering::Relaxed);
        let _ = T_ALLOCS.try_with(|c| c.set(c.get() + 1));
        let _ = T_BYTES.try_with(|c| c.set(c.get() + size));
    }
}

unsafe impl GlobalAlloc for Counting {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        Counting::bump(layout.size() as u64);
        System.alloc(layout)
    }
    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        System.dealloc(ptr, layout)
    }
    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        Counting::bump(new_size as u64);
        System.realloc(ptr, layout, new_size)
    }
}

#[global_allocator]
static GLOBAL: Counting = Counting;

fn corpus() -> String {
    let mut s = String::with_capacity(200_000);
    s.push_str(r#"{"users":["#);
    for i in 0..1000u64 {
        if i > 0 {
            s.push(',');
        }
        s.push_str(&format!(
            r#"{{"id":{},"name":"User {}","email":"user{}@example.com","created_at":"2023-01-{}T10:00:00Z","profile":{{"age":{},"city":"City {}","preferences":{{"theme":"{}","notifications":{}}}}}}}"#,
            i + 1,
            i + 1,
            i + 1,
            (i % 27) + 2,
            20 + (i % 50),
            i % 97,
            if i % 3 == 0 { "light" } else { "dark" },
            i % 2 == 0,
        ));
    }
    s.push_str("]}");
    s
}

/// Reset, run `f`, return (allocs, bytes). A few untimed reads
/// beforehand warm lazy statics so the counts are the measured call's.
fn count<T>(f: impl Fn() -> T) -> (u64, u64) {
    // one untimed pass so lazily-initialized state (engine handle
    // pools, serde caches) is not attributed to the measured pass
    std::hint::black_box(f());
    ALLOCS.store(0, Ordering::Relaxed);
    BYTES.store(0, Ordering::Relaxed);
    std::hint::black_box(f());
    (
        ALLOCS.load(Ordering::Relaxed),
        BYTES.load(Ordering::Relaxed),
    )
}

/// Thread-local twin of [`count`]: only THIS thread's allocations are
/// counted, so libtest's parallel tests (and their allocations) cannot
/// bleed into a measured window.
fn count_thread<T>(f: impl Fn() -> T) -> (u64, u64) {
    std::hint::black_box(f());
    T_ALLOCS.with(|c| c.set(0));
    T_BYTES.with(|c| c.set(0));
    std::hint::black_box(f());
    (T_ALLOCS.with(|c| c.get()), T_BYTES.with(|c| c.get()))
}

fn report(label: &str, allocs: u64, bytes: u64) {
    println!("  {label:<42} {allocs:>8} allocs  {bytes:>10} bytes");
}

#[test]
fn marshal_alloc_counts() {
    let json_str = match std::env::var("YEPTRIS_JSON_BENCH_FIXTURE") {
        Ok(path) => String::from_utf8(std::fs::read(&path).expect("fixture")).expect("utf8"),
        Err(_) => corpus(),
    };
    let data = json_str.as_bytes();
    println!(
        "\nhost-side allocation counts per operation ({:?} bytes)",
        data.len()
    );

    let (a, b) = count(|| Document::parse_json(data).expect("C-face parse"));
    report("yeptris Document::parse_json (C face only)", a, b);

    let (a, b) = count(|| {
        let doc = Document::parse_json(data).expect("C-face parse");
        Value::from_document(&doc).expect("marshal")
    });
    report("yeptris marshal Value::from_document only", a, b);

    let (a, b) = count(|| yeptris::json::parse(&json_str).expect("parse"));
    report("yeptris json::parse (C face + marshal)", a, b);

    let (a, b) = count(|| serde_json::from_slice::<serde_json::Value>(data).expect("serde parse"));
    report("serde_json::from_slice (total host cost)", a, b);
}

/// The borrowed serde mode's zero-copy claim (yeptris-rs#229),
/// measured instead of asserted by eye: a borrowed scalar field is a
/// view into the engine's storage, so the host allocation count and
/// byte total of `Document::deserialize` do NOT grow with the scalar's
/// length — while the owned `from_str` pays for a `String` copy.
#[derive(serde::Deserialize)]
struct ScalarRef<'a> {
    name: &'a str,
    id: u64,
}

#[derive(serde::Deserialize)]
struct ScalarOwned {
    name: String,
    id: u64,
}

#[test]
fn borrowed_scalars_do_not_allocate_with_length() {
    let doc_of = |len: usize| format!("name: {}\nid: 7\n", "x".repeat(len));
    let short = doc_of(8);
    let long = doc_of(4096);

    let borrowed = |text: &str| -> usize {
        let doc = Document::parse(text.as_bytes()).expect("parse");
        let v: ScalarRef<'_> = doc.deserialize().expect("borrowed");
        v.name.len() + v.id as usize
    };
    let owned = |text: &str| -> usize {
        let v: ScalarOwned = yeptris::from_str(text).expect("owned");
        v.name.len() + v.id as usize
    };

    // one untimed pass of every closure first: process-wide lazy
    // initialization (first std/allocator touch in the binary, stdio
    // statics) must not land in a measured window — `count` warms each
    // closure once, but the very first call in the process pays
    // one-time costs unrelated to the path under test
    std::hint::black_box(borrowed(&short));
    std::hint::black_box(borrowed(&long));
    std::hint::black_box(owned(&long));

    let b = |label: &str, text: &str| {
        let (a, bytes) = count_thread(|| borrowed(text));
        report(label, a, bytes);
        (a, bytes)
    };
    let (short_allocs, short_bytes) = b("borrowed deserialize (8-byte scalar)", &short);
    let (long_allocs, long_bytes) = b("borrowed deserialize (4096-byte scalar)", &long);
    assert_eq!(
        short_allocs, long_allocs,
        "borrowed allocation COUNT must not grow with scalar length"
    );
    assert_eq!(
        short_bytes, long_bytes,
        "borrowed allocation BYTES must not grow with scalar length"
    );

    let (owned_allocs, owned_bytes) = count_thread(|| owned(&long));
    report(
        "owned from_str (4096-byte scalar)",
        owned_allocs,
        owned_bytes,
    );
    assert!(
        owned_bytes >= long_bytes + 4096,
        "the owned route pays for the String copy: owned={owned_bytes} borrowed={long_bytes}"
    );
}
