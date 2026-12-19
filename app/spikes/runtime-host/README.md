# Runtime host

Runs one scripted model turn through the plugin's `KismetAIRuntime` outside the editor. Background
and results: [spike 1](../../docs/spikes.md#1-runtime-hosting).

`game` builds on a launcher engine. `program` needs a source engine: UBT refuses Program targets on an
installed one. It also needs Python on PATH, to compile the plugin's `Config` files in.

Link the plugin into both projects first, in PowerShell:

```
./setup.ps1
```

Then build with the source engine's own UBT. The full editor is not needed:

```
<engine>\Setup.bat
<engine>\Engine\Build\BatchFiles\Build.bat RuntimeHost Win64 Development -Project=<full path>\program\RuntimeHost.uproject -WaitMutex
```

Build `Shipping` as well. The exes are in `program\Binaries\Win64`. Set `KISMET_CONFIG_DIR` to an empty
folder before running one, or it uses your own Kismet settings.

It passes when it prints `RUNTIME_HOST ok=1` and `config=1` and exits with code 0:

| Exit code | Meaning |
|---|---|
| 0 | The turn ran and used its `Config` files |
| 1 | The turn failed |
| 2 | The turn ran, but without its `Config` files |

A Program target does not load the KismetAI plugin, so the runtime cannot find `Config` on disk.
`setup.ps1` writes `program\.embed-config`, which compiles the files in. Set it to `0` to see the
failure: the turn still says `ok=1`, with no prompt, tools, models or providers. UBT tracks this file,
but not the `KISMETAI_EMBED_CONFIG` variable.

The Shipping exe runs alone in an empty folder. It needs the VC++ runtime.

## Model calls

`live_test.py` runs the exe with the runtime's real `curl.exe` client against `fake_model_server.py`, a
local stand-in for Anthropic. It needs no key and no outside network:

```
python live_test.py program\Binaries\Win64\RuntimeHost-Win64-Shipping.exe <empty work folder>
```

It covers streaming, a tool call, cancel, resume in a new process, a rate limit, a dropped connection, an
overloaded server and a bad key. `LiveTurn.h` lists the arguments, and can also use a real key from a file.
