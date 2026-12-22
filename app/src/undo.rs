//! What a run changed in the project's text files, so that a person can take it back.
//!
//! One file per run, <supervisor>/undo/<session>/<turn>.json, with each file's text before the
//! run's first change and after its last. `turn` counts the user's messages in the session. A file
//! that somebody changed since is never touched. Assets are not covered: the editor owns those.

use crate::files::Files;
use crate::project::{read_json, Project};
use crate::store::Store;
use anyhow::{bail, Context, Result};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::sync::Mutex;

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
struct Change {
    path: String,
    /// None: the file did not exist.
    before: Option<String>,
    after: Option<String>,
}

fn folder(store: &Store, session: &str) -> Result<PathBuf> {
    if session.is_empty() || !session.chars().all(|c| c.is_ascii_alphanumeric() || c == '-') {
        bail!("'{session}' is not a session id");
    }
    Ok(store.dir.join("undo").join(session))
}

fn load(file: &Path) -> Vec<Change> {
    read_json(file).ok().and_then(|v| serde_json::from_value(v).ok()).unwrap_or_default()
}

/// Collects the changes of one run.
pub struct Undo {
    store: Store,
    turn: usize,
    /// Known once the run has started.
    file: Mutex<Option<PathBuf>>,
    changes: Mutex<Vec<Change>>,
}

impl Undo {
    pub fn new(store: Store, turn: usize) -> Undo {
        Undo { store, turn, file: Mutex::new(None), changes: Mutex::default() }
    }

    pub fn started(&self, session: &str) {
        *self.file.lock().unwrap() = folder(&self.store, session).ok().map(|dir| dir.join(format!("{}.json", self.turn)));
    }

    /// Best effort: without the record the file cannot be reverted, and the edit itself stands.
    pub fn note(&self, path: String, before: Option<String>, after: Option<String>) {
        let mut changes = self.changes.lock().unwrap();
        match changes.iter_mut().find(|c| c.path == path) {
            Some(change) => change.after = after,
            None => changes.push(Change { path, before, after }),
        }
        if let Some(file) = self.file.lock().unwrap().as_ref() {
            let _ = std::fs::create_dir_all(file.parent().unwrap_or(file));
            let _ = std::fs::write(file, json!(*changes).to_string());
        }
    }
}

/// The recorded runs of a session: which files, and whether each is still as the run left it
/// ("changed"), as it was before ("reverted"), or something else ("edited"). A file that was written
/// with the text it had is left out: there is nothing to take back.
pub fn list(project: &Project, session: &str) -> Result<Vec<Value>> {
    let files = Files::new(project.dir())?;
    let dir = folder(&Store::new(project)?, session)?;
    let mut runs: Vec<(usize, PathBuf)> = std::fs::read_dir(dir)
        .into_iter()
        .flatten()
        .flatten()
        .filter_map(|e| Some((e.path().file_stem()?.to_str()?.parse().ok()?, e.path())))
        .collect();
    runs.sort();
    let state = |c: &Change| match files.current(&c.path) {
        Ok(now) if now == c.after => "changed",
        Ok(now) if now == c.before => "reverted",
        _ => "edited",
    };
    Ok(runs
        .into_iter()
        .map(|(turn, file)| {
            let changes: Vec<Value> = load(&file).iter().filter(|c| c.before != c.after).map(|c| json!({ "path": c.path, "state": state(c) })).collect();
            json!({ "turn": turn, "files": changes })
        })
        .collect())
}

/// Puts files of one run back as they were before it, or with `revert` false as it left them.
/// All of them or none: everything is checked before anything is written.
pub fn set(project: &Project, session: &str, turn: usize, paths: &[String], revert: bool) -> Result<()> {
    let files = Files::new(project.dir())?;
    let changes = load(&folder(&Store::new(project)?, session)?.join(format!("{turn}.json")));
    let mut todo = Vec::new();
    for path in paths {
        let change = changes.iter().find(|c| c.path == *path).with_context(|| format!("there is no record of {path} before this task"))?;
        let (from, to) = if revert { (&change.after, &change.before) } else { (&change.before, &change.after) };
        let now = files.current(path)?;
        if now != *from && now != *to {
            bail!("{path} was changed after this task, so nothing was written");
        }
        todo.push((path, to));
    }
    todo.into_iter().try_for_each(|(path, text)| files.put(path, text.as_deref()))
}

pub fn forget(project: &Project, session: &str) -> Result<()> {
    let dir = folder(&Store::new(project)?, session)?;
    if dir.exists() {
        std::fs::remove_dir_all(dir)?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_run_is_taken_back_and_redone_but_never_over_later_work() {
        let dir = std::env::temp_dir().join(format!("kismet-undo-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("Source")).unwrap();
        std::fs::write(dir.join("Game.uproject"), "{}").unwrap();
        std::fs::write(dir.join("Source/A.cpp"), "one\r\n").unwrap();
        let project = Project::open(&dir.join("Game.uproject")).unwrap();
        let files = Files::new(project.dir()).unwrap();
        let undo = Undo::new(Store::new(&project).unwrap(), 2);
        undo.started("s-1");
        // Two edits of one file, and a new file.
        for (path, text) in [("Source/A.cpp", "two\r\n"), ("Source/A.cpp", "three\r\n"), ("Source/New.h", "new"), ("Game.uproject", "{}")] {
            let before = files.current(path).unwrap();
            files.put(path, Some(text)).unwrap();
            undo.note(path.into(), before, files.current(path).unwrap());
        }
        let both = ["Source/A.cpp".to_string(), "Source/New.h".to_string()];
        let states = || list(&project, "s-1").unwrap()[0].to_string();
        assert!(states().contains(r#""turn":2"#) && states().matches("\"changed\"").count() == 2, "{}", states());

        set(&project, "s-1", 2, &both, true).unwrap();
        assert_eq!(std::fs::read_to_string(dir.join("Source/A.cpp")).unwrap(), "one\r\n");
        assert!(!dir.join("Source/New.h").exists());
        assert_eq!(states().matches("\"reverted\"").count(), 2);
        set(&project, "s-1", 2, &both, false).unwrap();
        assert_eq!(std::fs::read_to_string(dir.join("Source/A.cpp")).unwrap(), "three\r\n");

        // One file has later work in it: neither is touched.
        std::fs::write(dir.join("Source/A.cpp"), "mine").unwrap();
        assert!(set(&project, "s-1", 2, &both, true).unwrap_err().to_string().contains("changed after this task"));
        assert!(dir.join("Source/New.h").exists());
        assert_eq!(states().matches("\"edited\"").count(), 1);
        assert!(set(&project, "s-1", 2, &["Source/Other.h".into()], true).is_err());
        assert!(set(&project, "../../x", 2, &both, true).is_err());
        forget(&project, "s-1").unwrap();
        assert!(list(&project, "s-1").unwrap().is_empty());
        std::fs::remove_dir_all(dir).unwrap();
    }
}
