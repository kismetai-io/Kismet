//! Reading, searching and editing source files inside one project folder.

use crate::project::absolute;
use anyhow::{bail, Context, Result};
use regex::{Regex, RegexBuilder};
use std::fs;
use std::path::{Component, Path, PathBuf};

const MAX_FILE: u64 = 4 * 1024 * 1024;
const MAX_LINES: usize = 1500;
const MAX_MATCHES: usize = 200;
/// Build output, caches and version control: never searched and never written.
const SKIPPED: [&str; 8] = ["Binaries", "Intermediate", "Saved", "DerivedDataCache", ".git", ".vs", ".svn", "node_modules"];

#[derive(Clone)]
pub struct Files {
    root: PathBuf,
}

impl Files {
    pub fn new(project_dir: &Path) -> Result<Files> {
        Ok(Files { root: absolute(project_dir)? })
    }

    /// The path below the project folder, or None.
    fn inside<'a>(&self, path: &'a Path) -> Option<&'a Path> {
        let mut rest = path.components();
        for part in self.root.components() {
            if !rest.next().is_some_and(|c| c.as_os_str().eq_ignore_ascii_case(part.as_os_str())) {
                return None;
            }
        }
        Some(rest.as_path())
    }

    /// A path the model gave, as a real path inside the project. Links are
    /// followed before the check, so a link in the project cannot lead out of it.
    fn resolve(&self, given: &str) -> Result<PathBuf> {
        let refuse = || format!("'{given}' is outside the project folder");
        if given.trim().is_empty() {
            bail!("the path is empty");
        }
        let mut path = PathBuf::new();
        for part in self.root.join(given.trim()).components() {
            match part {
                Component::ParentDir => {
                    path.pop();
                }
                Component::CurDir => {}
                Component::Normal(name) => {
                    // "a.cpp:x" is a hidden second stream of a.cpp, and "a.cpp." is a.cpp.
                    let name = name.to_string_lossy();
                    if name.contains(':') || name.ends_with(['.', ' ']) {
                        bail!("'{given}' is not a plain file path");
                    }
                    path.push(part);
                }
                _ => path.push(part),
            }
        }
        self.inside(&path).with_context(refuse)?;
        // The part that exists, with links resolved, and the rest as written.
        let mut existing = path.as_path();
        while !existing.exists() {
            // A link whose target is missing would be created through.
            if fs::symlink_metadata(existing).is_ok() {
                bail!(refuse());
            }
            existing = existing.parent().with_context(refuse)?;
        }
        let rest = path.strip_prefix(existing)?;
        let real = absolute(existing)?;
        let real = if rest.as_os_str().is_empty() { real } else { real.join(rest) };
        self.inside(&real).with_context(refuse)?;
        Ok(real)
    }

    pub fn relative(&self, path: &Path) -> String {
        self.inside(path).unwrap_or(path).to_string_lossy().replace('\\', "/")
    }

    fn writable(&self, given: &str) -> Result<PathBuf> {
        let path = self.resolve(given)?;
        let below = self.inside(&path).context("outside the project folder")?;
        if let Some(folder) = below.components().find_map(|c| SKIPPED.iter().find(|s| c.as_os_str().eq_ignore_ascii_case(s))) {
            bail!("{folder} holds generated files. Do not edit them");
        }
        if path.extension().is_some_and(|e| ["uasset", "umap"].iter().any(|x| e.eq_ignore_ascii_case(x))) {
            bail!("assets are changed with the editor tools, not as files");
        }
        Ok(path)
    }

    fn load(&self, path: &Path) -> Result<String> {
        let name = self.relative(path);
        let size = fs::metadata(path).with_context(|| format!("{name} does not exist"))?.len();
        if path.is_dir() {
            bail!("{name} is a folder. Use search_files to list it");
        }
        if size > MAX_FILE {
            bail!("{name} is {size} bytes, and the limit is {MAX_FILE}");
        }
        let bytes = fs::read(path)?;
        if bytes.contains(&0) {
            bail!("{name} is not a UTF-8 text file");
        }
        String::from_utf8(bytes).ok().with_context(|| format!("{name} is not a UTF-8 text file"))
    }

    /// Numbered lines from `offset`, counted from 1.
    pub fn read(&self, given: &str, offset: usize, limit: usize) -> Result<String> {
        let path = self.resolve(given)?;
        let name = self.relative(&path);
        // It holds the tokens of the test editor, and other conversations.
        if name.to_lowercase().starts_with("saved/kismetai") {
            bail!("Saved/KismetAI is private to Kismet");
        }
        let text = self.load(&path)?;
        let text = text.trim_start_matches('\u{feff}');
        let total = text.lines().count();
        if total == 0 {
            return Ok("[the file is empty]".into());
        }
        let offset = offset.max(1);
        if offset > total {
            bail!("{name} has only {total} lines");
        }
        let lines = text.lines().enumerate().skip(offset - 1).take(limit.clamp(1, MAX_LINES));
        let shown: Vec<String> = lines.map(|(i, l)| format!("{}\t{l}", i + 1)).collect();
        let last = offset - 1 + shown.len();
        let mut out = shown.join("\n");
        if last < total {
            out += &format!("\n[lines {offset} to {last} of {total}. Read on with offset {}]", last + 1);
        }
        Ok(out)
    }

    /// Lines that match `pattern`, or without one the files that match `glob`.
    pub fn search(&self, pattern: Option<&str>, folder: &str, glob: &str, ignore_case: bool) -> Result<String> {
        let start = self.resolve(if folder.trim().is_empty() { "." } else { folder })?;
        let pattern = pattern
            .filter(|p| !p.is_empty())
            .map(|p| RegexBuilder::new(p).case_insensitive(ignore_case).build())
            .transpose()
            .context("the pattern is not a valid regular expression")?;
        let mut files = Vec::new();
        self.walk(&start, &glob_regex(glob)?, &mut files);
        files.sort();
        let mut found = Vec::new();
        for file in &files {
            let name = self.relative(file);
            let Some(pattern) = &pattern else {
                found.push(name);
                continue;
            };
            let Ok(text) = self.load(file) else { continue };
            let lines = text.lines().enumerate().filter(|(_, l)| pattern.is_match(l));
            found.extend(lines.map(|(i, l)| format!("{name}:{}: {}", i + 1, l.trim_end().chars().take(300).collect::<String>())));
            if found.len() > MAX_MATCHES {
                break;
            }
        }
        if found.is_empty() {
            return Ok(format!("[nothing found in {} files]", files.len()));
        }
        if found.len() > MAX_MATCHES {
            found.truncate(MAX_MATCHES);
            found.push(format!("[only the first {MAX_MATCHES} are shown. Narrow the search]"));
        }
        Ok(found.join("\n"))
    }

    fn walk(&self, at: &Path, glob: &Regex, out: &mut Vec<PathBuf>) {
        if at.is_file() {
            return out.push(at.to_path_buf());
        }
        for entry in fs::read_dir(at).into_iter().flatten().flatten() {
            // Links are not followed: a linked plugin is outside the project.
            let Ok(kind) = entry.file_type() else { continue };
            let path = entry.path();
            if kind.is_dir() && !SKIPPED.iter().any(|s| entry.file_name().eq_ignore_ascii_case(s)) {
                self.walk(&path, glob, out);
            } else if kind.is_file() {
                let name = self.relative(&path);
                if glob.is_match(&name) || glob.is_match(name.rsplit('/').next().unwrap_or(&name)) {
                    out.push(path);
                }
            }
        }
    }

    /// Replaces text that occurs exactly once, or every occurrence.
    pub fn edit(&self, given: &str, old: &str, new: &str, all: bool) -> Result<String> {
        let path = self.writable(given)?;
        let name = self.relative(&path);
        let text = self.load(&path)?;
        // The model sees \n only, and the file keeps its own line ends.
        let windows = text.contains("\r\n");
        let plain = text.replace("\r\n", "\n");
        let (old, new) = (old.replace("\r\n", "\n"), new.replace("\r\n", "\n"));
        if old.is_empty() || old == new {
            bail!("old_text is empty or the same as new_text");
        }
        let count = plain.matches(&old).count();
        if count == 0 {
            bail!("old_text was not found in {name}. Read the file again and copy the text exactly, without line numbers");
        }
        if count > 1 && !all {
            bail!("old_text occurs {count} times in {name}. Include more lines, or set replace_all");
        }
        let line = plain[..plain.find(&old).unwrap_or(0)].matches('\n').count() + 1;
        let edited = plain.replace(&old, &new);
        self.store(&path, if windows { edited.replace('\n', "\r\n") } else { edited })?;
        let places = if count > 1 { format!(", {count} places") } else { String::new() };
        Ok(format!("edited {name} at line {line}{places}"))
    }

    /// The path below the project folder, with one spelling for each file.
    pub fn name(&self, given: &str) -> String {
        self.resolve(given).map_or_else(|_| given.to_string(), |path| self.relative(&path))
    }

    /// The whole text of a file the tools may write, or None when there is none.
    pub fn current(&self, given: &str) -> Result<Option<String>> {
        let path = self.writable(given)?;
        path.exists().then(|| self.load(&path)).transpose()
    }

    /// Makes a file exactly this text, or deletes it.
    pub fn put(&self, given: &str, text: Option<&str>) -> Result<()> {
        let path = self.writable(given)?;
        match text {
            Some(text) => {
                fs::create_dir_all(path.parent().context("no folder")?)?;
                self.store(&path, text.to_string())
            }
            None if path.exists() => fs::remove_file(&path).with_context(|| format!("cannot delete {}", self.relative(&path))),
            None => Ok(()),
        }
    }

    /// Creates a file, or replaces all of it.
    pub fn write(&self, given: &str, content: &str) -> Result<String> {
        let path = self.writable(given)?;
        let before = if path.exists() { Some(self.load(&path)?) } else { None };
        let mut content = content.replace("\r\n", "\n");
        if before.as_ref().is_some_and(|b| b.contains("\r\n")) {
            content = content.replace('\n', "\r\n");
        }
        fs::create_dir_all(path.parent().context("no folder")?)?;
        self.store(&path, content)?;
        Ok(format!("{} {}", if before.is_some() { "replaced" } else { "created" }, self.relative(&path)))
    }

    /// Through a temporary file, so a crash cannot leave half a source file.
    fn store(&self, path: &Path, text: String) -> Result<()> {
        let temp = path.with_file_name(format!("{}.kismet-tmp", path.file_name().unwrap_or_default().to_string_lossy()));
        let done = fs::write(&temp, text).and_then(|_| fs::rename(&temp, path));
        if done.is_err() {
            let _ = fs::remove_file(&temp);
        }
        done.with_context(|| format!("cannot write {}. Is it read-only or open in another program?", self.relative(path)))
    }
}

