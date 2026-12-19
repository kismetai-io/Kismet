#!/usr/bin/env python3
"""Drives the agent host over its protocol, against tests/fake_model.py. No key and no outside network.

Usage: host_test.py <KismetAgentHost exe> <empty work folder>
"""
import atexit
import json
import os
import queue
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

exe, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
work.mkdir(parents=True)
in_place = exe
# Run a copy, as an installed app would: beside its project file the engine finds its own config, and
# then keeps its files elsewhere.
(work / "bin").mkdir()
for file in [exe, *exe.parent.glob("*.dll")]:
    shutil.copy(file, work / "bin")
exe = work / "bin" / exe.name
KEY = "sk-fake-do-not-leak-4711"
env = dict(os.environ, KISMET_CONFIG_DIR=str(work / "config"), KISMET_TELEMETRY_DISABLE="1", KISMET_DIAGNOSTICS_DISABLE="1",
           KISMETAI_TRANSPORT_SCRATCH_ROOT=str(work / "scratch"))
project = work / "Some Project" / "Some.uproject"
project.parent.mkdir()
project.write_text("{}")
(project.parent / "AGENTS.md").write_text("PROJECT RULE 42", encoding="utf-8")
sessions = project.parent / "Saved" / "KismetAI" / "sessions"
requests_log = work / "requests.jsonl"
server = subprocess.Popen([sys.executable, str(Path(__file__).parents[1] / "tests" / "fake_model.py"), "0", str(requests_log)],
                          stdout=subprocess.PIPE, text=True)
atexit.register(server.kill)
base = "http://" + server.stdout.readline().split()[-1]
TOOLS = [{"name": "read_file", "description": "Read a file", "mutates": False,
          "input_schema": {"type": "object", "properties": {"path": {"type": "string"}}}},
         {"name": "build_project", "description": "Build", "mutates": True, "input_schema": {"type": "object"}}]
output = []   # every line any host printed
failed = []
hosts = []
kept = []   # a finished session, for the resume case


def requests(mode="ok"):
    lines = requests_log.read_text(encoding="utf-8").splitlines() if requests_log.exists() else []
    return [r for r in map(json.loads, lines) if r["mode"] == mode]


class Host:
    def __init__(self, init=True, program=None):
        self.process = subprocess.Popen([str(program or exe)], cwd=work, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                        stderr=open(work / "host.log", "ab"))
        hosts.append(self)
        self.events = queue.Queue()
        self.seen = []
        threading.Thread(target=self.read, daemon=True).start()
        self.hello = self.until("hello")
        if init:
            self.send(type="init", project=str(project), sessions_dir=str(sessions), plugin_version="9.8.7",
                      tools=TOOLS, instructions="APP INSTRUCTIONS")
            self.ready = self.until("ready")

    def read(self):
        for raw in self.process.stdout:
            line = raw.decode("utf-8", "replace")
            output.append(line)
            try:
                self.events.put(json.loads(line))
            except ValueError:
                self.events.put({"event": "NOT JSON", "line": line})
        self.events.put({"event": "EOF"})

    def send(self, **message):
        self.raw(json.dumps(message, ensure_ascii=False))

    def raw(self, line):
        self.process.stdin.write(line.encode() + b"\n")
        self.process.stdin.flush()

    def until(self, event, timeout=60, **fields):
        deadline = time.monotonic() + timeout
        while True:
            message = self.events.get(timeout=max(0.01, deadline - time.monotonic()))
            self.seen.append(message)
            if message["event"] == event and all(message.get(k) == v for k, v in fields.items()):
                return message
            if message["event"] == "NOT JSON":
                raise AssertionError(f"not a protocol line: {message['line']!r}")
            if message["event"] == "EOF":
                raise AssertionError(f"the host ended while the test waited for {event}")

    def start(self, run, script, mode="ok", **more):
        text = script if isinstance(script, str) else "SCRIPT: " + json.dumps(script, ensure_ascii=False)
        self.send(type=more.pop("type", "start"), run=run, message=text, **more,
                  config={"provider": "anthropic", "model": "claude-sonnet-4-6", "api_key": KEY, "base_url": f"{base}/{mode}"})

    def close(self):
        start = time.monotonic()
        self.process.stdin.close()
        code = self.process.wait(10)
        return code, time.monotonic() - start


