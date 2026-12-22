#!/usr/bin/env python3
"""Runs `kismet run` against a real project, a real editor and tests/fake_model.py. No key, no network.

Usage: run_test.py <kismet exe> <host .uproject> <empty work folder> [case ...]

The project needs a C++ module and the KismetAI plugin. The test adds KismetRunProbe.h and .cpp to the
first module and assets below /Game/KismetRunTest, and removes both at the end. It refuses to start while
an editor for the project runs.

Runs on Windows and macOS. What differs is in one block below: how a process is listed, stopped and
cancelled, and what the compiler calls an undeclared name. With KISMET_AGENT_HOST set, the run uses that
program in place of the agent host, such as tests/standin_host.py where the host cannot be built.
"""
import atexit
import json
import os
import queue
import re
import shutil
import signal
import subprocess
import sys
import threading
import time
from pathlib import Path

exe, uproject, work = (Path(a).resolve() for a in sys.argv[1:4])
only = sys.argv[4:]
work.mkdir(parents=True)
KEY = "sk-fake-do-not-leak-4711"
# One argument per line, such as an -ini: override to switch Live Coding off where its console cannot start.
WINDOWS = os.name == "nt"
if WINDOWS:
    DEFAULT_EDITOR_ARGS = "-warp"
    NEW_GROUP = {"creationflags": subprocess.CREATE_NEW_PROCESS_GROUP}
    CANCEL, KILL = signal.CTRL_BREAK_EVENT, signal.SIGTERM  # SIGTERM is TerminateProcess on Windows
    COMPILERS = ["cl.exe", "dotnet.exe"]
    BUILD_TOOL = "dotnet.exe"
    HOSTS = ["KismetAgentHost-Win64-Shipping.exe", "KismetAgentHost.exe"]
    # MSVC gives an undeclared name a code.
    UNDECLARED = ['"code":"C2065"']
    is_undeclared = lambda e: e["code"] == "C2065"
else:
    DEFAULT_EDITOR_ARGS = ""
    NEW_GROUP = {"start_new_session": True}
    CANCEL, KILL = signal.SIGINT, signal.SIGKILL
    COMPILERS = ["clang++", "clang", "dotnet"]
    BUILD_TOOL = "dotnet"
    HOSTS = ["KismetAgentHost-Mac-Shipping", "KismetAgentHost", "standin_host.py"]
    # clang gives it no code, and names it in the message.
    UNDECLARED = ['"code":""', "undeclared identifier 'Undeclared41'"]
    is_undeclared = lambda e: e["code"] == "" and "Undeclared41" in e["message"]
EDITOR_ARGS = os.environ.get("KISMET_TEST_EDITOR_ARGS", DEFAULT_EDITOR_ARGS).splitlines()
EDITOR_ARGS = ["--", *EDITOR_ARGS] if EDITOR_ARGS else []
env = dict(os.environ, KISMET_APP_HOME=str(work / "home"), KISMET_CONFIG_DIR=str(work / "config"), KISMET_API_KEY=KEY,
           KISMET_TELEMETRY_DISABLE="1", KISMETAI_TRANSPORT_SCRATCH_ROOT=str(work / "scratch"))
project = uproject.parent
module = next(p.parent for p in sorted(project.glob("Source/*/*.Build.cs")))
header, source = module / "KismetRunProbe.h", module / "KismetRunProbe.cpp"
rel = source.relative_to(project).as_posix()
content = project / "Content" / "KismetRunTest"
requests_log = work / "requests.jsonl"
server = subprocess.Popen([sys.executable, str(Path(__file__).with_name("fake_model.py")), "0", str(requests_log)],
                          stdout=subprocess.PIPE, text=True)
atexit.register(server.kill)
base = "http://" + server.stdout.readline().split()[-1]
printed = []
runs = []
failed = []

HEADER = """#pragma once
#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "KismetRunProbe.generated.h"

UCLASS(Blueprintable)
class AKismetRunProbe : public AActor
{
	GENERATED_BODY()
public:
	UFUNCTION(BlueprintPure, Category = "Probe")
	int32 Answer() const;
};
"""
SOURCE = """#include "KismetRunProbe.h"

int32 AKismetRunProbe::Answer() const
{
	return 41;
}
"""
# The editor prints its results over several lines, the app on one.
OK, NOT_OK = r'"success":\s*true', r'"success":\s*false'
ASSET = {"asset_type": "Blueprint", "path": "/Game/KismetRunTest", "parent_class": "KismetRunProbe"}


