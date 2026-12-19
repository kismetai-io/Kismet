//! The Win32 calls the supervisor needs, behind safe functions.

use crate::cancel::Cancel;
use anyhow::{bail, Result};
use std::ffi::{c_void, OsStr};
use std::io::Error;
use std::os::windows::ffi::{OsStrExt, OsStringExt};
use std::path::{Path, PathBuf};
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

    pub fn add_child(&self, child: &std::process::Child) -> Result<()> {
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
pub fn lock_mutex(name: &str, timeout: Duration) -> Result<Option<MutexGuard>> {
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

pub fn mutex_exists(name: &str) -> bool {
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
pub enum Hive {
    CurrentUser,
    LocalMachine,
}

pub fn registry_path(hive: Hive, key: &str, value: &str) -> Option<PathBuf> {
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
    }
}
