//! kismet: runs an Unreal Editor from outside it.

use anyhow::{bail, Context, Result};
use clap::{Args, Parser, Subcommand};
use kismet_core::cancel::Cancel;
use kismet_core::commands::{round, Session, Unsaved};
use kismet_core::home::{Attachment, Settings};
use kismet_core::output::{Output, Sink};
use kismet_core::project::{absolute, Project};
use kismet_core::store::Store;
use kismet_core::tools::Observer;
use kismet_core::{home, monitor, platform, run as agent, secrets};
use serde_json::{json, Value};
use std::io::Write;
use std::path::PathBuf;
use std::process::ExitCode;
use std::sync::Arc;
use std::time::Duration;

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

#[derive(Args)]
struct RunOptions {
    /// What to do. With --resume it may be left out
    #[arg(required_unless_present = "resume")]
    prompt: Option<String>,
    /// Continue the latest run, or the session with this id
    #[arg(long, num_args = 0..=1, require_equals = true, default_missing_value = "last", value_name = "SESSION")]
    resume: Option<String>,
    /// Look and propose, change nothing
    #[arg(long)]
    read_only: bool,
    /// Provider id, such as anthropic. The key comes from KISMET_API_KEY or Windows Credential Manager
    #[arg(long)]
    provider: Option<String>,
    #[arg(long)]
    model: Option<String>,
    /// Address of a compatible server
    #[arg(long)]
    base_url: Option<String>,
    /// Arguments for the editors the agent starts, after --
    #[arg(last = true)]
    editor_args: Vec<String>,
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
    /// Run the AI agent on this project, with the editor open or closed
    Run(RunOptions),
    /// Delete the app's settings and the provider keys it stored. Projects and their sessions stay
    Forget,
    #[command(hide = true)]
    Monitor {
        #[arg(long)]
        adopt: Option<u32>,
        #[arg(last = true)]
        editor_args: Vec<String>,
    },
}

fn run(cli: Cli) -> Result<()> {
    if let Cmd::Forget = &cli.command {
        let keys = secrets::delete_all()?;
        home::forget()?;
        println!("{}", if cli.json { json!({ "event": "result", "command": "forget", "ok": true, "keys": keys }).to_string() }
            else { format!("deleted the settings and {keys} stored key(s)") });
        return Ok(());
    }
    let (uproject, config_dir) = match &cli.command {
        Cmd::Attach { uproject, config_dir } => {
            if let Some(dir) = config_dir {
                std::fs::create_dir_all(dir)?;
            }
            (uproject.clone(), config_dir.as_deref().map(absolute).transpose()?)
        }
        _ => {
            let saved = Attachment::load();
            let attached = saved.as_ref().map(|a| a.project.clone());
            let project = cli.project.clone().or(attached).context("no project. Run kismet attach <uproject>")?;
            (project, saved.and_then(|a| a.config_dir))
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
        Attachment { project: project.uproject.clone(), config_dir }.save()?;
    }
    // Its tools take the command lock one at a time, so a person can still quit
    // or restart the editor during a run.
    if let Cmd::Run(options) = &cli.command {
        return run_agent(&project, &store, options, cli.json);
    }

    // Status only looks. Everything else may change the editor, one at a time.
    let _lock = match &cli.command {
        Cmd::Status { .. } => None,
        _ => match store.command_lock()? {
            Some(lock) => Some(lock),
            None => bail!("another kismet command is running for this project"),
        },
    };
    let sink = if cli.json { Sink::Json } else { Sink::Text };
    let mut s = Session { out: Output::new(sink, &store), project, store, cancel: Cancel::default() };
    let result = monitor::reconcile(&s.project, &s.store).and_then(|_| dispatch(&mut s, &cli.command));
    // Also after a failure: what happened up to it is part of the answer.
    s.out.transitions();
    result
}

fn run_agent(project: &Project, store: &Store, options: &RunOptions, json: bool) -> Result<()> {
    let session = match options.resume.as_deref() {
        Some("last") => Some(agent::last_session(store).context("there is no earlier run to resume")?),
        other => other.map(String::from),
    };
    let mut settings = Settings::load();
    for (given, setting) in [
        (&options.provider, &mut settings.provider),
        (&options.model, &mut settings.model),
        (&options.base_url, &mut settings.base_url),
    ] {
        if let Some(value) = given {
            *setting = value.clone();
        }
    }
    if !options.editor_args.is_empty() {
        settings.editor_args = options.editor_args.clone();
    }
    let prompt = options.prompt.clone().unwrap_or("Continue where you stopped.".into());
    let request = agent::Request { prompt, session, read_only: options.read_only, approve: None, key_env: None, settings };
    let cancel = Cancel::default();
    platform::on_console_stop(&cancel);
    let observe: Observer = if json { Arc::new(|event| println!("{event}")) } else { Arc::new(|event| print_event(&event)) };
    let end = agent::run(project, &request, &cancel, observe)?;
    let ok = end.outcome == "completed";
    if json {
        let line = json!({
            "event": "result", "command": "run", "ok": ok, "session": end.session,
            "outcome": end.outcome, "text": end.text, "error": end.error, "unsaved": end.unsaved,
        });
        println!("{line}");
    } else {
        println!("\n{} (session {})", end.outcome, end.session);
        if let Some(error) = &end.error {
            eprintln!("error: {error}");
        }
        if !end.unsaved.is_empty() {
            println!("changed and not saved: {}", end.unsaved.join(", "));
        }
    }
    if !ok {
        std::process::exit(1);
    }
    Ok(())
}

/// A run as a person reads it.
fn print_event(event: &Value) {
    let text = |value: &Value| value.as_str().unwrap_or_default().to_string();
    match (event["event"].as_str().unwrap_or_default(), event["type"].as_str().unwrap_or_default()) {
        ("agent", "text_delta") => print!("{}", text(&event["data"]["text"])),
        ("agent", "attempt_end") => match event["data"]["status"].as_str() {
            Some("completed") => println!(),
            Some("aborted") => println!("\n[stopped]"),
            _ => println!("\n[this answer broke off and does not count: {}]", text(&event["data"]["message"])),
        },
        ("tool_call", _) => {
            let arguments: String = event["arguments"].to_string().chars().take(160).collect();
            println!("> {} {arguments}", text(&event["name"]));
        }
        ("diagnostic", _) => println!(
            "    {}({}): {} {}: {}",
            text(&event["file"]), event["line"], text(&event["severity"]), text(&event["code"]), text(&event["message"])
        ),
        ("transition", _) => println!("    editor {} -> {}  ({})", text(&event["from"]), text(&event["to"]), text(&event["reason"])),
        ("note" | "progress", _) => println!("    {}", text(&event["message"])),
        _ => {}
    }
    let _ = std::io::stdout().flush();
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
        Cmd::Run(_) | Cmd::Forget | Cmd::Monitor { .. } => unreachable!("handled before the session starts"),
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