def every(*parts):
    """A pattern that needs all the parts, in any order."""
    return "(?s)^" + "".join(f"(?=.*{part})" for part in parts)


def say(text):
    print(text, flush=True)


def kismet(*args, check=True):
    done = subprocess.run([str(exe), "--json", *args], env=env, capture_output=True, text=True, encoding="utf-8")
    printed.append(done.stdout + done.stderr)
    result = json.loads(done.stdout.splitlines()[-1])
    if check and not result.get("ok"):
        raise AssertionError(f"kismet {' '.join(args)}: {result.get('error')}")
    return result


class Run:
    """One `kismet run`, read as it goes."""

    def __init__(self, script, *args, mode="ok"):
        prompt = [] if script is None else [script if isinstance(script, str) else "SCRIPT: " + json.dumps(script)]
        command = [str(exe), "--json", "run", "--provider", "anthropic", "--model", "claude-sonnet-4-6",
                   "--base-url", f"{base}/{mode}", *args, *prompt, *EDITOR_ARGS]
        self.process = subprocess.Popen(command, env=env, stdout=subprocess.PIPE, text=True, encoding="utf-8",
                                        **NEW_GROUP)
        runs.append(self)
        self.lines = queue.Queue()
        self.events = []
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.process.stdout:
            printed.append(line)
            self.lines.put(json.loads(line))
        self.lines.put(None)

    def until(self, wanted, timeout=900):
        deadline = time.monotonic() + timeout
        while True:
            event = self.lines.get(timeout=max(0.01, deadline - time.monotonic()))
            if event is None:
                raise AssertionError("the run ended early: " + json.dumps(self.events[-3:])[:1500])
            self.events.append(event)
            if wanted(event):
                return event

    def result(self):
        result = self.until(lambda e: e.get("event") == "result" and e.get("command", "run") == "run")
        self.process.wait(10)
        return result

    def tool(self, name):
        return self.until(lambda e: e.get("event") == "tool_call" and e["name"] == name)

    def transitions(self):
        return [f"{e['from']}>{e['to']}" for e in self.events if e.get("event") == "transition"]


def expect(condition, what):
    if not condition:
        raise AssertionError(what if isinstance(what, str) else json.dumps(what)[:1500])


def case(function):
    if only and function.__name__ not in only:
        return function
    start = time.perf_counter()
    try:
        note = function()
        say(f"PASS {function.__doc__} ({time.perf_counter() - start:.0f} s){': ' + note if note else ''}")
    except Exception as error:
        failed.append(function.__name__)
        say(f"FAIL {function.__doc__}: {type(error).__name__} {error}")
        for run in runs:
            run.process.kill()
            run.process.wait()
    return function


def processes(*names):
    """The pids of the running programs with one of these names."""
    if WINDOWS:
        found = set()
        for name in names:
            out = subprocess.run(["tasklist", "/FI", f"IMAGENAME eq {name}", "/FO", "CSV", "/NH"], capture_output=True, text=True).stdout
            found |= set(re.findall(r'^"[^"]+","(\d+)"', out, re.M))
        return found
    # A script is found by its name in the command line: its program is the interpreter.
    out = subprocess.run(["ps", "-axo", "pid=,comm=,args="], capture_output=True, text=True).stdout
    programs = subprocess.run(["ps", "-axo", "pid=,comm="], capture_output=True, text=True).stdout
    found = {pid for pid, program in re.findall(r"^\s*(\d+)\s+(.*?)\s*$", programs, re.M) if os.path.basename(program) in names}
    scripts = [name for name in names if name.endswith(".py")]
    return found | {pid for pid, line in re.findall(r"^\s*(\d+)\s+(.*)$", out, re.M) if any(f"/{s}" in line for s in scripts)}


def make_ready():
    state = kismet("status")["state"]
    if state != "Ready":
        kismet("launch", *EDITOR_ARGS)


def make_down():
    if kismet("status")["state"] == "Ready":
        kismet("quit", "--discard")


def reset_source():
    header.write_text(HEADER, newline="\n")
    source.write_text(SOURCE, newline="\n")


