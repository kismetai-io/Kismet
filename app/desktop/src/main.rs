//! The Kismet desktop app: a window over the same core as the command line.

// No console window in a release build.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use kismet_core::cancel::Cancel;
use kismet_core::commands::{Session, Unsaved};
use kismet_core::files::Files;
use kismet_core::home::{Approvals, Attachment, Projects, Seen, Settings};
use kismet_core::output::Sink;
use kismet_core::project::{absolute, engine_installed, Project};
use kismet_core::run::{self, Request};
use kismet_core::store::{now, Store};
use kismet_core::tools::Approve;
use kismet_core::{discover, editor as unreal, local, monitor, platform, secrets, sessions, undo};
use serde_json::{json, Value};
use std::ffi::OsString;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{channel, RecvTimeoutError, Sender};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::Duration;
use tauri::{AppHandle, Emitter, Manager, State, WebviewWindowBuilder};
use tauri_plugin_dialog::DialogExt;

#[cfg(target_os = "macos")]
mod debug_macos;
#[cfg(target_os = "macos")]
mod macos;

const PROVIDERS: &str = include_str!("../../../KismetAI/Config/providers.json");
const MODELS: &str = include_str!("../../../KismetAI/Config/models.json");
const REPOSITORY: &str = "https://github.com/kismetai-io/Kismet";
const LAUNCH_TIMEOUT: Duration = Duration::from_secs(1800);

#[derive(Default)]
struct App {
    /// Set while an agent run is active.
    run: Mutex<Option<Cancel>>,
    /// Set while launch, quit or restart is active.
    editor: Mutex<Option<Cancel>>,
    /// Set while a run waits for the user's answer to a rebuild.
    approval: Mutex<Option<Sender<bool>>>,
}

impl App {
    /// For what must not change under a run.
    fn no_run(&self) -> Answer<()> {
        if self.run.lock().unwrap().is_some() {
            return Err("stop the run first".into());
        }
        Ok(())
    }
}

type Answer<T> = Result<T, String>;

fn text(error: anyhow::Error) -> String {
    format!("{error:#}")
}

/// Everything the window shows comes through this one event.
fn emit(app: &AppHandle, event: Value) {
    let _ = app.emit("kismet", event);
}

fn attached() -> Answer<Project> {
    let attachment = Attachment::load().ok_or("no project is attached")?;
    // For the editors this process starts, as `kismet` does. Another project may
    // have been attached before, so one without its own folder gets the first value.
    static AT_START: OnceLock<Option<OsString>> = OnceLock::new();
    let at_start = AT_START.get_or_init(|| std::env::var_os("KISMET_CONFIG_DIR"));
    match attachment.config_dir.map(OsString::from).as_ref().or(at_start.as_ref()) {
        Some(dir) => std::env::set_var("KISMET_CONFIG_DIR", dir),
        None => std::env::remove_var("KISMET_CONFIG_DIR"),
    }
    Project::open(&attachment.project).map_err(text)
}

fn events(app: &AppHandle) -> Sink {
    let app = app.clone();
    Sink::Events(Box::new(move |event| emit(&app, event)))
}

/// Work that takes a while, off the thread that answers the window.
async fn blocking<T: Send + 'static>(work: impl FnOnce() -> Answer<T> + Send + 'static) -> Answer<T> {
    tauri::async_runtime::spawn_blocking(work).await.map_err(|e| e.to_string())?
}

#[tauri::command]
async fn browse(app: AppHandle) -> Answer<Option<String>> {
    blocking(move || {
        let file = app.dialog().file().add_filter("Unreal project", &["uproject"]).blocking_pick_file();
        Ok(file.map(|f| f.to_string()))
    })
    .await
}

/// Checks a project and, when nothing is missing, makes it the attached one.
#[tauri::command]
async fn attach(app: AppHandle, state: State<'_, App>, path: String) -> Answer<()> {
    state.no_run()?;
    blocking(move || {
        let path = absolute(&PathBuf::from(path.trim().trim_matches('"'))).map_err(text)?;
        let project = Project::open(&path).map_err(text)?;
        Session::open(&project, events(&app), Cancel::default()).and_then(|mut s| s.attach()).map_err(text)?;
        // A project attached with its own plugin settings folder keeps it.
        let config_dir = Attachment::load().filter(|a| a.project == project.uproject).and_then(|a| a.config_dir);
        Attachment { project: project.uproject.clone(), config_dir }.save().map_err(text)?;
        let mut projects = Projects::load();
        projects.seen.insert(project.uproject.clone(), Seen { opened: now() as u64, engine: project.engine_association });
        projects.add(project.uproject);
        projects.save().map_err(text)
    })
    .await
}

