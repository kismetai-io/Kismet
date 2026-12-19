# Runtime host

Runs one scripted model turn through the plugin's `KismetAIRuntime` outside the editor. Background
and results: [spike 1](../../docs/spikes.md#1-runtime-hosting).

`game` builds on a launcher engine. `program` needs a source engine, and **has never been compiled**:
UBT refused the target before reaching its code, so expect to fix something.

Link the plugin into both projects first, in PowerShell:

```
./setup.ps1
```

Then build with the source engine's own UBT. The full editor is not needed:

```
<engine>\Setup.bat
<engine>\Engine\Build\BatchFiles\Build.bat RuntimeHost Win64 Development -Project=<full path>\program\RuntimeHost.uproject -WaitMutex
```

Build `Shipping` as well. Run the Development exe: it passes when it logs `RUNTIME_HOST ok=1` and
exits with code 0.

To report: does it build unmodified, exe size and DLLs for both configurations, seconds from start to
exit, and build time. The Game target to compare with: 102 MB Shipping plus 21 MB of DLLs, 2.1 s.

A Program target does not load the KismetAI plugin, so the runtime's lookups of its `Config` folder
through `IPluginManager` find nothing. Whether a turn needs those files is part of the question.
