//! What `attach` finds out about a project: engine, toolchain, plugin.

use crate::win::{registry_path, Hive};
use anyhow::{bail, Context, Result};
use serde_json::Value;
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

#[derive(Clone, Debug)]
pub struct Project {
    pub uproject: PathBuf,
    pub name: String,
    /// "5.8", a source-build GUID, or a path.
    pub engine_association: String,
}

impl Project {
    pub fn open(path: &Path) -> Result<Project> {
        let uproject = absolute(path)?;
        if !uproject.extension().is_some_and(|e| e.eq_ignore_ascii_case("uproject")) {
            bail!("{} is not a .uproject file", uproject.display());
        }
        let json = read_json(&uproject)?;
        Ok(Project {
            name: uproject.file_stem().unwrap_or_default().to_string_lossy().into_owned(),
            engine_association: json["EngineAssociation"].as_str().unwrap_or_default().to_string(),
            uproject,
        })
    }

    pub fn dir(&self) -> &Path {
        self.uproject.parent().expect("an absolute file path has a parent")
    }

    pub fn saved(&self) -> PathBuf {
        self.dir().join("Saved")
    }

    /// The Editor target: Source/<X>Editor.Target.cs.
    pub fn editor_target(&self) -> Option<String> {
        let mut targets: Vec<String> = fs::read_dir(self.dir().join("Source"))
            .ok()?
            .flatten()
            .filter_map(|e| e.file_name().to_str()?.strip_suffix(".Target.cs").map(String::from))
            .filter(|name| name.ends_with("Editor"))
            .collect();
        targets.sort();
        let usual = format!("{}Editor", self.name);
        targets.iter().find(|t| **t == usual).or(targets.first()).cloned()
    }

    pub fn plugin(&self, engine: &Path) -> Option<Plugin> {
        [self.dir().join("Plugins"), engine.join("Engine/Plugins/Marketplace"), engine.join("Engine/Plugins")]
            .iter()
            .find_map(|dir| {
                let descriptor = dir.join("KismetAI/KismetAI.uplugin");
                let json = read_json(&descriptor).ok()?;
                Some(Plugin { version: json["VersionName"].as_str().unwrap_or("?").to_string(), descriptor })
            })
    }

    pub fn engine_dir(&self) -> Result<PathBuf> {
        resolve_engine(&self.engine_association, self.dir())
    }
}

pub struct Plugin {
    pub version: String,
    pub descriptor: PathBuf,
}

/// Absolute, without the `\\?\` prefix that UBT and the editor reject.
pub fn absolute(path: &Path) -> Result<PathBuf> {
    let full = fs::canonicalize(path).with_context(|| format!("cannot open {}", path.display()))?;
    Ok(match full.to_string_lossy().strip_prefix(r"\\?\") {
        Some(plain) if !plain.starts_with("UNC") => PathBuf::from(plain),
        _ => full,
    })
}

pub fn read_json(path: &Path) -> Result<Value> {
    let text = fs::read_to_string(path).with_context(|| format!("cannot read {}", path.display()))?;
    serde_json::from_str(text.trim_start_matches('\u{feff}')).with_context(|| format!("{} is not valid JSON", path.display()))
}

/// Launcher engines register under HKLM per version, but not all of them do:
/// on some machines a version exists only under HKCU `Builds`, the list for
/// source builds. Both are checked.
fn resolve_engine(association: &str, project_dir: &Path) -> Result<PathBuf> {
    let is_engine = |dir: &PathBuf| dir.join("Engine/Build/BatchFiles/Build.bat").is_file();
    if association.is_empty() {
        // No association: the project sits inside the engine's own tree.
        return project_dir.ancestors().map(Path::to_path_buf).find(is_engine).context("the .uproject names no engine");
    }
    let candidates = [
        registry_path(Hive::LocalMachine, &format!(r"SOFTWARE\EpicGames\Unreal Engine\{association}"), "InstalledDirectory"),
        registry_path(Hive::CurrentUser, r"SOFTWARE\Epic Games\Unreal Engine\Builds", association),
        Some(project_dir.join(association)),
        std::env::var_os("ProgramFiles").map(|p| PathBuf::from(p).join(format!("Epic Games/UE_{association}"))),
    ];
    candidates
        .into_iter()
        .flatten()
        .find(is_engine)
        .with_context(|| format!("Unreal Engine {association} is not installed or not registered"))
}

// ── MSVC ────────────────────────────────────────────────────────────────────

pub struct Toolchain {
    pub msvc: Option<String>,
    pub minimum: Option<String>,
    pub windows_sdk: Option<String>,
}

impl Toolchain {
    pub fn msvc_is_usable(&self) -> bool {
        match (&self.msvc, &self.minimum) {
            (Some(found), Some(minimum)) => version(found) >= version(minimum),
            (found, _) => found.is_some(),
        }
    }
}

fn version(text: &str) -> Vec<u32> {
    text.split('.').map(|p| p.parse().unwrap_or(0)).collect()
}

fn newest(dir: &Path) -> Option<String> {
    let names = fs::read_dir(dir).ok()?.flatten().filter_map(|e| e.file_name().into_string().ok());
    names.filter(|n| n.starts_with(|c: char| c.is_ascii_digit())).max_by_key(|n| version(n))
}

pub fn find_toolchain(engine: &Path) -> Toolchain {
    let program_files = PathBuf::from(std::env::var_os("ProgramFiles(x86)").unwrap_or_default());
    let installations = Command::new(program_files.join("Microsoft Visual Studio/Installer/vswhere.exe"))
        .args(["-all", "-products", "*", "-property", "installationPath"])
        .output()
        .map(|o| String::from_utf8_lossy(&o.stdout).into_owned())
        .unwrap_or_default();
    let msvc = installations
        .lines()
        .map(|dir| Path::new(dir.trim()).join(r"VC\Tools\MSVC"))
        .filter_map(|dir| {
            let found = newest(&dir)?;
            // An uninstalled toolset can leave its folder behind.
            dir.join(&found).join(r"bin\Hostx64\x64\cl.exe").is_file().then_some(found)
        })
        .max_by_key(|v| version(v));
    // The engine says which compilers it accepts. The file has comments, so it
    // is searched, not parsed.
    let minimum = fs::read_to_string(engine.join("Engine/Config/Windows/Windows_SDK.json")).ok().and_then(|text| {
        let rest = text.split_once("\"MinimumVisualCppVersion\"")?.1;
        rest.split('"').nth(1).map(String::from)
    });
    Toolchain { msvc, minimum, windows_sdk: newest(&program_files.join(r"Windows Kits\10\Include")) }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn versions_compare_by_number() {
        assert!(version("14.44.35207") > version("14.38.33130"));
        assert!(version("14.9.1") < version("14.38.0"));
    }

    #[test]
    fn an_old_compiler_is_not_usable() {
        let with = |msvc: Option<&str>| Toolchain {
            msvc: msvc.map(String::from),
            minimum: Some("14.38.33130".into()),
            windows_sdk: None,
        };
        assert!(with(Some("14.44.35207")).msvc_is_usable());
        assert!(!with(Some("14.29.30133")).msvc_is_usable());
        assert!(!with(None).msvc_is_usable());
    }
}