/// A folder as a person reads it: "~/Games/Shooter". Windows has no such short form.
fn from_home(folder: &Path) -> String {
    let short = if cfg!(windows) { None } else { platform::home_dir().ok().and_then(|home| folder.strip_prefix(home).ok().map(|rest| format!("~/{}", rest.display()))) };
    short.unwrap_or_else(|| folder.display().to_string())
}

/// One row of a project list. Only the path is looked at: the file is not opened.
fn row(path: &Path, attached: Option<&PathBuf>, engine: &str) -> Value {
    json!({
        "engine": engine,
        "installed": engine.is_empty() || engine_installed(engine),
        "path": path.display().to_string(),
        "name": path.file_stem().unwrap_or_default().to_string_lossy(),
        "folder": path.parent().map(from_home).unwrap_or_default(),
        "attached": attached.is_some_and(|a| a == path),
    })
}

/// The user's projects, the latest first. A project attached before this list existed is in it.
fn known() -> Projects {
    let mut projects = Projects::load();
    if let Some(attached) = Attachment::load().map(|a| a.project).filter(|p| !projects.known.contains(p)) {
        projects.known.push(attached);
    }
    projects
}

fn rows(projects: &Projects) -> Vec<Value> {
    let attached = Attachment::load().map(|a| a.project);
    let row = |path: &PathBuf| {
        let seen = projects.seen.get(path).cloned().unwrap_or_default();
        let mut row = row(path, attached.as_ref(), &seen.engine);
        row["opened"] = json!(seen.opened);
        row
    };
    projects.known.iter().map(row).collect()
}

#[tauri::command]
fn projects() -> Vec<Value> {
    rows(&known())
}

/// Adds projects to the list without attaching one. Nothing is added when one is not a project file.
#[tauri::command]
fn add_projects(paths: Vec<String>) -> Answer<Vec<Value>> {
    let paths: Vec<PathBuf> = paths.iter().map(|p| PathBuf::from(p.trim().trim_matches('"'))).collect();
    if let Some(bad) = paths.iter().find(|p| !p.is_absolute() || !p.extension().is_some_and(|e| e.eq_ignore_ascii_case("uproject"))) {
        return Err(format!("{} is not a .uproject file", bad.display()));
    }
    let mut projects = known();
    for path in paths.into_iter().rev() {
        // The user has just chosen this file, so it may be read.
        if let Ok(project) = Project::open(&path) {
            projects.seen.entry(path.clone()).or_default().engine = project.engine_association;
        }
        projects.add(path);
    }
    projects.save().map_err(text)?;
    Ok(rows(&projects))
}

/// Takes a project off the list. The project itself, and an attachment to it, stay.
#[tauri::command]
fn remove_project(path: String) -> Answer<Vec<Value>> {
    let mut projects = known();
    projects.remove(Path::new(&path));
    projects.save().map_err(text)?;
    Ok(rows(&projects))
}

#[tauri::command]
async fn browse_projects(app: AppHandle) -> Answer<Vec<String>> {
    blocking(move || {
        let files = app.dialog().file().add_filter("Unreal project", &["uproject"]).blocking_pick_files();
        Ok(files.unwrap_or_default().iter().map(|f| f.to_string()).collect())
    })
    .await
}

/// Projects on this computer that are not on the list yet: the ones Unreal Editor remembers,
/// and with `folders` also the ones a walk through the user's folders finds.
#[tauri::command]
async fn find_projects(folders: bool) -> Answer<Vec<Value>> {
    blocking(move || {
        let home = platform::home_dir().map_err(text)?;
        let listed = known().known;
        let recent = discover::recent_in_unreal(&home);
        let walked = if folders { discover::scan(&discover::folders(&home), Duration::from_secs(8)) } else { Vec::new() };
        let mut found: Vec<Value> = Vec::new();
        let recent = recent.iter().map(|r| (&r.path, "Opened in Unreal Editor", r.engine.as_str(), r.opened.as_str()));
        for (path, source, engine, opened) in recent.chain(walked.iter().map(|p| (p, "Found in your folders", "", ""))) {
            if listed.contains(path) || found.iter().any(|f| f["path"] == path.display().to_string().as_str()) {
                continue;
            }
            let mut entry = row(path, None, engine);
            entry["source"] = json!(source);
            entry["opened_utc"] = json!(opened);
            found.push(entry);
        }
        Ok(found)
    })
    .await
}

