//! Finds Unreal projects on this computer, to offer them when no project is attached.
//!
//! Two sources. Unreal Editor's own list of recently opened projects costs one small file per
//! engine version and touches no project folder. A walk through the user's folders finds the
//! rest; on macOS it can make the system ask before Documents is read, so it runs only when asked.

use std::fs;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

/// Folders that hold no projects of the user's own: build output, engine installs with their
/// templates, and the folders macOS guards one by one.
const SKIP: &[&str] = &[
    "Library", "Applications", "AppData", "node_modules", "target", "Intermediate", "Saved", "Binaries", "DerivedDataCache",
    "Content", "Source", "Plugins", "Epic Games", "Engine", "Templates", "Desktop", "Downloads", "Pictures", "Music", "Movies",
    "Public",
];

fn is_uproject(path: &Path) -> bool {
    path.extension().is_some_and(|e| e.eq_ignore_ascii_case("uproject"))
}

/// Every EditorSettings.ini of every engine version: `<records>/<version>/Saved/Config/<X>Editor/`.
fn editor_settings(home: &Path) -> Vec<PathBuf> {
    let mut files = Vec::new();
    for records in [home.join("Library/Application Support/Epic/UnrealEngine"), home.join("AppData/Local/UnrealEngine")] {
        for version in fs::read_dir(&records).into_iter().flatten().flatten() {
            for config in fs::read_dir(version.path().join("Saved/Config")).into_iter().flatten().flatten() {
                let file = config.path().join("EditorSettings.ini");
                if file.is_file() {
                    files.push(file);
                }
            }
        }
    }
    files
}

/// A project in the editor's own list.
#[derive(Clone, Debug, PartialEq)]
pub struct Recent {
    pub path: PathBuf,
    /// UTC, such as "2026.05.10-09.34.21", or empty.
    pub opened: String,
    /// The version of the editor that remembers it, such as "5.8".
    pub engine: String,
}

/// `RecentlyOpenedProjectFiles=(ProjectName="<path>",LastOpenTime=<time>)`, or the bare path of
/// older engines. The time sorts as text.
fn recent_entry(value: &str) -> Option<(String, PathBuf)> {
    let (path, time) = match value.split_once("ProjectName=\"") {
        Some((_, rest)) => {
            let (path, rest) = rest.split_once('"')?;
            (path, rest.split_once("LastOpenTime=").map_or("", |(_, t)| t.trim_end_matches(')')))
        }
        None => (value.trim(), ""),
    };
    let path = native(path);
    (path.is_absolute() && is_uproject(&path)).then(|| (time.to_string(), path))
}

/// The editor writes `C:/Work/Game/Game.uproject` on Windows too. With the system's own separator
/// the path is the same text as one the app got elsewhere.
fn native(path: &str) -> PathBuf {
    PathBuf::from(path.replace('/', std::path::MAIN_SEPARATOR_STR))
}

/// What the editor remembers, newest first, and the folders it made projects in.
fn editor_records(home: &Path) -> (Vec<Recent>, Vec<PathBuf>) {
    let (mut recent, mut folders) = (Vec::new(), Vec::new());
    for file in editor_settings(home) {
        // <version>/Saved/Config/<X>Editor/EditorSettings.ini
        let engine = file.ancestors().nth(4).and_then(Path::file_name).map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        for line in fs::read_to_string(file).unwrap_or_default().lines() {
            if let Some(value) = line.strip_prefix("RecentlyOpenedProjectFiles=") {
                recent.extend(recent_entry(value).map(|(opened, path)| Recent { path, opened, engine: engine.clone() }));
            } else if let Some(value) = line.strip_prefix("CreatedProjectPaths=") {
                folders.push(native(value.trim()));
            }
        }
    }
    recent.sort_by(|a, b| b.opened.cmp(&a.opened));
    (recent, folders)
}

fn unique(paths: Vec<PathBuf>) -> Vec<PathBuf> {
    let mut seen = Vec::new();
    for path in paths {
        if !seen.contains(&path) {
            seen.push(path);
        }
    }
    seen
}

/// Projects that Unreal Editor remembers opening, newest first. One that is certainly gone is
/// left out; one that cannot be checked stays.
pub fn recent_in_unreal(home: &Path) -> Vec<Recent> {
    let mut seen: Vec<Recent> = Vec::new();
    for recent in editor_records(home).0 {
        if !seen.iter().any(|s| s.path == recent.path) && recent.path.try_exists().unwrap_or(true) {
            seen.push(recent);
        }
    }
    seen
}

/// Where a walk starts: the folders the editor made projects in, Unreal's usual one, the
/// home folder, and the folder macOS shares between users.
pub fn folders(home: &Path) -> Vec<(PathBuf, usize)> {
    let mut roots: Vec<(PathBuf, usize)> = editor_records(home).1.into_iter().map(|dir| (dir, 2)).collect();
    roots.push((home.join("Documents").join("Unreal Projects"), 2));
    roots.push((home.to_path_buf(), 5));
    roots.push((PathBuf::from("/Users/Shared"), 3));
    roots
}

