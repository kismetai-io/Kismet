# kismet

Runs an Unreal Editor from outside it, so work on a project survives the editor closing and
reopening. This is the headless part: no agent loop and no UI yet.

```
kismet attach <uproject> [--config-dir DIR]   check engine, toolchain and plugin; adopt a running editor
kismet status [--watch]                       state, pid, port, plugin version, unsaved assets
kismet build                                  full UBT build; needs the editor closed
kismet launch [--timeout S] [-- ARGS]         start the editor and wait until it is ready
kismet quit [--save | --discard]              quit and wait until the process is gone
kismet restart [--save | --discard]           quit, build, launch
kismet patch                                  compile C++ changes into the running editor
kismet test [filter]                          automation tests in a separate headless editor
```

`--json` prints one object per line: `transition`, `diagnostic`, `note` and a final `result`.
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

`cargo test` needs no Unreal Engine. The diagnostic fixtures in `tests/fixtures` are real UBT output
with the user name replaced. For editors used in development pass `--config-dir`, so they stay out of `~/.kismet`.

Measurements and design consequences: [docs/spikes.md](docs/spikes.md).
