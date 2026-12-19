//! The running editor, seen from outside: its lockfile, its HTTP routes, and
//! the processes that belong to a project.

use crate::project::{absolute, read_json, Project};
use crate::win::{processes_named, Process, ProcessId};
use anyhow::{bail, Context, Result};
use serde_json::{json, Value};
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpStream};
use std::path::{Path, PathBuf};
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
        // Read every time: the plugin makes a new token on each launch.
        let token = std::fs::read_to_string(self.config_dir.join("server_token"))
            .with_context(|| format!("cannot read the server token in {}", self.config_dir.display()))?;
        let body = body.map(|b| b.to_string()).unwrap_or_default();
        let mut stream = TcpStream::connect_timeout(&SocketAddr::from((Ipv4Addr::LOCALHOST, self.port)), Duration::from_secs(2))?;
        stream.set_read_timeout(Some(timeout))?;
        stream.set_write_timeout(Some(Duration::from_secs(5)))?;
        write!(
            stream,
            "{method} /api/v1/editor/{route} HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Kismet-Token: {}\r\nContent-Type: application/json\r\nConnection: close\r\n",
            token.trim()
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
    let normal = |p: &str| p.replace('/', "\\").to_lowercase();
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
        path.rsplit('\\').next() == Some(&file)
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

/// The mutex a Live Coding session of this engine's editor holds. UBT refuses to
/// build while it exists, whichever project that editor has open.
pub fn live_coding_mutex(engine: &Path) -> String {
    let exe = engine.join(r"Engine\Binaries\Win64\UnrealEditor.exe");
    format!("Global\\LiveCoding_{}", exe.to_string_lossy().replace(['/', '\\', ':'], "+"))
}

/// The newest log that describes how the editor ended: a crash report written
/// since the launch, or else the editor's own log.
pub fn crash_log(project: &Project, launched_at: f64) -> Option<PathBuf> {
    let modified = |p: &Path| {
        let time = std::fs::metadata(p).ok()?.modified().ok()?;
        Some(time.duration_since(std::time::UNIX_EPOCH).ok()?.as_secs_f64())
    };
    let reports = std::fs::read_dir(project.saved().join("Crashes")).into_iter().flatten().flatten();
    let newest = reports
        .flat_map(|dir| std::fs::read_dir(dir.path()).into_iter().flatten().flatten())
        .map(|file| file.path())
        .filter(|path| path.extension().is_some_and(|e| e == "log"))
        .filter_map(|path| Some((modified(&path)?, path)))
        .filter(|(time, _)| *time >= launched_at)
        .max_by(|a, b| a.0.total_cmp(&b.0));
    newest.map(|(_, path)| path).or_else(|| {
        let log = project.saved().join("Logs").join(format!("{}.log", project.name));
        log.is_file().then_some(log)
    })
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
    fn live_coding_mutex_matches_the_engine_source() {
        assert_eq!(
            live_coding_mutex(Path::new(r"C:\Program Files\Epic Games\UE_5.8")),
            r"Global\LiveCoding_C++Program Files+Epic Games+UE_5.8+Engine+Binaries+Win64+UnrealEditor.exe"
        );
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