first = kismet("attach", str(uproject), "--config-dir", str(work / "config"), check=False)
expect(first.get("ok"), first)
expect(first["state"] in ("Down", "Crashed"), "an editor for this project runs. Close it first")


def stop(run):
    start = time.monotonic()
    run.process.send_signal(CANCEL)
    result = run.result()
    took = time.monotonic() - start
    expect(result["outcome"] == "cancelled" and not result["ok"], result)
    expect(took < 2, f"it took {took:.1f} s")
    return f"{took:.2f} s"


@case
def compile_error():
    "a compile error goes back to the model as diagnostics, and an editor tool says the editor is Down"
    make_down()
    header.write_text(HEADER, newline="\n")
    run = Run([
        {"tool": "write_file", "input": {"path": rel, "content": SOURCE.replace("41", "Undeclared41")}},
        {"tool": "build_project", "expect": "created|replaced"},
        # The error must come with its code, file and line.
        {"tool": "search_assets", "input": {"class_filter": "Blueprint"},
         "expect": every("BUILD_FAILED", *map(re.escape, UNDECLARED), re.escape(rel), '"line":5')},
        {"tool": "edit_file", "input": {"path": rel, "old_text": "Undeclared41", "new_text": "41"},
         "expect": r"EDITOR_NOT_READY.*is Down"},
        {"tool": "build_project", "expect": "edited .* at line 5"},
        {"text": "Fixed, built in $1 s", "expect": every(OK) + r'.*"seconds":([\d.]+)'}])
    result = run.result()
    expect(result["ok"] and result["text"].startswith("Fixed"), result)
    expect(any(e.get("event") == "diagnostic" and is_undeclared(e) for e in run.events), "no diagnostic event")
    return result["text"]


@case
def restart():
    "edits C++, builds, restarts the editor and uses the new class from an editor tool, in one run"
    # Build without the class: an earlier case or run may have left it in the module.
    make_down()
    for old in (header, source):
        old.unlink(missing_ok=True)
    kismet("build")
    make_ready()
    before = kismet("status")["pid"]
    run = Run([
        {"tool": "search_assets", "input": {"class_filter": "Blueprint", "path": "/Game"}},
        # The class does not exist yet, so this must fail: the success below then proves the restart. A read,
        # because the runtime calls a run "uncertain" when an edit failed without evidence of its effect.
        {"tool": "inspect_class", "input": {"class_name": "KismetRunProbe"}, "expect": OK},
        {"tool": "write_file", "input": {"path": rel[:-3] + "h", "content": HEADER}, "expect": NOT_OK},
        {"tool": "write_file", "input": {"path": rel, "content": SOURCE}, "expect": "created"},
        {"tool": "edit_file", "input": {"path": rel, "old_text": "return 41;", "new_text": "return 42;"}, "expect": "created"},
        {"tool": "restart_editor", "expect": "edited"},
        {"tool": "create_asset", "input": {**ASSET, "name": "BP_AfterRestart"},
         "expect": every(OK, '"build_seconds"')},
        {"tool": "read_blueprint", "input": {"blueprint": "/Game/KismetRunTest/BP_AfterRestart", "mode": "overview"},
         "expect": OK, "absent": "tool_use_error"},
        {"tool": "manage_asset", "input": {"action": "save", "asset_path": "/Game/KismetRunTest/BP_AfterRestart"},
         "expect": r"Parent Class\W+n?KismetRunProbe"},
        {"text": "Saved", "expect": OK, "absent": "tool_use_error"}])
    result = run.result()
    expect(result["ok"] and result["text"] == "Saved", result)
    expect((content / "BP_AfterRestart.uasset").is_file(), "the Blueprint is not on disk")
    after = kismet("status")
    expect(after["state"] == "Ready" and after["pid"] != before, after)
    expect(run.transitions() == ["Ready>Down", "Down>Building", "Building>Down", "Down>Launching", "Launching>Ready"], run.transitions())
    return next(f"{e['reason']}" for e in run.events if e.get("event") == "transition" and e["to"] == "Ready")


