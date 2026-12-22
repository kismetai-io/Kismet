//! The conversations of a project, read from the runtime's journals.

use crate::project::{read_json, Project};
use crate::run::sessions_dir;
use crate::store::Store;
use anyhow::{bail, Context, Result};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::fs::File;
use std::io::{BufRead, BufReader, Read, Seek, SeekFrom};
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::time::UNIX_EPOCH;

#[derive(Debug, Serialize, PartialEq)]
pub struct Summary {
    pub id: String,
    /// The name the user gave it, or the first thing the user asked.
    pub title: String,
    /// Its last run did not end with an answer.
    pub stopped: bool,
    /// Assets that its last run changed in the editor and did not save.
    pub unsaved: Vec<String>,
    /// Seconds since 1970.
    pub changed: u64,
}

/// What the app itself keeps about a conversation. The journal belongs to the runtime.
#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
struct Note {
    title: Option<String>,
    unsaved: Vec<String>,
}

fn notes_file(project: &Project) -> Result<PathBuf> {
    Ok(Store::new(project)?.dir.join("sessions.json"))
}

fn notes(project: &Project) -> BTreeMap<String, Note> {
    let read = || read_json(&notes_file(project).ok()?).ok();
    read().and_then(|v| serde_json::from_value(v).ok()).unwrap_or_default()
}

fn change_notes(project: &Project, change: impl FnOnce(&mut BTreeMap<String, Note>)) -> Result<()> {
    // A run ends on its own thread, while the user may rename.
    static ONE: Mutex<()> = Mutex::new(());
    let _one = ONE.lock().unwrap();
    let mut all = notes(project);
    change(&mut all);
    std::fs::write(notes_file(project)?, serde_json::to_string_pretty(&all)?)?;
    Ok(())
}

fn journal(project: &Project, id: &str) -> Result<PathBuf> {
    if id.is_empty() || !id.chars().all(|c| c.is_ascii_alphanumeric() || c == '-') {
        bail!("'{id}' is not a session id");
    }
    Ok(sessions_dir(project).join(format!("{id}.jsonl")))
}

pub fn rename(project: &Project, id: &str, title: &str) -> Result<()> {
    journal(project, id)?;
    let title: String = title.split_whitespace().collect::<Vec<_>>().join(" ").chars().take(120).collect();
    if title.is_empty() {
        bail!("the name is empty");
    }
    change_notes(project, |all| all.entry(id.into()).or_default().title = Some(title))
}

pub fn note_unsaved(project: &Project, id: &str, unsaved: Vec<String>) -> Result<()> {
    journal(project, id)?;
    change_notes(project, |all| all.entry(id.into()).or_default().unsaved = unsaved)
}

/// Deletes the conversation and what the app kept about it. What it changed in the project stays.
pub fn delete(project: &Project, id: &str) -> Result<()> {
    let path = journal(project, id)?;
    std::fs::remove_file(&path).with_context(|| format!("session {id} could not be deleted"))?;
    crate::undo::forget(project, id)?;
    change_notes(project, |all| drop(all.remove(id)))
}

/// Whether the last run ended before its answer. Read from the end: a journal can be long.
fn stopped(path: &Path) -> bool {
    const TAIL: u64 = 1024 * 1024;
    let read = || -> Result<Vec<u8>> {
        let mut file = File::open(path)?;
        let size = file.metadata()?.len();
        file.seek(SeekFrom::Start(size.saturating_sub(TAIL)))?;
        let mut raw = Vec::new();
        file.read_to_end(&mut raw)?;
        Ok(raw)
    };
    let raw = read().unwrap_or_default();
    let mut answered = None;
    for entry in raw.split(|b| *b == b'\n').rev().filter_map(|line| serde_json::from_slice::<Value>(line).ok()) {
        match entry["type"].as_str().unwrap_or_default() {
            "assistant_message" => {
                let calls = entry["content"].as_array().is_some_and(|c| c.iter().any(|b| b["type"] == "tool_use"));
                answered.get_or_insert(!calls);
            }
            "error" => {
                answered.get_or_insert(false);
            }
            "tool_result_message" => {
                answered.get_or_insert(false);
                if entry["results"].to_string().contains("DECLINED") {
                    return true;
                }
            }
            "user_message" => return answered != Some(true),
            _ => {}
        }
    }
    answered == Some(false)
}

/// Newest first.
pub fn list(project: &Project) -> Vec<Summary> {
    let mut notes = notes(project);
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
            let id = path.file_stem()?.to_string_lossy().into_owned();
            let note = notes.remove(&id).unwrap_or_default();
            Some(Summary { id, title: note.title.unwrap_or(title), stopped: stopped(&path), unsaved: note.unsaved, changed })
        })
        .collect();
    found.sort_by(|a, b| b.changed.cmp(&a.changed).then(a.id.cmp(&b.id)));
    found
}

/// What was said and done in one conversation, oldest first.
pub fn read(project: &Project, id: &str) -> Result<Vec<Value>> {
    let path = journal(project, id)?;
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
            // Not something that was said: how full the context was after this step.
            "token_stats" => {
                let mut stats = entry.clone();
                stats["kind"] = "usage".into();
                out.push(stats);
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
        assert!(sessions[0].stopped, "the last thing in it is an error");

        rename(&project, "s-1", "  Door \n work ").unwrap();
        note_unsaved(&project, "s-1", vec!["/Game/BP_Door".into()]).unwrap();
        let answered = r#"{"type":"user_message","content":"Fix"}
{"type":"assistant_message","content":[{"type":"text","text":"Done"}]}
{"type":"token_stats","context_used":5}"#;
        std::fs::write(sessions_dir(&project).join("s-1.jsonl"), answered).unwrap();
        let now = &list(&project)[0];
        assert_eq!((now.title.as_str(), now.stopped, now.unsaved.len()), ("Door work", false, 1));
        assert_eq!(read(&project, "s-1").unwrap()[2]["kind"], "usage");
        let declined = answered.replace("Done\"}]}", "Done\"}]}\n{\"type\":\"tool_result_message\",\"results\":[{\"content\":\"DECLINED\"}]}");
        std::fs::write(sessions_dir(&project).join("s-1.jsonl"), declined).unwrap();
        assert!(list(&project)[0].stopped);
        assert!(rename(&project, "s-1", " ").is_err() && rename(&project, "../x", "a").is_err());
        assert!(delete(&project, "../../../Game").is_err());
        delete(&project, "s-1").unwrap();
        assert!(list(&project).is_empty() && notes(&project).is_empty());

        assert!(read(&project, "../../../secret").is_err());
        assert!(read(&project, "none").is_err());
        std::fs::remove_dir_all(dir).unwrap();
    }
}
