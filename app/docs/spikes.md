# Spikes

Measured on 2026-12-18 and 19 with UE 5.8.4 (launcher install), MSVC 14.44, Windows 11,
20 cores, 32 GB. Plugin: branch `app-lifecycle-routes`, from 0.10.5.

The Program target in spike 1 was measured on 2026-12-19 on a second PC: UE 5.8.4 built from source,
MSVC 14.44, Windows Server 2025, 16 cores, 32 GB, no GPU.

| Spike | Answer |
|---|---|
| 1. Runtime hosting | Yes, as a Program target: one 10.9 MB exe, 0.19 s. Building it needs a source engine; running it does not. |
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

- **Program target: works.** The runtime module needed no change to build or run. It prints `ok=1 config=1` and exits with
  code 0 in Development and Shipping.
- **Game target: works too**, on an installed engine. The turn must run before the engine loads content
  (module phase `PostConfigInit`), because full startup without cooked content asserts in
  `FBufferReaderBase::Serialize`.

| | Program, Shipping | Program, Development | Game, Shipping | Game, Development |
|---|---|---|---|---|
| exe | 10.9 MB | 24.5 MB | 102 MB | 223 MB |
| Engine DLLs to ship | none | 0.1 MB (`tbbmalloc.dll`) | 21 MB | 21 MB |
| Start to exit, median of 10 | 0.19 s | 0.22 s | not measured | 2.1 s |
| Clean build | 53 s | 62 s | not measured | not measured |
| Build after touching one runtime file | 22 s | 18 s | not measured | not measured |

The two targets ran on different PCs, so the sizes compare directly and the times only roughly. The
first Program run after a build took 0.24 s (Shipping) and 0.46 s (Development).

**Outside the engine.** The Shipping exe, copied alone to an empty folder outside the engine and the
repo, passes and writes no files next to itself. The engine's path is compiled into it, so a second copy
had that path overwritten to imitate a PC without the engine: it passes too. UBT lists `tbb12.dll`,
`tbbmalloc.dll` and `dbghelp.dll` as dependencies, but the turn needs none of them. The exe does import
the VC++ runtime, which was installed on this PC.

Each run leaves a new folder with a `CrashReportClient.ini` under
`%LOCALAPPDATA%\RuntimeHost\Saved\Config\CrashReportClient`. The app has to turn this off or clean it up.

**Config files.** A Program target does not load the KismetAI plugin, so every `IPluginManager` lookup
finds nothing. Without embedding, all 12 prompt, tool, model and provider files are missing and the turn
still says `ok=1`, so the host now reports what it used:

| | Models | Providers | System prompt | Tools sent |
|---|---|---|---|---|
| Not embedded | 0 | 0 | 0 characters | 0 |
| Embedded | 89 | 28 | 55,473 characters | 13 |

Embedding fixes all of them. From the source, it does not fix the plugin version, which comes from the `.uplugin`:
telemetry, sign-in and API error reports send it empty, and the skill check uses its fallback `0.9.1`.
The app has to supply it.

**What had to be fixed.** Development compiled unmodified. The rest is in the spike project:

| Problem | Fix |
|---|---|
| Shipping: `embed_config.py missing at ...\program\Scripts\embed_config.py` | `setup.ps1` links `Scripts` |
| Development found no Config files | `setup.ps1` writes `.embed-config`, which UBT tracks |
| `RequestEngineExit("done")` failed an engine check (the reason must be longer than 4 characters) and cost 0.8 s | A longer reason |
| Shipping does not log | The host prints its result, and exits with 2 if Config is missing |

**Linked modules.** Core, CoreUObject, KismetAIRuntime, HTTP, SSL, Sockets, NetCommon, EventLoop, Json,
Projects, TraceLog, AutoRTFM, CorePreciseFP, BuildSettings and mimalloc, with OpenSSL and libcurl as
libraries. No Engine, rendering, audio or Slate. `bBuildWithEditorOnlyData` is on by default for Program
targets and brought in DerivedDataCache, Zen and the analytics modules; turning it off took Shipping from
12.6 to 10.9 MB.

The largest parts of the Shipping exe, from its link map (in memory, so the total is above the file size):

