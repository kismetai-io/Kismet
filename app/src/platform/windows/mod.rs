//! Windows: the Win32 calls the supervisor needs, behind safe functions, and
//! where the engine and its toolchain are on a Windows PC.

pub mod secrets;

use crate::cancel::Cancel;
use anyhow::{bail, Result};
use std::ffi::{c_void, OsStr};
use std::io::Error;
use std::os::windows::ffi::{OsStrExt, OsStringExt};
use std::fs::{self, File, OpenOptions};
use std::os::windows::fs::OpenOptionsExt;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command};
use std::ptr::{null, null_mut};
use std::sync::OnceLock;
use std::time::Duration;
use windows_sys::Wdk::System::Threading::NtQueryInformationProcess;
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::System::Console::{SetConsoleCtrlHandler, CTRL_BREAK_EVENT, CTRL_C_EVENT};
use windows_sys::Win32::System::Diagnostics::ToolHelp::*;
use windows_sys::Win32::System::JobObjects::*;
use windows_sys::Win32::System::Registry::*;
use windows_sys::Win32::System::Threading::*;
use windows_sys::Win32::UI::WindowsAndMessaging::*;

pub fn wide(text: impl AsRef<OsStr>) -> Vec<u16> {
    text.as_ref().encode_wide().chain([0]).collect()
}

fn from_wide(text: &[u16]) -> String {
    let end = text.iter().position(|c| *c == 0).unwrap_or(text.len());
    String::from_utf16_lossy(&text[..end])
}

/// # Safety
/// `text` is null or ends with a zero.
pub unsafe fn from_wide_ptr(text: *const u16) -> String {
    if text.is_null() {
        return String::new();
    }
    let length = (0..).take_while(|i| *text.add(*i) != 0).count();
    from_wide(std::slice::from_raw_parts(text, length))
}

pub struct Handle(HANDLE);
// Process, job and mutex handles may be used from any thread.
unsafe impl Send for Handle {}
unsafe impl Sync for Handle {}
impl Drop for Handle {
    fn drop(&mut self) {
        unsafe { CloseHandle(self.0) };
    }
}

// ── processes ───────────────────────────────────────────────────────────────

/// A pid together with its creation time. Windows reuses pids, so a pid read
/// from a file proves nothing alone.
#[derive(Clone, Copy, Debug, PartialEq, Eq, serde::Serialize, serde::Deserialize)]
pub struct ProcessId {
    pub pid: u32,
    pub created: u64,
}

pub struct Process {
    handle: Handle,
    pub id: ProcessId,
}

fn created(handle: HANDLE) -> Option<u64> {
    let (mut c, mut e, mut k, mut u) = unsafe { std::mem::zeroed::<(FILETIME, FILETIME, FILETIME, FILETIME)>() };
    let ok = unsafe { GetProcessTimes(handle, &mut c, &mut e, &mut k, &mut u) };
    (ok != 0).then_some((c.dwHighDateTime as u64) << 32 | c.dwLowDateTime as u64)
}

impl Process {
    /// A running process. None when it is gone or not accessible.
    pub fn open(pid: u32) -> Option<Process> {
        let raw = unsafe { OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SYNCHRONIZE, 0, pid) };
        if raw.is_null() {
            return None;
        }
        let handle = Handle(raw);
        let process = Process { id: ProcessId { pid, created: created(raw)? }, handle };
        process.is_running().then_some(process)
    }

    /// The same process instance `id` names, if it still runs.
    pub fn reopen(id: ProcessId) -> Option<Process> {
        Process::open(id.pid).filter(|p| p.id == id)
    }

    pub fn is_running(&self) -> bool {
        unsafe { WaitForSingleObject(self.handle.0, 0) == WAIT_TIMEOUT }
    }

    /// True when the process exited within the timeout.
    pub fn wait(&self, timeout: Option<Duration>) -> bool {
        let ms = timeout.map_or(INFINITE, |t| t.as_millis().min(u32::MAX as u128 - 1) as u32);
        unsafe { WaitForSingleObject(self.handle.0, ms) == WAIT_OBJECT_0 }
    }

    pub fn exit_code(&self) -> u32 {
        let mut code = 0;
        unsafe { GetExitCodeProcess(self.handle.0, &mut code) };
        code
    }

    pub fn command_line(&self) -> Option<String> {
        const PROCESS_COMMAND_LINE_INFORMATION: i32 = 60;
        let mut buffer = vec![0u64; 8192]; // u64 keeps the UNICODE_STRING aligned
        let mut used = 0;
        let status = unsafe {
            NtQueryInformationProcess(
                self.handle.0,
                PROCESS_COMMAND_LINE_INFORMATION,
                buffer.as_mut_ptr().cast(),
                (buffer.len() * 8) as u32,
                &mut used,
            )
        };
        if status < 0 {
            return None;
        }
        unsafe {
            let text = &*buffer.as_ptr().cast::<UNICODE_STRING>();
            Some(String::from_utf16_lossy(std::slice::from_raw_parts(text.Buffer, text.Length as usize / 2)))
        }
    }
}

