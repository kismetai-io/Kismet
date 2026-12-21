//! macOS: processes, process groups and locks through libc, and where the engine
//! keeps its programs on a Mac.
//!
//! Ported from the Windows module and checked by its unit tests on a macOS
//! runner. Not tried yet with an editor, the engine or the Keychain: see the
//! macOS section of docs/STATUS.md.

pub mod secrets;

use crate::cancel::Cancel;
use anyhow::{anyhow, bail, Result};
use std::fs::{File, OpenOptions};
use std::io::{Error, ErrorKind};
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{Mutex, OnceLock};
use std::time::{Duration, Instant};

const POLL: Duration = Duration::from_millis(20);

// ── processes ───────────────────────────────────────────────────────────────

/// A pid together with its start time in microseconds. macOS reuses pids, so a
/// pid read from a file proves nothing alone.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct ProcessId {
    pub pid: u32,
    pub created: u64,
}

pub struct Process {
    pub id: ProcessId,
    /// A child of this process: its exit status can be collected, and must be,
    /// or it stays a zombie that still looks alive.
    child: bool,
    status: Mutex<Option<i32>>,
}

/// pbi_status of a process that has exited and was not reaped yet.
const SZOMB: u32 = 5;

fn bsd_info(pid: u32) -> Option<libc::proc_bsdinfo> {
    let mut info: libc::proc_bsdinfo = unsafe { std::mem::zeroed() };
    let size = size_of::<libc::proc_bsdinfo>() as i32;
    let read = unsafe { libc::proc_pidinfo(pid as i32, libc::PROC_PIDTBSDINFO, 0, (&raw mut info).cast(), size) };
    (read == size).then_some(info)
}

fn started(info: &libc::proc_bsdinfo) -> u64 {
    info.pbi_start_tvsec * 1_000_000 + info.pbi_start_tvusec
}

impl Process {
    /// A running process. None when it is gone or not visible to this user.
    pub fn open(pid: u32) -> Option<Process> {
        let info = bsd_info(pid).filter(|i| i.pbi_status != SZOMB)?;
        let child = info.pbi_ppid == std::process::id();
        Some(Process { id: ProcessId { pid, created: started(&info) }, child, status: Mutex::new(None) })
    }

    /// The same process instance `id` names, if it still runs.
    pub fn reopen(id: ProcessId) -> Option<Process> {
        Process::open(id.pid).filter(|p| p.id == id)
    }

    fn from_child(child: &Child) -> Process {
        let pid = child.id();
        let created = bsd_info(pid).map_or(0, |i| started(&i));
        Process { id: ProcessId { pid, created }, child: true, status: Mutex::new(None) }
    }

    pub fn is_running(&self) -> bool {
        if self.child {
            let mut status = self.status.lock().unwrap();
            if status.is_some() {
                return false;
            }
            let mut raw = 0;
            match unsafe { libc::waitpid(self.id.pid as i32, &mut raw, libc::WNOHANG) } {
                0 => return true,
                pid if pid == self.id.pid as i32 => {
                    *status = Some(raw);
                    return false;
                }
                // Collected elsewhere: fall back to looking at the process.
                _ => {}
            }
        }
        bsd_info(self.id.pid).is_some_and(|i| started(&i) == self.id.created && i.pbi_status != SZOMB)
    }

    /// True when the process exited within the timeout.
    pub fn wait(&self, timeout: Option<Duration>) -> bool {
        let deadline = timeout.map(|t| Instant::now() + t);
        loop {
            if !self.is_running() {
                return true;
            }
            if deadline.is_some_and(|d| Instant::now() >= d) {
                return false;
            }
            std::thread::sleep(POLL);
        }
    }

    /// The exit code, or 128 + the signal that ended it. 0 for a process that is
    /// not a child of this one: macOS gives its status only to the parent, and 0
    /// leaves the verdict to the lockfile the plugin leaves behind.
    pub fn exit_code(&self) -> u32 {
        match *self.status.lock().unwrap() {
            Some(raw) if libc::WIFEXITED(raw) => libc::WEXITSTATUS(raw) as u32,
            Some(raw) if libc::WIFSIGNALED(raw) => 128 + libc::WTERMSIG(raw) as u32,
            _ => 0,
        }
    }

