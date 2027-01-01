//! Explicit emitter settings — the safe face over the engine's
//! size-versioned `yeptris_emit_options` (emit.h). Available without
//! the serde feature: [`crate::Document::serialize_with`] is DOM-only.

use crate::ffi;
use crate::{ErrorKind, Result};

/// The emitter's fold/wrap column ([`EmitOptions::line_width`]).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default)]
pub enum LineWidth {
    /// The engine default: 80 columns (libyaml/Psych `best_width`).
    #[default]
    Default,
    /// Never wrap or fold — Psych's `line_width: -1`.
    Unbounded,
    /// Wrap/fold at this column. Must be greater than twice the
    /// indent and at most `i32::MAX`; the C engine silently snaps a
    /// too-narrow width to 80, this face rejects it instead.
    Columns(u32),
}

/// Explicit emitter settings for [`crate::Document::serialize_with`] and
/// `to_string_with` (serde feature) — a safe face over the engine's size-versioned
/// `yeptris_emit_options`.
///
/// [`EmitOptions::new`] (also `Default`) selects exactly the engine's
/// defaults, so `serialize_with(&EmitOptions::new())` writes the same
/// bytes as [`Document::serialize`]. Pin every knob explicitly when
/// output must stay stable across engine default changes (the 0.6.62
/// fold-default flip):
///
/// ```
/// use yeptris::{EmitOptions, LineWidth};
///
/// let single_line = EmitOptions::new()
///     .line_width(LineWidth::Unbounded)
///     .block_fold(false);
/// assert_eq!(single_line.get_line_width(), LineWidth::Unbounded);
/// ```
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub struct EmitOptions {
    canonical: bool,
    line_width: LineWidth,
    indent: u8,
    explicit_document_start: bool,
    block_fold: bool,
    prefer_single_quotes: bool,
    header: bool,
    psych: bool,
}

impl Default for EmitOptions {
    fn default() -> Self {
        EmitOptions::new()
    }
}

impl EmitOptions {
    /// The engine defaults: fidelity (non-canonical) form, 80-column
    /// width, indent 2, implicit document start, block folding on.
    pub const fn new() -> Self {
        EmitOptions {
            canonical: false,
            line_width: LineWidth::Default,
            indent: 2,
            explicit_document_start: false,
            block_fold: true,
            prefer_single_quotes: false,
            header: false,
            psych: false,
        }
    }

    /// The engine's fixed canonical form: flow collections, quoted
    /// strings, typed words, shortest floats. With [`EmitOptions::psych`]
    /// on, selects the Psych/libyaml canonical document instead
    /// (verbose flow with `? key` / `: value` lines and trailing
    /// commas, DQ strings folded at the width, `! "7"` typed scalars,
    /// `!!null ""` nulls).
    pub const fn canonical(mut self, on: bool) -> Self {
        self.canonical = on;
        self
    }

    /// The fold/wrap column.
    pub const fn line_width(mut self, width: LineWidth) -> Self {
        self.line_width = width;
        self
    }

    /// Block indentation per level, `2..=9` (libyaml's range). The
    /// C engine silently replaces an out-of-range indent with 2; this
    /// face rejects it with [`ErrorKind::Arg`] at serialize time.
    pub const fn indent(mut self, indent: u8) -> Self {
        self.indent = indent;
        self
    }

    /// Emit the leading `---` on every document (Psych/libyaml's
    /// `implicit = false`).
    pub const fn explicit_document_start(mut self, on: bool) -> Self {
        self.explicit_document_start = on;
        self
    }

    /// Fold plain and single-quoted block scalars at the line width
    /// (the engine default, on). `false` keeps them on one line.
    pub const fn block_fold(mut self, on: bool) -> Self {
        self.block_fold = on;
        self
    }

    /// Prefer Psych's single-quoted spelling for a simple scalar the
    /// default routing double-quotes (libyaml's single_quoted_allowed
    /// law): a string such as `"a: b"` emits `'a: b'` instead of
    /// `"a: b"`. Off by default; a control byte or a multiline value
    /// libyaml would not single-quote stays double-quoted, and a
    /// scalar already recorded plain/single/block keeps its style.
    /// This replaces the hand-written quoting post-processor
    /// (lutaml/lutaml-rs#166).
    pub const fn prefer_single_quotes(mut self, on: bool) -> Self {
        self.prefer_single_quotes = on;
        self
    }

