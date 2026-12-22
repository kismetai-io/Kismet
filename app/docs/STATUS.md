# MVP status

Branch `app-mvp`, from `runtime-host-program` rebased on `main` (0.10.6). Pushed to `origin/app-mvp`; no pull request is open.

| Milestone | State |
|---|---|
| 0. Base | Done and verified |
| 1. Agent host | Done and verified |
| 2. Tools | Done and verified |
| 3. Headless run | Done and verified |
| 4. Desktop UI | Done and verified |
| 5. Installer | Done and verified |

## macOS port

Branch `app-mac`, from `app-mvp`, pushed to `origin/app-mac`. Milestone 1 was done on the Windows PC. The rest is being
done on a Mac: Apple M3 Pro, 18 GB, macOS 27.2.1, Xcode 16.4, UE 5.8.4 from the launcher (no source engine).

| Milestone | State |
|---|---|
| 1. Platform layer | Done. Verified on Windows, and on this Mac |
| 2. Supervisor on macOS | Done and verified on a real editor, with the limits below |
| 3. Agent host on macOS | **Stopped: it cannot be built on this Mac.** The source was made portable and has never been compiled on a Mac |
| 4. `kismet run` on macOS | The app's side is done and verified, with a stand-in for the host. Not verified with the real host |
| 5. Desktop app on macOS | Not started. It compiles for macOS |
| 6. Both systems | CI job exists (`.github/workflows/app.yml`). Scripts and README not done |

### Done and verified on Windows (milestone 1)

On the Windows PC, with the code of milestone 1:

| Check | Result |
|---|---|
| Rust tests | 44 of 44 (43 before, and one new for the exclusive file lock) |
| clippy, Windows and `aarch64-apple-darwin` (core crate) | clean |
| `tests/run_test.py`, all cases | 8 of 8 and the key check. Cancel 0.17 s and 0.11 s |
| Window test with the **installed** app, editor on `-warp` | 13 of 13 |
| Installer: install, uninstall with `/DELETEAPPDATA` | Nothing left: no files, keys, registry entries or processes |
| UI logic tests | 13 of 13 |

