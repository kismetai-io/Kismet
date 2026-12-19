# MVP status

Branch `app-mvp`, from `runtime-host-program` rebased on `main` (0.10.6). Nothing is pushed.

| Milestone | State |
|---|---|
| 0. Base | Done and verified |
| 1. Agent host | Done and verified |
| 2. Tools | Done and verified |
| 3. Headless run | Done and verified |
| 4. Desktop UI | Done and verified |
| 5. Installer | In progress |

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
- `run_tests` as an agent tool has only its refusal tested. `kismet test`, which it calls, was tested in the spikes.
- `retry-after` needs curl 7.83 or later. With an older one the runtime uses its own delay, as before.

## Decisions to review

1. **Nothing is pushed.** The brief's push rule was an unfilled either/or, so the safe half was taken.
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
