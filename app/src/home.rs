//! The app's own folder: which project is attached, and the settings. No secrets.

use crate::project::read_json;
use anyhow::{Context, Result};
use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

/// .kismet-app in the user's home folder, or KISMET_APP_HOME.
pub fn dir() -> Result<PathBuf> {
    Ok(match std::env::var_os("KISMET_APP_HOME") {
        Some(dir) => PathBuf::from(dir),
        None => crate::platform::home_dir()?.join(".kismet-app"),
    })
}

fn load<T: for<'a> Deserialize<'a>>(file: &str) -> Option<T> {
    serde_json::from_value(read_json(&dir().ok()?.join(file)).ok()?).ok()
}

fn save(file: &str, value: &impl Serialize) -> Result<()> {
    let dir = dir()?;
    std::fs::create_dir_all(&dir).with_context(|| format!("cannot create {}", dir.display()))?;
    std::fs::write(dir.join(file), serde_json::to_string_pretty(value)?)?;
    Ok(())
}

/// Deletes what the app keeps in its folder, and the folder when nothing else is in it.
pub fn forget() -> Result<()> {
    let dir = dir()?;
    for file in ["attached.json", "settings.json", "projects.json", "approvals.json", "host.log"] {
        let _ = std::fs::remove_file(dir.join(file));
    }
    let _ = std::fs::remove_dir_all(dir.join("host-config"));
    let _ = std::fs::remove_dir(&dir);
    for file in ["attached.json", "settings.json", "projects.json", "approvals.json"] {
        anyhow::ensure!(!dir.join(file).exists(), "{} could not be deleted", dir.join(file).display());
    }
    Ok(())
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct Attachment {
    pub project: PathBuf,
    /// KISMET_CONFIG_DIR for the editors launched for this project.
    pub config_dir: Option<PathBuf>,
}

impl Attachment {
    pub fn load() -> Option<Attachment> {
        load("attached.json")
    }
    pub fn save(&self) -> Result<()> {
        save("attached.json", self)
    }
}

/// The projects the user has added, the latest first. One of them at most is attached.
#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Projects {
    pub known: Vec<PathBuf>,
    /// What was seen when a project was opened or added, by its path. The list is then drawn
    /// without reading the project files, which could make macOS ask for permission.
    pub seen: BTreeMap<PathBuf, Seen>,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Seen {
    /// Seconds since 1970, or 0 when it was never opened here.
    pub opened: u64,
    /// The .uproject's EngineAssociation.
    pub engine: String,
}

impl Projects {
    pub fn load() -> Projects {
        load("projects.json").unwrap_or_default()
    }
    pub fn save(&self) -> Result<()> {
        save("projects.json", self)
    }
    /// Puts a project first, once.
    pub fn add(&mut self, project: PathBuf) {
        self.known.retain(|p| *p != project);
        self.known.insert(0, project);
    }
    pub fn remove(&mut self, project: &Path) {
        self.known.retain(|p| p != project);
        self.seen.remove(project);
    }
}

/// What the user allowed for good, by project.
#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
pub struct Approvals {
    /// The agent may rebuild and restart the editor without asking.
    pub restart: Vec<PathBuf>,
}

impl Approvals {
    pub fn load() -> Approvals {
        load("approvals.json").unwrap_or_default()
    }
    pub fn save(&self) -> Result<()> {
        save("approvals.json", self)
    }
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(default)]
pub struct Settings {
    /// A profile id of the plugin's providers.json.
    pub provider: String,
    pub model: String,
    /// Empty: the provider's own address.
    pub base_url: String,
    /// "low" to "max". Empty: what the model has by default.
    pub effort: String,
    pub editor_args: Vec<String>,
}

impl Default for Settings {
    fn default() -> Self {
        Settings { provider: "anthropic".into(), model: "claude-opus-5-5".into(), base_url: String::new(), effort: String::new(), editor_args: Vec::new() }
    }
}

impl Settings {
    pub fn load() -> Settings {
        load("settings.json").unwrap_or_default()
    }
    pub fn save(&self) -> Result<()> {
        save("settings.json", self)
    }
}