/// (pid, image name) of every process whose image name starts with `prefix`.
pub fn processes_named(prefix: &str) -> Vec<(u32, String)> {
    let mut out = Vec::new();
    unsafe {
        let snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if snapshot == INVALID_HANDLE_VALUE {
            return out;
        }
        let snapshot = Handle(snapshot);
        let mut entry: PROCESSENTRY32W = std::mem::zeroed();
        entry.dwSize = size_of::<PROCESSENTRY32W>() as u32;
        let mut more = Process32FirstW(snapshot.0, &mut entry);
        while more != 0 {
            let name = from_wide(&entry.szExeFile);
            if name.to_ascii_lowercase().starts_with(&prefix.to_ascii_lowercase()) {
                out.push((entry.th32ProcessID, name));
            }
            more = Process32NextW(snapshot.0, &mut entry);
        }
    }
    out
}

/// Titles of a process's visible top-level windows. A modal dialog stops the
/// editor's HTTP server, so its title is the only sign of what it waits for.
pub fn window_titles(pid: u32) -> Vec<String> {
    windows(pid, false)
}

/// The same for Windows message boxes only. The engine uses them before its own
/// windows exist, such as "Missing MyGame Modules".
pub fn message_boxes(pid: u32) -> Vec<String> {
    windows(pid, true)
}

fn windows(pid: u32, message_boxes: bool) -> Vec<String> {
    struct Search {
        pid: u32,
        message_boxes: bool,
        titles: Vec<String>,
    }
    unsafe extern "system" fn visit(window: HWND, data: LPARAM) -> BOOL {
        let search = &mut *(data as *mut Search);
        let mut pid = 0;
        GetWindowThreadProcessId(window, &mut pid);
        if pid == search.pid && IsWindowVisible(window) != 0 {
            let mut text = [0u16; 256];
            GetClassNameW(window, text.as_mut_ptr(), text.len() as i32);
            if search.message_boxes && from_wide(&text) != "#32770" {
                return 1;
            }
            if GetWindowTextW(window, text.as_mut_ptr(), text.len() as i32) > 0 {
                search.titles.push(from_wide(&text));
            }
        }
        1
    }
    let mut search = Search { pid, message_boxes, titles: Vec::new() };
    unsafe { EnumWindows(Some(visit), &mut search as *mut Search as LPARAM) };
    search.titles
}

// ── starting processes ──────────────────────────────────────────────────────

/// Quotes one argument the way CommandLineToArgvW and the MSVC runtime read it.
fn quote(argument: &str) -> String {
    if !argument.is_empty() && !argument.contains([' ', '\t', '"']) {
        return argument.to_string();
    }
    let mut out = String::from("\"");
    let mut backslashes = 0;
    for c in argument.chars() {
        match c {
            '\\' => backslashes += 1,
            '"' => {
                out.push_str(&"\\".repeat(backslashes + 1));
                backslashes = 0;
            }
            _ => backslashes = 0,
        }
        out.push(c);
    }
    out.push_str(&"\\".repeat(backslashes));
    out.push('"');
    out
}

