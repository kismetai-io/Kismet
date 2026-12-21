//! Everything that differs between operating systems. The rest of the core uses
//! only the names below, and each system's module provides all of them:
//!
//! - processes: `ProcessId`, `Process`, `processes_named`, `kill`, `spawn_detached`
//! - `Job`: a group of processes that ends together, and lets the editor outlive
//!   the monitor when asked to
//! - windows a process shows: `window_titles`, `message_boxes`
//! - `on_console_stop`: Ctrl+C sets a `Cancel`
//! - locks between processes: `lock_named`, `open_exclusive`, `is_held`
//! - the engine: `engine_candidates`, `build_command`, `editor_exe`, `editor_cmd_exe`,
//!   `live_coding_active`, `NO_LIVE_CODING`, `toolchain_checks`, `BINARIES`, `crash_folders`, `editor_log`
//! - `home_dir`, `no_console` and `secrets`, the provider keys
//!
//! Windows is what was built and tested first. macOS is being ported: what it
//! does not do yet fails with a message that says so.

#[cfg(windows)]
mod windows;
#[cfg(windows)]
pub use windows::*;

#[cfg(target_os = "macos")]
mod macos;
#[cfg(target_os = "macos")]
pub use macos::*;

#[cfg(not(any(windows, target_os = "macos")))]
compile_error!("kismet runs on Windows and macOS");