def case(function):
    start = time.perf_counter()
    try:
        function()
        print(f"PASS {function.__doc__} ({time.perf_counter() - start:.1f} s)", flush=True)
    except Exception as error:
        failed.append(function.__doc__)
        for host in hosts:
            host.process.kill()
        print(f"FAIL {function.__doc__}: {type(error).__name__} {error}", flush=True)
    return function


def expect(condition, what):
    if not condition:
        raise AssertionError(what)


def leftovers():
    """Files and folders the engine keeps for this program, wherever it runs from."""
    roots = [Path(os.environ["LOCALAPPDATA"]) / "KismetAgentHost", work / "bin", project.parent / "Saved" / "Config",
             in_place.parents[2] / "Saved"]
    return {str(p) for root in roots if root.exists() for p in (root, *root.rglob("*"))}


before = leftovers()


@case
def greets():
    "says hello, and refuses bad messages without ending"
    h = Host(init=False)
    expect(h.hello["protocol"] == 1 and h.hello["config_ok"] and h.hello["tools"] > 20, h.hello)
    h.start("r0", [{"text": "x"}])
    expect(h.until("rejected")["code"] == "not_initialized", "start before init")
    h.raw("not json")
    expect(h.until("rejected")["code"] == "bad_message", "not json")
    h.send(type="init", project=str(project), sessions_dir=str(sessions), tools=[{"name": "read_blueprint"}])
    expect(h.until("rejected")["code"] == "bad_init", "a taken tool name")
    h.send(type="init", project=str(project), sessions_dir=str(sessions), plugin_version="9.8.7", tools=TOOLS)
    h.until("ready")
    for bad, code in (("../../x", "bad_session"), ("no-such-session", "bad_session")):
        h.start("r1", [{"text": "x"}], session=bad)
        expect(h.until("rejected")["code"] == code, bad)
    code, seconds = h.close()
    expect(code == 0 and seconds < 3, f"exit {code} after {seconds:.1f} s")


@case
def tools_and_followup():
    "streams, calls app and editor tools, and continues the conversation"
    h = Host()
    expect(h.ready["plugin_version"] == "9.8.7", h.ready)
    h.start("r1", [{"tool": "read_file", "input": {"path": "Zażółć.cpp"}},
                   {"tool": "read_blueprint", "input": {"blueprint": "/Game/BP_Door"}, "expect": "ключ-7"},
                   {"text": "Angle is $1 grados, señor", "expect": r"angle.{1,4}(137\.5)"}])
    session = h.until("started")["session"]
    call = h.until("tool_call")
    expect((call["origin"], call["name"], call["arguments"]) == ("app", "read_file", {"path": "Zażółć.cpp"}), call)
    h.send(type="tool_result", call=call["call"], result="// ключ-7")
    call = h.until("tool_call")
    expect((call["origin"], call["arguments"]) == ("editor", {"blueprint": "/Game/BP_Door"}), call)
    h.start("r2", [{"text": "x"}])
    expect(h.until("rejected")["code"] == "busy", "a second run")
    h.send(type="tool_result", call=call["call"], result='{"success":true,"data":{"angle":137.5}}')
    end = h.until("finished")
    expect(end["outcome"] == "completed" and end["text"] == "Angle is 137.5 grados, señor", end)
    expect((sessions / f"{session}.jsonl").is_file(), "no journal in the project")
    request = requests()[-1]
    expect("APP INSTRUCTIONS" in request["system"], "app instructions missing")
    expect({"read_file", "read_blueprint"} <= set(request["tools"]), request["tools"])
    h.start("r3", [{"text": "again"}], type="message")
    end = h.until("finished")
    expect(end["session"] == session and end["text"] == "again", end)
    expect(requests()[-1]["messages"] > request["messages"], "the follow-up lost the history")
    h.close()
    kept.append(session)


@case
def resume():
    "a new process resumes a session"
    before = requests()[-1]["messages"]
    h = Host()
    h.start("r1", [{"text": "resumed"}], session=kept[0])
    end = h.until("finished")
    expect(end["session"] == kept[0] and end["text"] == "resumed", end)
    expect(requests()[-1]["messages"] > before, "the history was not sent")
    h.close()


