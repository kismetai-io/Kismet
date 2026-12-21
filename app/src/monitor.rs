//! The background process that owns one editor. It starts the editor inside a job,
//! waits for it, and records how it ended. The commands a user runs come
//! and go; this is what makes an exit observed at any time.

use crate::editor::{crash_log, lock_path};
use crate::machine::{classify_exit, Event};
use crate::project::Project;
use crate::store::{now, this_process, Store};
use crate::platform::{self, Job, Process, ProcessId};
use anyhow::{bail, Context, Result};
use std::path::PathBuf;
use std::time::{Duration, Instant};

/// How long the crash reporter may take to write its report after a crash.
const CRASH_REPORT_TIME: Duration = Duration::from_secs(60);
const CLEAN_EXIT_TIME: Duration = Duration::from_secs(10);

/// Starts `kismet monitor` in the background. `editor_args` are for a launch.
pub fn start(project: &Project, adopt: Option<ProcessId>, editor_args: &[String]) -> Result<Process> {
    let mut args = vec!["--project".into(), project.uproject.to_string_lossy().into_owned(), "monitor".into()];
    if let Some(id) = adopt {
        args.extend(["--adopt".into(), id.pid.to_string()]);
    }
    if !editor_args.is_empty() {
        args.push("--".into());
        args.extend_from_slice(editor_args);
    }
    platform::spawn_detached(&kismet_exe()?, &args, project.dir()).context("cannot start the background monitor")
}

/// kismet: this program, or the one beside the desktop app.
fn kismet_exe() -> Result<PathBuf> {
    let exe = std::env::current_exe()?.with_file_name(format!("kismet{}", std::env::consts::EXE_SUFFIX));
    if !exe.is_file() {
        bail!("{} is missing", exe.display());
    }
    Ok(exe)
}

/// The body of `kismet monitor`.
pub fn run(project: &Project, store: &Store, adopt: Option<u32>, editor_args: &[String]) -> Result<()> {
    let result = match adopt {
        Some(pid) => {
            let editor = Process::open(pid).context("the editor exited before it could be adopted")?;
            store.update(|r| r.monitor = this_process())?;
            watch(project, store, editor, None)
        }
        None => launch(project, store, editor_args),
    };
    if let Err(error) = &result {
        // Nobody sees this process's output.
        let _ = std::fs::write(store.dir.join("monitor-error.log"), format!("{error:#}\n"));
    }
    result
}

fn launch(project: &Project, store: &Store, editor_args: &[String]) -> Result<()> {
    let started = (|| {
        let exe: PathBuf = platform::editor_exe(&project.engine_dir()?);
        // Not killed when this process dies: the editor can hold unsaved work, and
        // a later command adopts it again.
        let job = Job::new(false)?;
        let mut args = vec![project.uproject.to_string_lossy().into_owned()];
        args.extend_from_slice(editor_args);
        let editor = job.spawn(&exe, &args, exe.parent().context("no editor folder")?)?;
        Ok::<_, anyhow::Error>((editor, job))
    })();
    let (editor, job) = match started {
        Ok(started) => started,
        Err(error) => {
            store.apply(Event::ExitedUnexpectedly, &format!("the editor could not start: {error:#}"), |_| ())?;
            bail!(error);
        }
    };
    store.update(|r| {
        r.editor = Some(editor.id);
        r.monitor = this_process();
    })?;
    watch(project, store, editor, Some(job))
}

fn watch(project: &Project, store: &Store, editor: Process, job: Option<Job>) -> Result<()> {
    editor.wait(None);
    let event = record_exit(project, store, editor.id, Some(editor.exit_code()))?;
    if let Some(job) = job {
        // A later command that accepted the crash, or started the next editor.
        let moved_on = || store.read().is_ok_and(|r| r.state != crate::machine::State::Crashed || r.editor != Some(editor.id));
        end_children(&job, event, moved_on);
    }
    if event == Some(Event::ExitedUnexpectedly) {
        // The crash report can appear after the process is gone.
        store.update(|r| {
            if r.editor == Some(editor.id) {
                r.crash_log = crash_log(project, r.launched_at, editor.id.pid);
            }
        })?;
    }
    Ok(())
}

