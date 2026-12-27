//! Shared test fixtures: the YAML corpus the differential gate
//! (`tests/differential.rs`) and the borrowed-mode sweep
//! (`tests/borrowed.rs`) both walk.

/// The corpus: scalar resolution, tags, aliases, duplicate keys,
/// complex keys, styles, structure — the surface the routes must
/// agree on.
pub fn corpus() -> Vec<&'static str> {
    vec![
        // scalar resolution
        "a: 1\nb: 1.5\nc: true\nd: null\ne: '1'\nf: 0x10\ng: 0o17\n",
        "empty:\n",
        "empty: ''\n",
        "tilde: '~'\n",
        "bare: ~\n",
        "y: yes\nn: no\non: on\noff: off\n",
        "big: 18446744073709551615\nsmall: -9223372036854775808\nover: 18446744073709551616\n",
        "hex: -0x10\noct: +0o7\nplus: +42\n",
        "fl: 1.5e10\nfl2: -1E-3\nfl3: .inf\nfl4: -.INF\nfl5: +.inf\nfl6: .nan\nfl7: 12.00\n",
        "str: plain string\nsq: 'single'\ndq: \"double\"\n",
        "block: |\n  line1\n  line2\n",
        "folded: >\n  fold1\n  fold2\n",
        "multi: |\n  a\n\n  b\n",
        "esc: \"tab\\there\"\n",
        "unicode: 'héllo — ünïcode ✓'\nplain: ünïcode\n",
        "dot: .\ndots: 1.2.3\nunder: 1_000\n",
        "top: 'null'\ntop2: \"~\"\ntop3: 'true'\n",
        // structure
        "nested:\n  a:\n    - 1\n    - b: 2\n",
        "seq:\n  - 1\n  - [2, 3]\n  - {k: v}\n",
        "emptyseq: []\nemptymap: {}\n",
        "a: [1, 2]\nb: {c: [d]}\n",
        "deep: {a: {b: {c: {d: [1, [2, [3]]]}}}}\n",
        "'quoted key': 1\n123: numkey\n1.5: floatkey\ntrue: boolkey\nnull: nullkey\n",
        "? [a, b]\n: v\nplain: x\n",
        "? {k: 1}\n: w\n",
        // duplicate keys — the DOM reports raw pairs; both routes fold
        "a: 1\na: 2\nb: 3\n",
        "a: '1'\na: 1\n",
        "dupnum:\n  0x10: a\n  16: b\n",
        "negzero:\n  -0.0: a\n  0.0: b\n",
        "nankeys:\n  .nan: a\n  .nan: b\n",
        "dup:\n  k: 1\n  k: 2\n  j: 3\n  k: 4\n",
        "Fast: 1\nFast: 2\n",
        // aliases
        "base: &b {x: 1}\ncopy: *b\n",
        "base: &b {x: 1}\nc1: *b\nc2: *b\n",
        "base: &x 5\nb: *x\nc: *x\n",
        "anch: &x !T {k: 1}\nref: *x\n",
        "base: &b {x: 1}\nchild:\n  <<: *b\n  y: 2\n",
        "l: &l [1, 2]\nm: {f: *l}\n",
        // tags
        "!Thing {a: 1}\n",
        "p: !!int 7\nq: !!str 7\nr: !T [1]\ns: !U {k: v}\n",
        "a: !!str 0123\nb: !!str 1.50\nc: !!str true\nd: !!str ~\ne: !!str\n",
        "t: !!bool 'true'\n",
        "tagged: !!int '5'\n",
        "tagnull: !!null ~\n",
        "!T\n",
        "!V [1, !W 2]\n",
        // parse failures — the engine verdicts, identically surfaced
        "a: [1,\n",
        "a: b: c\n",
        "a:\n- 1\n - 2\n",
        // content-less documents: the engine's synthesized empty scalar
        "---\n",
        "---\n...\n",
        "# just a comment\n",
        // null keys
        ": v\n",
        "? \n: v\n",
        "on: x\noff: y\n",
        // alias keys resolve before identity/delivery
        "k: &k1 name\n*k1: v\nother: w\n",
        // tagged scalar keys are distinct from their untagged twins
        "!!str 5: a\n5: b\n",
        // merge-key duplicates fold like any duplicate
        "a: &a {x: 1}\nb:\n  <<: *a\n  <<: {y: 2}\n  x: 3\n",
        // alias chains through containers
        "a: &x {v: 1}\nb: &y [*x]\nc: *y\n",
        // empty containers through aliases
        "e: &e {}\nf: *e\n",
        // alias payloads in typed-enum position
        "n: &n lz4\nm:\n  Named: *n\n",
        // self-referential aliases: the legacy route's eager walk
        // errors the whole deserialize (Parse) even where the
        // duplicate-key fold drops the cyclic value — the direct
        // route's drain preserves that verdict
        "b: &a0 {n: .nan, k2: *a0, k2: {}}\na: 'x'\n",
        "b: &a0 {k2: *a0}\n",
        "ok: fine\ncyc: &c [*c]\n",
    ]
}
