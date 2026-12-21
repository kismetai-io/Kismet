# kismet

Runs an Unreal Editor and an AI agent from outside the editor, so work on a project survives the editor
closing and reopening. One run can edit C++, build, restart the editor and work on Blueprints.

There are two ways in over the same core: the command line `kismet`, and the desktop app in `desktop/`.

```
kismet attach <uproject> [--config-dir DIR]   check engine, toolchain and plugin; adopt a running editor
kismet status [--watch]                       state, pid, port, plugin version, unsaved assets
kismet build                                  full UBT build; needs the editor closed
kismet launch [--timeout S] [-- ARGS]         start the editor and wait until it is ready
kismet quit [--save | --discard]              quit and wait until the process is gone
kismet restart [--save | --discard]           quit, build, launch
kismet patch                                  compile C++ changes into the running editor
kismet test [filter]                          automation tests in a separate headless editor
kismet run "<prompt>" [-- ARGS]               run the agent; ARGS go to the editors it starts
kismet run --resume[=SESSION] ["<prompt>"]    continue the latest run, or that session
kismet forget                                 delete the app's settings and stored provider keys
```

`--json` prints one object per line: `transition`, `diagnostic`, `note`, for `attach` one `check` per
requirement, for `run` also the host's events ([docs/protocol.md](docs/protocol.md)), and a final `result`.
The exit code is 0 only when the command did what it says.

States: `Down`, `Building`, `Launching`, `Ready`, `Crashed`. The rules are in `src/machine.rs`.

## How it works

- The KismetAI plugin writes `Saved/KismetAI/editor.lock.json` with its pid and port, and serves
  `/api/v1/editor/health`, `/quit` and `/live_coding`.
- `launch` starts a background `kismet monitor`, which starts the editor in a job object and waits
  for it. It records the exit at any time, and ends what the editor left running.
- If the monitor dies, the editor keeps running, because it can hold unsaved work. The next command
  starts a new monitor.
- State and logs are in `<Project>/Saved/KismetAI/supervisor`. The attached project is in
  `%USERPROFILE%\.kismet-app`, or in `KISMET_APP_HOME`.

## Agent runs

`kismet run` takes `--provider`, `--model`, `--base-url` and `--read-only`. Without them it uses the settings of the
desktop app (`settings.json` in the app's folder). The key comes from `KISMET_API_KEY`, or from Windows Credential Manager,
where the desktop app stores it as `KismetApp/<provider>`. Ctrl+C stops the run, and the session can be resumed.

The agent has two kinds of tools:

- **Editor tools** are the plugin's own. The app calls them over the plugin's `/mcp` route, found through the lockfile. For a
  run it takes a grant to create and edit assets under `/Game`, and gives it back at the end. Without a running editor the model
  gets `EDITOR_NOT_READY` with the editor's state, and the run goes on.
- **App tools** are `read_file`, `search_files`, `edit_file`, `write_file`, `build_project`, `restart_editor`, `patch_editor`,
  `run_tests` and `editor_status` (`src/tools.rs`). Files outside the project folder are refused, also through links.
  `restart_editor` can save unsaved assets but never discards them: that is a person's decision.

## Desktop app

`desktop/` is a Tauri 2 window. Its page is plain HTML and JavaScript in `desktop/ui`, with no build step.

```
cargo build --release --workspace             kismet-desktop.exe, with kismet.exe beside it
node --test desktop/test/model.test.mjs       what the window shows, without a window
node desktop/test/window_test.mjs target\release\kismet-desktop.exe <host .uproject> <new folder>
```

The last one drives the real window against a real editor and `tests/fake_model.py`. Screenshots: [docs/screens](docs/screens).

## Installer

```
powershell -ExecutionPolicy Bypass -File desktop\installer.ps1      target\release\bundle\nsis\Kismet_<version>_x64-setup.exe
```

It needs the agent host built in Shipping first (below), Node for the Tauri CLI, and the Visual C++ tools. The installer is
for one user, needs no administrator rights, is not signed, and does not update itself. It holds the desktop app, `kismet.exe`, the agent
host and the Visual C++ runtime. WebView2 is downloaded only when Windows does not have it. `/S` installs without questions.

Uninstalling closes the app and the monitor (`kismet.exe`) but not the editor. It leaves:

| Left behind | Removed by "Delete the application data" (`/DELETEAPPDATA` with `/S`) |
|---|---|
| `%USERPROFILE%\.kismet-app`: the attached project and the settings | yes |
| Provider keys in Windows Credential Manager, `KismetApp/<provider>` | yes |
| `%LOCALAPPDATA%\dev.kismet.desktop`: the window's browser data | yes |
| `HKCU\Software\kismet`: the install folder and language | yes |
| `<Project>\Saved\KismetAI`: sessions, state and logs | no, it belongs to the project |

`kismet forget` does the first two without uninstalling.

## Agent host

`agent-host/` is an Unreal Program that runs the plugin's agent loop without an editor. The app starts it
as a child process. The protocol is in [docs/protocol.md](docs/protocol.md). To build and test it:

```
powershell agent-host\setup.ps1
<engine>\Engine\Build\BatchFiles\Build.bat KismetAgentHost Win64 Shipping -Project=<full path>\agent-host\KismetAgentHost.uproject -WaitMutex
python agent-host\host_test.py agent-host\Binaries\Win64\KismetAgentHost-Win64-Shipping.exe <empty folder>
```

The test needs no key and no network: `tests/fake_model.py` stands in for the provider.

## Development

Code that differs between operating systems is in `src/platform`: `windows` and `macos` give the same names, chosen with
`cfg`, and nothing else in the core names a system. The app is built and tested on Windows. The macOS side compiles and
passes its unit tests; the rest of the port is tracked in [docs/STATUS.md](docs/STATUS.md#macos-port).

`cargo test` needs no Unreal Engine, on Windows or macOS. CI runs it on both (`.github/workflows/app.yml`). `tests/run_test.py` runs `kismet run` against a real project and editor, with the fake
model: restart, compile error, killed editor, killed app and resume, and cancel. The diagnostic fixtures in `tests/fixtures` are real UBT output
with the user name replaced. For editors used in development pass `--config-dir`, so they stay out of `~/.kismet`.

Measurements and design consequences: [docs/spikes.md](docs/spikes.md).
