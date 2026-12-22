//! What the agent can do. App tools run here, on the supervisor's own code. Editor
//! tools are the plugin's, reached over its MCP route.

use crate::cancel::Cancel;
use crate::commands::{round, Session, Unsaved};
use crate::editor;
use crate::files::Files;
use crate::machine::State;
use crate::monitor;
use crate::output::Sink;
use crate::project::Project;
use crate::platform::{self, ProcessId};
use crate::undo::Undo;
use anyhow::{anyhow, bail, Result};
use serde_json::{json, Value};
use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// What the model gets back.
#[derive(Debug, PartialEq)]
pub struct Reply {
    pub text: String,
    pub error_code: Option<String>,
    /// Nothing ran, so the same call may be sent again.
    pub not_started: bool,
}

impl Reply {
    fn text(text: String) -> Reply {
        Reply { text, error_code: None, not_started: false }
    }

    fn failed(code: &str, message: &str, details: Value) -> Reply {
        let mut error = json!({ "error_code": code, "message": message });
        if let (Some(error), Value::Object(details)) = (error.as_object_mut(), details) {
            error.extend(details);
        }
        let envelope = json!({ "success": false, "error": error });
        Reply { text: format!("<tool_use_error>{envelope}</tool_use_error>"), error_code: Some(code.into()), not_started: false }
    }

    fn not_started(code: &str, message: &str, details: Value) -> Reply {
        Reply { not_started: true, ..Reply::failed(code, message, details) }
    }
}

pub type Observer = Arc<dyn Fn(Value) + Send + Sync>;

/// Asks a person whether a tool may run. Waits for the answer, or for the cancel.
pub type Approve = Arc<dyn Fn(&str, &Cancel) -> bool + Send + Sync>;

pub struct Tools {
    pub approve: Option<Approve>,
    /// Where the run's changes to files are recorded.
    pub undo: Option<Arc<Undo>>,
    project: Project,
    files: Files,
    editor_args: Vec<String>,
    observe: Observer,
    /// The editor that let this run change assets, and the grant's id there.
    grant: Mutex<Option<(ProcessId, String)>>,
}

const LAUNCH_TIMEOUT: Duration = Duration::from_secs(600);

pub fn specs() -> Value {
    let tool = |name: &str, mutates: bool, description: &str, properties: Value, required: &[&str]| {
        json!({ "name": name, "mutates": mutates, "description": description,
            "input_schema": { "type": "object", "properties": properties, "required": required } })
    };
    let path = json!({ "type": "string", "description": "Path relative to the project folder, such as Source/MyGame/MyActor.cpp" });
    let build = "Compile the project's C++ with Unreal Build Tool while the editor is closed. Compiler errors come back with file and line. If the editor is running, use restart_editor";
    let patch = platform::NO_LIVE_CODING.is_none();
    let all = json!([
        tool("read_file", false, "Read a text file of the project, with line numbers.", json!({
            "path": path,
            "offset": { "type": "integer", "description": "First line, counted from 1" },
            "limit": { "type": "integer", "description": "Number of lines, at most 1500" },
        }), &["path"]),
        tool("search_files", false, "Find lines in the project's text files with a regular expression. Without a pattern, list files. Build output and linked plugins are skipped.", json!({
            "pattern": { "type": "string", "description": "Regular expression, matched line by line" },
            "folder": { "type": "string", "description": "Folder or file to search. Default: the whole project" },
            "glob": { "type": "string", "description": "File filter, such as *.cpp or Source/**/*.h" },
            "ignore_case": { "type": "boolean" },
        }), &[]),
        tool("edit_file", true, "Replace text in a source or config file. old_text must occur exactly once, unless replace_all is set. Copy it from read_file without the line numbers.", json!({
            "path": path, "old_text": { "type": "string" }, "new_text": { "type": "string" }, "replace_all": { "type": "boolean" },
        }), &["path", "old_text", "new_text"]),
        tool("write_file", true, "Create a source or config file, or replace all of it. Use edit_file to change part of a file.", json!({
            "path": path, "content": { "type": "string" },
        }), &["path", "content"]),
        tool("build_project", true, &format!("{build}{}.", if patch { " or patch_editor" } else { "" }), json!({}), &[]),
        tool("restart_editor", true, "Quit the editor, build the project, and start the editor again. Also starts an editor that is closed or has crashed. If the build fails, the editor stays closed and the compiler errors come back. Needed after changes to headers, UPROPERTY, UFUNCTION, constructors or modules.", json!({
            "save": { "type": "boolean", "description": "Save unsaved assets first. Without it a restart with unsaved assets is refused" },
        }), &[]),
        tool("patch_editor", true, "Compile changed .cpp files into the running editor with Live Coding. Only for function bodies. Use restart_editor for anything else.", json!({}), &[]),
        tool("run_tests", false, "Run Unreal automation tests in a separate headless editor.", json!({
            "filter": { "type": "string", "description": "Test name or prefix, such as MyGame.Inventory" },
        }), &["filter"]),
        tool("editor_status", false, "State of the Unreal editor: Down, Building, Launching, Ready or Crashed.", json!({}), &[]),
    ]);
    // A tool that cannot work here is not offered.
    all.as_array().into_iter().flatten().filter(|tool| patch || tool["name"] != "patch_editor").cloned().collect()
}