The last commit ("Match an editor's project path with the system's own separator") came after those runs. On Windows it
is the same code by construction (`MAIN_SEPARATOR` is `\`), and the Rust tests passed on it; the suites above were not run
again for it.

In CI (GitHub runners, `windows-latest` and `macos-latest`, Apple silicon): both jobs pass at `9dd0fe7` (run 50884564675). clippy is
clean and the desktop crate compiles on both. Rust tests: 44 of 44 on Windows, 41 of 41 on macOS; each system runs
its own platform tests (9 on Windows, 6 on macOS). The window logic tests pass on both.

### Done and verified on the Mac

The test project is a small C++ project with this branch's plugin copied into `Plugins`. It is not in the repository.

| Check | Result |
|---|---|
| `cargo test --workspace` | First run: 40 of 41, see "Failed" below. Now 58 of 58, and 200 runs in a row without a failure |
| clippy, macOS (workspace) and Windows (core crate, cross-checked from the Mac) | clean |
| `attach` | Engine from the launcher's list, Xcode 16.4 in the range the engine accepts (15.2 to 27.9), clang, plugin, target |
| `build` | 2.9 s with nothing to do, 6.3 s after a one-line change. A clean build of project and plugin took 294 s |
| Compile, link and header tool errors | Reported with file and line from real output; the fixtures are that output |
| `launch` | Ready after 72 s the first time, 20 to 23 s after that |
| `restart`, 10 times in a row, each after a one-line `.cpp` change | 10 of 10 end in Ready with the new value in the editor's log, in two series. Times below |
| `quit` | 2.8 to 3.8 s, exit code 0, lockfile gone |
| Editor killed (`SIGKILL`) | Crashed recorded 0.1 to 0.2 s after the kill, exit code 137 |
| Fatal error in the editor | Crashed 1.5 to 1.8 s after the trigger, exit code 1, with the log of the engine's crash report |
| Monitor killed | The editor survives. The next command starts a new monitor, which records a later kill with exit code 137 |
| Editor started by hand | `build` refuses and names the pid; `attach` adopts it; `quit` then works |
| Launch after a failed build | Stops after 37 s: "waits for an answer in its message box 'Missing MacProbe Modules'" |
| `test KismetAI.Lifecycle` | 9 passed in a separate headless editor, 24 s |
| `patch` | "there is no Live Coding on macOS", exit code 1. The agent is not offered `patch_editor` |

`kismet restart`, 10 runs, seconds:

| | Median | Min | Max |
|---|---|---|---|
| Quit, until the process is gone | 3.3 | 2.4 | 4.2 |
| Build | 6.3 | 6.1 | 6.6 |
| Launch, until ready | 22.4 | 20.4 | 22.7 |
| **Total** | **32.1** | **30.5** | **32.3** |

Windows, for comparison (docs/spikes.md): quit 3.8, build 6.0, launch 12.4, total 22.4.

### The agent host on macOS (milestone 3)

`Build.sh KismetAgentHost Mac Shipping` on UE 5.8.4 from the launcher fails after 2 seconds, before it compiles anything:

```
Targets with a unique build environment cannot be built with an installed engine.
Result: Failed (RulesError)
```

This Mac has no engine built from source (`Install.ini` lists none), so the milestone stopped here, as the brief says.
Nothing of it is verified: not the build, not `host_test.py`, not the size, the start time, curl, streaming, cancel or resume.

Done without a compiler, so that a Mac with a source engine can start: `AppLink.cpp` and `Main.cpp` keep their Windows
calls inside `#if PLATFORM_WINDOWS` and get POSIX ones beside them (`dup`, `write`, `_exit`, and `SIGPIPE` ignored so that a
write to a dead app fails and does not end the host), and `agent-host/setup.sh` makes the links that `setup.ps1` makes.

### `kismet run` on macOS (milestone 4)

`tests/run_test.py` runs on both systems. What differs is in one block at its top: how a process is listed, how a run is
cancelled (Ctrl+Break, or `SIGINT`), how the editor is killed, and what the compiler calls an undeclared name (`C2065`
from MSVC; clang gives no code, so the macOS case checks the message, the file and the line).

Without the agent host the run has nothing to talk to, so the suite was run with `tests/standin_host.py` in its place: a
Python program that speaks the host's protocol and runs a plain agent loop against the fake model. **It is not the host
and shares no code with it.** What these results cover is the app's side: the protocol as the app speaks it, the app's
tools, the supervisor inside a run, cancel and resume. What they do not cover is everything the runtime does.

| Case, on macOS with the stand-in | Result |
|---|---|
| Compile error goes back as diagnostics, an editor tool says the editor is Down | pass, 14 s |
| Edit C++, build, restart, use the new class from an editor tool, in one run | pass, 52 s |
| Editor killed in mid-run, the run goes on and brings it back | pass, 33 s |
| Cancel stops a streaming answer | pass, 0.07 s |
| Cancel stops a build, no compiler and no Building state left | pass, 0.09 s |
| App killed during a build, `--resume` continues the session, no host left | pass, 10 s |
| Paths outside the project, a busy project, an unknown session | pass |
| A refused key | pass |
| The key is in no file and no output | pass |

There are no Live Coding cases in this suite on either system.

### How macOS differs, and what was built for it

- **Engines.** The launcher lists what it installed in `~/Library/Application Support/Epic/UnrealEngineLauncher/LauncherInstalled.dat`;
  an engine is the entry named `UE_<version>`. Builds from source are registered in `.../Epic/UnrealEngine/Install.ini`
  under `[Installations]`, by GUID. Both are read as the engine reads them (`DesktopPlatformBase.cpp`, `DesktopPlatformMac.cpp`).
  Only the launcher's list was tried: this Mac has no source build.