/// Starts a process that inherits no handles. std::process::Command always lets
/// inheritable handles through, and a background process that holds the caller's
/// stdout pipe keeps `kismet launch | ...` from ever seeing its end.
fn create(program: &Path, args: &[String], cwd: Option<&Path>, flags: u32) -> std::io::Result<(Process, Handle)> {
    let line = std::iter::once(quote(&program.to_string_lossy())).chain(args.iter().map(|a| quote(a)));
    let mut line = wide(line.collect::<Vec<_>>().join(" "));
    let cwd = cwd.map(wide);
    unsafe {
        let mut startup: STARTUPINFOW = std::mem::zeroed();
        startup.cb = size_of::<STARTUPINFOW>() as u32;
        let mut info: PROCESS_INFORMATION = std::mem::zeroed();
        let ok = CreateProcessW(
            wide(program).as_ptr(),
            line.as_mut_ptr(),
            null(),
            null(),
            0,
            flags,
            null(),
            cwd.as_ref().map_or(null(), |c| c.as_ptr()),
            &startup,
            &mut info,
        );
        if ok == 0 {
            return Err(Error::last_os_error());
        }
        let handle = Handle(info.hProcess);
        let id = ProcessId { pid: info.dwProcessId, created: created(handle.0).unwrap_or(0) };
        Ok((Process { handle, id }, Handle(info.hThread)))
    }
}

/// Starts a process that outlives this one, its console and, when Windows
/// allows it, the job the caller's terminal put it in. A folder cannot be deleted
/// while it is the current one of a process, hence `cwd`.
pub fn spawn_detached(program: &Path, args: &[String], cwd: &Path) -> Result<Process> {
    let flags = DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP;
    match create(program, args, Some(cwd), flags | CREATE_BREAKAWAY_FROM_JOB) {
        Ok((process, _)) => Ok(process),
        // The surrounding job forbids breaking away.
        Err(e) if e.raw_os_error() == Some(ERROR_ACCESS_DENIED as i32) => Ok(create(program, args, Some(cwd), flags)?.0),
        Err(e) => Err(e.into()),
    }
}

// ── job objects ─────────────────────────────────────────────────────────────

pub struct Job(Handle);

impl Job {
    /// `kill_on_close` ends every member when this process dies. That is right for
    /// a build and wrong for an editor, which may hold unsaved work.
    pub fn new(kill_on_close: bool) -> Result<Job> {
        unsafe {
            let raw = CreateJobObjectW(null(), null());
            if raw.is_null() {
                bail!("CreateJobObject: {}", Error::last_os_error());
            }
            let job = Job(Handle(raw));
            let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
            // Breakaway stays allowed because the editor starts the shared Zen
            // server with it. Zen serves every editor on the machine, so it must
            // not end with this one.
            info.BasicLimitInformation.LimitFlags =
                JOB_OBJECT_LIMIT_BREAKAWAY_OK | if kill_on_close { JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE } else { 0 };
            let size = size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32;
            if SetInformationJobObject(raw, JobObjectExtendedLimitInformation, (&raw const info).cast(), size) == 0 {
                bail!("SetInformationJobObject: {}", Error::last_os_error());
            }
            Ok(job)
        }
    }

    /// Starts the process suspended and resumes it inside the job, so no child can
    /// start outside it.
    pub fn spawn(&self, program: &Path, args: &[String], cwd: &Path) -> Result<Process> {
        let (process, thread) = create(program, args, Some(cwd), CREATE_SUSPENDED)?;
        unsafe {
            if AssignProcessToJobObject(self.0 .0, process.handle.0) == 0 {
                let error = Error::last_os_error();
                TerminateProcess(process.handle.0, 1);
                bail!("AssignProcessToJobObject: {error}");
            }
            ResumeThread(thread.0);
        }
        Ok(process)
    }

    /// Starts `command` and puts the process in the job.
    pub fn spawn_child(&self, command: &mut Command) -> Result<Child> {
        let child = command.spawn()?;
        self.add_child(&child)?;
        Ok(child)
    }

    fn add_child(&self, child: &Child) -> Result<()> {
        use std::os::windows::io::AsRawHandle;
        if unsafe { AssignProcessToJobObject(self.0 .0, child.as_raw_handle()) } == 0 {
            bail!("AssignProcessToJobObject: {}", Error::last_os_error());
        }
        Ok(())
    }

    pub fn members(&self) -> Vec<u32> {
        const MAX: usize = 512;
        #[repr(C)]
        struct List {
            assigned: u32,
            listed: u32,
            ids: [usize; MAX],
        }
        let mut list = List { assigned: 0, listed: 0, ids: [0; MAX] };
        unsafe {
            QueryInformationJobObject(
                self.0 .0,
                JobObjectBasicProcessIdList,
                (&raw mut list).cast::<c_void>(),
                size_of::<List>() as u32,
                null_mut(),
            );
        }
        list.ids[..(list.listed as usize).min(MAX)].iter().map(|id| *id as u32).collect()
    }