const PATCH_RULE: &str = "Use patch_editor for a change inside function bodies while the editor \
runs. Use restart_editor for everything else. Use build_project when the editor is closed.";
const RESTART_RULE: &str = "Use restart_editor while the editor runs, and build_project when it is closed. \
This system has no Live Coding, so a running editor cannot take a C++ change without a restart.";

/// What the model is told about these tools.
pub fn instructions() -> String {
    match platform::NO_LIVE_CODING {
        None => INSTRUCTIONS.to_string(),
        Some(_) => INSTRUCTIONS.replace(PATCH_RULE, RESTART_RULE),
    }
}

const INSTRUCTIONS: &str = "\
## Working on the C++ project

You run outside the Unreal Editor, in the Kismet desktop app. Besides the Blueprint tools described above \
you have tools for the project's C++ source and for the editor itself. This section takes precedence where the \
text above says that you work on Blueprints only.

- C++ is yours to change: read_file, search_files, edit_file, write_file. Paths are relative to the project folder.
- An edit has no effect until it is compiled. Use patch_editor for a change inside function bodies while the editor \
runs. Use restart_editor for everything else. Use build_project when the editor is closed.
- After a build error, read the diagnostics, fix the source and build again.
- The editor may close, restart or crash during your work. This conversation goes on. Editor tools work only while \
the editor is Ready. An EDITOR_NOT_READY result names the state, and restart_editor brings the editor back.
- A Blueprint can use a new C++ class or property only after a build and an editor restart.
- Never claim that something compiles or works unless a tool result in this conversation shows it.";

impl Tools {
    pub fn new(project: &Project, editor_args: Vec<String>, observe: Observer) -> Result<Tools> {
        Ok(Tools { approve: None, undo: None, files: Files::new(project.dir())?, project: project.clone(), editor_args, observe, grant: Mutex::new(None) })
    }

