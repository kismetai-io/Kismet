//! The agent host: a child process that runs the plugin's agent loop. The protocol
//! is in docs/protocol.md.

use crate::home;
use crate::platform::{self, Job};
use anyhow::{bail, Context, Result};
use serde_json::Value;
use std::fs::File;
use std::io::{BufRead, BufReader, Write};
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::mpsc::Sender;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

pub const PROTOCOL: u64 = 1;

/// The way to send messages to the host, from any thread.
#[derive(Clone)]
pub struct HostInput(Arc<Mutex<Option<ChildStdin>>>);

impl HostInput {
    pub fn send(&self, message: &Value) -> Result<()> {
        let mut input = self.0.lock().unwrap();
        let input = input.as_mut().context("the agent host is closed")?;
        input.write_all(format!("{message}\n").as_bytes()).context("the agent host has ended")?;
        Ok(input.flush()?)
    }
}

pub struct Host {
    child: Child,
    pub input: HostInput,
    /// Ends the host, and curl below it, when this process dies.
    _job: Job,
}

/// KISMET_AGENT_HOST, or the exe beside this one, or the built one in a checkout.
pub fn find() -> Result<PathBuf> {
    if let Some(path) = std::env::var_os("KISMET_AGENT_HOST") {
        return Ok(path.into());
    }
    let here = std::env::current_exe()?;
    let exe = |name: &str| format!("{name}{}", std::env::consts::EXE_SUFFIX);
    let built = |dir: &Path| {
        let dir = dir.join("agent-host/Binaries").join(platform::BINARIES);
        [exe(&format!("KismetAgentHost-{}-Shipping", platform::BINARIES)), exe("KismetAgentHost")].map(|name| dir.join(name))
    };
    std::iter::once(here.with_file_name(exe("KismetAgentHost")))
        .chain(here.ancestors().skip(1).take(4).flat_map(built))
        .find(|path| path.is_file())
        .with_context(|| format!("{} is missing. Reinstall Kismet, or set KISMET_AGENT_HOST", exe("KismetAgentHost")))
}

impl Host {
    /// Starts the host. Its events go to `events`. None means that it has ended.
    pub fn start(events: Sender<Option<Value>>) -> Result<Host> {
        let exe = find()?;
        let home = home::dir()?;
        let config = home.join("host-config");
        std::fs::create_dir_all(&config)?;
        let job = Job::new(true)?;
        let mut child = job
            .spawn_child(
                platform::no_console(&mut Command::new(&exe))
            .current_dir(exe.parent().context("no host folder")?)
            // Its own folder: the plugin's holds tokens and keys of the editor.
            .env("KISMET_CONFIG_DIR", &config)
            .env("KISMET_TELEMETRY_DISABLE", "1")
            .env("KISMET_DIAGNOSTICS_DISABLE", "1")
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(File::create(home.join("host.log")).map_or(Stdio::null(), Stdio::from)),
            )
            .with_context(|| format!("cannot start {}", exe.display()))?;
        let input = HostInput(Arc::new(Mutex::new(child.stdin.take())));
        let output = child.stdout.take().context("no host output")?;
        std::thread::spawn(move || {
            for line in BufReader::new(output).split(b'\n').map_while(Result::ok) {
                if let Ok(event) = serde_json::from_slice(&line) {
                    if events.send(Some(event)).is_err() {
                        return;
                    }
                }
            }
            let _ = events.send(None);
        });
        Ok(Host { child, input, _job: job })
    }

    pub fn check_hello(hello: &Value) -> Result<()> {
        if hello["protocol"].as_u64() != Some(PROTOCOL) {
            bail!("the agent host speaks protocol {}, and this app needs {PROTOCOL}. Reinstall Kismet", hello["protocol"]);
        }
        if hello["config_ok"] != true {
            bail!("the agent host was built without its configuration files");
        }
        Ok(())
    }
}

impl Drop for Host {
    /// Closing its input lets the host end in order. After that it is ended.
    fn drop(&mut self) {
        self.input.0.lock().unwrap().take();
        let deadline = Instant::now() + Duration::from_millis(500);
        while matches!(self.child.try_wait(), Ok(None)) && Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(10));
        }
        let _ = self.child.kill();
        let _ = self.child.wait();
    }
}
