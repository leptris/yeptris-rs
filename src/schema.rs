//! Schema validation against the JSON Schema draft 2020-12 practical
//! subset (the engine's compiled face, validate.h; yeptris-rs#231).
//!
//! Compile once, validate many: [`Schema`] owns the engine's compiled
//! handle — the schema parsed once, its DOM and the pattern kernel's
//! compiled programs retained behind one opaque pointer
//! (`yeptris_schema_compile`). Validation returns every violation as a
//! typed [`Violation`]; an empty vec means the document is valid. A
//! document that does not parse is an [`Error`](crate::Error) with the
//! parse status, never a violation.
//!
//! The keyword subset is the engine's (validate.h): `type`, `enum`,
//! `const`, `pattern`, `minimum`/`maximum`/`exclusive*`, `multipleOf`,
//! `minLength`/`maxLength`, `minItems`/`maxItems`, `uniqueItems`,
//! `contains` (+ `minContains`/`maxContains`), `items`/`prefixItems`,
//! `properties`/`required`/`patternProperties`/`propertyNames`,
//! `additionalProperties`, `minProperties`/`maxProperties`,
//! `dependentRequired`, `dependentSchemas`, `if`/`then`/`else`,
//! `allOf`/`anyOf`/`oneOf`/`not`, `unevaluatedProperties`/
//! `unevaluatedItems`, `$ref`/`$dynamicRef`, and the boolean schemas;
//! unknown keywords are ignored, per 2020-12.
//!
//! ```
//! use yeptris::schema::Schema;
//!
//! let schema = Schema::compile(
//!     r#"{"properties":{"port":{"type":"integer","minimum":1}}}"#,
//! )
//! .unwrap();
//! assert!(schema.is_valid("port: 8080\n"));
//! let violations = schema.validate(b"port: 0\n").unwrap();
//! assert_eq!(violations[0].path, "/port");
//! assert_eq!(violations[0].schema_path, "/minimum");
//! ```

use std::fmt;

use crate::ffi;
use crate::{Document, Error};

/// A compiled JSON Schema: the engine's retained model behind one
/// opaque handle, freed on drop. The handle is immutable after compile
/// (every pattern program is built there), so a shared `Schema` is
/// safe across threads — the engine's read-only sharing law.
pub struct Schema {
    raw: ffi::SchemaHandle,
}

impl fmt::Debug for Schema {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.write_str("Schema(compiled)")
    }
}

/// A compile failure: `diag` carries the engine's message verbatim
/// (the error channel at the failed compile — "the schema bytes hold
/// no document", or the parse error with its line/column).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SchemaCompileError {
    pub diag: String,
}

impl fmt::Display for SchemaCompileError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "schema compile failed: {}", self.diag)
    }
}

impl std::error::Error for SchemaCompileError {}

/// One validation failure: where in the instance (`path`), which
/// keyword failed (`keyword` / `schema_path`), why (`message`), and
/// the offending node's position.
///
/// `path` is the engine's JSON-pointer instance path ("/a/b/0" — ~0/~1
/// escaped; `""` at the document root). The engine's report is flat —
/// it carries no schema-side path — and its structured-output face
/// (`yeptris_validate_report_write`) derives the keyword location from
/// the diagnostic code; `schema_path` mirrors exactly that derivation
/// ("/type", "/required", ...). Codes with no JSON Schema keyword
/// (`$ref` sites, the boolean `false` schema, the depth and limit
/// bookkeeping, the family-walk codes) read `""` — never a guess.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Violation {
    /// The engine's `YeptrisDiagCode` (validate.h, appending only).
    pub code: u32,
    /// The violated JSON Schema keyword ("type", "minimum", ...);
    /// `""` when the code carries no JSON Schema keyword.
    pub keyword: &'static str,
    /// The JSON-pointer instance path ("/a/b/0"; `""` at the root).
    pub path: String,
    /// The keyword location ("/type", "/minimum", ...; `""` at the
    /// root and for codes with no JSON Schema keyword).
    pub schema_path: String,
    /// The engine's bounded explanation ("2 is less than the minimum
    /// 3").
    pub message: String,
    /// 1-based line of the offending node (0 = unknown — scalars whose
    /// bytes the DOM owns carry no input position; the path still
    /// identifies them).
    pub line: u32,
    /// 1-based column of the offending node (0 = unknown).
    pub col: u32,
    /// The offending node's byte offset in the input.
    pub offset: u32,
}

impl fmt::Display for Violation {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{}: {}", self.path, self.message)
    }
}

impl Schema {
    /// Compile a JSON Schema (draft 2020-12 subset). JSON is YAML flow,
    /// so a YAML-shaped schema compiles too; document 0 of the stream
    /// is the schema. Every pattern is compiled here, once, not per
    /// validated string.
    pub fn compile(schema_json: &str) -> Result<Schema, SchemaCompileError> {
        match ffi::schema_compile(schema_json.as_bytes()) {
            Some(raw) => Ok(Schema { raw }),
            None => Err(SchemaCompileError {
                diag: ffi::last_error_message(),
            }),
        }
    }