    pub fn call(&self, origin: &str, name: &str, args: &Value, cancel: &Cancel) -> Reply {
        if origin == "editor" {
            return self.editor_tool(name, args);
        }
        let text = |field: &str| args[field].as_str().unwrap_or_default();
        let flag = |field: &str| args[field].as_bool().unwrap_or(false);
        let number = |field: &str, default: u64| args[field].as_u64().unwrap_or(default) as usize;
        let file = |result: Result<String>| match result {
            Ok(text) => Reply::text(text),
            Err(error) => Reply::failed("FILE_ERROR", &format!("{error:#}"), json!({})),
        };
        let allowed = name != "restart_editor" || self.approve.as_ref().is_none_or(|ask| ask(name, cancel));
        match name {
            "read_file" => file(self.files.read(text("path"), number("offset", 1), number("limit", 1500))),
            "search_files" => file(self.files.search(args["pattern"].as_str(), text("folder"), text("glob"), flag("ignore_case"))),
            "edit_file" => file(self.changing(text("path"), || self.files.edit(text("path"), text("old_text"), text("new_text"), flag("replace_all")))),
            "write_file" if !args["content"].is_string() => file(Err(anyhow!("content is missing"))),
            "write_file" => file(self.changing(text("path"), || self.files.write(text("path"), text("content")))),
            "editor_status" => self.command(cancel, "STATUS_FAILED", |s| s.try_ready().map(|_| json!({}))),
            "build_project" => self.locked(cancel, "BUILD_FAILED", |s| Ok(json!({ "seconds": round(s.build()?) }))),
            // The run was stopped while the question was open: that is no answer.
            "restart_editor" if !allowed && cancel.is_set() => Reply::not_started("STOPPED", "The run was stopped before the user answered.", json!({})),
            "restart_editor" if !allowed => Reply::not_started(
                "DECLINED",
                "The user did not allow the rebuild and restart. Do not try it again and do not work around it. \
                 Say what is done and what is left, and end your turn.",
                json!({}),
            ),
            "restart_editor" => {
                // Losing the user's unsaved work is not the model's decision.
                let unsaved = if flag("save") { Unsaved::Save } else { Unsaved::Refuse };
                self.locked(cancel, "RESTART_FAILED", |s| s.restart(unsaved, LAUNCH_TIMEOUT, &self.editor_args))
            }
            "patch_editor" => self.locked(cancel, "PATCH_FAILED", |s| {
                s.patch().map(|(result, seconds)| json!({ "result": result, "seconds": round(seconds) }))
            }),
            "run_tests" if text("filter").trim().is_empty() => Reply::failed("INVALID_ARGUMENTS", "filter is missing", json!({})),
            "run_tests" => self.locked(cancel, "TESTS_FAILED", |s| s.test(text("filter")).map(|_| json!({}))),
            _ => Reply::not_started("UNKNOWN_TOOL", &format!("there is no tool '{name}'"), json!({})),
        }
    }

    /// Records the file's text around a change that worked.
    fn changing(&self, path: &str, work: impl FnOnce() -> Result<String>) -> Result<String> {
        let before = self.files.current(path).ok();
        let done = work()?;
        if let (Some(undo), Some(before), Ok(after)) = (&self.undo, before, self.files.current(path)) {
            undo.note(self.files.name(path), before, after);
        }
        Ok(done)
    }

    /// A supervisor command that changes the editor, one at a time with the
    /// commands a person runs.
    fn locked(&self, cancel: &Cancel, code: &str, work: impl FnOnce(&mut Session) -> Result<Value>) -> Reply {
        self.command(cancel, code, |s| match s.store.command_lock()? {
            Some(_lock) => work(s),
            None => bail!("another kismet command is running for this project. Try again when it is done"),
        })
    }

    /// Runs supervisor code and returns what it reported: diagnostics, notes and
    /// the editor's state afterwards.
    fn command(&self, cancel: &Cancel, code: &str, work: impl FnOnce(&mut Session) -> Result<Value>) -> Reply {
        let heard = Arc::new(Mutex::new(Vec::new()));
        let (copy, observe, files) = (heard.clone(), self.observe.clone(), self.files.clone());
        let sink = Sink::Events(Box::new(move |mut event| {
            // The path the model and the person use, not the compiler's.
            if let Some(file) = event["file"].as_str() {
                event["file"] = files.relative(Path::new(file)).into();
            }
            copy.lock().unwrap().push(event.clone());
            observe(event);
        }));
        let mut state = Value::Null;
        let result = Session::open(&self.project, sink, cancel.clone()).and_then(|mut s| {
            let result = work(&mut s);
            s.out.transitions();
            state = json!(s.store.read()?.state);
            result
        });
        let mut details = report(&heard.lock().unwrap());
        details["editor_state"] = state;
        match result {
            Ok(data) => {
                for (key, value) in data.as_object().into_iter().flatten() {
                    details[key] = value.clone();
                }
                Reply::text(json!({ "success": true, "data": details }).to_string())
            }
            Err(error) => Reply::failed(code, &format!("{error:#}"), details),
        }
    }

    // ── editor tools ────────────────────────────────────────────────────────