#[tauri::command]
fn attached_project() -> Option<String> {
    Attachment::load().map(|a| a.project.display().to_string())
}

/// The engine version the attached project names, such as "5.8". Nothing for a source build, which has an id there.
#[tauri::command]
fn attached_engine() -> Option<String> {
    let project = Project::open(&Attachment::load()?.project).ok()?;
    Some(project.engine_association).filter(|e| !e.is_empty() && e.chars().all(|c| c.is_ascii_digit() || c == '.'))
}

/// launch, quit or restart. `unsaved` is refuse, save or discard.
#[tauri::command]
async fn editor(app: AppHandle, state: State<'_, App>, action: String, unsaved: String) -> Answer<()> {
    let project = attached()?;
    let cancel = Cancel::default();
    {
        let mut active = state.editor.lock().unwrap();
        if active.is_some() {
            return Err("an editor command is already running".into());
        }
        *active = Some(cancel.clone());
    }
    let sink = events(&app);
    let result = blocking(move || {
        let unsaved = match unsaved.as_str() {
            "save" => Unsaved::Save,
            "discard" => Unsaved::Discard,
            _ => Unsaved::Refuse,
        };
        let args = Settings::load().editor_args;
        let mut s = Session::open(&project, sink, cancel).map_err(text)?;
        let lock = s.store.command_lock().map_err(text)?;
        let _lock = lock.ok_or("another kismet command is running for this project")?;
        match action.as_str() {
            "launch" => s.launch(LAUNCH_TIMEOUT, &args).map(|_| ()),
            "quit" => s.quit(unsaved).map(|_| ()),
            "restart" => s.restart(unsaved, LAUNCH_TIMEOUT, &args).map(|_| ()),
            _ => return Err(format!("unknown action {action}")),
        }
        .map_err(text)
    })
    .await;
    state.editor.lock().unwrap().take();
    result
}

#[tauri::command]
fn start_run(app: AppHandle, state: State<App>, prompt: String, session: Option<String>, allow_restart: bool) -> Answer<()> {
    let project = attached()?;
    let settings = Settings::load();
    let key_env = provider(&settings.provider).and_then(|p| p["key_env"].as_str().map(String::from));
    let cancel = Cancel::default();
    {
        let mut active = state.run.lock().unwrap();
        if active.is_some() {
            return Err("a run is already active".into());
        }
        *active = Some(cancel.clone());
    }
    std::thread::spawn(move || {
        let request = Request { prompt, session, read_only: false, approve: Some(ask_user(&app, &project, allow_restart)), key_env, settings };
        let observer = app.clone();
        let result = run::run(&project, &request, &cancel, Arc::new(move |event| emit(&observer, event)));
        if let Ok(end) = &result {
            let _ = sessions::note_unsaved(&project, &end.session, end.unsaved.clone());
        }
        app.state::<App>().run.lock().unwrap().take();
        emit(&app, match result {
            Ok(end) => json!({ "event": "run_end", "session": end.session, "outcome": end.outcome, "error": end.error, "unsaved": end.unsaved }),
            Err(error) => json!({ "event": "run_end", "session": request.session, "outcome": "failed", "error": text(error) }),
        });
    });
    Ok(())
}

/// Asks in the window before a rebuild, once per run, unless the project is allowed for good.
/// `allowed`: the user has said yes already, by resuming after a no.
fn ask_user(app: &AppHandle, project: &Project, allowed: bool) -> Approve {
    let (app, path, allowed) = (app.clone(), project.uproject.clone(), AtomicBool::new(allowed));
    Arc::new(move |tool, cancel| {
        if allowed.load(Ordering::Relaxed) || Approvals::load().restart.contains(&path) {
            return true;
        }
        let (sender, answers) = channel();
        *app.state::<App>().approval.lock().unwrap() = Some(sender);
        emit(&app, json!({ "event": "approval", "tool": tool }));
        let answer = loop {
            match answers.recv_timeout(Duration::from_millis(50)) {
                Ok(answer) => break answer,
                Err(RecvTimeoutError::Timeout) if !cancel.is_set() => {}
                Err(_) => break false,
            }
        };
        app.state::<App>().approval.lock().unwrap().take();
        allowed.store(answer, Ordering::Relaxed);
        answer
    })
}

