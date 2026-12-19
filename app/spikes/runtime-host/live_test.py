#!/usr/bin/env python3
"""Runs the host exe against fake_model_server.py and checks every case. No key and no outside network.

Usage: live_test.py <RuntimeHost exe> <empty work folder>
"""
import json
import os
import re
import socket
import subprocess
import sys
import time
from pathlib import Path

exe, work = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
work.mkdir(parents=True, exist_ok=True)
log = work / "requests.jsonl"
log.unlink(missing_ok=True)
env = dict(os.environ, KISMET_CONFIG_DIR=str(work / "config"), KISMET_TELEMETRY_DISABLE="1",
           KISMETAI_TRANSPORT_SCRATCH_ROOT=str(work / "scratch"))
with socket.socket() as probe:
    probe.bind(("127.0.0.1", 0))
    port = probe.getsockname()[1]
server = subprocess.Popen([sys.executable, str(Path(__file__).with_name("fake_model_server.py")), str(port), str(log)],
                          stdout=subprocess.PIPE, text=True)
server.stdout.readline()
failed = []


def requests(mode):
    return [r for r in map(json.loads, log.read_text().splitlines()) if r["mode"] == mode] if log.exists() else []


def case(name, live, mode, code, sent, *extra, want=(), check=lambda out: ""):
    before = len([r for r in requests(mode) if "path" in r])
    start = time.perf_counter()
    run = subprocess.run([str(exe), f"-live={live}", f"-baseurl=http://127.0.0.1:{port}/{mode}", *extra],
                         cwd=exe.parent, env=env, capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=180)
    out = "\n".join(l[l.index("RUNTIME_HOST"):] for l in run.stdout.splitlines() if "RUNTIME_HOST" in l)
    got = len([r for r in requests(mode) if "path" in r]) - before
    missing = [w for w in want if w not in out]
    problem = check(out)
    ok = run.returncode == code and got == sent and not missing and not problem
    if not ok:
        failed.append(name)
    print(f"{'PASS' if ok else 'FAIL'} {name}: exit={run.returncode} (want {code}) requests={got} (want {sent}) "
          f"wall={time.perf_counter() - start:.2f}s" + (f" missing={missing}" if missing else "") + (f" problem: {problem}" if problem else ""))
    print("  " + out.replace("\n", "\n  "))
    return out


def number(out, name):
    found = re.search(name + r"[=:]([\d.]+)", out)
    return float(found.group(1)) if found else 0


def streamed(out):
    """The server spreads the answer over seconds, so its text must not arrive in one burst."""
    spread = number(out, "last_text") - number(out, "first_text")
    return "" if spread > 1 else f"all text arrived within {spread:.2f}s"


def cancelled(out):
    """A cancel counts only if most of the answer was still to come and the server saw the client leave."""
    deltas = number(out, "text_delta")
    time.sleep(0.5)
    if deltas > 100:
        return f"{deltas:.0f} text pieces had already arrived"
    return "" if any(r.get("client_gone") for r in requests("ok")) else "the server never saw the client leave"


try:
    first = case("streamed answer", "answer", "ok", 0, 1, check=streamed)
    session = re.search(r"session=(\S+)", first)
    case("tool call", "tools", "ok", 0, 2, want=["tools_called=read_blueprint"])
    case("cancel while streaming", "cancel", "ok", 0, 1, check=cancelled)
    case("resume in a new process", "resume", "ok", 0, 1, f"-session={session.group(1) if session else 'none'}")
    case("rate limited once", "answer", "ratelimit-once", 0, 2)
    case("connection dropped once", "answer", "drop-once", 0, 2)
    case("server overloaded", "answer", "overloaded", 1, 2, want=["error event"])
    case("bad key", "answer", "badkey", 1, 1, want=["error event"])
finally:
    server.kill()
time.sleep(0.5)
left = [str(p.relative_to(work)) for p in (work / "scratch").rglob("*") if p.is_file()]
print(f"{'PASS' if not left else 'FAIL'} no transport files left behind {left}")
if left:
    failed.append("leftovers")
print(f"{len(failed)} failed" + (f": {', '.join(failed)}" if failed else ""))
sys.exit(1 if failed else 0)