    pub fn terminate(&self) {
        unsafe { TerminateJobObject(self.0 .0, 1) };
    }
}

// ── console ─────────────────────────────────────────────────────────────────

static STOP: OnceLock<Cancel> = OnceLock::new();

/// Ctrl+C or Ctrl+Break sets `cancel`. A second one ends this process.
pub fn on_console_stop(cancel: &Cancel) {
    unsafe extern "system" fn handle(kind: u32) -> BOOL {
        let Some(cancel) = STOP.get().filter(|_| kind == CTRL_C_EVENT || kind == CTRL_BREAK_EVENT) else { return 0 };
        let first = !cancel.is_set();
        cancel.set();
        first as BOOL
    }
    if STOP.set(cancel.clone()).is_ok() {
        unsafe { SetConsoleCtrlHandler(Some(handle), 1) };
    }
}

// ── named mutexes ───────────────────────────────────────────────────────────

/// Ends one process. Only for members of a job this supervisor created, and for
/// an editor that hangs after an accepted quit.
pub fn kill(pid: u32, exit_code: u32) {
    unsafe {
        let raw = OpenProcess(PROCESS_TERMINATE, 0, pid);
        if !raw.is_null() {
            TerminateProcess(raw, exit_code);
            CloseHandle(raw);
        }
    }
}

pub struct MutexGuard(Handle);
impl Drop for MutexGuard {
    fn drop(&mut self) {
        unsafe { ReleaseMutex(self.0 .0) };
    }
}

/// Holds a named mutex. A holder that died counts as released.
fn lock_mutex(name: &str, timeout: Duration) -> Result<Option<MutexGuard>> {
    unsafe {
        let raw = CreateMutexW(null(), 0, wide(name).as_ptr());
        if raw.is_null() {
            bail!("CreateMutex {name}: {}", Error::last_os_error());
        }
        let handle = Handle(raw);
        match WaitForSingleObject(raw, timeout.as_millis() as u32) {
            WAIT_OBJECT_0 | WAIT_ABANDONED => Ok(Some(MutexGuard(handle))),
            WAIT_TIMEOUT => Ok(None),
            _ => bail!("waiting for {name}: {}", Error::last_os_error()),
        }
    }
}

/// A lock between processes on this PC, held until the guard is dropped or the
/// holder dies.
pub fn lock_named(name: &str, timeout: Duration) -> Result<Option<MutexGuard>> {
    lock_mutex(&format!("Local\\{name}"), timeout)
}

fn mutex_exists(name: &str) -> bool {
    let raw = unsafe { OpenMutexW(SYNCHRONIZATION_SYNCHRONIZE, 0, wide(name).as_ptr()) };
    if raw.is_null() {
        // Held by an elevated process: it exists, we may not open it.
        return unsafe { GetLastError() } == ERROR_ACCESS_DENIED;
    }
    drop(Handle(raw));
    true
}

// ── registry ────────────────────────────────────────────────────────────────

#[derive(Clone, Copy)]
enum Hive {
    CurrentUser,
    LocalMachine,
}

fn registry_path(hive: Hive, key: &str, value: &str) -> Option<PathBuf> {
    let hive = match hive {
        Hive::CurrentUser => HKEY_CURRENT_USER,
        Hive::LocalMachine => HKEY_LOCAL_MACHINE,
    };
    let mut buffer = [0u16; 1024];
    let mut size = (buffer.len() * 2) as u32;
    let status = unsafe {
        RegGetValueW(
            hive,
            wide(key).as_ptr(),
            wide(value).as_ptr(),
            RRF_RT_REG_SZ,
            null_mut(),
            buffer.as_mut_ptr().cast(),
            &mut size,
        )
    };
    let end = buffer.iter().position(|c| *c == 0)?;
    (status == ERROR_SUCCESS && end > 0).then(|| std::ffi::OsString::from_wide(&buffer[..end]).into())
}

// ── files ───────────────────────────────────────────────────────────────────

/// Opens a file no other process can open until this one closes it. Windows
/// releases it when this process ends, however it ends.
pub fn open_exclusive(path: &Path) -> std::io::Result<File> {
    OpenOptions::new().create(true).write(true).truncate(false).share_mode(0).open(path)
}