- **Xcode.** UBT takes the Xcode that `xcode-select -p` names and reads its version from the `Info.plist` beside the
  Developer folder. `attach` does the same and compares with `MinVersion` and `MaxVersion` in the engine's `Apple_SDK.json`.
  The Command Line Tools alone are reported as "not a full Xcode". A second check runs the toolchain's `clang++`.
- **Diagnostics.** clang prints `file:line:column: error: message`, with no code; a warning's code is its flag (`-Wunused-variable`).
  Apple's linker spreads an undefined symbol over several lines: it is reported with the object file, code `ld`, and the symbol.
- **The editor's helpers are not in its process group.** The engine starts every process in a group of its own
  (`MacPlatformProcess.cpp`: `POSIX_SPAWN_SETPGROUP`), so a group alone holds none of them. The macOS job now also follows
  what its members start, by looking at the process table five times a second, and it finds the crash reporter by the crash
  folder in its command line. The Zen server, its crash handler and the trace server are left alone by name: all editors
  share them, and they end by themselves. This answers decision 3: a process group was not enough.
- **A pid is reused at once.** macOS gives a pid that has just become free to the next process. The first version of the
  job ended "the group" by its number, and a finished job could so end a stranger that got the number: it killed the
  processes of other tests about once in 60 runs of the suite. A member is now known by pid and start time, the group
  counts as the job's only while a known process is in it, and the guard is retired when nothing of the job is left.
- **Processes are started one at a time.** macOS has no `pipe2`, so a pipe is open in every process that is forked
  in the moment between its making and its marking. Such a process kept a guard's pipe open, and the guard never saw its
  owner end. Every start in the macOS layer now takes one lock.
- **A job that must end with kismet has a guard.** A process group survives its owner. A `kill_on_close` job starts a small
  `/bin/sh` that waits on a pipe from kismet and ends the group when the pipe closes. Builds, test editors and the agent
  host use it.
- **Exit codes of an adopted editor are known** (decision 4). A kqueue with `NOTE_EXITSTATUS` gives the status of a process
  that is not a child, to anyone who may signal it. The monitor must be watching when the editor ends; an editor that ended
  while no monitor ran still reads as 0, and the lockfile decides.
- **Logs and crash reports are not in the project.** The editor's log is `~/Library/Logs/Unreal Engine/<Project>Editor/<Project>.log`.
  An installed engine writes crash reports of all projects to `~/Library/Application Support/Epic/UnrealEngine/<version>/Saved/Crashes/CrashReport-UE-<Project>-pid-<pid>-<id>`.
  `status` shows the report whose folder names the editor's pid.
- **The crash reporter holds the plugin's port.** It is started by the crashing editor and inherits its listening socket,
  so the next editor's plugin cannot bind 8323 while the reporter's window is open, gives up after 120 s, and `launch`
  waited its full timeout. The monitor now ends the reporter as soon as a later command accepts the crash or starts an
  editor, and after 60 s otherwise, as on Windows. On Windows nothing changed.
- **The message box at launch** is an `NSAlert` on a Mac. Windows of other programs cannot be listed without the Screen
  Recording permission, so it is recognised by the editor's log, which ends with "Incompatible or missing module" while the
  alert is open. No other dialog is recognised: see "Open".

### Failed, and what was done

- **Two more tests failed now and then** (about 1 run in 60, and only with the whole suite running): a job's fresh process
  was killed at once, or a guard did not end its group. Both were real faults in the macOS job, see "A pid is reused at
  once" and "Processes are started one at a time" above. After the fixes: 0 failures in 200 runs of the suite. The tests were
  not weakened; one got a second half, and one was added.
- **CI failed on the push of milestone 2**, macOS job, lint: the runner's Rust (1.100) has a clippy rule that the Rust
  on this Mac (1.95) did not have. Fixed, and this Mac now has the runner's version.
- **One Rust test failed on the first run here**, about one run in five: a file lock that had just been released still read
  as held. `flock` belongs to the open file, and a child that another thread forked shares it until its `exec`. A lock is
  now believed to be held only after 100 ms. The test is unchanged.
