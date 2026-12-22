//! The running editor, seen from outside: its lockfile, its HTTP routes, and
//! the processes that belong to a project.

use crate::project::{absolute, read_json, Project};
use crate::platform::{crash_folders, editor_log, processes_named, Process, ProcessId};
use anyhow::{bail, Context, Result};
use serde_json::{json, Value};
use std::io::{Read, Seek, SeekFrom, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpStream};
use std::path::{Path, PathBuf, MAIN_SEPARATOR, MAIN_SEPARATOR_STR};
use std::time::Duration;

pub struct Lock {
    pub pid: u32,
    pub port: u16,
    pub config_dir: PathBuf,
}

pub fn lock_path(project: &Project) -> PathBuf {
    project.saved().join("KismetAI").join("editor.lock.json")
}

pub fn read_lock(project: &Project) -> Option<Lock> {
    let json = read_json(&lock_path(project)).ok()?;
    Some(Lock {
        pid: json["pid"].as_u64()? as u32,
        port: json["port"].as_u64()? as u16,
        config_dir: json["config_dir"].as_str()?.into(),
    })
}

#[derive(Debug)]
pub struct Reply {
    pub status: u16,
    pub body: Value,
}

impl Reply {
    pub fn ok(&self) -> bool {
        self.status == 200
    }
    pub fn data(&self) -> &Value {
        &self.body["data"]
    }
    pub fn error_code(&self) -> &str {
        self.body["error"]["error_code"].as_str().unwrap_or("")
    }
    pub fn message(&self) -> String {
        self.body["error"]["message"].as_str().map_or_else(|| format!("HTTP {}", self.status), String::from)
    }
    pub fn strings(&self, field: &str) -> Vec<String> {
        let items = self.data()[field].as_array().cloned().unwrap_or_default();
        items.iter().filter_map(|v| v.as_str().map(String::from)).collect()
    }
}

impl Lock {
    pub fn health(&self, timeout: Duration) -> Result<Reply> {
        self.request("GET", "health", None, timeout)
    }

    pub fn quit(&self, unsaved: &str) -> Result<Reply> {
        // Saving happens before the reply, and large maps take a while.
        self.request("POST", "quit", Some(json!({ "unsaved": unsaved })), Duration::from_secs(300))
    }

    pub fn live_coding(&self) -> Result<Reply> {
        // Longer than the plugin's own limit, so its answer is the one reported.
        self.request("POST", "live_coding", Some(json!({})), Duration::from_secs(960))
    }

    fn request(&self, method: &str, route: &str, body: Option<Value>, timeout: Duration) -> Result<Reply> {
        self.with_server_token(method, &format!("/api/v1/editor/{route}"), body, timeout)
    }

    fn with_server_token(&self, method: &str, path: &str, body: Option<Value>, timeout: Duration) -> Result<Reply> {
        let token = self.secret("server_token")?;
        self.http(self.connect()?, method, path, &format!("X-Kismet-Token: {token}"), body, timeout)
    }

    /// Read every time: the plugin makes a new server token on each launch.
    fn secret(&self, file: &str) -> Result<String> {
        let path = self.config_dir.join(file);
        let text = std::fs::read_to_string(&path).with_context(|| format!("cannot read {}", path.display()))?;
        Ok(text.trim().to_string())
    }

    pub fn connect(&self) -> Result<TcpStream> {
        Ok(TcpStream::connect_timeout(&SocketAddr::from((Ipv4Addr::LOCALHOST, self.port)), Duration::from_secs(2))?)
    }