/// Records the end of `editor`. Does nothing if it was already recorded.
/// `exit_code` is None when nobody held the process and the code is lost.
pub fn record_exit(project: &Project, store: &Store, editor: ProcessId, exit_code: Option<u32>) -> Result<Option<Event>> {
    let lockfile_left = crate::editor::read_lock(project).is_some_and(|l| l.pid == editor.pid);
    let record = store.read()?;
    let event = classify_exit(exit_code.unwrap_or(0), record.quit_requested, lockfile_left);
    let code = exit_code.map_or("exit code unknown".into(), |c| format!("exit code {c}"));
    let reason = match event {
        Event::ExitedClean if record.quit_requested => format!("the editor quit ({code})"),
        Event::ExitedClean => format!("the editor was closed ({code})"),
        _ => format!("the editor ended unexpectedly ({code})"),
    };
    let crashed = event == Event::ExitedUnexpectedly;
    let log = if crashed { crash_log(project, record.launched_at, editor.pid) } else { None };
    let applied = store.apply_if(|r| r.editor == Some(editor) && is_live(r.state), event, &reason, |r| {
        r.quit_requested = false;
        r.crash_log = log;
        r.monitor = None;
        if !crashed {
            r.editor = None;
        }
    })?;
    if applied.is_some() && lockfile_left {
        // Its owner is gone and cannot delete it.
        let _ = std::fs::remove_file(lock_path(project));
    }
    Ok(applied.map(|_| event))
}

fn is_live(state: crate::machine::State) -> bool {
    matches!(state, crate::machine::State::Launching | crate::machine::State::Ready)
}

/// Ends what the editor left running. The crash reporter gets time to write its
/// report first; everything else goes at once after a crash. Where the reporter
/// stands in the way of the next editor, it goes as soon as someone moves on.
fn end_children(job: &Job, event: Option<Event>, moved_on: impl Fn() -> bool) {
    let crashed = event == Some(Event::ExitedUnexpectedly);
    let deadline = Instant::now() + if crashed { CRASH_REPORT_TIME } else { CLEAN_EXIT_TIME };
    loop {
        let reporters: Vec<u32> = platform::processes_named("CrashReportClient").into_iter().map(|(pid, _)| pid).collect();
        let members = job.members();
        let (reporting, others): (Vec<u32>, Vec<u32>) = members.iter().partition(|pid| reporters.contains(pid));
        if crashed {
            others.iter().for_each(|pid| platform::kill(*pid, 1));
        }
        let done = if crashed { reporting.is_empty() } else { members.is_empty() };
        let done = done || (crashed && platform::CRASH_REPORTER_HOLDS_PORT && moved_on());
        if done || Instant::now() >= deadline {
            break;
        }
        std::thread::sleep(Duration::from_millis(250));
    }
    job.terminate();
}

/// Brings the record in line with what is really running. Every command starts
/// with this, so a supervisor that was killed cannot leave a stale state.
pub fn reconcile(project: &Project, store: &Store) -> Result<()> {
    use crate::machine::State;
    let record = store.read()?;
    let alive = |id: Option<ProcessId>| id.and_then(Process::reopen).is_some();
    match record.state {
        State::Building if !alive(record.builder) => {
            store.apply_if(|r| r.state == State::Building && r.builder == record.builder, Event::BuildEnded, "the build was interrupted", |r| r.builder = None)?;
        }
        State::Launching | State::Ready => {
            let Some(editor) = record.editor else {
                // The launch was recorded, and the monitor died before starting an editor.
                if now() - record.launched_at > 15.0 && !alive(record.monitor) {
                    store.apply_if(|r| r.editor.is_none() && is_live(r.state), Event::ExitedUnexpectedly, "the launch was interrupted", |_| ())?;
                }
                return Ok(());
            };
            if alive(Some(editor)) {
                if !alive(record.monitor) {
                    start(project, Some(editor), &[])?;
                }
            } else {
                // A live monitor saw it too, and knows the exit code.
                let deadline = Instant::now() + Duration::from_secs(2);
                while alive(record.monitor) && is_live(store.read()?.state) && Instant::now() < deadline {
                    std::thread::sleep(Duration::from_millis(50));
                }
                record_exit(project, store, editor, None)?;
            }
        }
        _ => {}
    }
    Ok(())
}
