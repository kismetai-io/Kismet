//! macOS: processes, process groups and locks through libc, and where the engine
//! keeps its programs on a Mac.
//!
//! Ported from the Windows module and checked by its unit tests on a macOS
//! runner. Not tried yet with an editor, the engine or the Keychain: see the
//! macOS section of docs/STATUS.md.

pub mod secrets;

use crate::cancel::Cancel;
use anyhow::{Context, Result, anyhow, bail};
use std::fs::{File, OpenOptions};
use std::io::{Error, ErrorKind, Write};
use std::ffi::{CString, OsStr};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, ChildStdin, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering::SeqCst};
use std::sync::{Arc, Mutex, OnceLock};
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
    /// For a process that is not a child: a kqueue that reports its exit with
    /// its status. macOS gives the status to any process that may signal the
    /// other one, so an adopted editor's exit code is known too, as long as
    /// someone was watching when it ended.
    watch: Option<OwnedFd>,
    status: Mutex<Option<i32>>,
}

/// A kqueue that fires once when `pid` exits. None when it is already gone.
fn watch_exit(pid: u32) -> Option<OwnedFd> {
    unsafe {
        let queue = libc::kqueue();
        if queue < 0 {
            return None;
        }
        let queue = OwnedFd::from_raw_fd(queue);
        let mut change: libc::kevent = std::mem::zeroed();
        change.ident = pid as usize;
        change.filter = libc::EVFILT_PROC;
        change.flags = libc::EV_ADD | libc::EV_ONESHOT;
        change.fflags = libc::NOTE_EXIT | libc::NOTE_EXITSTATUS;
        let added = libc::kevent(queue.as_raw_fd(), &change, 1, std::ptr::null_mut(), 0, std::ptr::null());
        (added == 0).then_some(queue)
    }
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
        let id = ProcessId { pid, created: started(&info) };
        let watch = if child { None } else { watch_exit(pid) };
        // The pid can have gone to another process while the watch was set up.
        if watch.is_some() && bsd_info(pid).is_none_or(|i| started(&i) != id.created) {
            return None;
        }
        Some(Process { id, child, watch, status: Mutex::new(None) })
    }

    /// The same process instance `id` names, if it still runs.
    pub fn reopen(id: ProcessId) -> Option<Process> {
        Process::open(id.pid).filter(|p| p.id == id)
    }

    fn from_child(child: &Child) -> Process {
        Process::own_child(child.id())
    }

    /// A process that this one started, and so must collect.
    fn own_child(pid: u32) -> Process {
        let created = bsd_info(pid).map_or(0, |i| started(&i));
        Process { id: ProcessId { pid, created }, child: true, watch: None, status: Mutex::new(None) }
    }

    /// The status a watched process ended with, if its exit shows within `wait`.
    fn watched_exit(&self, wait: Duration) -> Option<i32> {
        let queue = self.watch.as_ref()?;
        let mut event: libc::kevent = unsafe { std::mem::zeroed() };
        let timeout = libc::timespec { tv_sec: wait.as_secs() as _, tv_nsec: wait.subsec_nanos() as _ };
        let fired = unsafe { libc::kevent(queue.as_raw_fd(), std::ptr::null(), 0, &mut event, 1, &timeout) };
        if fired != 1 || event.fflags & libc::NOTE_EXIT == 0 {
            return None;
        }
        // Without the status flag the system kept it back: unknown, read as 0.
        Some(if event.fflags & libc::NOTE_EXITSTATUS != 0 { event.data as i32 } else { 0 })
    }

    pub fn is_running(&self) -> bool {
        let mut status = self.status.lock().unwrap();
        if status.is_some() {
            return false;
        }
        if let Some(raw) = self.watched_exit(Duration::ZERO) {
            *status = Some(raw);
            return false;
        }
        if self.child {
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
        if bsd_info(self.id.pid).is_some_and(|i| started(&i) == self.id.created && i.pbi_status != SZOMB) {
            return true;
        }
        // A large process is a zombie for a while before its exit is announced.
        // The status is worth that wait: it tells a kill from a clean exit.
        *status = Some(self.watched_exit(Duration::from_secs(5)).unwrap_or(0));
        false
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

    /// The exit code, or 128 + the signal that ended it. 0 when the status is not
    /// known: the process is not a child and ended before this one watched it.
    /// 0 leaves the verdict to the lockfile the plugin leaves behind.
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

/// The file name of a process's program. Not proc_name, which cuts a name at
/// 16 characters: CrashReportClient has 17.
fn name(pid: u32) -> Option<String> {
    let mut buffer = [0u8; libc::PROC_PIDPATHINFO_MAXSIZE as usize];
    let length = unsafe { libc::proc_pidpath(pid as i32, buffer.as_mut_ptr().cast(), buffer.len() as u32) };
    let path = (length > 0).then(|| String::from_utf8_lossy(&buffer[..length as usize]).into_owned())?;
    Some(path.rsplit('/').next().unwrap_or(&path).to_string())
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

/// Titles of a process's windows. Always empty on macOS: reading other
/// programs' window titles needs the Screen Recording permission, which kismet
/// does not ask for. A dialog that stops the editor is therefore not named.
pub fn window_titles(_pid: u32) -> Vec<String> {
    Vec::new()
}

/// Message boxes a starting editor shows. Windows cannot be listed here without
/// the Screen Recording permission, so this knows one box only, the one that
/// stops a launch after a failed build: the engine writes the modules it misses
/// to its log and then waits in an alert ("Missing <Project> Modules"). The log
/// ends with those lines for as long as nobody answers.
pub fn message_boxes(pid: u32) -> Vec<String> {
    let line = Process::open(pid).and_then(|p| p.command_line()).unwrap_or_default();
    let project = line.split('"').flat_map(|part| part.split(' ')).chain(line.split('"')).find_map(|argument| {
        let file = Path::new(argument.trim());
        file.extension().is_some_and(|e| e == "uproject").then(|| file.file_stem().map(|s| s.to_string_lossy().into_owned()))?
    });
    let Some(project) = project else { return Vec::new() };
    let log = editor_log(Path::new(""), &project);
    let quiet = std::fs::metadata(&log).ok().and_then(|m| m.modified().ok()).and_then(|at| at.elapsed().ok());
    if quiet.is_none_or(|quiet| quiet < QUIET) {
        return Vec::new();
    }
    let text = read_tail(&log, 16 * 1024).unwrap_or_default();
    missing_modules_box(&text, &project).into_iter().collect()
}

/// A log that was written this recently belongs to an editor that is still working.
const QUIET: Duration = Duration::from_secs(5);

/// The title of the box the engine shows when the log ends with the modules it misses.
fn missing_modules_box(log: &str, project: &str) -> Option<String> {
    let missing = log.lines().rev().map(str::trim).filter(|line| !line.is_empty());
    let count = missing.take_while(|line| line.contains("Incompatible or missing module: ")).count();
    (count > 0).then(|| format!("Missing {project} Modules"))
}

fn read_tail(path: &Path, bytes: u64) -> Option<String> {
    use std::io::{Read, Seek, SeekFrom};
    let mut file = File::open(path).ok()?;
    let size = file.metadata().ok()?.len();
    file.seek(SeekFrom::Start(size.saturating_sub(bytes))).ok()?;
    let mut tail = Vec::new();
    file.read_to_end(&mut tail).ok()?;
    Some(String::from_utf8_lossy(&tail).into_owned())
}

/// Ends one process with SIGKILL. `exit_code` has no meaning here.
pub fn kill(pid: u32, _exit_code: u32) {
    unsafe { libc::kill(pid as i32, libc::SIGKILL) };
}

// ── starting processes ──────────────────────────────────────────────────────

/// Starts a process that outlives this one and its terminal: its own session,
/// no standard streams, and none of this process's open files. A folder in use
/// is no obstacle here, but `cwd` is kept the same as on Windows.
pub fn spawn_detached(program: &Path, args: &[String], cwd: &Path) -> Result<Process> {
    /// POSIX_SPAWN_SETSID, which the libc crate does not name for macOS.
    const SETSID: libc::c_int = 0x0400;
    let text = |part: &OsStr| CString::new(part.as_bytes()).context("a command line cannot hold a NUL");
    let (program, cwd) = (text(program.as_os_str())?, text(cwd.as_os_str())?);
    let mut words = vec![program.clone()];
    for arg in args {
        words.push(text(OsStr::new(arg))?);
    }
    let mut argv: Vec<*mut libc::c_char> = words.iter().map(|word| word.as_ptr().cast_mut()).collect();
    argv.push(std::ptr::null_mut());
    let mut pid = 0;
    let error = unsafe {
        let mut attributes: libc::posix_spawnattr_t = std::mem::zeroed();
        let mut files: libc::posix_spawn_file_actions_t = std::mem::zeroed();
        libc::posix_spawnattr_init(&mut attributes);
        libc::posix_spawn_file_actions_init(&mut files);
        libc::posix_spawnattr_setflags(&mut attributes, (SETSID | libc::POSIX_SPAWN_CLOEXEC_DEFAULT) as libc::c_short);
        for (fd, mode) in [(0, libc::O_RDONLY), (1, libc::O_WRONLY), (2, libc::O_WRONLY)] {
            libc::posix_spawn_file_actions_addopen(&mut files, fd, c"/dev/null".as_ptr(), mode, 0);
        }
        libc::posix_spawn_file_actions_addchdir_np(&mut files, cwd.as_ptr());
        let error = {
            let _one = one_at_a_time();
            libc::posix_spawn(&mut pid, program.as_ptr(), &files, &attributes, argv.as_ptr(), *libc::_NSGetEnviron())
        };
        libc::posix_spawn_file_actions_destroy(&mut files);
        libc::posix_spawnattr_destroy(&mut attributes);
        error
    };
    if error != 0 {
        return Err(Error::from_raw_os_error(error).into());
    }
    Ok(Process::own_child(pid as u32))
}

/// Starts every process of this layer, one at a time. macOS cannot make a pipe
/// that is closed in a new program from its first moment (there is no pipe2), so
/// a process started by another thread just then would keep the pipe open for as
/// long as it lives. A guard, or the agent host, would then never see this
/// process end.
fn one_at_a_time() -> std::sync::MutexGuard<'static, ()> {
    static ONE_AT_A_TIME: Mutex<()> = Mutex::new(());
    ONE_AT_A_TIME.lock().unwrap_or_else(|poisoned| poisoned.into_inner())
}

/// Starts a command. Nothing here may give a command a `pre_exec` step: without
/// one the standard library starts it with posix_spawn. With one it forks, and a
/// fork of a process with several threads can die on macOS before it gets to the
/// program: the system's own handlers in the new process stop it when another
/// thread held one of their locks (seen here as a child that ended at once with
/// SIGKILL, and a crash report that names `_notify_fork_child`).
fn start(command: &mut Command) -> std::io::Result<Child> {
    let _one = one_at_a_time();
    command.spawn()
}

// ── jobs ────────────────────────────────────────────────────────────────────

/// A process group, and what its members started.
///
/// A group alone does not hold an Unreal editor's helpers: the engine starts
/// every process in a group of its own (MacPlatformProcess.cpp, CreateProc), so
/// a shader compiler or the crash reporter is never in the editor's group. The
/// job therefore keeps looking at the process table and remembers what its
/// members start. Members are the group, those, and the crash reporter that
/// names the first process's crash.
///
/// A member is known by its pid and its start time, never by a number alone.
/// macOS gives a pid that has just become free to the next process, so the
/// number of a group whose processes are gone soon names a stranger's group.
/// The group counts as this job's only while a process the job knows is in it.
///
/// Two more things a Windows job does by itself are done by hand. A group does
/// not end when its owner is killed, so a `kill_on_close` job has a guard: a
/// small process that waits on a pipe from this one and ends the group when the
/// pipe closes, however this process ended. And services that all editors share
/// are left alone by name, where Windows lets them break away.
pub struct Job {
    group: Mutex<Option<i32>>,
    kill_on_close: bool,
    guard: Arc<Mutex<Option<Guard>>>,
    /// The processes this job started, and what they started, in any group.
    known: Arc<Mutex<Vec<ProcessId>>>,
    dropped: Arc<AtomicBool>,
}

/// Started by one editor, used by all of them, and they end by themselves when
/// the last editor is gone: the Zen storage server with its crash handler, and
/// the trace server.
const SHARED: [&str; 3] = ["zenserver", "crashpad_handler", "UnrealTraceServer"];
const LOOK: Duration = Duration::from_millis(200);

fn alive(id: ProcessId) -> bool {
    bsd_info(id.pid).is_some_and(|i| started(&i) == id.created && i.pbi_status != SZOMB)
}

/// Brings `known` up to date: drops what is gone, and adds what is in the group
/// and what known processes have started since the last look.
fn look(group: i32, known: &Mutex<Vec<ProcessId>>) {
    let table: Vec<(u32, libc::proc_bsdinfo)> = all_pids().into_iter().filter_map(|pid| Some((pid, bsd_info(pid)?))).collect();
    let mut known = known.lock().unwrap();
    // A process that has ended and was not collected yet stays: it still holds its pid.
    let entry = |id: &ProcessId| table.iter().find(|(pid, i)| *pid == id.pid && started(i) == id.created);
    known.retain(|id| entry(id).is_some());
    let add = |known: &mut Vec<ProcessId>, pid: u32, info: &libc::proc_bsdinfo| {
        let id = ProcessId { pid, created: started(info) };
        if !known.contains(&id) {
            known.push(id);
        }
    };
    // The group is this job's while one of its own is in it. After that the number means nothing.
    if known.iter().any(|id| entry(id).is_some_and(|(_, i)| i.pbi_pgid as i32 == group)) {
        for (pid, info) in table.iter().filter(|(_, i)| i.pbi_pgid as i32 == group) {
            add(&mut known, *pid, info);
        }
    }
    let mut next = 0;
    while let Some(parent) = known.get(next).copied() {
        next += 1;
        // A child cannot be older than its parent: an older process with that parent's number had another parent.
        for (pid, info) in table.iter().filter(|(_, i)| i.pbi_ppid == parent.pid && started(i) >= parent.created) {
            if !name(*pid).is_some_and(|n| SHARED.iter().any(|shared| n.starts_with(shared))) {
                add(&mut known, *pid, info);
            }
        }
    }
}

struct Guard {
    child: Child,
    pipe: Option<ChildStdin>,
}

impl Guard {
    /// `read` fails when the pipe closes without a line, which is what the death
    /// of this process looks like. A line means the job was dropped in order.
    fn start(group: i32) -> Option<Guard> {
        let mut command = Command::new("/bin/sh");
        command
            .args(["-c", &format!("read line || kill -KILL -- -{group}")])
            .current_dir("/")
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null());
        // Its own group: what ends the job's group, or Ctrl+C in a terminal, must not end the guard first.
        command.process_group(0);
        let mut child = start(&mut command).ok()?;
        let pipe = child.stdin.take();
        Some(Guard { child, pipe })
    }
}

impl Drop for Guard {
    fn drop(&mut self) {
        if let Some(mut pipe) = self.pipe.take() {
            let _ = pipe.write_all(b"done\n");
        }
        let _ = self.child.wait();
    }
}

impl Job {
    /// `kill_on_close` ends every member when the job is dropped or this process
    /// dies. That is right for a build and wrong for an editor, which may hold
    /// unsaved work.
    pub fn new(kill_on_close: bool) -> Result<Job> {
        Ok(Job {
            group: Mutex::new(None),
            kill_on_close,
            guard: Arc::default(),
            known: Arc::default(),
            dropped: Arc::default(),
        })
    }

    fn join(&self, command: &mut Command) {
        // 0 makes a new group, named after the process.
        command.process_group(self.group.lock().unwrap().unwrap_or(0));
    }

    fn started(&self, child: &Child) {
        let id = Process::from_child(child).id;
        self.known.lock().unwrap().push(id);
        let mut group = self.group.lock().unwrap();
        if group.is_none() {
            *group = Some(id.pid as i32);
            if self.kill_on_close {
                *self.guard.lock().unwrap() = Guard::start(id.pid as i32);
            }
            let (known, guard, dropped) = (self.known.clone(), self.guard.clone(), self.dropped.clone());
            std::thread::spawn(move || {
                while !dropped.load(SeqCst) {
                    look(id.pid as i32, &known);
                    if known.lock().unwrap().is_empty() {
                        // Nothing of this job is left, so its group's number is free for
                        // others. The guard must not end what gets it next.
                        guard.lock().unwrap().take();
                        return;
                    }
                    std::thread::sleep(LOOK);
                }
            });
        }
    }

    /// The crash reporter of the first process. The engine starts it in the
    /// moment of a crash, too late to be seen as a child, with the crash folder
    /// as its argument, and that folder's name has the pid.
    fn reporters(group: i32) -> Vec<ProcessId> {
        let crash = format!("-pid-{group}-");
        let named = processes_named("CrashReportClient").into_iter().filter_map(|(pid, _)| Process::open(pid));
        named.filter(|p| p.command_line().is_some_and(|line| line.contains(&crash))).map(|p| p.id).collect()
    }

    /// Starts `command` in the group.
    pub fn spawn_child(&self, command: &mut Command) -> Result<Child> {
        self.join(command);
        let child = start(command)?;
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
        self.running().into_iter().map(|id| id.pid).collect()
    }

    /// The members that run now.
    fn running(&self) -> Vec<ProcessId> {
        let Some(group) = *self.group.lock().unwrap() else { return Vec::new() };
        look(group, &self.known);
        let mut members: Vec<ProcessId> = self.known.lock().unwrap().iter().copied().filter(|id| alive(*id)).collect();
        for reporter in Job::reporters(group) {
            if !members.contains(&reporter) {
                members.push(reporter);
            }
        }
        members
    }

    /// Ends every member. A member may start another while this runs, so it
    /// looks again until none is left.
    pub fn terminate(&self) {
        for _ in 0..20 {
            let members = self.running();
            if members.is_empty() {
                return;
            }
            // Checked again in the moment of the kill: the pid alone could be another process by now.
            for id in members.into_iter().filter(|id| alive(*id)) {
                kill(id.pid, 1);
            }
            std::thread::sleep(POLL);
        }
    }
}

impl Drop for Job {
    fn drop(&mut self) {
        self.dropped.store(true, SeqCst);
        if self.kill_on_close {
            self.terminate();
        }
        // Now, and not when the thread that looks at the processes lets go of it.
        self.guard.lock().unwrap().take();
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

/// The folder the engine calls ApplicationSettingsDir on a Mac
/// (ApplePlatformProcess.cpp): Application Support of the user, then "Epic".
fn epic_settings() -> Option<PathBuf> {
    Some(home_dir().ok()?.join("Library/Application Support/Epic"))
}

/// The folder of launcher engine `association` ("5.8") in the text of
/// UnrealEngineLauncher/LauncherInstalled.dat. The launcher lists every app it
/// installed there, and the engine reads the ones named UE_<version>
/// (DesktopPlatformBase.cpp, ReadLauncherInstallationList).
fn launcher_install(list: &str, association: &str) -> Option<PathBuf> {
    let json: serde_json::Value = serde_json::from_str(list.trim_start_matches('\u{feff}')).ok()?;
    let wanted = format!("UE_{association}");
    let apps = json["InstallationList"].as_array()?;
    let app = apps.iter().find(|app| app["AppName"].as_str() == Some(&wanted))?;
    app["InstallLocation"].as_str().filter(|dir| !dir.is_empty()).map(PathBuf::from)
}

/// The folder of source build `association` ("{GUID}") in the text of
/// UnrealEngine/Install.ini, where the engine registers builds that did not
/// come from the launcher (DesktopPlatformMac.cpp, RegisterEngineInstallation).
fn registered_build(ini: &str, association: &str) -> Option<PathBuf> {
    let mut in_section = false;
    for line in ini.lines().map(str::trim) {
        if line.starts_with('[') {
            in_section = line.eq_ignore_ascii_case("[Installations]");
        } else if let Some((key, value)) = line.split_once('=').filter(|_| in_section) {
            if key.trim().eq_ignore_ascii_case(association) {
                return Some(PathBuf::from(value.trim().trim_matches('"'))).filter(|dir| !dir.as_os_str().is_empty());
            }
        }
    }
    None
}

/// A text file the engine wrote: UTF-8, or UTF-16 when a path needed it.
fn read_text(path: &Path) -> Option<String> {
    let bytes = std::fs::read(path).ok()?;
    match bytes.strip_prefix(&[0xff, 0xfe]) {
        Some(wide) => {
            let units: Vec<u16> = wide.as_chunks::<2>().0.iter().map(|pair| u16::from_le_bytes(*pair)).collect();
            Some(String::from_utf16_lossy(&units))
        }
        None => Some(String::from_utf8_lossy(&bytes).into_owned()),
    }
}

/// Where an engine for `association` may be, in the order to try: the
/// launcher's list, the list of registered source builds, and a path beside the
/// project.
pub fn engine_candidates(association: &str, project_dir: &Path) -> Vec<PathBuf> {
    let settings = epic_settings();
    let read = |file: &str| settings.as_ref().and_then(|dir| read_text(&dir.join(file)));
    [
        read("UnrealEngineLauncher/LauncherInstalled.dat").and_then(|list| launcher_install(&list, association)),
        read("UnrealEngine/Install.ini").and_then(|ini| registered_build(&ini, association)),
        Some(project_dir.join(association)),
    ]
    .into_iter()
    .flatten()
    .collect()
}

/// Where a crash of this project's editor leaves its report. An installed
/// engine keeps reports of all projects in the user's folder for that engine
/// version, and each report's folder names the project and the pid. An engine
/// built from source should use its own Saved folder, by the engine's rule for
/// its user folder (FPaths::EngineUserDir); that was not tried.
pub fn crash_folders(project_saved: &Path, engine: Option<&Path>) -> Vec<PathBuf> {
    let mut folders = vec![project_saved.join("Crashes")];
    if let Some(engine) = engine {
        let build: Option<serde_json::Value> =
            std::fs::read_to_string(engine.join("Engine/Build/Build.version")).ok().and_then(|text| serde_json::from_str(&text).ok());
        let number = |field: &str| build.as_ref().and_then(|b| b[field].as_u64());
        if let (Some(settings), Some(major), Some(minor)) = (epic_settings(), number("MajorVersion"), number("MinorVersion")) {
            folders.push(settings.join(format!("UnrealEngine/{major}.{minor}/Saved/Crashes")));
        }
        folders.push(engine.join("Engine/Saved/Crashes"));
    }
    folders
}

/// The editor's own log. On a Mac it is in the user's Logs folder, not in the project.
pub fn editor_log(project_saved: &Path, project: &str) -> PathBuf {
    match home_dir() {
        Ok(home) => home.join(format!("Library/Logs/Unreal Engine/{project}Editor/{project}.log")),
        Err(_) => project_saved.join("Logs").join(format!("{project}.log")),
    }
}

/// The engine starts its crash reporter from the crashing editor, and on a Mac
/// the reporter inherits the editor's open sockets. Until it ends it holds the
/// port the plugin listens on, and the next editor's plugin cannot start.
pub const CRASH_REPORTER_HOLDS_PORT: bool = true;

/// There is no Live Coding on macOS.
pub fn live_coding_active(_engine: &Path) -> bool {
    false
}

/// Why `patch` and the agent's patch tool do not exist here.
pub const NO_LIVE_CODING: Option<&str> =
    Some("there is no Live Coding on macOS: the engine has it on Windows only. Use kismet restart to build and start the editor again");

// ── Xcode ───────────────────────────────────────────────────────────────────

/// "16.4" as numbers, without zeros at the end: 15.2 is 15.2.0.
fn version(text: &str) -> Vec<u32> {
    let mut parts: Vec<u32> = text.trim().split('.').map(|p| p.parse().unwrap_or(0)).collect();
    while parts.last() == Some(&0) {
        parts.pop();
    }
    parts
}

fn run(program: &str, args: &[&str]) -> Option<String> {
    let mut command = Command::new(program);
    let child = start(command.args(args).stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null())).ok()?;
    let done = child.wait_with_output().ok()?;
    done.status.success().then(|| String::from_utf8_lossy(&done.stdout).trim().to_string())
}

/// The Xcode versions this engine accepts, from Engine/Config/Apple/Apple_SDK.json.
fn accepted_xcode(engine: &Path) -> (Option<String>, Option<String>) {
    let json = std::fs::read_to_string(engine.join("Engine/Config/Apple/Apple_SDK.json"))
        .ok()
        .and_then(|text| serde_json::from_str::<serde_json::Value>(&text).ok())
        .unwrap_or_default();
    let field = |name: &str| json[name].as_str().map(String::from);
    (field("MinVersion"), field("MaxVersion"))
}

/// What to say about the Xcode that `xcode-select -p` names. UBT finds it the
/// same way and reads its version from the Info.plist beside the Developer
/// folder (ApplePlatformSDK.cs), so the Command Line Tools alone do not count.
fn xcode_check(developer: Option<&Path>, found: Option<&str>, accepted: &(Option<String>, Option<String>)) -> std::result::Result<String, String> {
    const INSTALL: &str = "Xcode (from the App Store or developer.apple.com), chosen with xcode-select";
    let developer = developer.ok_or(INSTALL)?;
    let Some(found) = found else {
        return Err(format!("{INSTALL}. xcode-select points to {}, which is not a full Xcode", developer.display()));
    };
    let (minimum, maximum) = accepted;
    let range = || format!("{} to {}", minimum.as_deref().unwrap_or("any"), maximum.as_deref().unwrap_or("any"));
    if minimum.as_ref().is_some_and(|m| version(found) < version(m)) {
        return Err(format!("a newer Xcode: {found} is selected and this engine accepts {}", range()));
    }
    if maximum.as_ref().is_some_and(|m| version(found) > version(m)) {
        return Err(format!("an older Xcode: {found} is selected and this engine accepts {}", range()));
    }
    Ok(format!("{found} ({})", developer.display()))
}

/// What `attach` checks besides the engine: (name, found or what is missing).
pub fn toolchain_checks(engine: &Path) -> Vec<(&'static str, std::result::Result<String, String>)> {
    let developer = run("/usr/bin/xcode-select", &["-p"]).map(PathBuf::from);
    let plist = developer.as_ref().and_then(|dir| Some(dir.parent()?.join("Info.plist")));
    let found = plist.and_then(|plist| run("/usr/bin/plutil", &["-extract", "CFBundleShortVersionString", "raw", &plist.to_string_lossy()]));
    let xcode = xcode_check(developer.as_deref(), found.as_deref(), &accepted_xcode(engine));
    // The compiler UBT runs. It is missing while Xcode still installs its parts,
    // and it does not run until the license is accepted.
    let clang = match developer.map(|dir| dir.join("Toolchains/XcodeDefault.xctoolchain/usr/bin/clang++")) {
        Some(clang) if clang.is_file() => match run(&clang.to_string_lossy(), &["--version"]) {
            Some(text) => Ok(text.lines().next().unwrap_or_default().to_string()),
            None => Err("a clang that runs: open Xcode once, or run sudo xcodebuild -license".to_string()),
        },
        _ => Err("Xcode's command line tools (clang++ in its default toolchain)".to_string()),
    };
    vec![("xcode", xcode), ("clang", clang)]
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

        // In a session of its own, in the folder it was given, with its arguments.
        let folder = std::env::temp_dir().canonicalize().unwrap();
        let args = ["-c", "test \"$(pwd -P)\" = \"$1\" && sleep 60", "sh", &folder.to_string_lossy()].map(String::from);
        let process = spawn_detached(Path::new("/bin/sh"), &args, &folder).unwrap();
        std::thread::sleep(Duration::from_millis(300));
        assert!(process.is_running(), "the folder and the arguments arrived");
        assert_eq!(unsafe { libc::getsid(process.id.pid as i32) }, process.id.pid as i32);
        kill(process.id.pid, 1);
        assert!(process.wait(Some(Duration::from_secs(5))));
    }

    #[test]
    fn the_exit_code_of_a_process_that_is_not_a_child_is_observed() {
        // sh starts a second shell in the background, prints its pid and ends, so
        // that shell belongs to launchd and not to this process.
        let pid: u32 = run("/bin/sh", &["-c", "(sleep 1; exit 7) >/dev/null 2>&1 & echo $!"]).unwrap().parse().unwrap();
        let process = Process::open(pid).unwrap();
        assert!(!process.child && process.is_running());
        assert!(process.wait(Some(Duration::from_secs(5))));
        assert_eq!(process.exit_code(), 7);

        let pid: u32 = run("/bin/sh", &["-c", "sleep 60 >/dev/null 2>&1 & echo $!"]).unwrap().parse().unwrap();
        let process = Process::open(pid).unwrap();
        kill(pid, 1);
        assert!(process.wait(Some(Duration::from_secs(5))));
        assert_eq!(process.exit_code(), 128 + libc::SIGKILL as u32);
    }

    #[test]
    fn a_job_that_ends_with_its_owner_ends_when_the_owner_is_killed() {
        // The owner here is a guard's pipe: closing it without a line is what the
        // death of the owning process looks like to the guard.
        let job = Job::new(true).unwrap();
        let args = ["-c", "sleep 60; true"].map(String::from);
        let process = job.spawn(Path::new("/bin/sh"), &args, &std::env::temp_dir()).unwrap();
        let mut guard = job.guard.lock().unwrap().take().expect("a guard was started");
        assert!(process.is_running(), "ended at once, with exit code {}", process.exit_code());
        drop(guard.pipe.take());
        assert!(process.wait(Some(Duration::from_secs(5))), "the group ended with the pipe");
        assert_eq!(process.exit_code(), 128 + libc::SIGKILL as u32);
        drop(guard);

        // Dropped in order, the guard ends too.
        let job = Job::new(true).unwrap();
        let process = job.spawn(Path::new("/bin/sh"), &["-c".to_string(), "sleep 60; true".to_string()], &std::env::temp_dir()).unwrap();
        let guard = job.guard.lock().unwrap().as_ref().map(|g| g.child.id()).unwrap();
        drop(job);
        assert!(bsd_info(guard).is_none(), "the guard is gone");
        assert!(process.wait(Some(Duration::from_secs(5))), "a dropped job ends its processes");
    }

    #[test]
    fn a_job_whose_processes_are_gone_gives_up_its_group() {
        // The number of the group is free for another process then, and macOS
        // hands a free pid out again at once. Nothing may end a group by that
        // number any more: not the guard, and not the job.
        let job = Job::new(true).unwrap();
        let process = job.spawn(Path::new("/bin/sh"), &["-c".to_string(), "exit 0".to_string()], &std::env::temp_dir()).unwrap();
        assert!(process.wait(Some(Duration::from_secs(5))));
        let deadline = Instant::now() + Duration::from_secs(5);
        while job.guard.lock().unwrap().is_some() && Instant::now() < deadline {
            std::thread::sleep(POLL);
        }
        assert!(job.guard.lock().unwrap().is_none(), "the guard was retired");
        assert!(job.known.lock().unwrap().is_empty() && job.members().is_empty());
        // A stranger in a group of its own, standing in for one that got the number.
        let stranger = Job::new(false).unwrap();
        let other = stranger.spawn(Path::new("/bin/sh"), &["-c".to_string(), "sleep 60; true".to_string()], &std::env::temp_dir()).unwrap();
        *job.group.lock().unwrap() = Some(other.id.pid as i32);
        job.terminate();
        drop(job);
        std::thread::sleep(Duration::from_millis(300));
        assert!(other.is_running(), "a group the job does not know is left alone");
        stranger.terminate();
    }

    #[test]
    fn launcher_engines_come_from_the_launchers_list() {
        let list = r#"{"InstallationList": [
            {"InstallLocation": "/Users/Shared/Epic Games/UE_5.8", "AppName": "FabPlugin_5.8"},
            {"InstallLocation": "/Users/Shared/Epic Games/UE_5.8", "AppName": "UE_5.8", "AppVersion": "5.8.4-1+++UE5+Release-5.8-Mac"},
            {"InstallLocation": "/Volumes/Fast/UE_5.9", "AppName": "UE_5.9"}]}"#;
        assert_eq!(launcher_install(list, "5.8"), Some("/Users/Shared/Epic Games/UE_5.8".into()));
        assert_eq!(launcher_install(list, "5.9"), Some("/Volumes/Fast/UE_5.9".into()));
        assert_eq!(launcher_install(list, "5.7"), None);
        assert_eq!(launcher_install("not json", "5.8"), None);
    }

    #[test]
    fn source_builds_come_from_the_engines_install_file() {
        let ini = "[Other]\n{11111111-2222-3333-4444-555555555555}=/wrong\n\n[Installations]\n\
                   {11111111-2222-3333-4444-555555555555}=/Users/dev/Unreal Engine\n{AAAAAAAA-2222-3333-4444-555555555555}=\"/Users/dev/ue two\"\n";
        assert_eq!(registered_build(ini, "{11111111-2222-3333-4444-555555555555}"), Some("/Users/dev/Unreal Engine".into()));
        assert_eq!(registered_build(ini, "{aaaaaaaa-2222-3333-4444-555555555555}"), Some("/Users/dev/ue two".into()));
        assert_eq!(registered_build(ini, "5.8"), None);
    }

    #[test]
    fn xcode_must_be_a_full_one_in_the_range_the_engine_accepts() {
        let accepted = (Some("15.2.0".to_string()), Some("16.9.0".to_string()));
        let developer = Path::new("/Applications/Xcode.app/Contents/Developer");
        assert_eq!(xcode_check(Some(developer), Some("16.4"), &accepted), Ok("16.4 (/Applications/Xcode.app/Contents/Developer)".into()));
        assert!(xcode_check(Some(developer), Some("15.2"), &accepted).is_ok());
        assert!(xcode_check(Some(developer), Some("14.3.1"), &accepted).unwrap_err().starts_with("a newer Xcode"));
        assert!(xcode_check(Some(developer), Some("26.1"), &accepted).unwrap_err().starts_with("an older Xcode"));
        let tools = Path::new("/Library/Developer/CommandLineTools");
        assert!(xcode_check(Some(tools), None, &accepted).unwrap_err().contains("not a full Xcode"));
        assert!(xcode_check(None, None, &accepted).is_err());
        assert!(xcode_check(Some(developer), Some("16.4"), &(None, None)).is_ok());
    }

    #[test]
    fn a_process_that_a_member_started_in_another_group_is_a_member() {
        // perl gives the shell's child a group of its own, as the engine does
        // for every process an editor starts.
        let job = Job::new(false).unwrap();
        let script = "perl -e 'setpgrp(0, 0); sleep 60' & wait";
        let process = job.spawn(Path::new("/bin/sh"), &["-c".to_string(), script.to_string()], &std::env::temp_dir()).unwrap();
        let deadline = Instant::now() + Duration::from_secs(10);
        let moved = |pid: &u32| unsafe { libc::getpgid(*pid as i32) } != process.id.pid as i32;
        while !job.members().iter().any(moved) && Instant::now() < deadline {
            std::thread::sleep(POLL);
        }
        let outside = job.members().into_iter().find(moved).and_then(Process::open).expect("the other group's process is a member");
        // It stays one when the process that started it is gone.
        kill(process.id.pid, 1);
        assert!(process.wait(Some(Duration::from_secs(5))));
        assert_eq!(job.members(), [outside.id.pid]);
        job.terminate();
        assert!(outside.wait(Some(Duration::from_secs(5))), "ended with the job");
    }

    #[test]
    fn the_missing_modules_box_is_read_from_the_end_of_the_log() {
        // The last lines of a real log of UE 5.8 that waits in that alert.
        let waiting = "LogInit: Running DelayedAutoRegister Phase EarliestPossiblePluginsLoaded\n\
                       LogInit: Warning: Incompatible or missing module: MacProbe\n";
        assert_eq!(missing_modules_box(waiting, "MacProbe"), Some("Missing MacProbe Modules".into()));
        // Answered: the engine went on, or ended.
        let answered = format!("{waiting}LogCore: Engine exit requested (reason: EngineExit() was called)\n");
        assert_eq!(missing_modules_box(&answered, "MacProbe"), None);
        assert_eq!(missing_modules_box("", "MacProbe"), None);
    }
}
