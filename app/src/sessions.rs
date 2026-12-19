//! The conversations of a project, read from the runtime's journals.

use crate::project::Project;
use crate::run::sessions_dir;
use anyhow::{bail, Context, Result};
use serde::Serialize;
use serde_json::{json, Value};
use std::fs::File;
use std::io::{BufRead, BufReader};
use std::path::Path;
use std::time::UNIX_EPOCH;

#[derive(Debug, Serialize, PartialEq)]
pub struct Summary {
    pub id: String,
    /// The first thing the user asked.
    pub title: String,
    /// Seconds since 1970.
    pub changed: u64,
}

/// Newest first.
pub fn list(project: &Project) -> Vec<Summary> {
    let mut found: Vec<Summary> = std::fs::read_dir(sessions_dir(project))
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|entry| {
            let path = entry.path();
            if path.extension()? != "jsonl" {
                return None;
            }
            let changed = entry.metadata().ok()?.modified().ok()?.duration_since(UNIX_EPOCH).ok()?.as_secs();
            // A title is near the start. A journal without one was never used.
            let title = lines(&path).ok()?.take(20).find(|e| e["type"] == "user_message").map(|e| text_of(&e["content"]))?;
            let title = title.split_whitespace().collect::<Vec<_>>().join(" ").chars().take(120).collect();
            Some(Summary { id: path.file_stem()?.to_string_lossy().into_owned(), title, changed })
        })
        .collect();
    found.sort_by(|a, b| b.changed.cmp(&a.changed).then(a.id.cmp(&b.id)));
    found
}

/// What was said and done in one conversation, oldest first.
pub fn read(project: &Project, id: &str) -> Result<Vec<Value>> {
    if id.is_empty() || !id.chars().all(|c| c.is_ascii_alphanumeric() || c == '-') {
        bail!("'{id}' is not a session id");
    }
    let path = sessions_dir(project).join(format!("{id}.jsonl"));
    let mut out = Vec::new();
    for entry in lines(&path).with_context(|| format!("session {id} does not exist"))? {
        match entry["type"].as_str().unwrap_or_default() {
            "user_message" => {
                let text = text_of(&entry["content"]);
                if !text.is_empty() {
                    out.push(json!({ "kind": "user", "text": text }));
                }
            }
            "assistant_message" => {
                for block in entry["content"].as_array().into_iter().flatten() {
                    match block["type"].as_str() {
                        Some("text") => out.push(json!({ "kind": "assistant", "text": block["text"] })),
                        Some("tool_use") => out.push(json!({
                            "kind": "tool", "id": block["id"], "name": block["name"], "arguments": block["input"], "status": "unknown",
                        })),
                        _ => {}
                    }
                }
            }
            "tool_result_message" => {
                for result in entry["results"].as_array().into_iter().flatten() {
                    let row = out.iter_mut().rev().find(|row| row["kind"] == "tool" && row["id"] == result["tool_use_id"]);
                    if let Some(row) = row {
                        let failed = entry["status"] != "succeeded" || result["is_error"] == true;
                        row["status"] = if failed { "failed" } else { "done" }.into();
                        row["result"] = text_of(&result["content"]).into();
                    }
                }
            }
            "error" => out.push(json!({ "kind": "error", "text": entry["message"] })),
            _ => {}
        }
    }
    Ok(out)
}

/// The entries that can be read. The last line may be half written.
fn lines(path: &Path) -> Result<impl Iterator<Item = Value>> {
    let lines = BufReader::new(File::open(path)?).split(b'\n').map_while(Result::ok);
    Ok(lines.filter_map(|line| serde_json::from_slice(&line).ok()))
}

/// A message is a string or a list of blocks.
fn text_of(content: &Value) -> String {
    match content {
        Value::String(text) => text.clone(),
        Value::Array(blocks) => blocks.iter().filter_map(|b| b["text"].as_str()).collect::<Vec<_>>().join("\n"),
        _ => String::new(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_journal_becomes_a_conversation() {
        let dir = std::env::temp_dir().join(format!("kismet-sessions-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("Saved/KismetAI/sessions")).unwrap();
        std::fs::write(dir.join("Game.uproject"), "{}").unwrap();
        let project = Project::open(&dir.join("Game.uproject")).unwrap();
        assert!(list(&project).is_empty());
        let journal = [
            r#"{"type":"session_start","model":"m"}"#,
            r#"{"type":"user_message","content":"Fix\n the  door"}"#,
            r#"{"type":"assistant_message","content":[{"type":"text","text":"Looking"},{"type":"tool_use","id":"t1","name":"read_file","input":{"path":"a"}},{"type":"tool_use","id":"t2","name":"build_project","input":{}}]}"#,
            r#"{"type":"tool_result_message","status":"succeeded","results":[{"tool_use_id":"t1","content":"1\tint A;"}]}"#,
            r#"{"type":"user_message","content":[{"type":"text","text":"go on"}]}"#,
            r#"{"type":"error","message":"refused"}"#,
            r#"{"type":"assistant_mess"#,
        ];
        std::fs::write(sessions_dir(&project).join("s-1.jsonl"), journal.join("\n")).unwrap();
        std::fs::write(sessions_dir(&project).join("empty.jsonl"), journal[0]).unwrap();

        let sessions = list(&project);
        assert_eq!(sessions.len(), 1);
        assert_eq!((sessions[0].id.as_str(), sessions[0].title.as_str()), ("s-1", "Fix the door"));
        let rows = read(&project, "s-1").unwrap();
        let kinds: Vec<_> = rows.iter().map(|r| r["kind"].as_str().unwrap()).collect();
        assert_eq!(kinds, ["user", "assistant", "tool", "tool", "user", "error"]);
        assert_eq!((&rows[2]["status"], &rows[2]["result"]), (&json!("done"), &json!("1\tint A;")));
        assert_eq!(rows[3]["status"], "unknown", "a call without a recorded result");
        assert!(read(&project, "../../../secret").is_err());
        assert!(read(&project, "none").is_err());
        std::fs::remove_dir_all(dir).unwrap();
    }
}
