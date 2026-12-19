//! Compiler, linker and UnrealHeaderTool diagnostics out of UBT's output.

use serde::Serialize;
use std::collections::HashSet;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Serialize)]
#[serde(rename_all = "lowercase")]
pub enum Severity {
    Warning,
    Error,
}

#[derive(Clone, Debug, PartialEq, Eq, Hash, Serialize)]
pub struct Diagnostic {
    pub severity: Severity,
    /// Source file, or the object file or tool name for a linker error.
    pub file: String,
    /// 0 when the tool gives no line (linker errors).
    pub line: u32,
    pub column: Option<u32>,
    /// "C2065", "LNK2019". Empty for UnrealHeaderTool, which has no codes.
    pub code: String,
    pub message: String,
}

impl std::fmt::Display for Diagnostic {
    fn fmt(&self, f: &mut std::fmt::Formatter) -> std::fmt::Result {
        match self.line {
            0 => write!(f, "{}", self.file)?,
            line => write!(f, "{}({line})", self.file)?,
        }
        let severity = if self.severity == Severity::Error { "error" } else { "warning" };
        let space = if self.code.is_empty() { "" } else { " " };
        write!(f, ": {severity}{space}{}: {}", self.code, self.message)
    }
}

/// Every distinct diagnostic, in order. UBT can print the same one twice.
pub fn parse<'a>(lines: impl IntoIterator<Item = &'a str>) -> Vec<Diagnostic> {
    let mut seen = HashSet::new();
    lines.into_iter().filter_map(parse_line).filter(|d| seen.insert(d.clone())).collect()
}

/// MSVC:  `C:\a\b.cpp(12,3): error C2065: 'x': undeclared identifier`
/// link:  `b.cpp.obj : error LNK2019: unresolved external symbol ...`
/// UHT:   `C:\a\b.h(12): Error: Unrecognized type 'FFoo'`
pub fn parse_line(line: &str) -> Option<Diagnostic> {
    let line = line.trim();
    let (at, severity, marker_len) = find_marker(line)?;
    let (file, line_no, column) = parse_location(line[..at].trim_end())?;
    let rest = line[at + marker_len..].trim_start();
    let (code, message) = match rest.split_once(':') {
        Some((code, message)) if is_code(code.trim()) => (code.trim().to_string(), message.trim()),
        _ => (String::new(), rest.trim_start_matches(':').trim()),
    };
    // Without a line and without a code this is prose that mentions an error.
    if line_no == 0 && code.is_empty() {
        return None;
    }
    Some(Diagnostic { severity, file, line: line_no, column, code, message: message.to_string() })
}

/// The first ": error " style separator that has a plausible location before it.
fn find_marker(line: &str) -> Option<(usize, Severity, usize)> {
    const MARKERS: [(&str, Severity); 6] = [
        (": fatal error ", Severity::Error),
        (": error ", Severity::Error),
        (": error:", Severity::Error),
        (": warning ", Severity::Warning),
        (": warning:", Severity::Warning),
        (": fatal error:", Severity::Error),
    ];
    // ASCII lowercasing keeps byte offsets valid for slicing the original.
    let lower = line.to_ascii_lowercase();
    MARKERS
        .iter()
        .filter_map(|(text, severity)| {
            lower.find(text).map(|at| (at, *severity, text.trim_end_matches(':').len()))
        })
        .min_by_key(|(at, ..)| *at)
}

fn parse_location(text: &str) -> Option<(String, u32, Option<u32>)> {
    if text.is_empty() {
        return None;
    }
    if let Some((file, numbers)) = text.strip_suffix(')').and_then(|t| t.rsplit_once('(')) {
        let mut parts = numbers.split(',');
        if let Some(line) = parts.next().and_then(|n| n.trim().parse().ok()) {
            return Some((file.trim().to_string(), line, parts.next().and_then(|n| n.trim().parse().ok())));
        }
    }
    Some((text.to_string(), 0, None))
}

fn is_code(text: &str) -> bool {
    let digits = text.trim_start_matches(|c: char| c.is_ascii_alphabetic());
    !digits.is_empty() && digits.len() < text.len() && digits.chars().all(|c| c.is_ascii_digit())
}

#[cfg(test)]
mod tests {
    use super::*;

    // Captured from UE 5.8 UBT on Windows. Only the user name was replaced.
    const SUCCESS: &str = include_str!("../tests/fixtures/ubt-success.log");
    const COMPILE: &str = include_str!("../tests/fixtures/ubt-compile-error.log");
    const LINK: &str = include_str!("../tests/fixtures/ubt-link-error.log");
    const HEADER_TOOL: &str = include_str!("../tests/fixtures/ubt-uht-error.log");

    #[test]
    fn a_successful_build_has_no_diagnostics() {
        assert_eq!(parse(SUCCESS.lines()), vec![]);
    }

    #[test]
    fn compile_error_has_file_line_code_and_message() {
        let found = parse(COMPILE.lines());
        assert_eq!(found.len(), 1, "{found:#?}");
        let d = &found[0];
        assert_eq!(d.severity, Severity::Error);
        assert!(d.file.ends_with(r"\KismetDevProject\SupervisorProbe.cpp"), "{}", d.file);
        assert_eq!((d.line, d.column, d.code.as_str()), (8, Some(9), "C2065"));
        assert_eq!(d.message, "'UndeclaredThing': undeclared identifier");
    }

    #[test]
    fn linker_errors_name_the_object_and_have_no_line() {
        let found = parse(LINK.lines());
        let codes: Vec<_> = found.iter().map(|d| (d.code.as_str(), d.line)).collect();
        assert_eq!(codes, [("LNK2019", 0), ("LNK1120", 0)]);
        assert_eq!(found[0].file, "SupervisorProbe.cpp.obj");
        assert!(found[0].message.contains("MissingSymbol"));
    }

    #[test]
    fn header_tool_errors_have_a_line_and_no_code() {
        let found = parse(HEADER_TOOL.lines());
        assert_eq!(found.len(), 1, "{found:#?}");
        assert!(found[0].file.ends_with("BadHeader.h"));
        assert_eq!((found[0].line, found[0].code.as_str()), (9, ""));
        assert!(found[0].message.starts_with("Unable to find 'class'"));
    }

    #[test]
    fn warnings_are_kept_apart_from_errors() {
        let d = parse_line(r"C:\P\A.cpp(10,19): warning C4996: 'X': use Y instead").unwrap();
        assert_eq!((d.severity, d.code.as_str(), d.line), (Severity::Warning, "C4996", 10));
    }

    #[test]
    fn a_line_without_a_column_parses() {
        let d = parse_line(r"C:\P (x86)\A.cpp(7): fatal error C1083: Cannot open include file: 'a.h'").unwrap();
        assert_eq!((d.file.as_str(), d.line, d.column), (r"C:\P (x86)\A.cpp", 7, None));
        assert_eq!(d.message, "Cannot open include file: 'a.h'");
    }

    #[test]
    fn prose_about_errors_is_not_a_diagnostic() {
        for line in ["Result: Failed (OtherCompilationError)", "Note: error handling: see docs", "ERROR", ": error C1: x", ""] {
            assert_eq!(parse_line(line), None, "{line}");
        }
    }

    #[test]
    fn repeated_lines_are_reported_once() {
        let line = r"C:\P\A.cpp(1,1): error C2143: syntax error";
        assert_eq!(parse([line, line]).len(), 1);
    }
}
