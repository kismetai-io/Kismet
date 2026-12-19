# Agent host protocol

The app (Rust) starts `KismetAgentHost.exe` as a child process and talks to it over stdin and stdout.
Each message is one JSON object on one line, UTF-8, ending in `\n`. The host runs the agent loop and the
model calls. It has no tools of its own: every tool call goes to the app, and the app answers it.

Version: **1**. The app must refuse a host whose `hello` has another version.

The host ends when its stdin closes, so it cannot outlive the app. Nothing but protocol lines goes to
stdout. The engine's log goes to stderr.

## App to host

| `type` | Fields | Meaning |
|---|---|---|
| `init` | `project`, `sessions_dir`, `plugin_version`, `tools`, `instructions` | Once, first. `project` is the .uproject path. `tools` is the app's own tool list, below. |
| `start` | `run`, `message`, `config`, `session?`, `read_only?` | Start a run. With `session`, continue that conversation, also in a new process. |
| `message` | `run`, `message`, `config?` | Another user message in this process's current session. Same as `start` with that session. |
| `cancel` | `run` | Stop the run. It still ends with one `finished`. |
| `tool_result` | `call`, `result`, `error_code?`, `not_started?` | The answer to a `tool_call`. |
| `shutdown` | | Stop any run and exit. |

`run` is an id the app makes. One run at a time: a second `start` gets `rejected`.

`config`: `provider` (a profile id from `providers.json`), `model`, `api_key`, `base_url?`, `max_steps?`,
`max_retries?`, `effort?`. The key is sent only here. It is never an argument, an environment variable or
part of an event.

An app tool: `{"name", "description", "input_schema", "mutates"}`. `mutates` tools are refused in a
read-only run, and a successful one counts as progress. A name the runtime already uses is an error in
`init`.

`result` is the text the model sees. An error is `<tool_use_error>{"success":false,"error":{…}}</tool_use_error>`,
the form the runtime's prompt teaches. `not_started` says that nothing ran, so the same call may be sent again.

## Host to app

| `event` | Fields | Meaning |
|---|---|---|
| `hello` | `protocol`, `config_ok`, `models`, `providers`, `tools` | First line. `config_ok` false: the exe was built without its Config files. |
| `ready` | `plugin_version` | `init` was accepted. |
| `started` | `run`, `session` | The run has a session on disk. |
| `agent` | `run`, `type`, `data` | A runtime event, unchanged. The types are below. |
| `tool_call` | `run`, `call`, `origin`, `name`, `arguments` | Run this tool and answer with `tool_result`. `origin` is `editor` or `app`. |
| `tool_cancel` | `call` | The run no longer waits for this call. Stop it if possible. An answer is ignored. |
| `finished` | `run`, `session`, `outcome`, `text`, `error?` | The run is over. Exactly one per accepted `start` or `message`. |
| `rejected` | `run?`, `code`, `message` | The message was not acted on. |

`outcome` is the runtime's: `completed`, `waiting_for_user`, `cancelled`, `failed`, `partial`, `uncertain`.

### Runtime events the app uses

| `type` | Use |
|---|---|
| `attempt_start` | A model attempt begins. |
| `text_delta` | `text`, provisional until its attempt ends. |
| `attempt_end` | `status`. Anything but `completed`: drop the text of this `attempt_id`. |
| `tool_call`, `tool_result` | One row per call, joined by `tool_use_id`. |
| `error`, `done` | How the run ended. `finished` follows. |

Others (`context_budget`, `token_stats`, `todos`, …) are passed on and may be ignored.

## Rules

- A `tool_call` is answered once, in any order relative to other messages. The runtime makes one call at a time.
- After `cancel`, the host sends `tool_cancel` for a call in progress and does not wait for its answer. The
  call is recorded as having an unknown effect, because it may have finished.
- If the app dies, the host exits with the run unfinished. The next `start` with that `session` resumes from
  the journal. A call without a recorded result is shown to the model as unrecorded, and is not repeated.
- Sessions are the runtime's journals, `<sessions_dir>/<session>.jsonl`.
