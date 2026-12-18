# KismetAI

KismetAI lets an AI agent inspect, create and edit Unreal Engine Blueprint graphs.
It runs in the editor and checks changes by compiling and inspecting the result.

The plugin source is Apache-2.0 licensed. Configure your own supported provider to
run locally without a Kismet account. Model requests use your own provider
credentials and connection. An optional account adds bug reports from the editor and diagnostics sharing.
Kismet does not provide hosted inference or model quota. Provider charges are
handled by your provider; there is no Kismet checkout.

## Start

1. Install Unreal Engine and its platform compiler.
2. Put this `KismetAI` folder at `<YourProject>/Plugins/KismetAI`.
3. Build the project's Editor target, then open **Tools → Kismet**.
4. Configure a provider in the panel and make a small request on a test Blueprint.

See [INSTALL.md](INSTALL.md) for build commands.
Keep your project in source control and review generated edits.

### Gemini 4 cost estimates

The bundled Standard rates are in USD per million tokens, checked December 14, 2026.
Google supports implicit caching only, so there is no cache-write charge on Google direct.

- Gemini 4 Carbon: $4 input, $20 output, $0.20 cache read.
- Gemini 4 Neon: $3 input, $15 output, $0.15 cache read.
- Gemini 4 Hydrogen: $1.50 input, $7.50 output, $0.075 cache read.

Gemini 4 Argon is deprecated. From December 15, 2026 Google routes `gemini-4-argon` to
Gemini 4 Carbon at Carbon's rates, which match Argon's. Kismet no longer lists it, but a saved
Argon selection still runs. The `gemini` alias now selects Carbon.
[Google pricing](https://aistudio.google.com/docs/pricing),
[deprecations](https://aistudio.google.com/docs/deprecations)

Through OpenRouter, Kismet uses the rates reported by a successful Models API refresh and the
bundled rates until then.

### Local models

A local server sends nothing while it reads the prompt, which can take many minutes on a slow
machine. The panel says so while it waits. Kismet gives up after 60 minutes without output and
sends the request once more. To change the limit, set `local_idle_timeout_seconds` (60 to 86400)
in `~/.kismet/settings.json` and restart the editor.

Ollama cuts a prompt that is longer than the context window it loaded the model with. Kismet's
instructions and tools need about 24,000 tokens before your first message, so give Ollama a
larger window if the panel warns you, for example `OLLAMA_CONTEXT_LENGTH=65536 ollama serve`.

## Development

The editor adapter lives in `Source/KismetAI`, the provider-neutral runtime in
`Source/KismetAIRuntime`, and graph layout in `Source/KismetLayoutCore`.
Configuration and embedded panel UI are in `Config`.

See CONTRIBUTING.md for tests and module boundaries and SECURITY.md for reports
(both at the root of <https://github.com/kismetai-io/Kismet>, and beside this
file in release archives), and [NOTICE.md](NOTICE.md) for third-party
terms. Unreal Engine is a separate dependency and is not covered by our license.

## Source archive

Install Python 3 and gitleaks, then run:

```sh
python3 Scripts/package_source.py /tmp/KismetAI-source.zip
```

The exporter includes source, configuration, public documentation and notices.
It excludes Git history, development projects, local data and engine binaries,
and scans the exact archive input for secrets. Review Epic's distribution terms
before publishing editor-tool source or compiled packages.