    fn http(&self, mut stream: TcpStream, method: &str, path: &str, auth: &str, body: Option<Value>, timeout: Duration) -> Result<Reply> {
        let body = body.map(|b| b.to_string()).unwrap_or_default();
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(Duration::from_secs(5)))?;
        write!(
            stream,
            "{method} {path} HTTP/1.1\r\nHost: 127.0.0.1\r\n{auth}\r\nContent-Type: application/json\r\nConnection: close\r\n"
        )?;
        // The plugin refuses a Content-Length on GET.
        if method != "GET" {
            write!(stream, "Content-Length: {}\r\n", body.len())?;
        }
        write!(stream, "\r\n{body}")?;
        // The server closes the connection after each answer.
        let mut raw = Vec::new();
        stream.read_to_end(&mut raw)?;
        parse_response(&raw)
    }

    // ── agent tools ─────────────────────────────────────────────────────────

    /// Lets MCP callers of this editor create and edit assets under /Game, which
    /// is what the plugin's own panel may do. Returns the grant's id.
    pub fn grant_edits(&self) -> Result<String> {
        let grant = json!({
            "entry_points": ["mcp"], "operations": ["edit", "create"], "scope": ["/Game"],
            "label": "kismet app run", "expires_in_seconds": 12 * 3600,
        });
        let reply = self.with_server_token("POST", "/api/v1/authority/grants", Some(grant), Duration::from_secs(60))?;
        match reply.data()["grant"]["id"].as_str() {
            Some(id) if reply.ok() => Ok(id.to_string()),
            _ => bail!("the editor refused the grant: {}", reply.message()),
        }
    }

    pub fn revoke(&self, grant: &str, timeout: Duration) -> Result<()> {
        self.with_server_token("POST", "/api/v1/authority/revoke", Some(json!({ "grant_id": grant })), timeout).map(|_| ())
    }

    /// Saves one asset, for a person who asked for it.
    pub fn save_asset(&self, asset: &str) -> Result<()> {
        let grant = self.grant_edits()?;
        let saved = self.connect().and_then(|stream| self.call_tool(stream, "manage_asset", &json!({ "action": "save", "asset_path": asset })));
        let _ = self.revoke(&grant, Duration::from_secs(5));
        match saved? {
            (_, false) => Ok(()),
            (text, true) => {
                let why = serde_json::from_str::<Value>(&text).ok().and_then(|v| v["error"]["message"].as_str().map(String::from));
                bail!("{}", why.unwrap_or(text))
            }
        }
    }

    /// Runs one plugin tool over MCP: (text, failed).
    pub fn call_tool(&self, stream: TcpStream, name: &str, arguments: &Value) -> Result<(String, bool)> {
        if !self.config_dir.join("mcp_token").is_file() {
            // The plugin makes the token when the first request arrives.
            let _ = self.http(self.connect()?, "POST", "/mcp", "Authorization: none", Some(json!({})), Duration::from_secs(60));
        }
        let auth = format!("Authorization: Bearer {}", self.secret("mcp_token")?);
        let call = json!({ "jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": { "name": name, "arguments": arguments } });
        let reply = self.http(stream, "POST", "/mcp", &auth, Some(call), Duration::from_secs(1800))?;
        if let Some(error) = reply.body["error"].as_object() {
            return Ok((error.get("message").and_then(Value::as_str).unwrap_or("refused").to_string(), true));
        }
        let result = &reply.body["result"];
        let text = result["content"][0]["text"].as_str().with_context(|| format!("no tool result in the answer (HTTP {})", reply.status))?;
        Ok((text.to_string(), result["isError"].as_bool().unwrap_or(false)))
    }
}

fn parse_response(raw: &[u8]) -> Result<Reply> {
    let text = String::from_utf8_lossy(raw);
    let (head, body) = text.split_once("\r\n\r\n").context("the editor closed the connection without an answer")?;
    let status = head.split(' ').nth(1).and_then(|s| s.parse().ok()).context("not an HTTP answer")?;
    Ok(Reply { status, body: serde_json::from_str(body).unwrap_or(Value::Null) })
}

/// Editor processes that have this project open, from their command lines. This
/// finds editors without the plugin, still starting, or running tests.
pub fn find_editors(project: &Project) -> Vec<ProcessId> {
    processes_named("UnrealEditor")
        .into_iter()
        .filter_map(|(pid, _)| Process::open(pid))
        .filter(|p| p.command_line().is_some_and(|line| names_project(&line, &project.uproject)))
        .map(|p| p.id)
        .collect()
}

