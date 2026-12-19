//! The supervisor's record of one project, in <Project>/Saved/KismetAI/supervisor.
//!
//! Several processes write it: the command the user runs, and the monitor that
//! waits for the editor to exit. Every change is a read-modify-write under one
//! named mutex, and every transition is also a line in events.jsonl.

use crate::machine::{next, Event, State};
use crate::project::Project;
use crate::win::{lock_mutex, Process, ProcessId};
use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};
use std::collections::hash_map::DefaultHasher;
use std::fs::{self, File, OpenOptions};
use std::hash::{Hash, Hasher};
use std::io::{Read, Seek, SeekFrom, Write};
use std::os::windows::fs::OpenOptionsExt;
use std::path::PathBuf;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Record {
    pub state: State,
    pub editor: Option<ProcessId>,
    /// The editor was running before kismet saw it.
    pub adopted: bool,
    pub launched_at: f64,
    /// The process that waits for the editor to exit.
    pub monitor: Option<ProcessId>,
    /// The command that is building. If it dies, the build is over.
    pub builder: Option<ProcessId>,
    pub quit_requested: bool,
    pub crash_log: Option<PathBuf>,
}

impl Default for Record {
    fn default() -> Self {
        Record {
            state: State::Down,
            editor: None,
            adopted: false,
            launched_at: 0.0,
            monitor: None,
            builder: None,
            quit_requested: false,
            crash_log: None,
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
pub struct Transition {
    /// Always "transition"; tells the line apart in --json output.
    pub event: String,
    pub from: State,
    pub to: State,
    pub reason: String,
    pub at: f64,
}

pub fn now() -> f64 {
    SystemTime::now().duration_since(UNIX_EPOCH).unwrap_or_default().as_secs_f64()
}

#[derive(Clone)]
pub struct Store {
    pub dir: PathBuf,
    mutex: String,
}

impl Store {
    pub fn new(project: &Project) -> Result<Store> {
        Store::at(project.saved().join("KismetAI").join("supervisor"))
    }

    pub fn at(dir: PathBuf) -> Result<Store> {
        fs::create_dir_all(&dir).with_context(|| format!("cannot create {}", dir.display()))?;
        let mut hash = DefaultHasher::new();
        dir.to_string_lossy().to_lowercase().hash(&mut hash);
        Ok(Store { dir, mutex: format!("Local\\kismet-{:016x}", hash.finish()) })
    }

    fn record_path(&self) -> PathBuf {
        self.dir.join("state.json")
    }

    pub fn events_path(&self) -> PathBuf {
        self.dir.join("events.jsonl")
    }

    fn read_unlocked(&self) -> Record {
        // A missing or damaged file means nothing is known, which is Down. The
        // process scan before every build and launch covers the rest.
        fs::read_to_string(self.record_path()).ok().and_then(|t| serde_json::from_str(&t).ok()).unwrap_or_default()
    }

    fn locked<T>(&self, work: impl FnOnce() -> Result<T>) -> Result<T> {
        let _guard = lock_mutex(&self.mutex, Duration::from_secs(10))?.context("the state file stayed locked for 10 seconds")?;
        work()
    }

    pub fn read(&self) -> Result<Record> {
        self.locked(|| Ok(self.read_unlocked()))
    }

    /// Changes fields without changing the state.
    pub fn update(&self, change: impl FnOnce(&mut Record)) -> Result<Record> {
        self.locked(|| {
            let mut record = self.read_unlocked();
            let state = record.state;
            change(&mut record);
            record.state = state;
            self.write_unlocked(&record)?;
            Ok(record)
        })
    }

    /// Applies an event, with the fields that change along with it. An event the
    /// current state does not allow changes nothing and is an error.
    pub fn apply(&self, event: Event, reason: &str, change: impl FnOnce(&mut Record)) -> Result<Record> {
        Ok(self.apply_if(|_| true, event, reason, change)?.expect("the condition is always true"))
    }

    /// `apply`, but only if the record still looks as expected. The monitor uses
    /// it so that a late report about one editor cannot touch the next one.
    pub fn apply_if(
        &self,
        expected: impl FnOnce(&Record) -> bool,
        event: Event,
        reason: &str,
        change: impl FnOnce(&mut Record),
    ) -> Result<Option<Record>> {
        self.locked(|| {
            let mut record = self.read_unlocked();
            if !expected(&record) {
                return Ok(None);
            }
            let from = record.state;
            let to = next(from, event)?;
            change(&mut record);
            record.state = to;
            self.write_unlocked(&record)?;
            let line = Transition { event: "transition".into(), from, to, reason: reason.into(), at: now() };
            let mut file = OpenOptions::new().create(true).append(true).open(self.events_path())?;
            file.write_all((serde_json::to_string(&line)? + "\n").as_bytes())?;
            Ok(Some(record))
        })
    }

    fn write_unlocked(&self, record: &Record) -> Result<()> {
        let temp = self.dir.join("state.json.tmp");
        fs::write(&temp, serde_json::to_string_pretty(record)?)?;
        fs::rename(&temp, self.record_path())?;
        Ok(())
    }

    /// One command at a time may change the editor. Released when dropped, or by
    /// Windows when the process ends.
    pub fn command_lock(&self) -> Result<Option<File>> {
        const ERROR_SHARING_VIOLATION: i32 = 32;
        match OpenOptions::new().create(true).write(true).truncate(false).share_mode(0).open(self.dir.join("command.lock")) {
            Ok(file) => Ok(Some(file)),
            Err(e) if e.raw_os_error() == Some(ERROR_SHARING_VIOLATION) => Ok(None),
            Err(e) => Err(e.into()),
        }
    }
}

/// Reads the transitions added to events.jsonl since it was created. A command
/// prints its own transitions and the monitor's through this, in order.
pub struct EventTail {
    path: PathBuf,
    offset: u64,
}

impl EventTail {
    pub fn new(store: &Store) -> EventTail {
        let path = store.events_path();
        EventTail { offset: fs::metadata(&path).map_or(0, |m| m.len()), path }
    }

    pub fn read(&mut self) -> Vec<Transition> {
        let mut text = String::new();
        let read = File::open(&self.path).and_then(|mut f| {
            f.seek(SeekFrom::Start(self.offset))?;
            f.read_to_string(&mut text)
        });
        // Whole lines only; the rest is read next time.
        let Some(end) = read.ok().and_then(|_| text.rfind('\n')) else { return Vec::new() };
        self.offset += end as u64 + 1;
        text[..end].lines().filter_map(|l| serde_json::from_str(l).ok()).collect()
    }
}

/// This process, as other supervisor processes will look it up.
pub fn this_process() -> Option<ProcessId> {
    Process::open(std::process::id()).map(|p| p.id)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn store(name: &str) -> Store {
        let dir = std::env::temp_dir().join(format!("kismet-store-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        Store::at(dir).unwrap()
    }

    #[test]
    fn transitions_are_saved_and_tailed() {
        let store = store("tail");
        store.apply(Event::BuildStarted, "before", |_| ()).unwrap();
        let mut tail = EventTail::new(&store);
        store.apply(Event::BuildEnded, "built", |_| ()).unwrap();
        store.apply(Event::LaunchStarted, "launch", |r| r.launched_at = 5.0).unwrap();
        let steps: Vec<_> = tail.read().into_iter().map(|t| (t.from, t.to, t.reason)).collect();
        assert_eq!(
            steps,
            [(State::Building, State::Down, "built".into()), (State::Down, State::Launching, "launch".into())]
        );
        assert!(tail.read().is_empty());
        let record = store.read().unwrap();
        assert_eq!((record.state, record.launched_at), (State::Launching, 5.0));
        fs::remove_dir_all(&store.dir).unwrap();
    }

    #[test]
    fn an_illegal_event_changes_nothing() {
        let store = store("illegal");
        assert!(store.apply(Event::HealthOk, "x", |r| r.adopted = true).is_err());
        let record = store.read().unwrap();
        assert_eq!((record.state, record.adopted), (State::Down, false));
        assert!(!store.events_path().exists());
        fs::remove_dir_all(&store.dir).unwrap();
    }

    #[test]
    fn a_late_exit_report_does_not_touch_the_next_editor() {
        let store = store("late");
        let editor = |pid| Some(ProcessId { pid, created: 1 });
        store.apply(Event::LaunchStarted, "second editor", |r| r.editor = editor(2)).unwrap();
        let late = store.apply_if(|r| r.editor == editor(1), Event::ExitedUnexpectedly, "first editor", |_| ()).unwrap();
        assert!(late.is_none());
        assert_eq!(store.read().unwrap().state, State::Launching);
        fs::remove_dir_all(&store.dir).unwrap();
    }

    #[test]
    fn one_command_at_a_time() {
        let store = store("lock");
        let held = store.command_lock().unwrap();
        assert!(held.is_some());
        assert!(store.command_lock().unwrap().is_none());
        drop(held);
        assert!(store.command_lock().unwrap().is_some());
        fs::remove_dir_all(&store.dir).unwrap();
    }
}
