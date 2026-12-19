//! kismet: runs an Unreal Editor from outside it.

mod commands;
mod diagnostics;
mod editor;
mod machine;
mod monitor;
mod output;
mod project;
mod store;
mod win;

use anyhow::{bail, Context, Result};
use clap::{Args, Parser, Subcommand};
use commands::{round, Session, Unsaved};
use output::Output;
use project::{absolute, read_json, Project};
use serde_json::json;
use std::path::PathBuf;
use std::process::ExitCode;
use std::time::Duration;
use store::Store;

#[derive(Parser)]
#[command(name = "kismet", version, about = "Builds, starts, patches and stops an Unreal Editor from outside it")]
struct Cli {
    /// Print one JSON object per line
    #[arg(long, global = true)]
    json: bool,
    /// Use this project instead of the attached one
    #[arg(long, global = true, value_name = "UPROJECT")]
    project: Option<PathBuf>,
    #[command(subcommand)]
    command: Cmd,
}

#[derive(Args)]
struct LaunchOptions {
    /// Seconds to wait for the editor to become ready
    #[arg(long, default_value_t = 600)]
    timeout: u64,
    /// More editor arguments, after --
    #[arg(last = true)]
    editor_args: Vec<String>,
}

#[derive(Args)]
struct UnsavedOptions {
    /// Save unsaved assets first
    #[arg(long, conflicts_with = "discard")]
    save: bool,
    /// Lose unsaved changes
    #[arg(long)]
    discard: bool,
}

impl UnsavedOptions {
    fn policy(&self) -> Unsaved {
        match (self.save, self.discard) {
            (true, _) => Unsaved::Save,
            (_, true) => Unsaved::Discard,
            _ => Unsaved::Refuse,
        }
    }
}

#[derive(Subcommand)]
enum Cmd {
    /// Choose a project, check its engine, toolchain and plugin, adopt a running editor
    Attach {
        uproject: PathBuf,
        /// KISMET_CONFIG_DIR for the editors launched for this project
        #[arg(long)]
        config_dir: Option<PathBuf>,
    },
    /// State, editor pid, plugin version and port
    Status {
        /// Keep printing transitions until interrupted
        #[arg(long)]
        watch: bool,
    },
    /// Full UBT build. Needs the editor closed
    Build,
    /// Start the editor and wait until it is ready
    Launch(LaunchOptions),
    /// Quit the editor and wait until its process is gone
    Quit(UnsavedOptions),
    /// Quit, build and launch
    Restart {
        #[command(flatten)]
        unsaved: UnsavedOptions,
        #[command(flatten)]
        launch: LaunchOptions,
    },
    /// Compile changed C++ into the running editor with Live Coding
    Patch,
    /// Run automation tests in a separate headless editor
    Test {
        #[arg(default_value = "KismetAI")]
        filter: String,
    },
    #[command(hide = true)]
    Monitor {
        #[arg(long)]
        adopt: Option<u32>,
        #[arg(last = true)]
        editor_args: Vec<String>,
    },
}

fn attachment_path() -> Result<PathBuf> {
    let home = match std::env::var_os("KISMET_APP_HOME") {
        Some(dir) => PathBuf::from(dir),
        None => PathBuf::from(std::env::var_os("USERPROFILE").context("USERPROFILE is not set")?).join(".kismet-app"),
    };
    Ok(home.join("attached.json"))
}

fn run(cli: Cli) -> Result<()> {
    let saved = attachment_path()?;
    let (uproject, config_dir) = match &cli.command {
        Cmd::Attach { uproject, config_dir } => {
            if let Some(dir) = config_dir {
                std::fs::create_dir_all(dir)?;
            }
            (uproject.clone(), config_dir.as_deref().map(absolute).transpose()?)
        }
        _ => {
            let json = read_json(&saved).ok();
            let text = |field: &str| json.as_ref().and_then(|j| j[field].as_str()).map(PathBuf::from);
            let project = cli.project.clone().or(text("project")).context("no project. Run kismet attach <uproject>")?;
            (project, text("config_dir"))
        }
    };
    if let Some(dir) = &config_dir {
        // The monitor and the editor inherit it. Set before any thread starts.
        std::env::set_var("KISMET_CONFIG_DIR", dir);
    }
    let project = Project::open(&uproject)?;
    let store = Store::new(&project)?;

    if let Cmd::Monitor { adopt, editor_args } = &cli.command {
        return monitor::run(&project, &store, *adopt, editor_args);
    }
    if let Cmd::Attach { .. } = &cli.command {
        std::fs::create_dir_all(saved.parent().context("no home folder")?)?;
        std::fs::write(&saved, json!({ "project": project.uproject, "config_dir": config_dir }).to_string())?;
    }

    // Status only looks. Everything else may change the editor, one at a time.
    let _lock = match &cli.command {
        Cmd::Status { .. } => None,
        _ => match store.command_lock()? {
            Some(lock) => Some(lock),
            None => bail!("another kismet command is running for this project"),
        },
    };
    let mut s = Session { out: Output::new(cli.json, &store), project, store };
    let result = monitor::reconcile(&s.project, &s.store).and_then(|_| dispatch(&mut s, &cli.command));
    // Also after a failure: what happened up to it is part of the answer.
    s.out.transitions();
    result
}

fn dispatch(s: &mut Session, command: &Cmd) -> Result<()> {
    let seconds = |t: f64| json!({ "seconds": round(t) });
    match command {
        Cmd::Attach { .. } => s.attach()?,
        Cmd::Status { watch } => s.status(*watch)?,
        Cmd::Build => {
            let t = s.build()?;
            s.out.result("build", &format!("built in {t:.1} s"), seconds(t));
        }
        Cmd::Launch(o) => {
            let t = s.launch(Duration::from_secs(o.timeout), &o.editor_args)?;
            s.out.result("launch", "", seconds(t));
        }
        Cmd::Quit(o) => {
            let t = s.quit(o.policy())?;
            s.out.result("quit", &format!("quit in {t:.1} s"), seconds(t));
        }
        Cmd::Restart { unsaved, launch } => {
            let times = s.restart(unsaved.policy(), Duration::from_secs(launch.timeout), &launch.editor_args)?;
            let text = format!(
                "restarted in {} s (quit {}, build {}, launch {})",
                times["total_seconds"], times["quit_seconds"], times["build_seconds"], times["launch_seconds"]
            );
            s.out.result("restart", &text, times);
        }
        Cmd::Patch => {
            let (result, t) = s.patch()?;
            let mut fields = seconds(t);
            fields["result"] = result.clone().into();
            s.out.result("patch", &format!("{} in {t:.1} s", result.replace('_', " ")), fields);
        }
        Cmd::Test { filter } => s.test(filter)?,
        Cmd::Monitor { .. } => unreachable!("handled before the session starts"),
    }
    Ok(())
}

fn main() -> ExitCode {
    let cli = Cli::parse();
    let json = cli.json;
    match run(cli) {
        Ok(()) => ExitCode::SUCCESS,
        Err(error) => {
            if json {
                println!("{}", json!({ "event": "result", "ok": false, "error": format!("{error:#}") }));
            } else {
                eprintln!("error: {error:#}");
            }
            ExitCode::FAILURE
        }
    }
}