    /// The arguments, quoted where they hold a space, as one line.
    pub fn command_line(&self) -> Option<String> {
        let mut mib = [libc::CTL_KERN, libc::KERN_PROCARGS2, self.id.pid as i32];
        let mut buffer = vec![0u8; 256 * 1024];
        let mut size = buffer.len();
        let ok = unsafe {
            libc::sysctl(mib.as_mut_ptr(), 3, buffer.as_mut_ptr().cast(), &mut size, std::ptr::null_mut(), 0)
        };
        if ok != 0 || size < 4 {
            return None;
        }
        // argc, the executable path, padding zeros, then argc strings.
        let argc = i32::from_ne_bytes(buffer[..4].try_into().ok()?) as usize;
        let rest = &buffer[4..size];
        let path_end = rest.iter().position(|b| *b == 0)?;
        let args_start = path_end + rest[path_end..].iter().position(|b| *b != 0)?;
        let args: Vec<String> = rest[args_start..]
            .split(|b| *b == 0)
            .take(argc)
            .map(|a| {
                let a = String::from_utf8_lossy(a);
                if a.contains(' ') { format!("\"{a}\"") } else { a.into_owned() }
            })
            .collect();
        Some(args.join(" "))
    }
}

fn all_pids() -> Vec<u32> {
    let count = unsafe { libc::proc_listallpids(std::ptr::null_mut(), 0) };
    if count <= 0 {
        return Vec::new();
    }
    // Room for processes that start meanwhile.
    let mut pids = vec![0i32; count as usize + 64];
    let bytes = (pids.len() * size_of::<i32>()) as i32;
    let listed = unsafe { libc::proc_listallpids(pids.as_mut_ptr().cast(), bytes) };
    pids.truncate(listed.max(0) as usize);
    pids.into_iter().filter(|pid| *pid > 0).map(|pid| pid as u32).collect()
}

fn name(pid: u32) -> Option<String> {
    let mut buffer = [0u8; 256];
    let length = unsafe { libc::proc_name(pid as i32, buffer.as_mut_ptr().cast(), buffer.len() as u32) };
    (length > 0).then(|| String::from_utf8_lossy(&buffer[..length as usize]).into_owned())
}

/// (pid, name) of every process whose name starts with `prefix`.
pub fn processes_named(prefix: &str) -> Vec<(u32, String)> {
    let prefix = prefix.to_ascii_lowercase();
    all_pids()
        .into_iter()
        .filter_map(|pid| Some((pid, name(pid)?)))
        .filter(|(_, name)| name.to_ascii_lowercase().starts_with(&prefix))
        .collect()
}

/// Titles of a process's windows. Not built for macOS: reading other programs'
/// window titles needs the Screen Recording permission. Empty.
pub fn window_titles(_pid: u32) -> Vec<String> {
    Vec::new()
}

/// Message boxes a starting editor shows. Not built for macOS yet. Empty.
pub fn message_boxes(_pid: u32) -> Vec<String> {
    Vec::new()
}

/// Ends one process with SIGKILL. `exit_code` has no meaning here.
pub fn kill(pid: u32, _exit_code: u32) {
    unsafe { libc::kill(pid as i32, libc::SIGKILL) };
}

// ── starting processes ──────────────────────────────────────────────────────

/// Starts a process that outlives this one and its terminal: its own session,
/// no standard streams. A folder in use is no obstacle here, but `cwd` is kept
/// the same as on Windows.
pub fn spawn_detached(program: &Path, args: &[String], cwd: &Path) -> Result<Process> {
    let mut command = Command::new(program);
    command.args(args).current_dir(cwd).stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null());
    unsafe {
        command.pre_exec(|| if libc::setsid() < 0 { Err(Error::last_os_error()) } else { Ok(()) });
    }
    let child = command.spawn()?;
    Ok(Process::from_child(&child))
}

// ── jobs ────────────────────────────────────────────────────────────────────

/// A process group. The first process started in it leads it; the others join.
/// Unlike a Windows job, a process can leave its group (by starting a session of
/// its own), and nothing ends the group when this process is killed: only a
/// clean exit or drop of a `kill_on_close` job does.
pub struct Job {
    group: Mutex<Option<i32>>,
    kill_on_close: bool,
}

impl Job {
    /// `kill_on_close` ends every member when the job is dropped. That is right
    /// for a build and wrong for an editor, which may hold unsaved work.
    pub fn new(kill_on_close: bool) -> Result<Job> {
        Ok(Job { group: Mutex::new(None), kill_on_close })
    }

    fn join(&self, command: &mut Command) {
        let group = self.group.lock().unwrap().unwrap_or(0);
        unsafe {
            command.pre_exec(move || if libc::setpgid(0, group) < 0 { Err(Error::last_os_error()) } else { Ok(()) });
        }
    }

    fn started(&self, child: &Child) {
        self.group.lock().unwrap().get_or_insert(child.id() as i32);
    }

    /// Starts `command` in the group.
    pub fn spawn_child(&self, command: &mut Command) -> Result<Child> {
        self.join(command);
        let child = command.spawn()?;
        self.started(&child);
        Ok(child)
    }