    /// Validate one instance stream (YAML or JSON — the engine's core12
    /// front door; a multi-document stream's paths carry their document
    /// index, "/1/a"). An empty vec = valid; an instance that does not
    /// parse is an [`Error`] with the parse status, never a violation.
    pub fn validate(&self, input: &[u8]) -> Result<Vec<Violation>, Error> {
        let (status, diags) = ffi::schema_validate(self.raw, input);
        if status != ffi::YEPTRIS_OK && status != ffi::YEPTRIS_ERROR_SCHEMA {
            return Err(Error::from_status(status));
        }
        Ok(diags.into_iter().map(Violation::from_view).collect())
    }

    /// Validate an already-parsed document.
    ///
    /// The engine's compiled face validates bytes only (there is no
    /// document entry beside `yeptris_schema_validate` at v0.6.120), so
    /// this rides the emitter: the document is serialized to the
    /// engine's canonical YAML and validated as bytes — the same data
    /// model and verdicts as [`Schema::validate`] on the original
    /// input, with `line`/`col`/`offset` naming the canonical spelling.
    pub fn validate_doc(&self, doc: &Document<'_>) -> Result<Vec<Violation>, Error> {
        let bytes = doc.serialize()?;
        self.validate(&bytes)
    }

    /// The boolean form: true when the instance parses and carries no
    /// violations.
    pub fn is_valid(&self, input: &str) -> bool {
        self.validate(input.as_bytes())
            .map(|v| v.is_empty())
            .unwrap_or(false)
    }
}

impl Drop for Schema {
    fn drop(&mut self) {
        ffi::schema_free(self.raw);
    }
}

impl Violation {
    fn from_view(d: ffi::DiagnosticView) -> Violation {
        let keyword = keyword_for(d.code);
        let schema_path = if keyword.is_empty() {
            String::new()
        } else {
            format!("/{}", keyword)
        };
        Violation {
            code: d.code,
            keyword,
            path: d.path,
            schema_path,
            message: d.detail,
            line: d.line,
            col: d.col,
            offset: d.offset,
        }
    }
}

/// The diagnostic code -> violated JSON Schema keyword table (validate.h's
/// `YeptrisDiagCode`), mirroring the engine's own `keyword_names`
/// (validate/output.c — the structured-output face's `keywordLocation`
/// derivation, without the leading slash). `""` = no JSON Schema keyword:
/// the family-walk codes, `$ref` sites, the boolean `false` schema, and
/// the depth/limit bookkeeping. A code past the table degrades to `""`.
fn keyword_for(code: u32) -> &'static str {
    match code {
        ffi::YEPTRIS_DIAG_TYPE => "type",
        ffi::YEPTRIS_DIAG_REQUIRED => "required",
        ffi::YEPTRIS_DIAG_ENUM => "enum",
        ffi::YEPTRIS_DIAG_CONST => "const",
        ffi::YEPTRIS_DIAG_PATTERN => "pattern",
        ffi::YEPTRIS_DIAG_MINIMUM => "minimum",
        ffi::YEPTRIS_DIAG_MAXIMUM => "maximum",
        ffi::YEPTRIS_DIAG_EXCLUSIVE_MINIMUM => "exclusiveMinimum",
        ffi::YEPTRIS_DIAG_EXCLUSIVE_MAXIMUM => "exclusiveMaximum",
        ffi::YEPTRIS_DIAG_MIN_LENGTH => "minLength",
        ffi::YEPTRIS_DIAG_MAX_LENGTH => "maxLength",
        ffi::YEPTRIS_DIAG_MIN_ITEMS => "minItems",
        ffi::YEPTRIS_DIAG_MAX_ITEMS => "maxItems",
        ffi::YEPTRIS_DIAG_UNIQUE_ITEMS => "uniqueItems",
        ffi::YEPTRIS_DIAG_ADDITIONAL_PROPERTY => "additionalProperties",
        ffi::YEPTRIS_DIAG_ANY_OF => "anyOf",
        ffi::YEPTRIS_DIAG_ONE_OF => "oneOf",
        ffi::YEPTRIS_DIAG_NOT => "not",
        ffi::YEPTRIS_DIAG_MULTIPLE_OF => "multipleOf",
        ffi::YEPTRIS_DIAG_MIN_PROPERTIES => "minProperties",
        ffi::YEPTRIS_DIAG_MAX_PROPERTIES => "maxProperties",
        ffi::YEPTRIS_DIAG_CONTAINS => "contains",
        ffi::YEPTRIS_DIAG_MIN_CONTAINS => "minContains",
        ffi::YEPTRIS_DIAG_MAX_CONTAINS => "maxContains",
        ffi::YEPTRIS_DIAG_DEPENDENT_REQUIRED => "dependentRequired",
        ffi::YEPTRIS_DIAG_UNEVALUATED_PROPERTY => "unevaluatedProperties",
        ffi::YEPTRIS_DIAG_UNEVALUATED_ITEM => "unevaluatedItems",
        _ => "",
    }
}
