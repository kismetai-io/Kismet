//! The commands a user runs.

use crate::cancel::Cancel;
use crate::diagnostics::{self, Severity};
use crate::editor::{self, Lock, Reply};
use crate::machine::{Event, State};
use crate::monitor;
use crate::output::{Output, Sink};
use crate::project::{find_toolchain, Project};
use crate::store::{now, this_process, Record, Store};
use crate::win::{self, Job, Process, ProcessId};
use anyhow::{anyhow, bail, Context, Result};
use serde_json::{json, Value};
use std::fs::File;
use std::io::{BufRead, BufReader, Write};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::Arc;
use std::time::{Duration, Instant};

const POLL: Duration = Duration::from_millis(200);
/// For a person to answer a message box of a starting editor.
const ANSWER_TIME: Duration = Duration::from_secs(30);
/// From the plugin's own shutdown to the end of the process. Normally 1 to 3 s.
const EXIT_TIME: Duration = Duration::from_secs(60);
/// No console of its own: nothing flashes up from the desktop app, and Ctrl+C in
/// a terminal reaches kismet, which then ends the process in order.
pub const CREATE_NO_WINDOW: u32 = 0x0800_0000;

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Unsaved {
    Refuse,
    Save,
    Discard,
}

impl Unsaved {
    fn as_str(self) -> &'static str {
        match self {
            Unsaved::Refuse => "refuse",
            Unsaved::Save => "save",
            Unsaved::Discard => "discard",
        }
    }
}

pub struct Session {
    pub project: Project,
    pub store: Store,
    pub out: Output,
    pub cancel: Cancel,
}

impl Session {
    /// A session for one command, with the record brought up to date.
    pub fn open(project: &Project, sink: Sink, cancel: Cancel) -> Result<Session> {
        let store = Store::new(project)?;
        monitor::reconcile(project, &store)?;
        Ok(Session { out: Output::new(sink, &store), project: project.clone(), store, cancel })
    }

    // ── attach ──────────────────────────────────────────────────────────────

    pub fn attach(&mut self) -> Result<()> {
        let mut missing = 0;
        let mut check = |name: &str, found: Result<String, String>| {
            missing += found.is_err() as usize;
            self.out.check(name, found.is_ok(), &found.unwrap_or_else(|missing| missing));
        };
        check("project", Ok(self.project.uproject.display().to_string()));
        match self.project.engine_dir() {
            Ok(dir) => {
                check("engine", Ok(format!("{} ({})", self.project.engine_association, dir.display())));
                let tools = find_toolchain(&dir);
                check("msvc", match &tools.msvc {
                    Some(v) if tools.msvc_is_usable() => Ok(v.clone()),
                    Some(v) => Err(format!(
                        "a newer MSVC: {v} is installed and this engine needs {}",
                        tools.minimum.clone().unwrap_or_default()
                    )),
                    None => Err("the MSVC x64 toolchain (Visual Studio or Build Tools with \"Desktop development with C++\")".into()),
                });
                check("windows", tools.windows_sdk.map(|v| format!("SDK {v}")).ok_or("a Windows 10 or 11 SDK".into()));
                check("plugin", match self.project.plugin(&dir) {
                    Some(p) => Ok(format!("KismetAI {} ({})", p.version, p.descriptor.display())),
                    None => Err("the KismetAI plugin (project Plugins folder or engine Marketplace folder)".into()),
                });
            }
            Err(error) => check("engine", Err(format!("{error:#}"))),
        }
        let target = self.project.editor_target();
        check("target", target.ok_or("an Editor target (Source/*Editor.Target.cs). Is this a C++ project?".into()));

        self.adopt()?;
        if missing > 0 {
            bail!("{missing} thing(s) missing");
        }
        let state = self.store.read()?.state;
        self.out.result("attach", &format!("attached, editor {state}"), json!({ "state": state }));
        Ok(())
    }