    /// Starts a program in the group, with no standard streams.
    pub fn spawn(&self, program: &Path, args: &[String], cwd: &Path) -> Result<Process> {
        let mut command = Command::new(program);
        command.args(args).current_dir(cwd).stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null());
        let child = self.spawn_child(&mut command)?;
        Ok(Process::from_child(&child))
    }

    pub fn members(&self) -> Vec<u32> {
        let Some(group) = *self.group.lock().unwrap() else { return Vec::new() };
        all_pids()
            .into_iter()
            .filter(|pid| unsafe { libc::getpgid(*pid as i32) } == group)
            .filter(|pid| bsd_info(*pid).is_some_and(|i| i.pbi_status != SZOMB))
            .collect()
    }

    pub fn terminate(&self) {
        if let Some(group) = *self.group.lock().unwrap() {
            unsafe { libc::killpg(group, libc::SIGKILL) };
        }
    }
}

impl Drop for Job {
    fn drop(&mut self) {
        if self.kill_on_close {
            self.terminate();
        }
    }
}

// ── console ─────────────────────────────────────────────────────────────────

static STOP: OnceLock<Cancel> = OnceLock::new();

/// Ctrl+C (SIGINT) sets `cancel`. A second one ends this process.
pub fn on_console_stop(cancel: &Cancel) {
    extern "C" fn handle(_signal: libc::c_int) {
        // Only atomic operations: this runs inside a signal handler.
        if let Some(cancel) = STOP.get() {
            if cancel.is_set() {
                unsafe { libc::_exit(130) };
            }
            cancel.set();
        }
    }
    if STOP.set(cancel.clone()).is_ok() {
        unsafe { libc::signal(libc::SIGINT, handle as *const () as libc::sighandler_t) };
    }
}

// ── locks ───────────────────────────────────────────────────────────────────

