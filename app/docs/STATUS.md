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