    fn editor_tool(&self, name: &str, args: &Value) -> Reply {
        let down = |state: State, why: Option<String>| {
            let hint = match state {
                State::Building => "A build is running. Try again when it is done.",
                State::Launching => "It is starting. Try again in a moment.",
                _ => "Use restart_editor to build the project and start it.",
            };
            let message = match why {
                None => format!("The Unreal editor is {state}, so '{name}' did not run. {hint}"),
                Some(why) => format!("The Unreal editor is running but cannot be reached, so '{name}' did not run: {why}"),
            };
            Reply::not_started("EDITOR_NOT_READY", &message, json!({ "editor_state": state }))
        };
        let broken = |error: anyhow::Error| Reply::not_started("SUPERVISOR_ERROR", &format!("{error:#}"), json!({}));
        let observe = self.observe.clone();
        let mut session = match Session::open(&self.project, Sink::Events(Box::new(move |e| observe(e))), Cancel::default()) {
            Ok(session) => session,
            Err(error) => return broken(error),
        };
        let ready = session.try_ready().unwrap_or(false);
        session.out.transitions();
        let record = match session.store.read() {
            Ok(record) => record,
            Err(error) => return broken(error),
        };
        let (true, Some(id)) = (ready, record.editor) else { return down(record.state, None) };
        let reached = editor::require_lock(&self.project, id.pid).and_then(|lock| {
            self.grant(&lock, id)?;
            Ok((lock.connect()?, lock))
        });
        let (stream, lock) = match reached {
            Ok(reached) => reached,
            Err(error) => return down(record.state, Some(format!("{error:#}"))),
        };
        match lock.call_tool(stream, name, args) {
            Ok((text, false)) => Reply::text(text),
            Ok((text, true)) => {
                let code = serde_json::from_str::<Value>(&text).ok().and_then(|v| v["error"]["error_code"].as_str().map(String::from));
                Reply {
                    text: format!("<tool_use_error>{text}</tool_use_error>"),
                    error_code: Some(code.unwrap_or("TOOL_FAILED".into())),
                    not_started: false,
                }
            }
            Err(error) => {
                // The monitor records a dead editor within moments.
                let deadline = Instant::now() + Duration::from_secs(3);
                let mut state = record.state;
                while state == State::Ready && Instant::now() < deadline {
                    std::thread::sleep(Duration::from_millis(100));
                    let _ = monitor::reconcile(&self.project, &session.store);
                    state = session.store.read().map_or(state, |r| r.state);
                }
                session.out.transitions();
                let message = format!(
                    "The connection to the editor ended while '{name}' was running ({error:#}). The editor is {state}. \
                     The call may or may not have taken effect: check before you repeat it."
                );
                Reply::failed("EDITOR_LOST", &message, json!({ "editor_state": state }))
            }
        }
    }

    /// Once per editor process: a restarted editor has forgotten the last grant.
    fn grant(&self, lock: &editor::Lock, id: ProcessId) -> Result<()> {
        let mut grant = self.grant.lock().unwrap();
        if grant.as_ref().is_none_or(|(editor, _)| *editor != id) {
            *grant = Some((id, lock.grant_edits()?));
        }
        Ok(())
    }

    /// Takes the permission back at the end of a run. Best effort, and quick.
    pub fn finish(&self) {
        // Held by a call that is still waiting for the editor: the grant expires.
        let Some((id, grant)) = self.grant.try_lock().ok().and_then(|mut g| g.take()) else { return };
        if let Some(lock) = editor::read_lock(&self.project).filter(|l| l.pid == id.pid) {
            let _ = lock.revoke(&grant, Duration::from_millis(500));
        }
    }
}