/// allow (this run), always (this project from now on) or deny.
#[tauri::command]
fn answer_approval(state: State<App>, answer: String) -> Answer<()> {
    let waiting = state.approval.lock().unwrap().take().ok_or("nothing waits for an answer")?;
    if answer == "always" {
        let mut approvals = Approvals::load();
        approvals.restart.push(attached()?.uproject);
        approvals.save().map_err(text)?;
    }
    waiting.send(answer != "deny").map_err(|_| "the run has ended".to_string())
}

#[tauri::command]
fn restart_allowed() -> bool {
    attached().is_ok_and(|p| Approvals::load().restart.contains(&p.uproject))
}

/// Takes "always allow" back for the attached project.
#[tauri::command]
fn ask_again() -> Answer<()> {
    let project = attached()?.uproject;
    let mut approvals = Approvals::load();
    approvals.restart.retain(|p| *p != project);
    approvals.save().map_err(text)
}

fn ready_editor(project: &Project) -> Answer<unreal::Lock> {
    let record = Store::new(project).and_then(|s| s.read()).map_err(text)?;
    let id = record.editor.ok_or("the editor is not running")?;
    unreal::require_lock(project, id.pid).map_err(text)
}

/// What is changed in the editor and not saved.
#[tauri::command]
async fn unsaved_assets() -> Answer<Vec<String>> {
    blocking(|| {
        let reply = ready_editor(&attached()?)?.health(Duration::from_secs(5)).map_err(text)?;
        Ok(reply.strings("dirty_packages"))
    })
    .await
}

#[tauri::command]
async fn save_asset(asset: String) -> Answer<()> {
    blocking(move || ready_editor(&attached()?)?.save_asset(&asset).map_err(text)).await
}

/// Why the editor crashed, from its log.
#[tauri::command]
async fn crash_text() -> Answer<String> {
    blocking(|| {
        let record = Store::new(&attached()?).and_then(|s| s.read()).map_err(text)?;
        let log = record.crash_log.ok_or("the editor left no crash log")?;
        let path = PathBuf::from(&log);
        Ok(format!("{}\n{}", unreal::log_end(&path).map_err(text)?, path.display()))
    })
    .await
}

#[tauri::command]
async fn rename_session(id: String, title: String) -> Answer<()> {
    blocking(move || sessions::rename(&attached()?, &id, &title).map_err(text)).await
}

#[tauri::command]
async fn delete_session(state: State<'_, App>, id: String) -> Answer<()> {
    state.no_run()?;
    blocking(move || sessions::delete(&attached()?, &id).map_err(text)).await
}

/// The text files that each run of a session changed, and whether they can go back.
#[tauri::command]
async fn undo_list(session: String) -> Answer<Vec<Value>> {
    blocking(move || undo::list(&attached()?, &session).map_err(text)).await
}

#[tauri::command]
async fn undo_set(state: State<'_, App>, session: String, turn: usize, paths: Vec<String>, revert: bool) -> Answer<()> {
    state.no_run()?;
    blocking(move || undo::set(&attached()?, &session, turn, &paths, revert).map_err(text)).await
}

/// How the agent names these files. Only files of the attached project: the agent can read nothing else.
#[tauri::command]
fn project_paths(paths: Vec<String>) -> Answer<Value> {
    let project = attached()?;
    let files = Files::new(project.dir()).map_err(text)?;
    let (mut inside, mut outside) = (Vec::new(), Vec::new());
    for path in &paths {
        let name = files.name(path);
        if Path::new(&name).is_absolute() || !project.dir().join(&name).is_file() {
            outside.push(Path::new(path).file_name().unwrap_or_default().to_string_lossy().into_owned());
            continue;
        }
        let asset = name.strip_prefix("Content/").and_then(|n| n.strip_suffix(".uasset").or(n.strip_suffix(".umap")));
        inside.push(asset.map(|a| format!("/Game/{a}")).unwrap_or(name));
    }
    Ok(json!({ "inside": inside, "outside": outside }))
}

#[tauri::command]
async fn browse_files(app: AppHandle) -> Answer<Vec<String>> {
    let project = attached()?;
    blocking(move || {
        let files = app.dialog().file().set_directory(project.dir()).blocking_pick_files();
        Ok(files.unwrap_or_default().iter().map(|f| f.to_string()).collect())
    })
    .await
}