/// True when a command line has this .uproject as an argument. An absolute
/// path must be this file; a relative one is matched by name, since the
/// directory it is relative to is unknown.
fn names_project(command_line: &str, uproject: &Path) -> bool {
    // One separator: '\\' on Windows, where '/' means the same; '/' elsewhere.
    let normal = |p: &str| p.replace('/', MAIN_SEPARATOR_STR).to_lowercase();
    let wanted = normal(&uproject.to_string_lossy());
    let file = uproject.file_name().unwrap_or_default().to_string_lossy().to_lowercase();
    arguments(command_line).iter().map(|a| normal(a)).any(|a| {
        // "-project=C:\x.uproject" is accepted too.
        let path = a.rsplit('=').next().unwrap_or(&a);
        if !path.ends_with(".uproject") {
            return false;
        }
        if Path::new(path).is_absolute() {
            // Through a junction or a short name the text differs and the file is the same.
            return path == wanted || absolute(Path::new(path)).is_ok_and(|p| normal(&p.to_string_lossy()) == wanted);
        }
        path.rsplit(MAIN_SEPARATOR).next() == Some(&file)
    })
}

fn arguments(line: &str) -> Vec<String> {
    let mut out = vec![String::new()];
    let mut quoted = false;
    for c in line.chars() {
        match c {
            '"' => quoted = !quoted,
            ' ' if !quoted => out.push(String::new()),
            _ => out.last_mut().expect("never empty").push(c),
        }
    }
    out.retain(|a| !a.is_empty());
    out
}

/// The newest log that describes how editor `pid` ended: a crash report written
/// since the launch, or else the editor's own log.
pub fn crash_log(project: &Project, launched_at: f64, pid: u32) -> Option<PathBuf> {
    let modified = |p: &Path| {
        let time = std::fs::metadata(p).ok()?.modified().ok()?;
        Some(time.duration_since(std::time::UNIX_EPOCH).ok()?.as_secs_f64())
    };
    let folders = crash_folders(&project.saved(), project.engine_dir().ok().as_deref());
    let reports = folders.iter().flat_map(|folder| std::fs::read_dir(folder).into_iter().flatten().flatten());
    let newest = reports
        // A report whose folder names a pid is about that process only.
        .filter(|dir| names_pid(&dir.file_name().to_string_lossy()).is_none_or(|named| named == pid))
        .flat_map(|dir| std::fs::read_dir(dir.path()).into_iter().flatten().flatten())
        .map(|file| file.path())
        .filter(|path| path.extension().is_some_and(|e| e == "log"))
        .filter_map(|path| Some((modified(&path)?, path)))
        .filter(|(time, _)| *time >= launched_at)
        .max_by(|a, b| a.0.total_cmp(&b.0));
    newest.map(|(_, path)| path).or_else(|| {
        let log = editor_log(&project.saved(), &project.name);
        log.is_file().then_some(log)
    })
}

/// The pid in "CrashReport-UE-Game-pid-1234-<id>".
fn names_pid(folder: &str) -> Option<u32> {
    folder.split_once("-pid-")?.1.split('-').next()?.parse().ok()
}

/// The end of an editor's log, from the line that says why it ended when there is one.
pub fn log_end(path: &Path) -> Result<String> {
    const TAIL: u64 = 256 * 1024;
    const LINES: usize = 40;
    let mut file = std::fs::File::open(path).with_context(|| format!("cannot read {}", path.display()))?;
    let size = file.metadata()?.len();
    file.seek(SeekFrom::Start(size.saturating_sub(TAIL)))?;
    let mut raw = Vec::new();
    file.read_to_end(&mut raw)?;
    let text = String::from_utf8_lossy(&raw);
    let lines: Vec<&str> = text.lines().filter(|l| !l.trim().is_empty()).collect();
    let why = lines.iter().position(|l| ["Assertion failed", "Fatal error", "Unhandled Exception", "Ensure condition failed"].iter().any(|w| l.contains(w)));
    let start = why.unwrap_or(lines.len().saturating_sub(LINES));
    Ok(lines[start..].iter().take(LINES).copied().collect::<Vec<_>>().join("\n"))
}