/// The error `open_exclusive` gives when another process has the file open.
pub fn is_held(error: &std::io::Error) -> bool {
    const ERROR_SHARING_VIOLATION: i32 = 32;
    error.raw_os_error() == Some(ERROR_SHARING_VIOLATION)
}

/// No console of its own: nothing flashes up from the desktop app, and Ctrl+C in
/// a terminal reaches kismet, which then ends the process in order.
pub fn no_console(command: &mut Command) -> &mut Command {
    const CREATE_NO_WINDOW: u32 = 0x0800_0000;
    command.creation_flags(CREATE_NO_WINDOW)
}

/// %USERPROFILE%.
pub fn home_dir() -> Result<PathBuf> {
    Ok(PathBuf::from(std::env::var_os("USERPROFILE").ok_or_else(|| anyhow::anyhow!("USERPROFILE is not set"))?))
}

// ── the engine ──────────────────────────────────────────────────────────────

/// The engine's name for this platform, as in Binaries/Win64.
pub const BINARIES: &str = "Win64";

pub fn build_script(engine: &Path) -> PathBuf {
    engine.join(r"Engine\Build\BatchFiles\Build.bat")
}

/// UBT for `target` in Development. The caller adds the project and the rest.
pub fn build_command(engine: &Path, target: &str) -> Command {
    let mut command = Command::new(build_script(engine));
    command
        .args([target, BINARIES, "Development"])
        // English messages. It also avoids C1510 where the compiler's own
        // language pack is not installed.
        .env("VSLANG", "1033");
    no_console(&mut command);
    command
}

pub fn editor_exe(engine: &Path) -> PathBuf {
    engine.join(r"Engine\Binaries\Win64\UnrealEditor.exe")
}

/// The editor for commandlets and tests: a console program on Windows.
pub fn editor_cmd_exe(engine: &Path) -> PathBuf {
    engine.join(r"Engine\Binaries\Win64\UnrealEditor-Cmd.exe")
}

/// Where an engine for `association` may be, in the order to try. Launcher
/// engines register under HKLM per version, but not all of them do: on some
/// machines a version exists only under HKCU `Builds`, the list for source
/// builds. Both are checked.
pub fn engine_candidates(association: &str, project_dir: &Path) -> Vec<PathBuf> {
    [
        registry_path(Hive::LocalMachine, &format!(r"SOFTWARE\EpicGames\Unreal Engine\{association}"), "InstalledDirectory"),
        registry_path(Hive::CurrentUser, r"SOFTWARE\Epic Games\Unreal Engine\Builds", association),
        Some(project_dir.join(association)),
        std::env::var_os("ProgramFiles").map(|p| PathBuf::from(p).join(format!("Epic Games/UE_{association}"))),
    ]
    .into_iter()
    .flatten()
    .collect()
}

/// The mutex a Live Coding session of this engine's editor holds. UBT refuses to
/// build while it exists, whichever project that editor has open.
fn live_coding_mutex(engine: &Path) -> String {
    let exe = engine.join(r"Engine\Binaries\Win64\UnrealEditor.exe");
    format!("Global\\LiveCoding_{}", exe.to_string_lossy().replace(['/', '\\', ':'], "+"))
}

/// Where a crash of this project's editor leaves its report.
pub fn crash_folders(project_saved: &Path, _engine: Option<&Path>) -> Vec<PathBuf> {
    vec![project_saved.join("Crashes")]
}

/// The editor's own log.
pub fn editor_log(project_saved: &Path, project: &str) -> PathBuf {
    project_saved.join("Logs").join(format!("{project}.log"))
}

/// The crash reporter does not keep the next editor from starting here.
pub const CRASH_REPORTER_HOLDS_PORT: bool = false;

/// Why there is no Live Coding on this system. There is.
pub const NO_LIVE_CODING: Option<&str> = None;

/// True while an editor of this engine has a Live Coding session.
pub fn live_coding_active(engine: &Path) -> bool {
    mutex_exists(&live_coding_mutex(engine))
}

// ── MSVC ────────────────────────────────────────────────────────────────────

struct Toolchain {
    msvc: Option<String>,
    minimum: Option<String>,
    windows_sdk: Option<String>,
}