/// The models of the servers on this computer. Null: the server is not running.
#[tauri::command]
async fn local_models() -> Answer<Value> {
    blocking(|| Ok(json!({ "ollama": local::models("ollama"), "lmstudio": local::models("lmstudio") }))).await
}

#[tauri::command]
fn stop_run(state: State<App>) {
    if let Some(cancel) = state.run.lock().unwrap().as_ref() {
        cancel.set();
    }
}

#[tauri::command]
async fn list_sessions() -> Answer<Value> {
    blocking(|| Ok(json!(sessions::list(&attached()?)))).await
}

#[tauri::command]
async fn read_session(id: String) -> Answer<Vec<Value>> {
    blocking(move || sessions::read(&attached()?, &id).map_err(text)).await
}

/// The settings, the choices for them, and for which providers a key is stored.
/// The key itself never goes to the window.
#[tauri::command]
fn get_settings() -> Answer<Value> {
    let (providers, models) = (parse(PROVIDERS)?, parse(MODELS)?);
    let providers: Vec<Value> = list(&providers["providers"])
        .map(|p| {
            let id = p["id"].as_str().unwrap_or_default();
            let from_env = p["key_env"].as_str().is_some_and(|name| std::env::var(name).is_ok_and(|key| !key.is_empty()));
            json!({
                "vendor": p["vendor"], "plan": p["plan"] == true, "notice": p["plan_notice"], "sign_in": !p["sign_in"].is_null(),
                "key_env": p["key_env"], "from_env": from_env, "key_page": p["key_url"].is_string(), "custom": id.starts_with("custom-"),
                "id": id, "name": p["display_name"], "option": p["option"], "base_url": p["base_url"],
                "local": p["local"] == true, "has_key": secrets::stored(id),
            })
        })
        .collect();
    let models: Vec<Value> = list(&models["models"])
        .filter(|m| m["picker"] == true)
        .map(|m| {
            let can = &m["capabilities"];
            // "Claude Opus 5.5", where the plugin's own list says "Opus 5.5".
            let name = if m["provider"] == "anthropic" && m["openrouter_name"].is_string() { &m["openrouter_name"] } else { &m["display_name"] };
            json!({
                "id": m["id"], "name": name, "provider": m["provider"], "context": m["context_window"],
                "efforts": can["effort"], "effort": m["recommended_effort"], "fast": can["fast_mode"].is_string(),
            })
        })
        .collect();
    Ok(json!({ "settings": Settings::load(), "providers": providers, "models": models, "key_store": secrets::STORE }))
}

fn parse(text: &str) -> Answer<Value> {
    serde_json::from_str(text).map_err(|e| e.to_string())
}

fn provider(id: &str) -> Option<Value> {
    let all = parse(PROVIDERS).ok()?;
    let found = list(&all["providers"]).find(|p| p["id"] == id).cloned();
    found
}

/// Stores a provider's key, or deletes it when it is empty. Changes nothing else.
#[tauri::command]
fn save_key(provider: String, key: String) -> Answer<()> {
    if self::provider(&provider).is_none() {
        return Err(format!("unknown provider {provider}"));
    }
    match key.trim() {
        "" => secrets::delete(&provider),
        key => secrets::save(&provider, key),
    }
    .map_err(text)
}

fn list(value: &Value) -> Box<dyn Iterator<Item = &Value> + '_> {
    match value {
        Value::Array(items) => Box::new(items.iter()),
        Value::Object(items) => Box::new(items.values()),
        _ => Box::new(std::iter::empty()),
    }
}

#[tauri::command]
fn save_settings(settings: Value) -> Answer<()> {
    let settings: Settings = serde_json::from_value(settings).map_err(|e| e.to_string())?;
    settings.save().map_err(text)
}

/// What the About page and a copied status say about this app.
#[tauri::command]
fn about() -> Value {
    let plugin = attached().ok().and_then(|project| {
        let engine = project.engine_dir().ok()?;
        project.plugin(&engine)
    });
    let system = if cfg!(target_os = "macos") {
        let asked = std::process::Command::new("/usr/bin/sw_vers").arg("-productVersion").output();
        asked.ok().and_then(|out| String::from_utf8(out.stdout).ok()).map(|v| v.trim().to_string())
    } else {
        None
    };
    json!({
        "version": env!("CARGO_PKG_VERSION"), "os": std::env::consts::OS, "os_version": system, "arch": std::env::consts::ARCH,
        "key_store": secrets::STORE, "plugin": plugin.map(|p| p.version),
    })
}

