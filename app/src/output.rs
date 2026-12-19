//! Everything a command reports: as text, as one JSON object per line, or to a
//! caller inside this process (the agent's tools and the desktop app).

use crate::diagnostics::Diagnostic;
use crate::store::{EventTail, Store};
use serde_json::{json, Value};

pub enum Sink {
    Text,
    Json,
    Events(Box<dyn Fn(Value) + Send>),
}

pub struct Output {
    sink: Sink,
    tail: EventTail,
}

impl Output {
    /// Transitions from this moment on are printed by `transitions`.
    pub fn new(sink: Sink, store: &Store) -> Output {
        Output { sink, tail: EventTail::new(store) }
    }

    fn emit(&self, event: Value, text: impl FnOnce() -> String) {
        match &self.sink {
            Sink::Text => {
                let text = text();
                if !text.is_empty() {
                    println!("{text}");
                }
            }
            Sink::Json => println!("{event}"),
            Sink::Events(send) => send(event),
        }
    }

    pub fn transitions(&mut self) {
        for t in self.tail.read() {
            self.emit(serde_json::to_value(&t).unwrap_or_default(), || format!("{} -> {}  ({})", t.from, t.to, t.reason));
        }
    }

    pub fn note(&self, text: &str) {
        self.emit(json!({ "event": "note", "message": text }), || text.to_string());
    }

    /// Progress a person wants to see and a script does not.
    pub fn progress(&self, text: &str) {
        if !matches!(self.sink, Sink::Json) {
            self.emit(json!({ "event": "progress", "message": text }), || format!("  {text}"));
        }
    }

    /// One requirement of `attach`, met or not.
    pub fn check(&self, name: &str, ok: bool, detail: &str) {
        self.emit(json!({ "event": "check", "name": name, "ok": ok, "detail": detail }), || {
            format!("{:<10} {detail}", if ok { name } else { "missing" })
        });
    }

    pub fn diagnostic(&self, d: &Diagnostic) {
        let mut event = serde_json::to_value(d).unwrap_or_default();
        event["event"] = "diagnostic".into();
        self.emit(event, || d.to_string());
    }

    /// The last line of a command that worked.
    pub fn result(&self, command: &str, human: &str, mut fields: Value) {
        fields["event"] = "result".into();
        fields["command"] = command.into();
        fields["ok"] = true.into();
        self.emit(fields, || human.to_string());
    }
}