impl Toolchain {
    fn msvc_is_usable(&self) -> bool {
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

fn find_toolchain(engine: &Path) -> Toolchain {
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

/// What `attach` checks besides the engine: (name, found or what is missing).
pub fn toolchain_checks(engine: &Path) -> Vec<(&'static str, std::result::Result<String, String>)> {
    let tools = find_toolchain(engine);
    let msvc = match &tools.msvc {
        Some(v) if tools.msvc_is_usable() => Ok(v.clone()),
        Some(v) => Err(format!("a newer MSVC: {v} is installed and this engine needs {}", tools.minimum.clone().unwrap_or_default())),
        None => Err("the MSVC x64 toolchain (Visual Studio or Build Tools with \"Desktop development with C++\")".into()),
    };
    let sdk = tools.windows_sdk.map(|v| format!("SDK {v}")).ok_or("a Windows 10 or 11 SDK".into());
    vec![("msvc", msvc), ("windows", sdk)]
}

/// Links `link` to the folder `target`, for tests of paths that lead out.
#[cfg(test)]
pub fn link_dir(link: &Path, target: &Path) -> std::io::Result<()> {
    let made = Command::new("cmd").args(["/c", "mklink", "/J"]).arg(link).arg(target).output()?;
    if made.status.success() {
        Ok(())
    } else {
        Err(std::io::Error::other(String::from_utf8_lossy(&made.stdout).into_owned()))
    }
}

#[cfg(test)]
pub fn remove_link_dir(link: &Path) -> std::io::Result<()> {
    fs::remove_dir(link)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn quoting_survives_spaces_quotes_and_trailing_backslashes() {
        assert_eq!(quote("plain"), "plain");
        assert_eq!(quote(r"C:\Program Files\x"), r#""C:\Program Files\x""#);
        assert_eq!(quote(r#"a"b c"#), r#""a\"b c""#);
        assert_eq!(quote(r"C:\my dir\"), r#""C:\my dir\\""#);
    }

    #[test]
    fn a_process_identity_includes_its_creation_time() {
        let me = Process::open(std::process::id()).unwrap();
        assert!(me.command_line().unwrap().contains("kismet"));
        assert!(Process::reopen(me.id).is_some());
        let reused = ProcessId { created: me.id.created + 1, ..me.id };
        assert!(Process::reopen(reused).is_none(), "a reused pid is another process");
    }

    #[test]
    fn ending_a_job_ends_the_children_and_the_exit_is_observed() {
        let job = Job::new(false).unwrap();
        let cmd = PathBuf::from(std::env::var("ComSpec").unwrap());
        let args = ["/c", "ping -n 60 127.0.0.1 >nul"].map(String::from);
        let process = job.spawn(&cmd, &args, &std::env::temp_dir()).unwrap();
        let deadline = std::time::Instant::now() + Duration::from_secs(10);
        while job.members().len() < 2 && std::time::Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(20));
        }
        let members = job.members();
        assert!(members.len() >= 2, "cmd and ping are both in the job: {members:?}");
        let child = members.iter().find(|pid| **pid != process.id.pid).and_then(|pid| Process::open(*pid)).unwrap();
        job.terminate();
        assert!(process.wait(Some(Duration::from_secs(5))), "root ended");
        assert!(child.wait(Some(Duration::from_secs(5))), "child ended with it");
        assert_eq!(process.exit_code(), 1);
    }

    #[test]
    fn a_missing_mutex_does_not_exist() {
        assert!(!mutex_exists("Local\\kismet-no-such-mutex"));
        let _held = lock_mutex("Local\\kismet-test-mutex", Duration::ZERO).unwrap().unwrap();
        assert!(mutex_exists("Local\\kismet-test-mutex"));
        let _named = lock_named("kismet-test-named", Duration::ZERO).unwrap().unwrap();
        assert!(mutex_exists("Local\\kismet-test-named"));
    }

    #[test]
    fn live_coding_mutex_matches_the_engine_source() {
        assert_eq!(
            live_coding_mutex(Path::new(r"C:\Program Files\Epic Games\UE_5.8")),
            r"Global\LiveCoding_C++Program Files+Epic Games+UE_5.8+Engine+Binaries+Win64+UnrealEditor.exe"
        );
    }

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

    #[test]
    fn an_exclusive_file_is_held_against_a_second_open() {
        let path = std::env::temp_dir().join(format!("kismet-exclusive-{}", std::process::id()));
        let first = open_exclusive(&path).unwrap();
        assert!(is_held(&open_exclusive(&path).unwrap_err()));
        drop(first);
        drop(open_exclusive(&path).unwrap());
        let _ = fs::remove_file(path);
    }
}