- **The first build of the test project failed.** The plugin was a symbolic link, and Unreal Build Accelerator refuses to
  write through one ("dir not populated"). The test project has a copy of the plugin. A project with a linked plugin needs
  `-NoUBA -NoUBALocal`, which `kismet build` does not pass.
- **An adopted editor's kill was first recorded with exit code 0.** A large process is a zombie for a moment before its exit
  is announced, and the status was given up too early. It is now waited for.
- **A relaunch after a real crash hung for 10 minutes**: the crash reporter and the port, above.
- macOS CI first failed to compile the desktop crate: Tauri needs `desktop/icons/icon.png` there. The PNG was taken out of
  the existing `icon.ico`.
- macOS CI then failed 2 tests with Windows paths as input. One showed a real fault in the project matcher. Fixed, and the
  inputs are split by system. No test was removed.

### Open, or not verified

- **Dialogs of a running editor are not named.** On Windows a command that gets no answer lists the editor's window titles.
  On macOS that needs the Screen Recording permission, which was not asked for, so the message ends without the list.
- **ShaderCompileWorker was never seen** on this Mac, also with `-DDC-ForceMemoryCache`. That a job ends processes its
  members started in other groups is tested with a stand-in and with the real crash reporter, not with a shader worker.
- **"User closes the window" was not tried**: nothing here can click, and asking the editor to quit through System Events
  needs a permission. The same code path as `quit` (exit code 0, no lockfile) reads as Down.
- A port held by another program, or by the crash reporter of an editor kismet never watched, still makes `launch` wait
  for its timeout.
- Source engines: lookup and crash folder are written from the engine source and not tried.
- `SIGTERM` does not end the engine's crash reporter. kismet uses `SIGKILL`.

### Rerun on Windows: every change to code Windows uses

From milestone 1:

- `src/win.rs` is `src/platform/windows/mod.rs`, and `src/secrets.rs` is `src/platform/windows/secrets.rs`. Code unchanged.
- Moved into `platform/windows` with the same values and order: engine lookup (HKLM, HKCU `Builds`, beside the project,
  Program Files), the MSVC and SDK check and its messages, `Build.bat` with `Win64 Development` and `VSLANG=1033`, the
  editor and `UnrealEditor-Cmd.exe` paths, the Live Coding mutex, `CREATE_NO_WINDOW`, `%USERPROFILE%`.
- `Job::add_child` became `Job::spawn_child`: start, then put in the job, in that order as before. A failure to put the
  process in the job now carries "cannot start <exe>" for the test and host commands.
- The state file's mutex has the same name, `Local\kismet-<hash>`, built in two parts.
- `run.lock` and `command.lock` open through `platform::open_exclusive`, with the same `share_mode(0)`.
- The agent host lookup builds the same file names from `BINARIES` and `EXE_SUFFIX`.
- The project matcher uses `MAIN_SEPARATOR` where it had `\`.
- `windows-sys` is a Windows-only dependency. `libc` is a macOS-only one.
- New: `desktop/icons/icon.png` (not used on Windows) and `.github/workflows/app.yml`.

From milestone 2:

- `src/diagnostics.rs`: a location may now be `file:line:column` (clang), a message may end in a `[-W...]` flag, and
  lines of Apple's linker are read. MSVC and UHT lines take the same path as before; the Windows fixtures and tests are unchanged.
- `src/editor.rs`: `crash_log` takes the editor's pid and asks `platform::crash_folders` and `platform::editor_log`. On
  Windows those return `Saved\Crashes` and `Saved\Logs\<Project>.log`, as before. A report folder that names a pid
  (`-pid-<n>-`) is used only for that pid; Windows folders name none.
- `src/monitor.rs`: `end_children` may stop waiting for the crash reporter early, only where
  `platform::CRASH_REPORTER_HOLDS_PORT` is true. It is false on Windows.
- `src/commands.rs`: `patch` fails first where `platform::NO_LIVE_CODING` says why. It is `None` on Windows.
- `src/tools.rs`: the tool list and the instructions are built by functions. On Windows `instructions()` returns the same
  text and `specs()` the same nine tools; a test checks both. `run.rs` calls `tools::instructions()`.
- New constants and functions in `platform/windows`: `NO_LIVE_CODING`, `CRASH_REPORTER_HOLDS_PORT`, `crash_folders`, `editor_log`.
- `agent-host/Source`: the Windows calls are inside `#if PLATFORM_WINDOWS`, unchanged. This must be rebuilt and `host_test.py` rerun.