    /// Takes over an editor that is already running for this project.
    fn adopt(&mut self) -> Result<()> {
        let record = self.store.read()?;
        if !matches!(record.state, State::Down | State::Crashed) {
            return Ok(());
        }
        let editors = editor::find_editors(&self.project);
        let locked = editor::read_lock(&self.project).and_then(|l| Process::open(l.pid)).map(|p| p.id);
        // The lockfile first: it names the editor whose plugin answers. The pid in
        // it counts only if that process is an editor for this project.
        let Some(id) = locked.filter(|id| editors.contains(id)).or(editors.first().copied()) else {
            return Ok(());
        };
        self.acknowledge_crash("adopting a running editor")?;
        self.store.apply(Event::Adopted, &format!("found a running editor, pid {}", id.pid), |r| {
            *r = Record { state: r.state, editor: Some(id), adopted: true, launched_at: now(), ..Record::default() };
        })?;
        monitor::start(&self.project, Some(id), &[])?;
        let deadline = Instant::now() + Duration::from_secs(15);
        while Instant::now() < deadline && !self.try_ready()? {
            std::thread::sleep(POLL);
        }
        self.out.transitions();
        if self.store.read()?.state == State::Launching {
            self.out.note(&format!("the editor (pid {}) does not answer yet{}", id.pid, open_windows(id.pid)));
        }
        Ok(())
    }

    // ── status ──────────────────────────────────────────────────────────────

    pub fn status(&mut self, watch: bool) -> Result<()> {
        self.try_ready()?;
        self.out.transitions();
        self.print_status()?;
        if !watch {
            return Ok(());
        }
        loop {
            std::thread::sleep(POLL);
            monitor::reconcile(&self.project, &self.store)?;
            self.try_ready()?;
            self.out.transitions();
            std::io::stdout().flush()?;
        }
    }

    fn print_status(&mut self) -> Result<()> {
        let record = self.store.read()?;
        let mut lines = vec![format!("state    {}", record.state)];
        let mut fields = json!({ "state": record.state, "project": self.project.uproject });
        // What is installed; a running editor answers for itself below.
        let mut version = self.project.engine_dir().ok().and_then(|e| self.project.plugin(&e)).map(|p| p.version);

        if let (Some(id), State::Launching | State::Ready) = (record.editor, record.state) {
            lines.push(format!("pid      {}{}", id.pid, if record.adopted { " (adopted)" } else { "" }));
            fields["pid"] = id.pid.into();
            fields["adopted"] = record.adopted.into();
            match editor::read_lock(&self.project).filter(|l| l.pid == id.pid) {
                Some(lock) => {
                    lines.push(format!("port     {}", lock.port));
                    fields["port"] = lock.port.into();
                    match lock.health(Duration::from_secs(3)) {
                        Ok(reply) => {
                            version = reply.data()["version"].as_str().map(String::from).or(version);
                            let waiting = reply.strings("waiting_for");
                            let dirty = reply.strings("dirty_packages");
                            if !waiting.is_empty() {
                                lines.push(format!("waiting  {}", waiting.join(", ")));
                            }
                            if !dirty.is_empty() {
                                lines.push(format!("unsaved  {}", dirty.join(", ")));
                            }
                            fields["waiting_for"] = json!(waiting);
                            fields["unsaved"] = json!(dirty);
                            fields["live_coding"] = reply.data()["live_coding"].clone();
                        }
                        Err(_) => {
                            lines.push(format!("waiting  the editor does not answer{}", open_windows(id.pid)));
                            fields["waiting_for"] = json!(["no_answer"]);
                            fields["windows"] = json!(win::window_titles(id.pid));
                        }
                    }
                }
                None => lines.push("port     unknown (no lockfile)".into()),
            }
        } else if let Some(id) = editor::find_editors(&self.project).first() {
            lines.push(format!("note     an editor for this project runs as pid {} and is not attached: run kismet attach", id.pid));
            fields["unattached_pid"] = id.pid.into();
        }
        if let Some(version) = version {
            lines.push(format!("plugin   {version}"));
            fields["plugin_version"] = version.into();
        }
        if record.state == State::Crashed {
            if let Some(log) = record.crash_log.or_else(|| editor::crash_log(&self.project, record.launched_at)) {
                lines.push(format!("log      {}", log.display()));
                fields["crash_log"] = json!(log);
            }
        }
        self.out.result("status", &lines.join("\n"), fields);
        Ok(())
    }

    // ── build ───────────────────────────────────────────────────────────────

