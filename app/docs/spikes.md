# Spikes

Measured on 2026-12-18 and 19 with UE 5.8.4 (launcher install), MSVC 14.44, Windows 11,
20 cores, 32 GB. Plugin: branch `app-lifecycle-routes`, from 0.10.5.

| Spike | Answer |
|---|---|
| 1. Runtime hosting | Not as a Program target without a source engine. A Game target works: 102 MB Shipping. |
| 2. Live Coding trigger | Yes, with success, "no changes" and compiler errors. |
| 3. Readiness and quit | Yes, with no dialog. An engine dialog that is already open stops every route. |
| 4. Restart cycle | Median 22.4 s: quit 3.8, build 6.0, launch to ready 12.4. |

## 1. Runtime hosting

**Question.** Can `KismetAIRuntime` be built as a standalone Program target and run one scripted
model turn outside the editor?

**What ran.** `spikes/runtime-host`: two small projects that use the plugin's unmodified runtime
module through a junction (`setup.ps1` creates it). The turn is the real `FKismetAIAgent` with the
test suite's scripted model client: no network, no key.

**Result.**

- **Program target: refused by UBT, for two separate reasons.**
  - Default: `Targets with a unique build environment cannot be built with an installed engine.`
  - With a shared environment forced:
    `Program targets are not currently supported from this engine distribution.`
  - Config cannot change the second one. `InstalledPlatformInfo.cs` reads a `Program` entry as `Game`.
  - So a Program target needs a source engine. None is installed here, so its size was not measured.
- **Game target: builds on the installed engine and runs the turn.**
  `ok=1 answer='Scripted turn complete.' model_calls=1`, events `session_start, attempt_start,
  token_stats, attempt_end, done`. The turn took 23 ms and the whole process 2.1 s.
- The turn must run before the engine loads content (module phase `PostConfigInit`). Full engine
  startup without cooked content asserts in `FBufferReaderBase::Serialize`.

| Game target | exe | DLLs listed in the .target file |
|---|---|---|
| Development | 223 MB | 21 MB |
| Shipping | 102 MB | 21 MB |

Shipping does not log, so its evidence that the turn passed is exit code 0.

The 21 MB are DirectX, Aftermath, audio and TBB. The exe imports several of them at load time, so
they ship with it although the runtime uses none. It also needs the VC++ runtime.

**Consequence.** The runtime does not depend on the editor, and that is now proven by running it.
Three ways to host the loop:

1. **A source engine in the app's build pipeline only.** Gives a true Program target, without
   Engine, rendering or audio. Users still need only the launcher engine. The size is unknown until
   someone builds it.
2. **The Game target.** Works today. The cost is about 100 MB and an engine that is stopped halfway
   through startup, which Epic does not support as a way to run.
3. **Port the loop to Rust.** Smallest result, and a second implementation of about 50 runtime
   source files to keep in step with the plugin.

Recommendation: 1, and 2 as the fallback that is known to work. Build the Program target on a source
engine before deciding, because its size and startup time are the missing numbers.

## 2. Live Coding trigger

**Question.** Can a plugin route start a compile through `ILiveCodingModule` and return success or
the compiler errors?

**What ran.** `POST /api/v1/editor/live_coding` in a windowed editor, on a function in the project
module that logs its value every second.

**Result.**

| Step | Answer | Time | Running code |
|---|---|---|---|
| No source change | 200 `no_changes` | 3.8 s | 1 |
| `return 1` to `return 42` | 200 `patched` | 7.5 s | 42 |
| Undeclared identifier | 422 with `SupervisorProbe.cpp(8,9): error C2065` | 4.2 s | still 42 |
| Fixed | 200 `patched` | about 7 s | 43 |

What the API does not give, from the 5.8 source:

- `Compile(None, &Result)` returns `InProgress` and nothing reports the outcome later.
  `OnPatchComplete` fires only when a patch loaded.
- `Compile(WaitForCompletion, &Result)` returns the outcome but holds the game thread behind a
  progress dialog, so no route could answer during it.
- The compiler text goes to the Live Coding console window only.

The route therefore starts the compile asynchronously, reads the outcome from `LogLiveCoding`, and
reads the errors from UBT's log (`%LOCALAPPDATA%\UnrealBuildTool\Log.txt` for an installed engine).
The log strings are the same in UE 5.6 to 5.9. If no known line appears, the answer is
`LIVE_CODING_RESULT_UNKNOWN`, never success. Health kept answering during a compile.

**Consequence.** Patch for function bodies, restart for the rest. The session is active from editor
start on this machine, and UBT then refuses every build that uses the same engine, for any project:
`Unable to build while Live Coding is active`. `kismet build` checks the same mutex first.