| Part | MB | Can it go? |
|---|---|---|
| Core | 2.5 | No |
| CoreUObject | 2.4 | Only if the runtime stops depending on it |
| OpenSSL | 2.3 | No: the runtime and the engine's HTTP use it |
| KismetAIRuntime | 1.5 | 0.65 MB of it is `ui.html`, the editor panel page, which a host does not need |
| libcurl and nghttp2 | 0.7 | Only with the engine's HTTP, which sign-in and telemetry use |
| Oodle | 0.6 | Not tried |
| libpas | 0.6 | Not tried |
| mimalloc | 0.5 | Not tried |

The program project also builds and passes from a clean checkout by following its README, on an engine
whose editor had already been built.

**Model calls.** `live_test.py` runs the host with the runtime's real `curl.exe` client against a fake
Anthropic server on the same PC. The run is on a worker thread while the main thread ticks. All eight cases
pass in Shipping and Development:

| Case | Result |
|---|---|
| Streamed answer | First text after 0.14 s of a 3.7 s answer |
| Tool call | Two requests; the answer uses the (canned) tool result |
| Cancel while streaming | Returns in 0.09 s, and the server sees the connection close |
| Resume in a new process | The model gets the earlier conversation |
| Rate limited once | Retries and completes |
| Connection dropped in mid-answer | Retries and completes |
| Overloaded, bad key | Fails with a clear error event, after one retry and none |

- **This found a bug in the runtime, now fixed.** Text never streamed on Windows: the runtime opened the
  response file without write sharing, Windows refused while `curl` was writing it, and the whole answer
  came in one burst at the end (first text at 3.54 s). The editor plugin uses the same code. With the fix
  the plugin's automation suite passes on the source engine: 1,303 of 1,303.
- **Still open: `retry-after` is ignored.** The client cannot see the header through `curl`. Told to wait 1 s,
  it retried after about 0.6 s.
- After a dropped connection the text starts again from the beginning. The UI has to discard the first
  attempt when a new `attempt_start` arrives.

**Not tested.** A successful call to a real provider (a made-up key got the expected 401 from Anthropic over
HTTPS), sign-in and telemetry (engine HTTP), and a PC that never had the engine.

**Consequence.** The ways to host the loop:

1. **Program target.** Small, starts at once, and uses the plugin's own runtime source. The cost is a
   source engine on the build machine: a GitHub account linked to Epic, and about a minute per clean
   build. The full editor is not needed.
2. **Game target.** Builds on a launcher engine. The cost is over 120 MB and an engine that is stopped
   halfway through startup, which Epic does not support as a way to run.
3. **Port the loop to Rust.** A second implementation of about 50 runtime source files to keep in step
   with the plugin. At 10.9 MB there is little size left to win.

**Recommendation: the Program target.** Keep the Game target as the fallback for building without a
source engine. Check Epic's license terms for shipping a program built from engine source before release.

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

## macOS (Apple M3 Pro, macOS 27.2, Xcode 16.4, UE 5.8.4 from the launcher)

**Agent host: not built, so not measured.** `Build.sh KismetAgentHost Mac Shipping -project=...` stops in 2 seconds:

```
Targets with a unique build environment cannot be built with an installed engine.
Result: Failed (RulesError)
```

A Program target needs an engine built from source, and this Mac has none. The host's size and start time on macOS are
unknown, and `host_test.py` was not run there.

**Restart cycle**, 10 of 10, each after a one-line `.cpp` change, medians in seconds: quit 3.4, build 6.4, launch 22.3,
total 31.9 (Windows: 3.8, 6.0, 12.4, 22.4). The launch is the difference. Why was not looked into.

**What the port ran into**, each with its fix in `src/platform/macos`:

- There is no job object. A job is a process group, plus what its members started, found by parent and start time.
- A pid is reused at once, so a pid or a group number alone names nobody. Members are pid and start time.
- `fork` in a program with several threads can die before `exec` on macOS 27 (`_notify_fork_child` in the crash report).
  Every process is started with `posix_spawn`.
- There is no `pipe2`, so processes are started one at a time; otherwise a pipe leaks into a stranger.
- A lock (`flock`) can be refused for the moment in which a forked child still holds a copy of the file.
- The engine's crash reporter keeps the editor's listening port, and `SIGTERM` does not end it.
- The box "Missing <Project> Modules" is an `NSAlert`. Without the Screen Recording permission it is found in the
  editor's log, not on screen.
- There is no `UnrealEditor-Cmd` and no Live Coding.
- In a Mac editor, the engine's own file reader locks a file against writers (`flock`), whatever `bAllowWrite` says.