    pub fn build(&mut self) -> Result<f64> {
        let started = Instant::now();
        let engine = self.project.engine_dir()?;
        let target = self.project.editor_target().context("the project has no Editor target")?;
        self.acknowledge_crash("starting a build")?;
        let state = self.store.read()?.state;
        if state != State::Down {
            bail!("a build needs the editor closed, and it is {state}. Use kismet restart, or kismet quit first");
        }
        // The record can be Down while someone runs an editor kismet never saw.
        if let Some(id) = editor::find_editors(&self.project).first() {
            bail!("an editor for this project runs as pid {} and holds the module DLLs. Close it, or run kismet attach", id.pid);
        }
        if win::mutex_exists(&editor::live_coding_mutex(&engine)) {
            bail!("a Live Coding session of this engine is active (maybe for another project). UBT cannot build until that editor closes");
        }

        self.store.apply(Event::BuildStarted, &format!("building {target}"), |r| r.builder = this_process())?;
        self.out.transitions();
        let result = self.run_ubt(&engine, &target);
        let reason = match &result {
            Ok(0) => "the build succeeded".to_string(),
            Ok(code) => format!("the build failed, exit code {code}"),
            Err(error) => format!("the build did not finish: {error:#}"),
        };
        self.store.apply(Event::BuildEnded, &reason, |r| r.builder = None)?;
        self.out.transitions();
        match result? {
            0 => Ok(started.elapsed().as_secs_f64()),
            code => bail!("the build failed, exit code {code}. Full output: {}", self.build_log().display()),
        }
    }

    fn build_log(&self) -> PathBuf {
        self.store.dir.join("build.log")
    }

    fn run_ubt(&self, engine: &Path, target: &str) -> Result<i32> {
        // A build must not outlive the command that started it.
        let job = Arc::new(Job::new(true)?);
        let mut child = Command::new(engine.join(r"Engine\Build\BatchFiles\Build.bat"))
            .args([target, "Win64", "Development"])
            .arg(format!("-Project={}", self.project.uproject.display()))
            .arg("-WaitMutex")
            // English messages. It also avoids C1510 where the compiler's own
            // language pack is not installed.
            .env("VSLANG", "1033")
            .creation_flags(CREATE_NO_WINDOW)
            .stdin(Stdio::null())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .spawn()?;
        job.add_child(&child)?;
        let _stop = self.cancel.end_job(&job);

        let mut log = File::create(self.build_log())?;
        let mut lines = Vec::new();
        let mut reader = BufReader::new(child.stdout.take().context("no build output")?);
        let mut raw = Vec::new();
        // Bytes, not str: compiler output is not always UTF-8.
        while reader.read_until(b'\n', &mut raw)? > 0 {
            log.write_all(&raw)?;
            let line = String::from_utf8_lossy(&raw).trim_end().to_string();
            if is_build_step(&line) {
                self.out.progress(&line);
            }
            lines.push(line);
            raw.clear();
        }
        let code = child.wait()?.code().unwrap_or(-1);
        if self.cancel.is_set() {
            bail!("it was stopped");
        }

        let found = diagnostics::parse(lines.iter().map(String::as_str));
        found.iter().for_each(|d| self.out.diagnostic(d));
        if code != 0 && !found.iter().any(|d| d.severity == Severity::Error) {
            // UBT's own errors have no file and no code. Show the end of the output.
            let tail: Vec<_> = lines.iter().filter(|l| !l.is_empty()).rev().take(8).collect();
            tail.iter().rev().for_each(|l| self.out.note(l));
        }
        Ok(code)
    }

    // ── launch ──────────────────────────────────────────────────────────────

