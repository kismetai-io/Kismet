# MVP status

Branch `app-mvp`, from `runtime-host-program` rebased on `main` (0.10.6). Nothing is pushed.

| Milestone | State |
|---|---|
| 0. Base | Done and verified |
| 1. Agent host | Done and verified |
| 2. Tools | Done and verified |
| 3. Headless run | Done and verified |
| 4. Desktop UI | In progress |
| 5. Installer | Not started |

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

## Failed, and what was done

- **Live Coding cannot start on this PC, and then the editor hangs when it quits.** The engine's `LiveCodingConsole.exe` crashes
  on a PC without a GPU ("Microsoft Basic Render Driver"), also when started by hand, and it takes no `-warp`. The editor
  waits for it forever in its last shutdown step. So `patch_editor` is not verified with this engine build. The hang is an engine
  fault, but it blocked every restart, so `kismet` now ends such a process: see decision 7.

## Not verified, or known limits

- **A run can end as `uncertain` although its goal was reached.** The plugin's runtime says so when an edit failed without
  evidence of its effect, such as a Blueprint of a class that is not compiled yet. That rule was not changed. `kismet run` then exits with 1.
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