## 3. Readiness and quit

**Question.** Is there a health route that means "ready", and a route that saves everything and
quits, and does either block on a dialog in a windowed editor?

**What ran.** `/api/v1/status` already existed but answers before assets are loaded, so two routes
were added: `GET /api/v1/editor/health` and `POST /api/v1/editor/quit`.

**Result.**

- Health over a launch: lockfile at 15.2 s with 503 `waiting=[asset_registry]`, 200 at 15.7 s.
- Quit with unsaved work: 409 `UNSAVED_PACKAGES` with the names; nothing changes.
- Quit with `save`: answered in 0.3 s, process gone after 6.1 s, exit code 0, asset on disk,
  lockfile removed, no dialog. `discard` is the same without the file.
- A level that was never saved needs a name, which takes a dialog. `save` refuses it with
  `UNSAVEABLE_PACKAGES` before writing anything. Covered by an automation test only.
- **A dialog that is already open stops every route, health included.** The engine's modal loop ticks
  Slate and not the core ticker that the HTTP server runs on.

Quit uses `QUIT_EDITOR`, not `CLOSE_SLATE_MAINFRAME`. The second one asks about unsaved packages and
can ask for confirmation.

**Consequence.** The supervisor must look from outside: when health does not answer it lists the
editor's window titles (`Open windows: 'Message', ...`). It probes for 10 s before a quit or a patch.
Without that probe, `quit` waited 300 s behind a dialog.

## 4. Restart cycle time

**Question.** How long do quit, an incremental build after a one-line change, relaunch and time to
ready take?

**What ran.** `kismet restart` 10 times in a row, each after a one-line `.cpp` change in the project
module, with nothing else running. Each run was checked for exit code 0, state Ready, and the new
value in the editor's log. 10 of 10 passed.

| Seconds | Median | Min | Max |
|---|---|---|---|
| Quit, until the process is gone | 3.8 | 2.9 | 5.8 |
| Build | 6.0 | 5.7 | 6.6 |
| Launch, until ready | 12.4 | 12.1 | 13.5 |
| **Total** | **22.4** | **21.4** | **24.9** |

Single runs outside the series: a one-file change in the plugin's editor module built in 8.1 s and
restarted in 24.1 s. A change to `KismetAIModule.h` took 141 s to build.

**Consequence.** A restart costs about three times a patch (7 to 8 s). These numbers are a floor: the
project has one level and one Blueprint, and launch time grows with content.

## Supervisor behaviour proven on a real editor

| Case | Result |
|---|---|
| Kill, as Task Manager does | Crashed recorded 0.37 s after the kill, seen by `status` within 2.3 s |
| Fatal error in the editor | Crashed, with the log in `Saved\Crashes\UECC-...` |
| Monitor process killed | Editor survives; the next command starts a new monitor |
| Editor started by hand | `build` refuses and names the pid; `attach` adopts it |
| User closes the window | Down, not Crashed |
| Compile error | Exit code 1, `SupervisorProbe.cpp(34): error C2065` |

## Environment notes

Things about Windows and UE that the next person will meet too.

- **An engine can be registered in two places.** A launcher install may be missing from HKLM
  `SOFTWARE\EpicGames\Unreal Engine\<version>` and listed only under HKCU
  `SOFTWARE\Epic Games\Unreal Engine\Builds`, the place for source builds. Check both.
- **The MSVC folder name is not the compiler version.** Folder 14.44.35207 held compiler
  14.44.35227. UE 5.8 bans compilers up to 14.44.35210, so a check by folder name would be wrong.
- **Memory limits parallel compiles.** With 32 GB nearly full, UBA killed and retried compiles.
- **Every editor start writes a new `server_token`.** Two editors that share a config folder lock
  out each other's clients. `kismet test` uses its own folder and port for this reason. Two projects
  open at once with the default folder have the problem today.
- **A running monitor locks `kismet.exe`.** It cannot be overwritten while an editor runs, but it can
  be renamed. The installer has to handle this.
- **`zenserver.exe` is shared by all editors** and starts outside the supervisor's job object on
  purpose, so the job allows breakaway.
- **The engine may ask "are you sure?" when the window is closed.** The supervisor reports the dialog.
- **After a crash the editor can open a "Restore Packages" dialog at startup** if it has autosaves.
  This comes from the engine source and was not seen. `kismet launch -- -AutoDeclinePackageRecovery`
  skips it and drops the recovery data.
- **A PC without a GPU** can run a windowed editor on Windows' software renderer:
  `kismet launch -- -warp`. Launch, patch and quit were tested this way.
- **The spike 1 builds take 6.2 GB** under `spikes/runtime-host` (git-ignored).