    pub fn launch(&mut self, timeout: Duration, editor_args: &[String]) -> Result<f64> {
        let started = Instant::now();
        self.project.engine_dir()?;
        self.acknowledge_crash("starting the editor")?;
        let state = self.store.read()?.state;
        if state != State::Down {
            bail!("cannot launch: the editor is {state}");
        }
        if let Some(id) = editor::find_editors(&self.project).first() {
            bail!("an editor for this project already runs as pid {}. Run kismet attach to take it over", id.pid);
        }
        self.store.apply(Event::LaunchStarted, "starting the editor", |r| {
            *r = Record { state: r.state, launched_at: now(), ..Record::default() };
        })?;
        self.out.transitions();
        monitor::start(&self.project, None, editor_args)?;

        let mut next_report = Instant::now() + Duration::from_secs(20);
        let mut asked: Option<Instant> = None;
        loop {
            let ready = self.try_ready()?;
            let record = self.store.read()?;
            self.out.transitions();
            if ready {
                return Ok(started.elapsed().as_secs_f64());
            }
            if record.state != State::Launching {
                let log = record.crash_log.map(|l| format!(". Log: {}", l.display())).unwrap_or_default();
                bail!("the editor ended before it was ready{log}");
            }
            if self.cancel.is_set() {
                bail!("stopped waiting for the editor, which is still starting");
            }
            let pid = record.editor.map(|e| e.pid);
            if pid.is_none() && started.elapsed() > Duration::from_secs(30) {
                bail!("the background monitor did not start the editor. See {}", self.store.dir.join("monitor-error.log").display());
            }
            let windows = || pid.map(open_windows).unwrap_or_default();
            if started.elapsed() > timeout {
                bail!("the editor was not ready after {} s and is still starting{}", timeout.as_secs(), windows());
            }
            // Nothing goes on until someone answers it, and nobody may be there.
            let boxes = pid.map(win::message_boxes).unwrap_or_default();
            if boxes.is_empty() {
                asked = None;
            } else if asked.get_or_insert_with(Instant::now).elapsed() > ANSWER_TIME {
                let hint = if boxes.iter().any(|b| b.starts_with("Missing ")) { ". Answer it, or close that editor and build the project" } else { "" };
                bail!("the starting editor waits for an answer in its message box '{}'{hint}", boxes.join("', '"));
            }
            if Instant::now() >= next_report {
                self.out.note(&format!("still waiting for the editor{}", windows()));
                next_report = Instant::now() + Duration::from_secs(20);
            }
            std::thread::sleep(POLL);
        }
    }

    /// True when the editor is Ready, moving it there if its health route says so.
    pub fn try_ready(&mut self) -> Result<bool> {
        let record = self.store.read()?;
        let (State::Launching, Some(id)) = (record.state, record.editor) else {
            return Ok(record.state == State::Ready);
        };
        // A lockfile of an earlier editor has another pid.
        let Some(lock) = editor::read_lock(&self.project).filter(|l| l.pid == id.pid) else { return Ok(false) };
        // Not listening, busy or a token not yet written: all mean "not yet".
        if !lock.health(Duration::from_secs(5)).is_ok_and(|r| r.ok()) {
            return Ok(false);
        }
        let seconds = now() - record.launched_at;
        let reason = format!("the editor is ready after {seconds:.1} s, port {}", lock.port);
        let expected = |r: &Record| r.state == State::Launching && r.editor == Some(id);
        Ok(self.store.apply_if(expected, Event::HealthOk, &reason, |_| ())?.is_some())
    }

    // ── quit ────────────────────────────────────────────────────────────────

    pub fn quit(&mut self, unsaved: Unsaved) -> Result<f64> {
        let started = Instant::now();
        let (id, lock) = self.ready_editor("quit")?;
        let editor = Process::reopen(id).context("the editor has just exited")?;
        // Before the request: the editor may be gone before the reply is read.
        self.store.update(|r| r.quit_requested = true)?;
        let refused = match lock.quit(unsaved.as_str()) {
            Ok(reply) if reply.ok() => {
                for field in ["saved", "discarded"] {
                    reply.strings(field).iter().for_each(|name| self.out.note(&format!("{field} {name}")));
                }
                None
            }
            Ok(reply) => Some(quit_refusal(&reply)),
            Err(error) => Some(anyhow!("the editor did not answer the quit request ({error:#}){}", open_windows(id.pid))),
        };
        if let Some(error) = refused {
            self.store.update(|r| r.quit_requested = false)?;
            return Err(error);
        }
        // The reply means "accepted". The editor holds its DLLs until it exits.
        let deadline = Instant::now() + Duration::from_secs(180);
        let mut plugin_gone: Option<Instant> = None;
        while !editor.wait(Some(POLL)) {
            // The plugin deletes its lockfile when the engine unloads it, long after
            // the packages were saved or discarded. An engine module can hang after
            // that: Live Coding does when its console could not start.
            if editor::read_lock(&self.project).is_some_and(|l| l.pid == id.pid) {
                plugin_gone = None;
            } else if plugin_gone.get_or_insert_with(Instant::now).elapsed() > EXIT_TIME {
                let seconds = EXIT_TIME.as_secs();
                self.out.note(&format!("the editor had shut down but its process hung for {seconds} s, so it was ended"));
                win::kill(id.pid, 0);
                editor.wait(Some(Duration::from_secs(10)));
                break;
            }
            if self.cancel.is_set() {
                bail!("stopped waiting for the editor, which is still quitting");
            }
            if Instant::now() < deadline {
                continue;
            }
            bail!("the editor accepted the quit and is still running after 180 s{}", open_windows(id.pid));
        }
        self.wait_for_exit_record(id)?;
        self.out.transitions();
        match self.store.read()?.state {
            State::Down => Ok(started.elapsed().as_secs_f64()),
            state => bail!("the editor ended while quitting, and it is recorded as {state}"),
        }
    }