pub struct NamedLock(#[allow(dead_code)] File);

/// A lock that was just released can still read as held for a moment: flock
/// belongs to the open file, and a child this process forked shares that open
/// file until its exec closes it. So "held" is believed only after this long.
const FORK_GRACE: Duration = Duration::from_millis(100);

/// Takes an exclusive flock. False when another holder kept it for `timeout`.
fn flock(file: &File, timeout: Duration) -> std::io::Result<bool> {
    let deadline = Instant::now() + timeout.max(FORK_GRACE);
    loop {
        match file.try_lock() {
            Ok(()) => return Ok(true),
            Err(std::fs::TryLockError::WouldBlock) if Instant::now() < deadline => std::thread::sleep(POLL),
            Err(std::fs::TryLockError::WouldBlock) => return Ok(false),
            Err(std::fs::TryLockError::Error(e)) => return Err(e),
        }
    }
}

/// A lock between processes of this user, held until the guard is dropped or
/// the holder dies: flock on a file in the temporary folder.
pub fn lock_named(name: &str, timeout: Duration) -> Result<Option<NamedLock>> {
    let path = std::env::temp_dir().join(format!("{name}.lock"));
    let file = OpenOptions::new().create(true).write(true).truncate(false).open(&path)?;
    match flock(&file, timeout) {
        Ok(taken) => Ok(taken.then_some(NamedLock(file))),
        Err(e) => bail!("cannot lock {}: {e}", path.display()),
    }
}

/// Opens a file and holds an exclusive lock on it until it is closed. The system
/// releases it when this process ends, however it ends.
pub fn open_exclusive(path: &Path) -> std::io::Result<File> {
    let file = OpenOptions::new().create(true).write(true).truncate(false).open(path)?;
    if flock(&file, Duration::ZERO)? {
        Ok(file)
    } else {
        Err(Error::from(ErrorKind::WouldBlock))
    }
}

/// The error `open_exclusive` gives when another holder has the file.
pub fn is_held(error: &std::io::Error) -> bool {
    error.kind() == ErrorKind::WouldBlock
}

pub fn no_console(command: &mut Command) -> &mut Command {
    command
}

/// $HOME.
pub fn home_dir() -> Result<PathBuf> {
    std::env::var_os("HOME").map(PathBuf::from).ok_or_else(|| anyhow!("HOME is not set"))
}

// ── the engine ──────────────────────────────────────────────────────────────

/// The engine's name for this platform, as in Binaries/Mac.
pub const BINARIES: &str = "Mac";

pub fn build_script(engine: &Path) -> PathBuf {
    engine.join("Engine/Build/BatchFiles/Mac/Build.sh")
}

/// UBT for `target` in Development. The caller adds the project and the rest.
pub fn build_command(engine: &Path, target: &str) -> Command {
    let mut command = Command::new(build_script(engine));
    command.args([target, BINARIES, "Development"]);
    command
}

pub fn editor_exe(engine: &Path) -> PathBuf {
    engine.join("Engine/Binaries/Mac/UnrealEditor.app/Contents/MacOS/UnrealEditor")
}

/// The editor for commandlets and tests. The engine's own automation tool uses
/// the same program as the editor on a Mac (AutomationUtils/CommandletUtils.cs).
pub fn editor_cmd_exe(engine: &Path) -> PathBuf {
    editor_exe(engine)
}

/// Where an engine for `association` may be. Only a path next to the project
/// for now: how the launcher and source builds record engines on a Mac is not
/// read yet.
pub fn engine_candidates(association: &str, project_dir: &Path) -> Vec<PathBuf> {
    vec![project_dir.join(association)]
}

/// There is no Live Coding on macOS.
pub fn live_coding_active(_engine: &Path) -> bool {
    false
}

/// What `attach` checks besides the engine. Xcode is not checked yet, so attach
/// reports it as missing rather than guess.
pub fn toolchain_checks(_engine: &Path) -> Vec<(&'static str, std::result::Result<String, String>)> {
    vec![("xcode", Err("a check for Xcode, which is not built for macOS yet".into()))]
}

#[cfg(test)]
pub fn link_dir(link: &Path, target: &Path) -> std::io::Result<()> {
    std::os::unix::fs::symlink(target, link)
}

#[cfg(test)]
pub fn remove_link_dir(link: &Path) -> std::io::Result<()> {
    std::fs::remove_file(link)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_process_identity_includes_its_start_time() {
        let me = Process::open(std::process::id()).unwrap();
        assert!(me.command_line().unwrap().contains("kismet"));
        assert!(Process::reopen(me.id).is_some());
        let reused = ProcessId { created: me.id.created + 1, ..me.id };
        assert!(Process::reopen(reused).is_none(), "a reused pid is another process");
        assert!(!processes_named(&name(me.id.pid).unwrap()).is_empty());
    }

    #[test]
    fn ending_a_job_ends_the_children_and_the_exit_is_observed() {
        let job = Job::new(false).unwrap();
        let args = ["-c", "sleep 60; true"].map(String::from);
        let process = job.spawn(Path::new("/bin/sh"), &args, &std::env::temp_dir()).unwrap();
        let deadline = Instant::now() + Duration::from_secs(10);
        while job.members().len() < 2 && Instant::now() < deadline {
            std::thread::sleep(POLL);
        }
        let members = job.members();
        assert!(members.len() >= 2, "sh and sleep are both in the job: {members:?}");
        let child = members.iter().find(|pid| **pid != process.id.pid).and_then(|pid| Process::open(*pid)).unwrap();
        assert!(process.is_running());
        job.terminate();
        assert!(process.wait(Some(Duration::from_secs(5))), "root ended");
        assert!(child.wait(Some(Duration::from_secs(5))), "child ended with it");
        assert_eq!(process.exit_code(), 128 + libc::SIGKILL as u32);
    }

    #[test]
    fn an_exit_code_is_observed() {
        let job = Job::new(true).unwrap();
        let args = ["-c", "exit 3"].map(String::from);
        let process = job.spawn(Path::new("/bin/sh"), &args, &std::env::temp_dir()).unwrap();
        assert!(process.wait(Some(Duration::from_secs(5))));
        assert_eq!(process.exit_code(), 3);
    }

    #[test]
    fn a_named_lock_is_held_until_dropped() {
        let name = format!("kismet-test-{}", std::process::id());
        let held = lock_named(&name, Duration::ZERO).unwrap().unwrap();
        assert!(lock_named(&name, Duration::from_millis(100)).unwrap().is_none());
        drop(held);
        assert!(lock_named(&name, Duration::ZERO).unwrap().is_some());
    }

    #[test]
    fn an_exclusive_file_is_held_against_a_second_open() {
        let path = std::env::temp_dir().join(format!("kismet-exclusive-{}", std::process::id()));
        let first = open_exclusive(&path).unwrap();
        assert!(is_held(&open_exclusive(&path).unwrap_err()));
        drop(first);
        drop(open_exclusive(&path).unwrap());
        let _ = std::fs::remove_file(path);
    }

    #[test]
    fn a_detached_process_runs_on_its_own() {
        let args = ["-c", "exit 0"].map(String::from);
        let process = spawn_detached(Path::new("/bin/sh"), &args, &std::env::temp_dir()).unwrap();
        assert!(process.wait(Some(Duration::from_secs(5))));
        assert_eq!(process.exit_code(), 0);
    }
}