/// What a command reported, for the model.
fn report(heard: &[Value]) -> Value {
    // The runtime cuts an error result at 5000 characters. This list comes first
    // in it, so a longer one would push out the message and the editor's state.
    const MAX: usize = 3500;
    let of = |kind: &str| heard.iter().filter(|e| e["event"] == kind).cloned().collect::<Vec<_>>();
    let mut out = json!({});
    let mut diagnostics = of("diagnostic");
    // Errors first: they are what the next edit is about.
    diagnostics.sort_by_key(|d| d["severity"] != "error");
    let mut size = 0;
    let mut shown = 0;
    for d in &mut diagnostics {
        if let Some(message) = d["message"].as_str().filter(|m| m.len() > 600) {
            d["message"] = message.chars().take(600).collect::<String>().into();
        }
        d.as_object_mut().map(|d| d.remove("event"));
        size += d.to_string().len();
        if size > MAX {
            break;
        }
        shown += 1;
    }
    if shown < diagnostics.len() {
        out["diagnostics_not_shown"] = (diagnostics.len() - shown).into();
        diagnostics.truncate(shown);
    }
    if !diagnostics.is_empty() {
        out["diagnostics"] = diagnostics.into();
    }
    let notes: Vec<Value> = of("note").into_iter().map(|n| n["message"].clone()).collect();
    if !notes.is_empty() {
        out["notes"] = notes.into();
    }
    for result in of("result") {
        if let Some(passed) = result["passed"].as_u64() {
            out["tests_passed"] = passed.into();
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::machine::Event;
    use crate::store::{this_process, Store};
    use std::io::{Read, Write};
    use std::net::TcpListener;
    use std::path::PathBuf;

    fn project(name: &str) -> (Project, PathBuf) {
        let dir = std::env::temp_dir().join(format!("kismet-tools-{name}-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("Saved/KismetAI")).unwrap();
        std::fs::write(dir.join("Game.uproject"), r#"{"EngineAssociation":"none"}"#).unwrap();
        (Project::open(&dir.join("Game.uproject")).unwrap(), dir)
    }

    fn tools(project: &Project) -> Tools {
        Tools::new(project, Vec::new(), Arc::new(|_| ())).unwrap()
    }

    #[test]
    fn the_patch_tool_is_offered_only_where_live_coding_exists() {
        assert!(INSTRUCTIONS.contains(PATCH_RULE));
        let names: Vec<String> = specs().as_array().unwrap().iter().map(|t| t["name"].as_str().unwrap().to_string()).collect();
        let text = specs().to_string() + &instructions();
        let offered = platform::NO_LIVE_CODING.is_none();
        assert_eq!(names.len(), if offered { 9 } else { 8 }, "{names:?}");
        assert_eq!(names.iter().any(|n| n == "patch_editor"), offered);
        assert_eq!(text.contains("patch_editor"), offered, "{text}");
        assert_eq!(instructions() == INSTRUCTIONS, offered);
        if let Some(why) = platform::NO_LIVE_CODING {
            let (project, dir) = project("patch");
            let reply = tools(&project).call("app", "patch_editor", &json!({}), &Cancel::default());
            assert_eq!(reply.error_code.as_deref(), Some("PATCH_FAILED"));
            assert!(reply.text.contains(why), "{}", reply.text);
            std::fs::remove_dir_all(dir).unwrap();
        }
    }

    #[test]
    fn an_editor_tool_without_an_editor_names_the_state() {
        let (project, dir) = project("down");
        let reply = tools(&project).call("editor", "read_blueprint", &json!({}), &Cancel::default());
        assert!(reply.not_started);
        assert_eq!(reply.error_code.as_deref(), Some("EDITOR_NOT_READY"));
        assert!(reply.text.contains("is Down") && reply.text.contains("restart_editor"), "{}", reply.text);
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_failed_command_says_why_and_names_the_state() {
        let (project, dir) = project("fail");
        let tools = tools(&project);
        let reply = tools.call("app", "build_project", &json!({}), &Cancel::default());
        assert_eq!(reply.error_code.as_deref(), Some("BUILD_FAILED"));
        assert!(reply.text.contains("is not installed") && reply.text.contains(r#""editor_state":"Down""#), "{}", reply.text);
        let unknown = tools.call("app", "nope", &json!({}), &Cancel::default());
        assert_eq!(unknown.error_code.as_deref(), Some("UNKNOWN_TOOL"));
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_long_list_of_errors_is_cut_before_the_runtime_cuts_it() {
        let diagnostic = |severity: &str, line: u32| {
            json!({ "event": "diagnostic", "severity": severity, "line": line, "code": "C1", "file": "x.cpp", "message": "m".repeat(900) })
        };
        let mut heard: Vec<Value> = (0..40).map(|i| diagnostic("warning", i)).collect();
        heard.push(diagnostic("error", 77));
        let report = report(&heard);
        assert!(report.to_string().len() < 4000);
        assert_eq!(report["diagnostics"][0]["line"], 77, "errors come first");
        let shown = report["diagnostics"].as_array().unwrap().len();
        assert_eq!(report["diagnostics_not_shown"], 41 - shown);
    }

    #[test]
    fn a_restart_the_user_refuses_does_not_start() {
        let (project, dir) = project("declined");
        let mut tools = tools(&project);
        tools.approve = Some(Arc::new(|tool, _| tool != "restart_editor"));
        let reply = tools.call("app", "restart_editor", &json!({}), &Cancel::default());
        assert_eq!((reply.error_code.as_deref(), reply.not_started), (Some("DECLINED"), true));
        let stopped = Cancel::default();
        stopped.set();
        assert_eq!(tools.call("app", "restart_editor", &json!({}), &stopped).error_code.as_deref(), Some("STOPPED"), "no answer is not a refusal");
        tools.approve = Some(Arc::new(|_, _| true));
        let reply = tools.call("app", "restart_editor", &json!({}), &Cancel::default());
        assert_eq!(reply.error_code.as_deref(), Some("RESTART_FAILED"), "allowed, and this project has no engine");
        std::fs::remove_dir_all(dir).unwrap();
    }

    #[test]
    fn a_busy_supervisor_is_an_error_and_not_a_wait() {
        let (project, dir) = project("busy");
        let held = Store::new(&project).unwrap().command_lock().unwrap();
        let reply = tools(&project).call("app", "restart_editor", &json!({}), &Cancel::default());
        assert!(reply.text.contains("another kismet command"), "{}", reply.text);
        drop(held);
        std::fs::remove_dir_all(dir).unwrap();
    }

    /// This process plays the editor: the record and the lockfile name it.
    #[test]
    fn an_editor_tool_goes_to_the_lockfile_port_with_the_right_tokens() {
        let (project, dir) = project("ready");
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        for (file, text) in [("server_token", "server-secret"), ("mcp_token", "mcp-secret")] {
            std::fs::write(dir.join(file), text).unwrap();
        }
        let me = this_process().unwrap();
        let lockfile = json!({ "pid": me.pid, "port": port, "config_dir": dir });
        std::fs::write(editor::lock_path(&project), lockfile.to_string()).unwrap();
        let store = Store::new(&project).unwrap();
        store.apply(Event::LaunchStarted, "test", |r| (r.editor, r.monitor) = (Some(me), Some(me))).unwrap();
        store.apply(Event::HealthOk, "test", |_| ()).unwrap();

        let server = std::thread::spawn(move || {
            let answers = [
                r#"{"success":true,"data":{"grant":{"id":"g1"}}}"#,
                r#"{"result":{"content":[{"type":"text","text":"{\"success\":true}"}],"isError":false}}"#,
                r#"{"result":{"content":[{"type":"text","text":"{\"success\":false,\"error\":{\"error_code\":\"NOT_FOUND\"}}"}],"isError":true}}"#,
                "",
            ];
            answers.map(|answer| {
                // The connection opened to see whether the editor answers is the one used.
                let (mut stream, _) = listener.accept().unwrap();
                let mut request = String::new();
                let mut buffer = [0; 4096];
                while !request.ends_with('}') {
                    let size = stream.read(&mut buffer).unwrap();
                    request += &String::from_utf8_lossy(&buffer[..size]);
                }
                // The last call finds an editor that dies without an answer.
                if !answer.is_empty() {
                    write!(stream, "HTTP/1.1 200 OK\r\n\r\n{answer}").unwrap();
                }
                request
            })
        });
        let tools = tools(&project);
        let call = || tools.call("editor", "read_blueprint", &json!({ "blueprint": "/Game/A" }), &Cancel::default());
        assert_eq!(call().text, r#"{"success":true}"#);
        let missing = call();
        assert_eq!((missing.error_code.as_deref(), missing.not_started), (Some("NOT_FOUND"), false));
        let lost = call();
        assert_eq!((lost.error_code.as_deref(), lost.not_started), (Some("EDITOR_LOST"), false));
        let [grant, first, ..] = server.join().unwrap();
        assert!(grant.starts_with("POST /api/v1/authority/grants") && grant.contains("X-Kismet-Token: server-secret"));
        assert!(first.starts_with("POST /mcp") && first.contains("Authorization: Bearer mcp-secret"));
        assert!(first.contains(r#""name":"read_blueprint""#) && first.contains("/Game/A"));
        std::fs::remove_dir_all(dir).unwrap();
    }
}
