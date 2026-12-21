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
    /// "C2065", "LNK2019". For clang the warning's flag, "-Wunused-variable",
    /// and "ld" for its linker. Empty for clang errors and UnrealHeaderTool,
    /// which have no codes.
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
    let mut linker = AppleLinker::default();
    let found = lines.into_iter().flat_map(|line| match linker.read(line) {
        Some(found) => found,
        None => parse_line(line).into_iter().collect(),
    });
    found.filter(|d| seen.insert(d.clone())).collect()
}

/// Apple's linker says what is wrong over several lines, with no "error":
///
/// ```text
/// Undefined symbols for architecture arm64:
///   "MissingSymbol()", referenced from:
///       SupervisorProbeValue() in SupervisorProbe.cpp.o
/// ld: symbol(s) not found for architecture arm64
/// ```
#[derive(Default)]
struct AppleLinker {
    /// The symbol whose users are being listed.
    symbol: Option<String>,
    listing: bool,
}

impl AppleLinker {
    /// The diagnostics of a line that belongs to the linker. None for any other line.
    fn read(&mut self, line: &str) -> Option<Vec<Diagnostic>> {
        let linker = |file: &str, severity, message: String| Diagnostic {
            severity,
            file: file.to_string(),
            line: 0,
            column: None,
            code: "ld".into(),
            message,
        };
        if let Some(message) = line.strip_prefix("ld: ") {
            self.listing = false;
            let (severity, message) = match message.strip_prefix("warning: ") {
                Some(warning) => (Severity::Warning, warning),
                None => (Severity::Error, message.strip_prefix("error: ").unwrap_or(message)),
            };
            return Some(vec![linker("ld", severity, message.trim().to_string())]);
        }
        if line.starts_with("Undefined symbols for architecture") {
            (self.listing, self.symbol) = (true, None);
            return Some(Vec::new());
        }
        if !self.listing {
            return None;
        }
        // The list is indented, and ends with the first line that is not.
        if !line.starts_with(' ') {
            self.listing = false;
            return None;
        }
        let line = line.trim();
        if let Some(symbol) = line.strip_suffix(", referenced from:") {
            self.symbol = Some(symbol.trim_matches('"').to_string());
            return Some(Vec::new());
        }
        let symbol = self.symbol.as_deref().unwrap_or("?");
        let (user, object) = line.rsplit_once(" in ").unwrap_or(("", line.strip_prefix("in ").unwrap_or(line)));
        let by = if user.is_empty() { String::new() } else { format!(", referenced from {user}") };
        Some(vec![linker(object, Severity::Error, format!("undefined symbol {symbol}{by}"))])
    }
}

