//! One agent run: the host on one side, the tools on the other, and an observer
//! that sees everything. The command line and the desktop app both use this.

use crate::cancel::Cancel;
use crate::home::{self, Settings};
use crate::host::Host;
use crate::project::{read_json, Project};
use crate::secrets;
use crate::store::{now, Store};
use crate::sessions;
use crate::tools::{self, Approve, Observer, Tools};
use crate::undo::Undo;
use anyhow::{bail, Context, Result};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::path::PathBuf;
use std::sync::mpsc::{channel, Receiver, RecvTimeoutError};
use std::sync::Arc;
use std::time::{Duration, Instant};

/// After a cancel the host has this long to end the run in order.
const CANCEL_TIME: Duration = Duration::from_millis(1200);

pub struct Request {
    pub prompt: String,
    /// Continue this conversation.
    pub session: Option<String>,
    pub read_only: bool,
    /// Asked before the agent rebuilds and restarts the editor. None: it may, as on the command line.
    pub approve: Option<Approve>,
    /// The environment variable that may hold the provider's key, after the key store.
    pub key_env: Option<String>,
    pub settings: Settings,
}

#[derive(Debug)]
pub struct Finished {
    pub session: String,
    /// "completed", or how else the run ended.
    pub outcome: String,
    pub text: String,
    pub error: Option<String>,
    /// Assets that the run changed in the editor and did not save. The plugin
    /// calls such a run "partial".
    pub unsaved: Vec<String>,
}

pub fn sessions_dir(project: &Project) -> PathBuf {
    project.saved().join("KismetAI").join("sessions")
}

/// The session of this project's latest app run.
pub fn last_session(store: &Store) -> Option<String> {
    read_json(&store.dir.join("last-run.json")).ok()?["session"].as_str().map(String::from)
}

fn config(request: &Request) -> Value {
    let settings = &request.settings;
    let from_env = || request.key_env.as_ref().and_then(|name| std::env::var(name).ok());
    let key = std::env::var("KISMET_API_KEY").ok().or_else(|| secrets::load(&settings.provider)).or_else(from_env).unwrap_or_default();
    let mut config = json!({ "provider": settings.provider, "model": settings.model, "base_url": settings.base_url, "api_key": key });
    if !settings.effort.is_empty() {
        config["effort"] = settings.effort.as_str().into();
    }
    config
}

/// The next event must be this one.
fn expect(events: &Receiver<Option<Value>>, name: &str) -> Result<Value> {
    let event = events.recv_timeout(Duration::from_secs(60)).ok().flatten();
    let event = event.with_context(|| {
        let log = home::dir().map(|d| d.join("host.log").display().to_string()).unwrap_or_default();
        format!("the agent host did not start. See {log}")
    })?;
    if event["event"] != name {
        bail!("the agent host refused to start: {}", event["message"].as_str().unwrap_or("unexpected answer"));
    }
    Ok(event)
}

/// Runs the agent until it is done. `observe` gets the host's events and what the
/// app tools report. An error means that the run could not start. Anything later
/// is an outcome.
pub fn run(project: &Project, request: &Request, cancel: &Cancel, observe: Observer) -> Result<Finished> {
    let store = Store::new(project)?;
    // Released by the system when this process ends, however it ends.
    let _lock = crate::platform::open_exclusive(&store.dir.join("run.lock")).context("another run is active for this project")?;

    let turn = match &request.session {
        Some(id) => sessions::read(project, id).map_or(0, |rows| rows.iter().filter(|r| r["kind"] == "user").count()),
        None => 0,
    };
    let undo = Arc::new(Undo::new(store.clone(), turn));
    let mut tools = Tools::new(project, request.settings.editor_args.clone(), observe.clone())?;
    (tools.approve, tools.undo) = (request.approve.clone(), Some(undo.clone()));
    let tools = Arc::new(tools);
    let (sender, events) = channel();
    let host = Host::start(sender)?;
    Host::check_hello(&expect(&events, "hello")?)?;
    let plugin = project.engine_dir().ok().and_then(|engine| project.plugin(&engine));
    host.input.send(&json!({
        "type": "init", "project": project.uproject, "sessions_dir": sessions_dir(project),
        "plugin_version": plugin.map(|p| p.version).unwrap_or_default(),
        "tools": tools::specs(), "instructions": tools::instructions(),
    }))?;
    expect(&events, "ready")?;
    let id = format!("{:.0}", now() * 1000.0);
    let mut start = json!({
        "type": "start", "run": id, "message": request.prompt, "config": config(request), "read_only": request.read_only,
    });
    if let Some(session) = &request.session {
        start["session"] = session.as_str().into();
    }
    host.input.send(&start)?;

    let mut finished = Finished {
        session: request.session.clone().unwrap_or_default(),
        outcome: "failed".into(),
        text: String::new(),
        error: Some("the agent host ended unexpectedly. The session can be resumed".into()),
        unsaved: Vec::new(),
    };
    let mut calls: HashMap<String, Cancel> = HashMap::new();
    let mut cancelled_at: Option<Instant> = None;
    loop {
        if cancel.is_set() && cancelled_at.is_none() {
            cancelled_at = Some(Instant::now());
            calls.values().for_each(Cancel::set);
            let _ = host.input.send(&json!({ "type": "cancel", "run": id }));
        }
        if cancelled_at.is_some_and(|at| at.elapsed() > CANCEL_TIME) {
            finished.outcome = "cancelled".into();
            finished.error = None;
            break;
        }
        let event = match events.recv_timeout(Duration::from_millis(50)) {
            Ok(Some(event)) => event,
            Ok(None) | Err(RecvTimeoutError::Disconnected) => break,
            Err(RecvTimeoutError::Timeout) => continue,
        };
        // Before the next step, so that what a tool reports comes after its call.
        observe(event.clone());
        let text = |field: &str| event[field].as_str().unwrap_or_default().to_string();
        match event["event"].as_str().unwrap_or_default() {
            "started" => {
                finished.session = text("session");
                undo.started(&finished.session);
                let last = json!({ "session": finished.session }).to_string();
                let _ = std::fs::write(store.dir.join("last-run.json"), last);
            }
            "tool_call" => {
                let stop = Cancel::default();
                calls.insert(text("call"), stop.clone());
                let (tools, input) = (tools.clone(), host.input.clone());
                std::thread::spawn(move || {
                    let name = |field: &str| event[field].as_str().unwrap_or_default();
                    let reply = tools.call(name("origin"), name("name"), &event["arguments"], &stop);
                    let _ = input.send(&json!({
                        "type": "tool_result", "call": event["call"], "result": reply.text,
                        "error_code": reply.error_code.unwrap_or_default(), "not_started": reply.not_started,
                    }));
                });
            }
            "tool_cancel" => {
                if let Some(stop) = calls.get(&text("call")) {
                    stop.set();
                }
            }
            "agent" => {
                if let Some(packages) = event["data"]["completion_summary"]["unsaved_packages"].as_array() {
                    finished.unsaved = packages.iter().filter_map(|p| p.as_str().map(String::from)).collect();
                }
            }
            "rejected" => {
                finished.error = Some(text("message"));
                break;
            }
            "finished" => {
                finished.outcome = text("outcome");
                finished.session = text("session");
                finished.text = text("text");
                finished.error = event["error"]["message"].as_str().map(String::from);
                break;
            }
            _ => {}
        }
    }
    calls.values().for_each(Cancel::set);
    tools.finish();
    Ok(finished)
}
