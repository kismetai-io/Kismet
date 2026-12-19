//! Everything a command prints. With --json each line on stdout is one object.

use crate::diagnostics::Diagnostic;
use crate::store::{EventTail, Store};
use serde_json::{json, Value};

pub struct Output {
    pub json: bool,
    tail: EventTail,
}

impl Output {
    /// Transitions from this moment on are printed by `transitions`.
    pub fn new(json: bool, store: &Store) -> Output {
        Output { json, tail: EventTail::new(store) }
    }

    pub fn transitions(&mut self) {
        for t in self.tail.read() {
            if self.json {
                println!("{}", serde_json::to_string(&t).unwrap_or_default());
            } else {
                println!("{} -> {}  ({})", t.from, t.to, t.reason);
            }
        }
    }

    pub fn note(&self, text: &str) {
        if self.json {
            println!("{}", json!({ "event": "note", "message": text }));
        } else {
            println!("{text}");
        }
    }

    /// Progress a person wants to see and a program does not.
    pub fn progress(&self, text: &str) {
        if !self.json {
            println!("  {text}");
        }
    }

    pub fn diagnostic(&self, d: &Diagnostic) {
        if self.json {
            let mut line = serde_json::to_value(d).unwrap_or_default();
            line["event"] = "diagnostic".into();
            println!("{line}");
            return;
        }
        let place = if d.line > 0 { format!("{}({})", d.file, d.line) } else { d.file.clone() };
        let code = if d.code.is_empty() { String::new() } else { format!(" {}", d.code) };
        println!("{place}: {}{code}: {}", format!("{:?}", d.severity).to_lowercase(), d.message);
    }

    /// The last line of a command that worked.
    pub fn result(&self, command: &str, human: &str, mut fields: Value) {
        if self.json {
            fields["event"] = "result".into();
            fields["command"] = command.into();
            fields["ok"] = true.into();
            println!("{fields}");
        } else if !human.is_empty() {
            println!("{human}");
        }
    }
}