    /// The monitor records the exit within milliseconds. Without one, this does.
    fn wait_for_exit_record(&self, id: ProcessId) -> Result<()> {
        let deadline = Instant::now() + Duration::from_secs(5);
        while Instant::now() < deadline {
            let record = self.store.read()?;
            if record.editor != Some(id) || record.state == State::Crashed {
                return Ok(());
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        monitor::record_exit(&self.project, &self.store, id, None).map(|_| ())
    }

    fn ready_editor(&self, command: &str) -> Result<(ProcessId, Lock)> {
        let record = self.store.read()?;
        match (record.state, record.editor) {
            (State::Ready, Some(id)) => {
                let lock = editor::require_lock(&self.project, id.pid)?;
                // Quit and patch may take minutes to answer. An editor behind a
                // dialog never will, so find that out before waiting for them.
                if let Err(error) = lock.health(Duration::from_secs(10)) {
                    bail!("the editor does not answer, so nothing was changed ({error:#}){}", open_windows(id.pid));
                }
                Ok((id, lock))
            }
            (state, _) => bail!("kismet {command} needs a Ready editor, and it is {state}"),
        }
    }

    // ── restart ─────────────────────────────────────────────────────────────

    pub fn restart(&mut self, unsaved: Unsaved, timeout: Duration, editor_args: &[String]) -> Result<Value> {
        let started = Instant::now();
        let quit = match self.store.read()?.state {
            // Nothing to quit: the rest of a restart is still what was asked for.
            State::Down | State::Crashed => 0.0,
            _ => self.quit(unsaved)?,
        };
        let build = self.build()?;
        let launch = self.launch(timeout, editor_args)?;
        Ok(json!({
            "quit_seconds": round(quit), "build_seconds": round(build), "launch_seconds": round(launch),
            "total_seconds": round(started.elapsed().as_secs_f64()),
        }))
    }

    // ── patch ───────────────────────────────────────────────────────────────

    pub fn patch(&mut self) -> Result<(String, f64)> {
        let (id, lock) = self.ready_editor("patch")?;
        let started = Instant::now();
        self.out.progress("compiling with Live Coding");
        let reply = lock.live_coding().map_err(|error| {
            anyhow!("no answer to the Live Coding request ({error:#}). Do not assume the patch was applied{}", open_windows(id.pid))
        })?;
        if reply.ok() {
            let result = reply.data()["result"].as_str().unwrap_or("unknown").to_string();
            return Ok((result, started.elapsed().as_secs_f64()));
        }
        let raw = reply.strings("compiler_errors");
        let found = diagnostics::parse(raw.iter().map(String::as_str));
        found.iter().for_each(|d| self.out.diagnostic(d));
        if found.is_empty() {
            reply.strings("log").iter().for_each(|line| self.out.note(line));
        }
        bail!("{}: {}", reply.error_code(), reply.message());
    }

    // ── test ────────────────────────────────────────────────────────────────

    pub fn test(&mut self, filter: &str) -> Result<()> {
        if self.store.read()?.state == State::Building {
            bail!("a build is running");
        }
        let exe = self.project.engine_dir()?.join(r"Engine\Binaries\Win64\UnrealEditor-Cmd.exe");
        let log = self.store.dir.join("test.log");
        let _ = std::fs::remove_file(&log);
        // Its own port and config folder. Every editor writes a new server_token
        // at startup, so a shared folder would lock the main editor's clients out.
        let config = self.store.dir.join("test-config");
        std::fs::create_dir_all(&config)?;
        let port = std::net::TcpListener::bind("127.0.0.1:0")?.local_addr()?.port();

        let started = Instant::now();
        self.out.progress(&format!("running {filter} in a headless editor"));
        let job = Arc::new(Job::new(true)?);
        let mut child = Command::new(&exe)
            .arg(&self.project.uproject)
            .arg(format!("-ExecCmds=Automation RunTests {filter}"))
            .arg("-testexit=Automation Test Queue Empty")
            .args(["-unattended", "-nopause", "-NullRHI", "-nosplash", "-nosound"])
            .arg(format!("-abslog={}", log.display()))
            .env("KISMET_CONFIG_DIR", &config)
            .env("KISMETAI_PORT", port.to_string())
            .creation_flags(CREATE_NO_WINDOW)
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
            .with_context(|| format!("cannot start {}", exe.display()))?;
        job.add_child(&child)?;
        let _stop = self.cancel.end_job(&job);
        let code = child.wait()?.code().unwrap_or(-1);
        if self.cancel.is_set() {
            bail!("the tests were stopped");
        }

        let text = String::from_utf8_lossy(&std::fs::read(&log).unwrap_or_default()).into_owned();
        let results = parse_tests(&text);
        let failed: Vec<_> = results.iter().filter(|(ok, _)| !ok).map(|(_, path)| path.clone()).collect();
        for path in &failed {
            self.out.note(&format!("failed {path}"));
        }
        let passed = results.len() - failed.len();
        let summary = format!("{passed} passed, {} failed in {:.0} s", failed.len(), started.elapsed().as_secs_f64());
        if results.is_empty() {
            bail!("no test ran for '{filter}' (editor exit code {code}). Log: {}", log.display());
        }
        if !failed.is_empty() {
            bail!("{summary}. Log: {}", log.display());
        }
        // Every result so far can be a success and the editor still have crashed.
        if !text.contains("TestExit: Automation Test Queue Empty") {
            bail!("the test editor ended early (exit code {code}) after {summary}. Log: {}", log.display());
        }
        self.out.result("test", &summary, json!({ "passed": passed, "failed": 0, "log": log }));
        Ok(())
    }

    fn acknowledge_crash(&self, reason: &str) -> Result<()> {
        if self.store.read()?.state == State::Crashed {
            self.store.apply(Event::CrashAcknowledged, reason, |r| r.editor = None)?;
        }
        Ok(())
    }
}

pub fn round(seconds: f64) -> f64 {
    (seconds * 100.0).round() / 100.0
}

fn quit_refusal(reply: &Reply) -> anyhow::Error {
    let packages = reply.strings("packages");
    match reply.error_code() {
        "UNSAVED_PACKAGES" => anyhow!("unsaved changes in {}. Pass --save or --discard", packages.join(", ")),
        _ if reply.status == 404 => anyhow!("this editor's plugin has no quit route. Update KismetAI"),
        code if packages.is_empty() => anyhow!("{code}: {}", reply.message()),
        code => anyhow!("{code}: {} ({})", reply.message(), packages.join(", ")),
    }
}

/// ". Open windows: ..." or nothing. While a dialog is open the editor cannot
/// answer, so this is how a person learns that it waits for them.
fn open_windows(pid: u32) -> String {
    let titles = win::window_titles(pid);
    if titles.is_empty() {
        return String::new();
    }
    format!(". Open windows: '{}'", titles.join("', '"))
}

/// "[12/69] Compile [x64] File.cpp"
fn is_build_step(line: &str) -> bool {
    line.strip_prefix('[').and_then(|l| l.split_once(']')).is_some_and(|(step, _)| {
        step.split_once('/').is_some_and(|(a, b)| [a, b].iter().all(|n| n.trim().parse::<u32>().is_ok()))
    })
}

/// (passed, test path) from an automation log.
fn parse_tests(log: &str) -> Vec<(bool, String)> {
    log.lines()
        .filter_map(|line| {
            let rest = line.split_once("Test Completed. Result={")?.1;
            let (result, rest) = rest.split_once('}')?;
            let path = rest.split_once("Path={")?.1.split_once('}')?.0;
            Some((result == "Success", path.to_string()))
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_results_come_from_the_automation_log() {
        let log = "[x][301]LogAutomationController: Display: Test Completed. Result={Success} Name={A} Path={KismetAI.X.A}\n\
                   [x][302]LogAutomationController: Error: Test Completed. Result={Fail} Name={B} Path={KismetAI.X.B}\n";
        assert_eq!(parse_tests(log), [(true, "KismetAI.X.A".into()), (false, "KismetAI.X.B".into())]);
    }

    #[test]
    fn build_steps_are_told_from_other_bracketed_lines() {
        assert!(is_build_step("[1/4] Compile [x64] A.cpp"));
        assert!(!is_build_step("[Adaptive Build] Excluded from unity file"));
    }
}