/// MSVC:  `C:\a\b.cpp(12,3): error C2065: 'x': undeclared identifier`
/// link:  `b.cpp.obj : error LNK2019: unresolved external symbol ...`
/// UHT:   `C:\a\b.h(12): Error: Unrecognized type 'FFoo'`
/// clang: `/a/b.cpp:12:3: error: use of undeclared identifier 'x'`
pub fn parse_line(line: &str) -> Option<Diagnostic> {
    let line = line.trim();
    let (at, severity, marker_len) = find_marker(line)?;
    let (file, line_no, column) = parse_location(line[..at].trim_end())?;
    let rest = line[at + marker_len..].trim_start();
    let (code, message) = match rest.split_once(':') {
        Some((code, message)) if is_code(code.trim()) => (code.trim().to_string(), message.trim()),
        _ => clang_flag(rest.trim_start_matches(':').trim()),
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
    // clang: file:line:column, or file:line.
    let mut numbers = Vec::new();
    let mut file = text;
    while let Some((before, number)) = file.rsplit_once(':').filter(|_| numbers.len() < 2) {
        match number.parse::<u32>() {
            Ok(number) if !before.is_empty() => numbers.insert(0, number),
            _ => break,
        }
        file = before;
    }
    if let Some(line) = numbers.first() {
        return Some((file.to_string(), *line, numbers.get(1).copied()));
    }
    Some((text.to_string(), 0, None))
}

/// clang names the flag of a warning at the end of its message: `unused
/// variable 'x' [-Wunused-variable]`. That flag is its code.
fn clang_flag(message: &str) -> (String, &str) {
    match message.strip_suffix(']').and_then(|m| m.rsplit_once(" [")) {
        Some((message, flag)) if flag.starts_with("-W") => (flag.to_string(), message.trim_end()),
        _ => (String::new(), message),
    }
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

    // Captured from UE 5.8 UBT on macOS, with Xcode 16.4. Only the user name and
    // the project's folder were replaced.
    const MAC_SUCCESS: &str = include_str!("../tests/fixtures/ubt-mac-success.log");
    const MAC_COMPILE: &str = include_str!("../tests/fixtures/ubt-mac-compile-error.log");
    const MAC_LINK: &str = include_str!("../tests/fixtures/ubt-mac-link-error.log");
    const MAC_HEADER_TOOL: &str = include_str!("../tests/fixtures/ubt-mac-uht-error.log");

    #[test]
    fn a_successful_mac_build_has_no_diagnostics() {
        assert_eq!(parse(MAC_SUCCESS.lines()), vec![]);
    }

    #[test]
    fn a_clang_error_has_file_line_and_message_and_no_code() {
        let found = parse(MAC_COMPILE.lines());
        assert_eq!(found.len(), 1, "{found:#?}");
        let d = &found[0];
        assert_eq!(d.severity, Severity::Error);
        assert_eq!(d.file, "/Users/dev/projects/MacProbe/Source/MacProbe/SupervisorProbe.cpp");
        assert_eq!((d.line, d.column, d.code.as_str()), (8, Some(9), ""));
        assert_eq!(d.message, "use of undeclared identifier 'UndeclaredThing'");
        assert_eq!(d.to_string(), format!("{}(8): error: use of undeclared identifier 'UndeclaredThing'", d.file));
    }

    #[test]
    fn apple_linker_errors_name_the_object_and_the_symbol() {
        let found = parse(MAC_LINK.lines());
        let seen: Vec<_> = found.iter().map(|d| (d.file.as_str(), d.code.as_str(), d.line, d.severity)).collect();
        assert_eq!(seen, [("SupervisorProbe.cpp.o", "ld", 0, Severity::Error), ("ld", "ld", 0, Severity::Error)]);
        assert_eq!(found[0].message, "undefined symbol MissingSymbol(), referenced from SupervisorProbeValue()");
        assert_eq!(found[1].message, "symbol(s) not found for architecture arm64");
    }

    #[test]
    fn mac_header_tool_errors_have_a_line_and_no_code() {
        let found = parse(MAC_HEADER_TOOL.lines());
        assert_eq!(found.len(), 1, "{found:#?}");
        assert!(found[0].file.ends_with("/MacProbe/Source/MacProbe/BadHeader.h"));
        assert_eq!((found[0].line, found[0].code.as_str()), (11, ""));
        assert!(found[0].message.starts_with("Unable to find 'class'"));
    }

    #[test]
    fn a_clang_warning_has_its_flag_as_code() {
        let d = parse_line("/Users/dev/My Game/A.cpp:5:8: warning: unused variable 'Unused' [-Wunused-variable]").unwrap();
        assert_eq!((d.severity, d.file.as_str(), d.line, d.column), (Severity::Warning, "/Users/dev/My Game/A.cpp", 5, Some(8)));
        assert_eq!((d.code.as_str(), d.message.as_str()), ("-Wunused-variable", "unused variable 'Unused'"));
        let d = parse_line("/a/b.h:7: fatal error: 'x.h' file not found").unwrap();
        assert_eq!((d.file.as_str(), d.line, d.column, d.code.as_str()), ("/a/b.h", 7, None, ""));
        // A note explains the error before it and is not one itself.
        assert_eq!(parse_line("/a/b.h:7:3: note: declared here"), None);
    }

    #[test]
    fn the_apple_linker_reads_several_symbols_and_its_own_warnings() {
        let lines = [
            "Undefined symbols for architecture arm64:",
            "  \"A()\", referenced from:",
            "      B() in One.cpp.o",
            "      C() in Two.cpp.o",
            "  \"_OBJC_CLASS_$_X\", referenced from:",
            "       in Three.o",
            "ld: warning: ignoring duplicate libraries: '-lc++'",
            "ld: symbol(s) not found for architecture arm64",
            "clang++: error: linker command failed with exit code 1 (use -v to see invocation)",
        ];
        let found = parse(lines);
        let seen: Vec<_> = found.iter().map(|d| (d.file.as_str(), d.message.as_str())).collect();
        assert_eq!(seen, [
            ("One.cpp.o", "undefined symbol A(), referenced from B()"),
            ("Two.cpp.o", "undefined symbol A(), referenced from C()"),
            ("Three.o", "undefined symbol _OBJC_CLASS_$_X"),
            ("ld", "ignoring duplicate libraries: '-lc++'"),
            ("ld", "symbol(s) not found for architecture arm64"),
        ]);
        assert_eq!(found[3].severity, Severity::Warning);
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
