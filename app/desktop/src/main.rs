//! The Kismet desktop app: a window over the same core as the command line.

// No console window in a release build.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use kismet_core::cancel::Cancel;
use kismet_core::commands::{Session, Unsaved};
use kismet_core::home::{Attachment, Settings};
use kismet_core::output::Sink;
use kismet_core::project::{absolute, Project};
use kismet_core::run::{self, Request};
use kismet_core::store::Store;
use kismet_core::{monitor, secrets, sessions};
use serde_json::{json, Value};
use std::ffi::OsString;
use std::path::PathBuf;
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
const LAUNCH_TIMEOUT: Duration = Duration::from_secs(1800);

#[derive(Default)]
struct App {
    /// Set while an agent run is active.
    run: Mutex<Option<Cancel>>,
    /// Set while launch, quit or restart is active.
    editor: Mutex<Option<Cancel>>,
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
    if state.run.lock().unwrap().is_some() {
        return Err("stop the run first".into());
    }
    blocking(move || {
        let path = absolute(&PathBuf::from(path.trim().trim_matches('"'))).map_err(text)?;
        let project = Project::open(&path).map_err(text)?;
        Session::open(&project, events(&app), Cancel::default()).and_then(|mut s| s.attach()).map_err(text)?;
        // A project attached with its own plugin settings folder keeps it.
        let config_dir = Attachment::load().filter(|a| a.project == project.uproject).and_then(|a| a.config_dir);
        Attachment { project: project.uproject.clone(), config_dir }.save().map_err(text)
    })
    .await
}

#[tauri::command]
fn attached_project() -> Option<String> {
    Attachment::load().map(|a| a.project.display().to_string())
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
fn start_run(app: AppHandle, state: State<App>, prompt: String, session: Option<String>) -> Answer<()> {
    let project = attached()?;
    let cancel = Cancel::default();
    {
        let mut active = state.run.lock().unwrap();
        if active.is_some() {
            return Err("a run is already active".into());
        }
        *active = Some(cancel.clone());
    }
    std::thread::spawn(move || {
        let request = Request { prompt, session, read_only: false, settings: Settings::load() };
        let observer = app.clone();
        let result = run::run(&project, &request, &cancel, Arc::new(move |event| emit(&observer, event)));
        app.state::<App>().run.lock().unwrap().take();
        emit(&app, match result {
            Ok(end) => json!({ "event": "run_end", "session": end.session, "outcome": end.outcome, "error": end.error, "unsaved": end.unsaved }),
            Err(error) => json!({ "event": "run_end", "session": request.session, "outcome": "failed", "error": text(error) }),
        });
    });
    Ok(())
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
    let parse = |text: &str| serde_json::from_str::<Value>(text).map_err(|e| e.to_string());
    let (providers, models) = (parse(PROVIDERS)?, parse(MODELS)?);
    let providers: Vec<Value> = list(&providers["providers"])
        .filter(|p| p["sign_in"].is_null())
        .map(|p| {
            let id = p["id"].as_str().unwrap_or_default();
            json!({
                "id": id, "name": p["display_name"], "option": p["option"], "base_url": p["base_url"],
                "local": p["local"] == true, "has_key": secrets::stored(id),
            })
        })
        .collect();
    let models: Vec<Value> = list(&models["models"])
        .filter(|m| m["picker"] == true)
        .map(|m| json!({ "id": m["id"], "name": m["display_name"], "provider": m["provider"] }))
        .collect();
    Ok(json!({ "settings": Settings::load(), "providers": providers, "models": models, "key_store": secrets::STORE }))
}

fn list(value: &Value) -> Box<dyn Iterator<Item = &Value> + '_> {
    match value {
        Value::Array(items) => Box::new(items.iter()),
        Value::Object(items) => Box::new(items.values()),
        _ => Box::new(std::iter::empty()),
    }
}

/// `key`: none keeps the stored one, an empty one deletes it.
#[tauri::command]
fn save_settings(settings: Value, key: Option<String>) -> Answer<()> {
    let settings: Settings = serde_json::from_value(settings).map_err(|e| e.to_string())?;
    settings.save().map_err(text)?;
    match key.as_deref().map(str::trim) {
        None => Ok(()),
        Some("") => secrets::delete(&settings.provider).map_err(text),
        Some(key) => secrets::save(&settings.provider, key).map_err(text),
    }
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
    Ok(json!({ "event": "editor", "state": record.state, "pid": record.editor.map(|e| e.pid), "crash_log": record.crash_log }))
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
            browse, attach, attached_project, editor, editor_now, start_run, stop_run, list_sessions, read_session, get_settings,
            save_settings
        ])
        .run(tauri::generate_context!())
        .expect("the window could not open");
}
