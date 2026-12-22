#!/usr/bin/env python3
"""A stand-in for the agent host. It is NOT the agent host and has none of the plugin's runtime.

It speaks docs/protocol.md and a plain agent loop against Anthropic's /v1/messages, so that the app's
side of a run (tools, supervisor, cancel, resume) can be tried where the real host cannot be built: a
Program target needs an engine built from source. A result with this program says nothing about the
real host. Point the app at it with KISMET_AGENT_HOST. Standard library only.

An answer that breaks off is asked for again, twice at most. What it leaves out: other retries, context management, read-only runs, the runtime's own tools except the list of
steps (update_todos), its checks on a result, and every provider but one. Its token numbers are what the provider reported, without a cost.
"""
import http.client
import json
import os
import sys
import threading
import urllib.error
import urllib.request
import uuid
from pathlib import Path

UNRECORDED = ('<tool_use_error>{"success":false,"error":{"error_code":"RESULT_NOT_RECORDED","message":'
              '"No result was recorded for this call. It may have finished or partly finished; check before repeating it."}}'
              "</tool_use_error>")
out_lock = threading.Lock()
protocol_out = os.fdopen(os.dup(1), "w", encoding="utf-8", newline="\n")
os.dup2(2, 1)


def send(event, **fields):
    with out_lock:
        try:
            protocol_out.write(json.dumps({"event": event, **fields}) + "\n")
            protocol_out.flush()
        except OSError:
            os._exit(0)


class Run:
    def __init__(self, host, message):
        self.host, self.id, self.config = host, message["run"], message.get("config") or {}
        self.cancelled = threading.Event()
        self.answers, self.waiting, self.call = {}, threading.Condition(), None
        self.session = message.get("session") or str(uuid.uuid4())
        self.journal = Path(host.sessions) / f"{self.session}.jsonl"
        self.messages = []
        self.unsaved = []
        self.usage, self.turn = {}, 0
        self.prompt = message.get("message") or ""

    def record(self, **entry):
        self.journal.parent.mkdir(parents=True, exist_ok=True)
        with open(self.journal, "a", encoding="utf-8") as file:
            file.write(json.dumps(entry) + "\n")

    def load(self):
        """The conversation so far, as messages for the model."""
        open_calls = []
        for line in self.journal.read_text(encoding="utf-8").splitlines():
            try:
                entry = json.loads(line)
            except ValueError:
                continue
            if entry.get("type") == "user_message":
                self.messages.append({"role": "user", "content": entry["content"]})
            elif entry.get("type") == "assistant_message":
                self.messages.append({"role": "assistant", "content": entry["content"]})
                open_calls = [b["id"] for b in entry["content"] if b.get("type") == "tool_use"]
            elif entry.get("type") == "tool_result_message":
                self.messages.append({"role": "user", "content": [{"type": "tool_result", **r} for r in entry["results"]]})
                open_calls = []
        if open_calls:
            self.results([{"tool_use_id": call, "content": UNRECORDED, "is_error": True} for call in open_calls], "unrecorded")

    def results(self, results, status):
        self.record(type="tool_result_message", status=status, results=results)
        self.messages.append({"role": "user", "content": [{"type": "tool_result", **r} for r in results]})

    def agent(self, kind, **data):
        send("agent", run=self.id, type=kind, data=data)

    def finish(self, outcome, text="", error=None):
        fields = {"run": self.id, "session": self.session, "outcome": outcome, "text": text}
        if error:
            fields["error"] = {"message": error}
            self.record(type="error", message=error)
            self.agent("error", message=error)
        self.agent("done", outcome=outcome)
        self.host.run = None
        send("finished", **fields)

    def ask_model(self, attempt):
        """(text, tool calls) of one answer. None when cancelled."""
        body = {"model": self.config.get("model"), "max_tokens": 8192, "stream": True, "system": self.host.instructions,
                "messages": self.messages, "tools": [{k: t[k] for k in ("name", "description", "input_schema")} for t in self.host.tools]}
        request = urllib.request.Request(self.config.get("base_url", "").rstrip("/") + "/v1/messages", json.dumps(body).encode(), {
            "content-type": "application/json", "x-api-key": self.config.get("api_key", ""), "anthropic-version": "2023-06-01"})
        text, calls, block = "", [], None
        with urllib.request.urlopen(request, timeout=120) as response:
            for raw in response:
                if self.cancelled.is_set():
                    return None
                if not raw.startswith(b"data:"):
                    continue
                event = json.loads(raw[5:])
                self.usage.update({k: v for k, v in (event.get("usage") or event.get("message", {}).get("usage") or {}).items() if v})
                if event["type"] == "content_block_start":
                    block = dict(event["content_block"], json="")
                elif event["type"] == "content_block_delta" and event["delta"]["type"] == "text_delta":
                    text += event["delta"]["text"]
                    self.agent("text_delta", text=event["delta"]["text"], attempt_id=attempt)
                elif event["type"] == "content_block_delta" and event["delta"]["type"] == "input_json_delta":
                    block["json"] += event["delta"]["partial_json"]
                elif event["type"] == "content_block_stop" and block and block["type"] == "tool_use":
                    calls.append({"type": "tool_use", "id": block["id"], "name": block["name"], "input": json.loads(block["json"] or "{}")})
                elif event["type"] == "message_stop":
                    self.count_tokens()
                    return text, calls
        raise OSError("the answer ended early")

    def count_tokens(self):
        """What the runtime reports after each answer, as an event and in the journal."""
        self.turn += 1
        used, written = self.usage.get("input_tokens", 0), self.usage.get("output_tokens", 0)
        stats = {"input": used, "output": written, "cost_basis": "unavailable", "turn": self.turn, "context_used": used + written}
        self.agent("token_stats", **stats)
        self.record(type="token_stats", **stats)

    def use_tool(self, call):
        """The app's answer to one call. None when cancelled."""
        self.agent("tool_call", tool_use_id=call["id"], tool=call["name"], args=call["input"])
        if call["name"] == "update_todos":  # The runtime keeps this one itself.
            self.agent("tool_result", tool_use_id=call["id"], result='{"success":true}', is_error=False)
            return {"tool_use_id": call["id"], "content": '{"success":true}', "is_error": False}
        origin = "app" if any(t["name"] == call["name"] for t in self.host.tools) else "editor"
        with self.waiting:
            self.call = f"c{len(self.messages)}-{call['id'][-6:]}"
            send("tool_call", run=self.id, call=self.call, origin=origin, name=call["name"], arguments=call["input"])
            while self.call not in self.answers and not self.cancelled.is_set():
                self.waiting.wait(0.02)
            if self.call not in self.answers:
                send("tool_cancel", call=self.call)
                return None
            answer = self.answers.pop(self.call)
        failed = bool(answer.get("error_code")) or answer["result"].lstrip().startswith("<tool_use_error>")
        self.note_saving(answer["result"])
        self.agent("tool_result", tool_use_id=call["id"], result=answer["result"], is_error=failed)
        return {"tool_use_id": call["id"], "content": answer["result"], "is_error": failed}

    def note_saving(self, result):
        """The plugin's results say which package an edit left unsaved, and which a save wrote."""
        try:
            outcome = json.loads(result)["data"]["outcome"]
            package, saved = outcome["package"], outcome["save_status"] == "saved"
        except (ValueError, KeyError, TypeError):
            return
        if saved and package in self.unsaved:
            self.unsaved.remove(package)
        elif not saved and outcome.get("applied_in_memory") and package not in self.unsaved:
            self.unsaved.append(package)

    def work(self):
        try:
            if self.journal.exists():
                self.load()
            else:
                self.record(type="session_start", model=self.config.get("model"))
            send("started", run=self.id, session=self.session)
            if self.prompt:
                self.record(type="user_message", content=self.prompt)
                self.messages.append({"role": "user", "content": self.prompt})
            broken = 0
            for attempt in range(1, 200):
                self.agent("attempt_start", attempt_id=attempt)
                try:
                    answer = self.ask_model(attempt)
                except urllib.error.HTTPError:
                    raise
                except (OSError, http.client.HTTPException):
                    broken += 1
                    if broken > 2:
                        raise
                    self.agent("attempt_end", attempt_id=attempt, status="failed")
                    continue
                if answer is None:
                    self.agent("attempt_end", attempt_id=attempt, status="aborted")
                    return self.finish("cancelled")
                self.agent("attempt_end", attempt_id=attempt, status="completed")
                text, calls = answer
                content = ([{"type": "text", "text": text}] if text else []) + calls
                self.record(type="assistant_message", content=content)
                self.messages.append({"role": "assistant", "content": content})
                if not calls:
                    if self.unsaved:
                        self.agent("completion", completion_summary={"unsaved_packages": self.unsaved})
                    return self.finish("partial" if self.unsaved else "completed", text)
                results = []
                for call in calls:
                    result = self.use_tool(call)
                    if result is None:
                        return self.finish("cancelled")
                    results.append(result)
                self.results(results, "succeeded")
            self.finish("failed", error="too many steps")
        except urllib.error.HTTPError as error:
            detail = error.read().decode("utf-8", "replace")
            try:
                detail = json.loads(detail)["error"]["message"]
            except (ValueError, KeyError, TypeError):
                pass
            self.finish("failed", error=f"the provider answered {error.code}: {detail}")
        except Exception as error:  # A run always ends with one `finished`.
            self.finish("failed", error=f"{type(error).__name__}: {error}")