@case
def editor_killed():
    "the editor is killed in mid-run, and the run goes on and brings it back"
    reset_source()
    make_ready()
    run = Run([
        {"tool": "search_assets", "input": {"class_filter": "Blueprint"}},
        # Not the same call again: the runtime answers a repeated read itself.
        {"tool": "search_assets", "input": {"class_filter": "Blueprint", "limit": 5}, "expect": OK, "wait": 8},
        {"tool": "restart_editor", "expect": r"EDITOR_NOT_READY.*is Crashed"},
        {"tool": "search_assets", "input": {"class_filter": "Blueprint"}, "expect": OK},
        {"text": "Back again", "expect": OK, "absent": "tool_use_error"}])
    run.until(lambda e: e.get("type") == "tool_result")
    pid = kismet("status")["pid"]
    os.kill(pid, KILL)
    result = run.result()
    expect(result["ok"] and result["text"] == "Back again", result)
    expect("Ready>Crashed" in run.transitions() or kismet("status")["pid"] != pid, run.transitions())


@case
def cancel_streaming():
    "a cancel stops a streaming answer within 2 seconds"
    run = Run([{"slow": 1000}])
    run.until(lambda e: e.get("type") == "text_delta")
    return stop(run)


@case
def cancel_building():
    "a cancel stops a build within 2 seconds, and leaves no compiler and no Building state"
    make_down()
    reset_source()
    compilers = processes(*COMPILERS)
    run = Run([{"tool": "build_project"}, {"text": "not reached"}])
    run.tool("build_project")
    run.until(lambda e: e.get("event") == "transition" and e["to"] == "Building")
    deadline = time.monotonic() + 20
    while not processes(BUILD_TOOL) - compilers:
        expect(time.monotonic() < deadline, "UBT never started, so this proves nothing")
    note = stop(run)
    time.sleep(1)
    left = processes(*COMPILERS) - compilers
    expect(not left, f"still running: {left}")
    expect(kismet("status")["state"] == "Down", "the state is not Down")
    return note


@case
def app_killed():
    "the app is killed during a build, and kismet run --resume continues the session"
    make_down()
    reset_source()
    hosts = processes(*HOSTS)
    run = Run([
        {"tool": "read_file", "input": {"path": rel}},
        {"tool": "build_project", "expect": r"return 41;"},
        # After the resume: the build has no recorded result, and is not passed off as a success.
        {"tool": "build_project", "absent": OK},
        {"text": "Built after the resume", "expect": OK}])
    session = run.until(lambda e: e.get("event") == "started")["session"]
    run.until(lambda e: e.get("event") == "transition" and e["to"] == "Building")
    run.process.kill()
    run.process.wait()
    time.sleep(1)
    left = processes(*HOSTS) - hosts
    expect(not left, f"the host outlived the app: {left}")
    run = Run(None, "--resume")
    result = run.result()
    expect(result["ok"] and result["text"] == "Built after the resume" and result["session"] == session, result)


@case
def refusals():
    "paths outside the project, a busy project and an unknown session are refused"
    outside = work / "outside.txt"
    outside.write_text("private")
    run = Run([
        {"tool": "read_file", "input": {"path": str(outside)}},
        {"tool": "write_file", "input": {"path": "../kismet-outside.txt", "content": "x"}, "expect": "outside the project", "absent": "private"},
        {"slow": 150, "expect": "outside the project"}])
    run.until(lambda e: e.get("type") == "text_delta")
    second = Run([{"text": "x"}]).result()
    expect(not second["ok"] and "another run" in second["error"], second)
    expect(run.result()["ok"], "the first run was disturbed")
    expect(not (project.parent / "kismet-outside.txt").exists(), "a file was written outside")
    unknown = Run("x", "--resume=00000000-no-such").result()
    expect(not unknown["ok"], unknown)


@case
def bad_key():
    "a refused key ends the run with the provider's reason"
    result = Run([{"text": "x"}], mode="badkey").result()
    expect(not result["ok"] and result["outcome"] == "failed" and result["error"], result)
    return result["error"][:120]


try:
    make_down()
finally:
    header.unlink(missing_ok=True)
    source.unlink(missing_ok=True)
    shutil.rmtree(content, ignore_errors=True)
leaks = [str(p) for root in (work, project / "Saved" / "KismetAI") for p in root.rglob("*")
         if p.is_file() and KEY.encode() in p.read_bytes()]
if leaks or KEY in "".join(printed):
    failed.append("key leak")
say(f"{'FAIL' if leaks else 'PASS'} the key is in no file and no output {leaks}")
say(f"{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
sys.exit(1 if failed else 0)