@case
def cancel_stream():
    "a cancel stops a streaming answer within 2 seconds"
    h = Host()
    h.start("r1", [{"slow": 500}])
    h.until("agent", type="text_delta")
    start = time.monotonic()
    h.send(type="cancel", run="r1")
    end = h.until("finished")
    took = time.monotonic() - start
    expect(end["outcome"] == "cancelled" and took < 2, f"{end} after {took:.1f} s")
    time.sleep(0.5)
    expect(any(r.get("client_gone") for r in requests()), "the server never saw the client leave")
    h.close()


@case
def cancel_tool():
    "a cancel does not wait for a tool"
    h = Host()
    h.start("r1", [{"tool": "build_project"}, {"text": "not reached"}])
    call = h.until("tool_call")
    start = time.monotonic()
    h.send(type="cancel", run="r1")
    expect(h.until("tool_cancel")["call"] == call["call"], "tool_cancel names the call")
    end = h.until("finished")
    expect(end["outcome"] != "completed" and time.monotonic() - start < 2, end)
    h.send(type="tool_result", call=call["call"], result="late")
    h.start("r2", [{"text": "alive"}], type="message")
    expect(h.until("finished")["text"] == "alive", "the host did not survive a late answer")
    h.close()


@case
def killed():
    "a killed host loses no session, and the open call is not repeated"
    h = Host()
    script = [{"tool": "read_file", "input": {"path": "a"}}, {"tool": "build_project", "expect": "FIRST"},
              {"text": "carried on", "absent": "FIRST"}]
    h.start("r1", script)
    session = h.until("started")["session"]
    h.send(type="tool_result", call=h.until("tool_call")["call"], result="FIRST")
    h.until("tool_call", name="build_project")
    h.process.kill()
    h.process.wait()
    h = Host()
    h.start("r2", "Continue.", session=session)
    end = h.until("finished")
    expect(end["text"] == "carried on", end)
    expect(not [e for e in h.seen if e["event"] == "tool_call"], "a call was repeated")
    h.close()


@case
def retry_after():
    "waits as long as retry-after says"
    h = Host()
    h.start("r1", [{"text": "ok now"}], mode="ratelimit-once")
    expect(h.until("finished")["text"] == "ok now", "no answer after the wait")
    first, second = [r["t"] for r in requests("ratelimit-once")]
    expect(6 <= second - first < 12, f"the retry came after {second - first:.1f} s, the server asked for 6")
    h.close()


@case
def dropped():
    "a dropped attempt is marked, and the retry completes"
    h = Host()
    h.start("r1", [{"text": "one two three four five six"}], mode="drop-once")
    end = h.until("finished")
    expect(end["text"] == "one two three four five six", end)
    status = [e["data"]["status"] for e in h.seen if e.get("type") == "attempt_end"]
    expect(status == ["interrupted", "completed"], status)
    h.close()


@case
def bad_key():
    "a refused key ends the run as failed"
    h = Host()
    h.start("r1", [{"text": "x"}], mode="badkey")
    end = h.until("finished")
    expect(end["outcome"] == "failed" and end["error"]["message"], end)
    h.close()


@case
def closes():
    "ends within 5 seconds when the app goes away during a run"
    h = Host()
    h.start("r1", [{"slow": 1000}])
    h.until("agent", type="text_delta")
    code, seconds = h.close()
    expect(code == 0 and seconds < 5, f"exit {code} after {seconds:.1f} s")


@case
def clean():
    "leaves no key, no transport file and no engine file"
    for name in ("output", "sessions", "config"):
        text = "".join(output) if name == "output" else "".join(
            p.read_text(encoding="utf-8", errors="replace")
            for p in (sessions if name == "sessions" else work / "config").rglob("*") if p.is_file())
        expect(KEY not in text, f"the key is in the {name}")
    left = [str(p) for p in (work / "scratch").rglob("*") if p.is_file()]
    expect(not left, left)
    Host(program=in_place).close()
    expect(leftovers() <= before, leftovers() - before)


print(f"{len(failed)} failed")
sys.exit(1 if failed else 0)