class Host:
    def __init__(self):
        self.run, self.tools, self.instructions, self.sessions = None, [], "", ""

    def handle(self, message):
        kind = message.get("type")
        if kind == "init":
            self.tools, self.instructions, self.sessions = message["tools"], message.get("instructions", ""), message["sessions_dir"]
            send("ready", plugin_version=message.get("plugin_version", ""))
        elif kind in ("start", "message"):
            if self.run:
                return send("rejected", run=message.get("run"), code="RUN_ACTIVE", message="A run is active")
            session = message.get("session")
            if session and not (Path(self.sessions) / f"{session}.jsonl").is_file():
                return send("rejected", run=message.get("run"), code="NO_SESSION", message=f"Session {session} does not exist")
            self.run = Run(self, message)
            threading.Thread(target=self.run.work, daemon=True).start()
        elif kind == "cancel" and self.run:
            self.run.cancelled.set()
        elif kind == "tool_result" and self.run:
            with self.run.waiting:
                if message.get("call") == self.run.call:
                    self.run.answers[message["call"]] = message
                    self.run.waiting.notify_all()
        elif kind == "shutdown":
            os._exit(0)


def main():
    host = Host()
    send("hello", protocol=1, config_ok=True, models=[], providers=["anthropic"], tools=[], stand_in=True)
    for line in sys.stdin.buffer:
        if line.strip():
            host.handle(json.loads(line))
    os._exit(0)


if __name__ == "__main__":
    main()