Checked from the Mac: `cargo check` and clippy for `x86_64-pc-windows-msvc` pass for the core crate. They do not work for the
desktop crate (its resource compiler is missing here), so that crate's Windows build is checked by CI only.

### Decisions to review

1. **Milestone 1 on Windows.** The prompt was written for a Mac; that PC is Windows. Doing the refactor there let the
   Windows suites run on it.
2. **The brief's blanks were filled from the machine.** The Mac's details were read, not asked for. A new test project was
   made outside the repository. The line about a test key was not resolved, so no real provider was called.
3. **A job on macOS follows processes, it does not contain them.** Something that starts between two looks and outlives
   its parent by less than 200 ms can be missed, and a process could hide by starting a session and losing its parent first.
   macOS has nothing like a job object for programs that are not sandboxed. See "How macOS differs".
4. **Shared engine services are kept by name**: `zenserver`, `crashpad_handler`, `UnrealTraceServer`. A new engine version
   may add one, and the job would end it with the editor. It would be started again by the next editor.
5. **The guard is `/bin/sh`**, not a second copy of kismet, so that the library needs no program of its own.
6. **The crash reporter is ended early on macOS** when someone moves on, which can cut off a person who is typing a
   description into its window.
7. **A lock on macOS is believed to be held only after 100 ms.** A refusal ("another kismet command is running") comes
   that much later.
8. **The test editor on macOS is the editor itself.** There is no `UnrealEditor-Cmd` on a Mac.
9. **CI uses action tags, as `main` does.** The unmerged branch `ci/pin-actions` would pin them to commit SHAs.
10. **Tests split by system.** Inputs only one system reads as paths run on that system only, with `cfg` in the test code.
11. **The linker's diagnostics have the code `ld`**, and clang errors have none. The model sees an empty `code`.

## Done when

| Condition | True? | Evidence, all from the final code |
|---|---|---|
| `kismet run` passes the restart case and the four failure cases | Yes | `tests/run_test.py`: all 8 cases and the key check in one pass |
| The desktop app does the same run from its window, editor on `-warp` | Yes | `desktop/test/window_test.mjs`, with the **installed** app: 13 of 13 |
| The installer installs, runs and uninstalls on this PC | Yes | See milestone 5 |
| The plugin suite and the Rust tests pass | Yes | Plugin: 1,327 of 1,327. Rust: 43 of 43. UI logic: 13 of 13. Agent host: 11 of 11, also on the packaged files |

Every model answer in these tests came from a scripted fake server. No real provider was called.

## Verified

**0. Base.** The rebase had no conflicts. Plugin suite: 1,321 of 1,321 passed (143 with warnings). Rust: 30 of 30.

**1. Agent host.** `agent-host/host_test.py`: 11 of 11 cases pass in Development and Shipping: streaming, app and
editor tool calls, follow-up message, resume in a new process, resume after the host was killed with a call open
(the call is not repeated), cancel while streaming and while a tool runs (under 1 s each), `retry-after` of 6 s
honoured, dropped connection, refused key, app gone in mid-run, nothing left on disk. The host is 11 MB in Shipping.
Plugin suite with the runtime changes: 1,326 of 1,326.
The crash reporter folder is written by the engine at startup and deleted by the host right after. A file system
watcher saw both, in both builds.

