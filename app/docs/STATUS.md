# MVP status

Branch `app-mvp`, from `runtime-host-program` rebased on `main` (0.10.6). Nothing is pushed.

| Milestone | State |
|---|---|
| 0. Base | Done and verified |
| 1. Agent host | Done and verified |
| 2. Tools | In progress |
| 3. Headless run | Not started |
| 4. Desktop UI | Not started |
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

## Not verified, or known limits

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