fn walk(dir: &Path, depth: usize, deadline: Instant, found: &mut Vec<PathBuf>) {
    if Instant::now() > deadline {
        return;
    }
    let entries: Vec<_> = fs::read_dir(dir).into_iter().flatten().flatten().collect();
    let projects: Vec<PathBuf> = entries.iter().map(|e| e.path()).filter(|p| is_uproject(p) && p.is_file()).collect();
    if !projects.is_empty() {
        // A project's own folders hold no other project of the user's.
        found.extend(projects);
        return;
    }
    if depth == 0 {
        return;
    }
    for entry in entries {
        let name = entry.file_name();
        let name = name.to_string_lossy();
        // A link is not followed: it could lead anywhere, or back here.
        if entry.file_type().is_ok_and(|t| t.is_dir()) && !name.starts_with('.') && !SKIP.contains(&name.as_ref()) {
            walk(&entry.path(), depth - 1, deadline, found);
        }
    }
}

/// Every .uproject under the given folders, each to its own depth, for at most `limit`.
pub fn scan(roots: &[(PathBuf, usize)], limit: Duration) -> Vec<PathBuf> {
    let deadline = Instant::now() + limit;
    let mut found = Vec::new();
    for (root, depth) in roots {
        walk(root, *depth, deadline, &mut found);
    }
    found.sort();
    unique(found)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn temp(name: &str) -> PathBuf {
        let dir = std::env::temp_dir().join(format!("kismet-discover-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn project(dir: &Path, name: &str) -> PathBuf {
        fs::create_dir_all(dir).unwrap();
        let file = dir.join(format!("{name}.uproject"));
        fs::write(&file, "{}").unwrap();
        file
    }

    #[test]
    fn the_editors_recent_projects_come_newest_first_without_the_missing_ones() {
        let home = temp("records");
        let old = project(&home.join("Work/Old"), "Old");
        let new = project(&home.join("Work/New"), "New");
        let gone = home.join("Work/Gone/Gone.uproject");
        let config = home.join("Library/Application Support/Epic/UnrealEngine/5.8/Saved/Config/MacEditor");
        fs::create_dir_all(&config).unwrap();
        let line = |p: &Path, time: &str| format!("RecentlyOpenedProjectFiles=(ProjectName=\"{}\",LastOpenTime={time})\n", p.display());
        let text = format!(
            "[/Script/UnrealEd.EditorSettings]\n{}{}{}RecentlyOpenedProjectFiles={}\nCreatedProjectPaths={}\n",
            line(&old, "2025.01.02-03.04.05"),
            line(&gone, "2026.06.01-00.00.00"),
            line(&new, "2026.05.10-09.34.21"),
            old.display(),
            home.join("Made").display(),
        );
        fs::write(config.join("EditorSettings.ini"), text).unwrap();

        let recent = recent_in_unreal(&home);
        assert_eq!(recent.iter().map(|r| &r.path).collect::<Vec<_>>(), [&new, &old]);
        assert_eq!((recent[0].opened.as_str(), recent[0].engine.as_str()), ("2026.05.10-09.34.21", "5.8"));
        assert_eq!(folders(&home)[0], (home.join("Made"), 2));
        fs::remove_dir_all(&home).unwrap();
    }

    /// The line is what a 5.8 editor wrote on Windows: forward slashes after the drive.
    #[cfg(windows)]
    #[test]
    fn the_editors_list_on_windows_gives_paths_with_backslashes() {
        let home = temp("records-windows");
        let game = project(&home.join("Work").join("Game"), "Game");
        let config = home.join(r"AppData\Local\UnrealEngine\5.8\Saved\Config\WindowsEditor");
        fs::create_dir_all(&config).unwrap();
        let slashes = |p: &Path| p.display().to_string().replace('\\', "/");
        let text = format!(
            "[/Script/UnrealEd.EditorSettings]\nRecentlyOpenedProjectFiles=(ProjectName=\"{}\",LastOpenTime=2026.12.23-01.42.31)\nCreatedProjectPaths={}\n",
            slashes(&game),
            slashes(&home.join("Made")),
        );
        fs::write(config.join("EditorSettings.ini"), text).unwrap();

        let recent = recent_in_unreal(&home);
        assert_eq!(recent.len(), 1);
        assert_eq!(recent[0].path.to_string_lossy(), game.to_string_lossy());
        assert_eq!((recent[0].opened.as_str(), recent[0].engine.as_str()), ("2026.12.23-01.42.31", "5.8"));
        assert_eq!(folders(&home)[0].0.to_string_lossy(), home.join("Made").to_string_lossy());
        // A walk gives the same text for the same file, so the two sources can be told apart.
        let usual = project(&home.join("Documents").join("Unreal Projects").join("Usual"), "Usual");
        let walked = scan(&folders(&home), Duration::from_secs(5));
        assert!(walked.iter().any(|p| p.to_string_lossy() == usual.to_string_lossy()), "{walked:?}");
        assert!(walked.iter().any(|p| p.to_string_lossy() == game.to_string_lossy()), "{walked:?}");
        fs::remove_dir_all(&home).unwrap();
    }

    #[test]
    fn a_walk_finds_projects_and_leaves_build_output_and_deep_folders_alone() {
        let root = temp("walk");
        let a = project(&root.join("Games/A"), "A");
        let b = project(&root.join("B"), "B");
        project(&root.join("Games/A/Plugins/Inner"), "Inner");
        project(&root.join("Library/Hidden"), "Hidden");
        project(&root.join(".cache/Dot"), "Dot");
        project(&root.join("one/two/three/Deep"), "Deep");

        assert_eq!(scan(&[(root.clone(), 2)], Duration::from_secs(5)), vec![b, a]);
        assert!(scan(&[(root.clone(), 2)], Duration::ZERO).is_empty(), "no time, no walk");
        fs::remove_dir_all(&root).unwrap();
    }
}