**2. Tools** and **3. Headless run.** One commit, because they share the crate and were tested together. 43 Rust tests.
`tests/run_test.py` runs `kismet run` with a scripted fake model against a real C++ project and a real windowed editor
on `-warp`. All 8 cases pass:

| Case | Evidence |
|---|---|
| Restart | One run writes a class, edits the `.cpp`, quits, builds and restarts the editor, creates a Blueprint of the new class through the plugin, reads it back and saves it. Before the restart the editor did not know the class. |
| Compile error | `C2065` reaches the model with file and line. It fixes the file and builds. An editor tool in between gets `EDITOR_NOT_READY`, "is Down". |
| Editor killed | The run goes on, the model is told "is Crashed", and `restart_editor` brings the editor back. |
| App killed | Killed during a build. No host is left. `kismet run --resume` continues the same session, and the lost build is not passed off as a success. |
| Cancel | 0.2 s while streaming, 0.1 s during a build, and no compiler is left. |
| Refusals | Files outside the project, a second run for the same project, an unknown session. |
| Refused key | The run fails with the provider's reason. |
| Key leak | The key is in no file and no output. |

**4. Desktop UI.** Tauri 2 with WebView2, over the same core as the command line. 13 of 13 tests of the UI logic pass.
`desktop/test/window_test.mjs` clicks and types in the real window, with a real project, an editor on `-warp` and the fake model.
All 13 checks pass. Screenshots: [screens](screens).

| Check | Evidence |
|---|---|
| Attach | A wrong path is refused. A file can be chosen in the Windows file dialog. The six checks are listed. |
| Settings | The key goes to Credential Manager, is never sent back to the window, is in no file, and can be deleted. |
| The run of milestone 3 | Launch button, two new C++ files, `C2065` shown with file and line, fix, restart, a Blueprint of the new class, saved. 104 s. |
| Stop | 0.2 s while an answer streams. |
| Resume | The app was ended and opened again. The editor was still Ready, the session with its diagnostic was there, and it went on. |
| Retried attempt | The text of a dropped attempt leaves the screen and only the second one stays. |
| Unsaved work | Quit names the unsaved asset and asks. Discard then quits. |

The test found three faults, all fixed:

- **A run could end because something else read its session file.** The plugin's journal could not be appended to while another
  program had it open, and the window's session list reads those files. The plugin now lets others read, and tries for up to 1 s
  when one blocks it. The new automation test fails with the old code.
- **After a failed build the editor starts with a message box ("Missing ... Modules"), and `launch` waited up to 30 minutes.**
  It now stops after 30 s and names the box.
- A run that left an asset unsaved ended with no reason given. `kismet run` and the window now name the assets.

**5. Installer.** `desktop/installer.ps1` builds `Kismet_0.1.0_x64-setup.exe`, 7.3 MB, per user, unsigned, no auto-update. It was
installed, used and uninstalled in silent mode (`/S`), from a normal user shell, with the registry and profile folders listed before and after:

| Case | Result |
|---|---|
| Install | No administrator rights. Files in `%LOCALAPPDATA%\Kismet`, shortcuts on the desktop and in the Start menu, an entry in the list of apps. |
| Use | The installed app passed the whole window test with its own `kismet.exe` and agent host. |
| Uninstall while the app is open and an editor runs | Both programs are closed and all files are gone. The editor keeps running. |
| Install again | The project and the running editor are found again. |
| Install over the open app | The app is closed and updated. It stays closed until it is opened again. |
| Uninstall with `/DELETEAPPDATA` | Nothing is left outside the project. |

A plain uninstall leaves the attached project and settings (`%USERPROFILE%\.kismet-app`), provider keys in Credential Manager,
the window's browser data (`%LOCALAPPDATA%\dev.kismet.desktop`), `HKCU\Software\kismet`, and `Saved/KismetAI` in projects.
The first uninstall also left an empty folder that the engine makes for the agent host. The host now removes it itself.
No user name or computer name is in the packaged programs. The agent host contains paths of the engine folder it was built from.