/// `*` within a folder, `**` across folders, `?` one character.
fn glob_regex(glob: &str) -> Result<Regex> {
    let glob = if glob.trim().is_empty() { "**" } else { glob.trim() };
    let text = regex::escape(&glob.replace('\\', "/"))
        .replace(r"\*\*/", "(.*/)?")
        .replace(r"\*\*", ".*")
        .replace(r"\*", "[^/]*")
        .replace(r"\?", "[^/]");
    Ok(RegexBuilder::new(&format!("^{text}$")).case_insensitive(true).build()?)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// <temp>/<name>/{Project/..., Outside/secret.txt}
    fn project(name: &str) -> (Files, PathBuf) {
        let base = std::env::temp_dir().join(format!("kismet-files-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        for dir in ["Project/Source/Game", "Project/Intermediate", "Outside"] {
            fs::create_dir_all(base.join(dir)).unwrap();
        }
        fs::write(base.join("Outside/secret.txt"), "secret").unwrap();
        fs::write(base.join("Project/Source/Game/A.cpp"), "int A = 1;\r\nint B = 2;\r\nint B2 = 2;\r\n").unwrap();
        fs::write(base.join("Project/Intermediate/Gen.cpp"), "int A = 1;").unwrap();
        (Files::new(&base.join("Project")).unwrap(), absolute(&base).unwrap())
    }

    fn refused<T: std::fmt::Debug>(result: Result<T>, why: &str) {
        let error = format!("{:#}", result.unwrap_err());
        assert!(error.contains(why), "{error}");
    }

    #[test]
    fn paths_outside_the_project_are_refused() {
        let (files, base) = project("outside");
        let absolute_path = base.join("Outside/secret.txt").display().to_string();
        let sibling = base.join("ProjectB").join("x.cpp").display().to_string();
        let mut paths = vec!["../Outside/secret.txt", "Nope/../../Outside/secret.txt", absolute_path.as_str(), sibling.as_str()];
        // Forms that only Windows reads as paths. Elsewhere they name files in the project.
        #[cfg(windows)]
        paths.extend([
            r"Source\..\..\Outside\secret.txt",
            r"C:\Windows\win.ini",
            r"\Windows\win.ini",
            r"\\?\C:\Windows\win.ini",
            r"\\localhost\C$\Windows\win.ini",
            "C:win.ini",
        ]);
        #[cfg(not(windows))]
        paths.extend(["/etc/hosts", "Source/../../Outside/secret.txt"]);
        for path in paths {
            refused(files.read(path, 1, 10), "outside the project folder");
            refused(files.write(path, "x"), "outside the project folder");
            refused(files.edit(path, "secret", "x", false), "outside the project folder");
        }
        refused(files.search(None, "..", "", false), "outside the project folder");
        assert_eq!(fs::read_to_string(base.join("Outside/secret.txt")).unwrap(), "secret");
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn a_link_in_the_project_does_not_lead_out_of_it() {
        let (files, base) = project("link");
        let link = base.join("Project").join("Source").join("Link");
        crate::platform::link_dir(&link, &base.join("Outside")).unwrap();
        refused(files.read("Source/Link/secret.txt", 1, 10), "outside the project folder");
        refused(files.write("Source/Link/new.txt", "x"), "outside the project folder");
        assert!(!files.search(Some("secret"), "", "", false).unwrap().contains("secret.txt"));
        crate::platform::remove_link_dir(&link).unwrap();
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn generated_files_assets_and_streams_are_not_written() {
        let (files, base) = project("generated");
        refused(files.write("Intermediate/Gen.cpp", "x"), "generated");
        refused(files.write("source/../SAVED/x.ini", "x"), "generated");
        refused(files.write("Content/BP_A.uasset", "x"), "editor tools");
        refused(files.write("Source/Game/A.cpp:hidden", "x"), "plain file path");
        refused(files.write("Content/BP_A.uasset.", "x"), "plain file path");
        refused(files.read("Saved/KismetAI/supervisor/test-config/server_token", 1, 1), "private");
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn an_edit_keeps_line_ends_and_needs_one_match() {
        let (files, base) = project("edit");
        refused(files.edit("Source/Game/A.cpp", "= 2;", "= 3;", false), "occurs 2 times");
        refused(files.edit("Source/Game/A.cpp", "missing", "x", false), "not found");
        let edited = files.edit("Source/Game/A.cpp", "int B = 2;\nint B2", "int B = 5;\nint C", false).unwrap();
        assert_eq!(edited, "edited Source/Game/A.cpp at line 2");
        let path = base.join("Project/Source/Game/A.cpp");
        assert_eq!(fs::read_to_string(&path).unwrap(), "int A = 1;\r\nint B = 5;\r\nint C = 2;\r\n");
        files.write("Source/Game/A.cpp", "one\ntwo\n").unwrap();
        assert_eq!(fs::read_to_string(&path).unwrap(), "one\r\ntwo\r\n");
        assert_eq!(files.write("Source/New/B.h", "#pragma once\n").unwrap(), "created Source/New/B.h");
        assert_eq!(fs::read_dir(path.parent().unwrap()).unwrap().count(), 1, "no temporary file is left");
        fs::write(&path, [0xff, 0xfe, 0x41, 0x00]).unwrap();
        refused(files.edit("Source/Game/A.cpp", "A", "B", false), "UTF-8");
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn search_finds_lines_and_files_and_skips_build_output() {
        let (files, base) = project("search");
        assert_eq!(files.search(Some(r"int\s+A\b"), "", "*.cpp", false).unwrap(), "Source/Game/A.cpp:1: int A = 1;");
        assert_eq!(files.search(None, "", "Source/**/*.cpp", false).unwrap(), "Source/Game/A.cpp");
        assert_eq!(files.search(Some("INT b2"), "Source", "", true).unwrap(), "Source/Game/A.cpp:3: int B2 = 2;");
        assert!(files.search(Some("zzz"), "", "*.h", false).unwrap().starts_with("[nothing"));
        refused(files.search(Some("("), "", "", false), "regular expression");
        fs::remove_dir_all(base).unwrap();
    }

    #[test]
    fn reading_numbers_lines_and_says_how_to_go_on() {
        let (files, base) = project("read");
        let text = files.read("Source/Game/A.cpp", 2, 1).unwrap();
        assert_eq!(text, "2\tint B = 2;\n[lines 2 to 2 of 3. Read on with offset 3]");
        refused(files.read("Source/Game/A.cpp", 9, 1), "only 3 lines");
        refused(files.read("Source", 1, 1), "folder");
        fs::remove_dir_all(base).unwrap();
    }
}