    /// Emit the `%YAML 1.1` directive line and its explicit `---`
    /// marker (Psych's `header: true`). Directory-free and off by
    /// default; the JSON serializers ignore it.
    pub const fn header(mut self, on: bool) -> Self {
        self.header = on;
        self
    }

    /// Psych YAMLTree scalar-style parity (engine `psych_yaml`,
    /// leptris/yeptris-rs#269): string scalars take Psych's
    /// `visit_String` style selection followed by libyaml's
    /// degradation — including folded block scalars (`>-`) for strings
    /// longer than an explicit [`EmitOptions::line_width`], Psych's
    /// quoting choices, nulls as Psych's empty scalar, and the
    /// always-present `---` document marker.
    /// With this on, [`EmitOptions::line_width`] accepts any column
    /// (0 and widths at or below twice the indent follow libyaml's
    /// clamp) and [`EmitOptions::indent`] accepts values outside
    /// `2..=9` (libyaml clamps them to 2) instead of returning
    /// [`ErrorKind::Arg`]. Off by default: today's engine bytes.
    pub const fn psych(mut self, on: bool) -> Self {
        self.psych = on;
        self
    }

    pub const fn is_header(&self) -> bool {
        self.header
    }

    pub const fn is_psych(&self) -> bool {
        self.psych
    }

    pub const fn is_canonical(&self) -> bool {
        self.canonical
    }

    pub const fn get_line_width(&self) -> LineWidth {
        self.line_width
    }

    pub const fn get_indent(&self) -> u8 {
        self.indent
    }

    pub const fn is_explicit_document_start(&self) -> bool {
        self.explicit_document_start
    }

    pub const fn is_block_fold(&self) -> bool {
        self.block_fold
    }

    pub const fn is_prefer_single_quotes(&self) -> bool {
        self.prefer_single_quotes
    }

    /// The C struct, every field declared present. Settings the
    /// engine would silently clamp are refused here instead — except
    /// in [`EmitOptions::psych`] mode, where Psych/libyaml's own
    /// clamps apply (indentation outside `2..=9` -> 2; a line width
    /// at or below twice the indent -> 80 for folding, the raw width
    /// still selecting folded block scalars).
    pub(crate) fn ffi(&self) -> Result<ffi::YeptrisEmitOptions> {
        if !self.psych && !(2..=9).contains(&self.indent) {
            return Err(ErrorKind::Arg.into());
        }
        let psych_width = match self.line_width {
            LineWidth::Default => -2, /* line_width not given */
            LineWidth::Unbounded => -1,
            LineWidth::Columns(n) => {
                std::os::raw::c_int::try_from(n).map_err(|_| ErrorKind::Arg)?
            }
        };
        let best_width = match self.line_width {
            LineWidth::Default => 0,
            LineWidth::Unbounded => -1,
            LineWidth::Columns(n) => {
                let n = std::os::raw::c_int::try_from(n).map_err(|_| ErrorKind::Arg)?;
                if !self.psych && n <= 2 * std::os::raw::c_int::from(self.indent) {
                    return Err(ErrorKind::Arg.into());
                }
                n
            }
        };
        Ok(ffi::YeptrisEmitOptions {
            size: std::mem::size_of::<ffi::YeptrisEmitOptions>() as u32,
            canonical: self.canonical.into(),
            best_width,
            /* Psych.dump always writes the document start marker */
            explicit_doc_start: (self.psych || self.explicit_document_start).into(),
            best_indent: self.indent.into(),
            block_fold: self.block_fold.into(),
            prefer_single_quotes: (self.prefer_single_quotes && !self.psych).into(),
            encoding: 0,
            preserve_comments: 0,
            explicit_doc_end: 0,
            yaml_version: if self.header { 11 } else { 0 },
            psych_yaml: self.psych.into(),
            psych_line_width: if self.psych { psych_width } else { -2 },
        })
    }
}