/// Opens one of a fixed set of places in the system's own program. The window names the place, never an address.
#[tauri::command]
fn open_place(place: String) -> Answer<()> {
    let target = match place.as_str() {
        "docs" => REPOSITORY.to_string(),
        "issue" => format!("{REPOSITORY}/issues/new"),
        "news" => format!("{REPOSITORY}/releases"),
        // The provider's own page for keys, from the plugin's list.
        _ if place.starts_with("key:") => provider(&place[4..]).and_then(|p| p["key_url"].as_str().map(String::from)).ok_or("there is no page for keys")?,
        "logs" => Store::new(&attached()?).map_err(text)?.dir.display().to_string(),
        _ => return Err(format!("unknown place {place}")),
    };
    let program = if cfg!(windows) { "explorer" } else { "open" };
    let mut command = std::process::Command::new(program);
    platform::no_console(command.arg(target)).spawn().map(|_| ()).map_err(|e| e.to_string())
}

/// Tells the window when the editor's state changes, whoever changed it.
fn watch_editor(app: AppHandle) {
    let mut last = Value::Null;
    loop {
        let now = match attached().and_then(|p| editor_state(&p).map_err(text)) {
            Ok(state) => state,
            Err(error) => json!({ "event": "editor", "state": null, "error": error }),
        };
        if now != last {
            emit(&app, now.clone());
            last = now;
        }
        std::thread::sleep(Duration::from_millis(500));
    }
}

fn editor_state(project: &Project) -> anyhow::Result<Value> {
    let store = Store::new(project)?;
    monitor::reconcile(project, &store)?;
    // Moves Launching to Ready when the editor answers.
    Session::open(project, Sink::Events(Box::new(|_| ())), Cancel::default())?.try_ready()?;
    let record = store.read()?;
    Ok(json!({ "event": "editor", "state": record.state, "pid": record.editor.map(|e| e.pid), "port": unreal::read_lock(project).filter(|l| record.editor.is_some_and(|e| e.pid == l.pid)).map(|l| l.port), "crash_log": record.crash_log }))
}

/// The window missed what was sent before it listened.
#[tauri::command]
async fn editor_now() -> Answer<Value> {
    blocking(|| editor_state(&attached()?).map_err(text)).await
}

fn open_window(app: &tauri::App) -> tauri::Result<()> {
    let config = &app.config().app.windows[0];
    let mut window = WebviewWindowBuilder::from_config(app.handle(), config)?;
    // For test/window_test.mjs. WebView2 itself listens on 127.0.0.1 only. WKWebView
    // has no such port: on macOS the app serves the test itself, below.
    let port = std::env::var("KISMET_DESKTOP_DEBUG_PORT").ok().and_then(|p| p.parse::<u16>().ok());
    if let Some(port) = port {
        // This replaces Tauri's own arguments, so they are repeated.
        window = window.additional_browser_args(&format!(
            "--disable-features=msWebOOUI,msPdfOOUI,msSmartScreenProtection --autoplay-policy=no-user-gesture-required --remote-debugging-port={port}"
        ));
    }
    let window = window.build()?;
    #[cfg(target_os = "macos")]
    if let Some(port) = port {
        debug_macos::serve(window, port);
    }
    let _ = window;
    Ok(())
}

fn main() {
    #[cfg(target_os = "macos")]
    macos::keep_typed_text();
    tauri::Builder::default()
        .plugin(tauri_plugin_dialog::init())
        .manage(App::default())
        .setup(|app| {
            open_window(app)?;
            let handle = app.handle().clone();
            std::thread::spawn(move || watch_editor(handle));
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![
            browse, attach, attached_project, attached_engine, projects, add_projects, remove_project, browse_projects, find_projects, editor, editor_now, start_run, stop_run, list_sessions, read_session, get_settings,
            save_settings, save_key, about, open_place, answer_approval, restart_allowed, ask_again, unsaved_assets, save_asset, crash_text, rename_session,
            delete_session, undo_list, undo_set, project_paths, browse_files, local_models
        ])
        .run(tauri::generate_context!())
        .expect("the window could not open");
}