pub fn require_lock(project: &Project, pid: u32) -> Result<Lock> {
    match read_lock(project) {
        Some(lock) if lock.pid == pid => Ok(lock),
        _ => bail!("the editor (pid {pid}) has no lockfile, so its plugin cannot be reached. Is KismetAI enabled and up to date in this project?"),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    #[cfg(windows)]
    fn finds_the_project_in_real_command_lines() {
        let project = Path::new(r"C:\repos\Dev\Dev.uproject");
        for line in [
            r#""C:\UE\UnrealEditor.exe" "C:\repos\Dev\Dev.uproject""#,
            r#"C:\UE\UnrealEditor-Cmd.exe C:/repos/Dev/Dev.uproject -unattended"#,
            r#"UnrealEditor.exe ..\Dev\Dev.uproject"#,
            r#"UnrealEditor.exe -project=C:\repos\dev\dev.uproject"#,
        ] {
            assert!(names_project(line, project), "{line}");
        }
        for line in [
            r#"UnrealEditor.exe C:\other\Dev.uproject"#,
            r#"UnrealEditor.exe C:\repos\Dev\NotDev.uproject"#,
            r#"UnrealEditor.exe -log=C:\repos\Dev\Dev.uproject.log"#,
            "UnrealEditor.exe",
        ] {
            assert!(!names_project(line, project), "{line}");
        }
    }

    #[test]
    #[cfg(not(windows))]
    fn finds_the_project_in_real_command_lines() {
        let project = Path::new("/Users/dev/repos/Dev/Dev.uproject");
        let editor = "/Users/Shared/Epic Games/UE_5.8/Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor";
        for line in [
            format!(r#""{editor}" /Users/dev/repos/Dev/Dev.uproject"#),
            format!(r#""{editor}" "/Users/dev/repos/Dev/Dev.uproject" -unattended"#),
            "UnrealEditor ../Dev/Dev.uproject".into(),
            "UnrealEditor -project=/Users/dev/repos/Dev/Dev.uproject".into(),
        ] {
            assert!(names_project(&line, project), "{line}");
        }
        for line in [
            "UnrealEditor /Users/dev/other/Dev.uproject",
            "UnrealEditor /Users/dev/repos/Dev/NotDev.uproject",
            "UnrealEditor -log=/Users/dev/repos/Dev/Dev.uproject.log",
            r"UnrealEditor C:\repos\Dev\Dev.uproject",
            "UnrealEditor",
        ] {
            assert!(!names_project(line, project), "{line}");
        }
    }

    #[test]
    fn the_end_of_a_log_starts_where_the_editor_says_why() {
        let file = std::env::temp_dir().join(format!("kismet-log-{}.log", std::process::id()));
        let plain = (0..100).map(|i| format!("line {i}\n")).collect::<String>();
        std::fs::write(&file, &plain).unwrap();
        let end = log_end(&file).unwrap();
        assert!(end.starts_with("line 60") && end.ends_with("line 99"), "{end}");
        std::fs::write(&file, format!("{plain}Assertion failed: Door [Door.cpp:42]\n\nstack\n")).unwrap();
        assert_eq!(log_end(&file).unwrap(), "Assertion failed: Door [Door.cpp:42]\nstack");
        std::fs::remove_file(file).unwrap();
    }

    #[test]
    fn a_crash_folder_can_name_the_process_it_is_about() {
        assert_eq!(names_pid("CrashReport-UE-MacProbe-pid-48272-AC8F8A2C984D38FF4173649B5F5ECD48"), Some(48272));
        assert_eq!(names_pid("UECC-Windows-0A1B2C3D4E5F"), None);
    }

    #[test]
    fn responses_parse_and_errors_keep_their_code() {
        let raw = b"HTTP/1.1 409 Response\r\nConnection: close\r\n\r\n{\"success\":false,\"error\":{\"error_code\":\"UNSAVED_PACKAGES\",\"message\":\"m\"},\"data\":{\"packages\":[\"/Game/A\"]}}";
        let reply = parse_response(raw).unwrap();
        assert!(!reply.ok());
        assert_eq!((reply.error_code(), reply.strings("packages")), ("UNSAVED_PACKAGES", vec!["/Game/A".to_string()]));
        assert!(parse_response(b"").is_err());
    }
}