## Failed, and what was done

- **Live Coding cannot start on this PC, and then the editor hangs when it quits.** The engine's `LiveCodingConsole.exe` crashes
  on a PC without a GPU ("Microsoft Basic Render Driver"), also when started by hand, and it takes no `-warp`. The editor
  waits for it forever in its last shutdown step. So `patch_editor` is not verified with this engine build. The hang is an engine
  fault, but it blocked every restart, so `kismet` now ends such a process: see decision 7.

## Not verified, or known limits

- **A run can end as `uncertain` although its goal was reached.** The plugin's runtime says so when an edit failed without
  evidence of its effect, such as a Blueprint of a class that is not compiled yet. That rule was not changed. `kismet run` then exits with 1.
- The window was not tried on a PC with a GPU, with more than one monitor, or with a screen reader.
- Closing the window during a run stops the run. The session can be resumed. This was tested with `kismet run`, not with the window.
- The text of an answer that was stopped is not in the session file, so it is gone when the session is opened again.
- "Save and go on" was not clicked by the test, only "Discard changes".
- The installer's pages were not clicked through, only `/S` was used. It was not tried on a PC without WebView2, without the
  Visual C++ runtime, or on Windows 10 or 11 (this PC runs Windows Server 2025). SmartScreen will warn, because it is unsigned.
- `run_tests` as an agent tool has only its refusal tested. `kismet test`, which it calls, was tested in the spikes.
- `retry-after` needs curl 7.83 or later. With an older one the runtime uses its own delay, as before.

## Decisions to review

1. **Only the branch is pushed.** It went to `origin/app-mvp` after the work was finished. There is no pull request and nothing is merged into `main`.
2. **No real provider call.** The brief's test key line was also unfilled. All model calls use a fake server.
3. **The runtime got a seam for tools the hosting program adds** (`GetHostTools`). Without it the loop refuses any
   tool name that is not in the plugin's registry. The other way, adding app tools to the registry, would have shown them
   to the plugin's own users.
4. **`retry-after` is capped at 120 s**, so a run never looks hung for longer.
5. **An editor call refused because the editor is down may be sent again unchanged.** The runtime normally skips a
   repeated failed call, which would have blocked the same call after a restart.
6. **The protocol does not carry the plugin's "some operations failed" flag.** MCP drops it, so the host reads it back
   from the result's own counters. A separate field in the MCP answer would be cleaner, but changes a public contract.
7. **An editor that hangs after an accepted quit is ended after 60 s**, counted from when the plugin has shut down. By then
   unsaved work was saved or discarded as asked. The command's output says that it happened.
8. **The model cannot discard unsaved work.** `restart_editor` can save, or is refused. Only a person can discard.
9. **A run takes a permission grant in the editor** to create and edit assets under `/Game`, for at most 12 hours, and gives it back at
   the end. That is what the plugin's own panel may do. Deleting assets is not included.
10. **`Saved/KismetAI` cannot be read by the agent's file tools**, because it holds tokens and other conversations.
11. **The plugin's journal writer was changed** (its own commit), because the fault ended runs. It affects the plugin's own panel too.
12. **The window can be opened with a debugging port**, only when `KISMET_DESKTOP_DEBUG_PORT` is set. The window test needs it. A program
    that can set this variable already runs as the same user.
13. **Milestones 2 and 3 share one commit.** They were tested together.
14. **Check the license before this installer is published.** The agent host contains compiled Unreal Engine code. Whether it may be
    given to people outside an Unreal project depends on Epic's license. That was not decided here.
15. **The Visual C++ runtime files are shipped beside the programs**, so the installer needs no administrator rights. Windows Update
    does not update these copies.
16. **Installing and uninstalling end the editor monitor** (`kismet.exe`), because its file is in use. The editor is not touched, and the app
    watches it again after the next start.
17. **Uninstalling keeps the stored provider keys** unless the person chooses to delete the app's data. `kismet forget` deletes them too.
