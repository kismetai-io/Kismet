#!/usr/bin/env python3
"""A scripted stand-in for Anthropic's POST /v1/messages. Standard library only, listens on 127.0.0.1.

Usage: fake_model.py <port> <request_log.jsonl>

The prompt holds the script: "SCRIPT: [step, step, ...]". Each request gets the step after the last
assistant message, so the script position comes from the history the client sends, also after a resume.

  {"tool": "name", "input": {...}}   call a tool
  {"text": "..."}                    answer, and end the turn
  {"slow": 200}                      stream that many words, 20 ms apart
  "expect": "regex"                  on any step: the newest tool result must match, or the answer
                                     is "SCRIPT FAILED ..." and the run ends there
  "absent": "regex"                  the same, but it must not match
  "say": "..."                       text before the tool call
  "wait": 5                          seconds before the answer starts
  "tokens": 48200                    how many input tokens the answer reports, 100 without it

"$1" in a text is the first group of the step's "expect". Without a script the answer is "No script."

The first part of the URL path picks a transport fault: ok, ratelimit-once, badkey, overloaded, drop-once.
"""
import json
import re
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

LOG = open(sys.argv[2], "a", encoding="utf-8")
LOCK = threading.Lock()
SEEN: dict[str, int] = {}


def blocks(message):
    content = message.get("content", "")
    return [{"type": "text", "text": content}] if isinstance(content, str) else content


def plain(result):
    content = result.get("content", "")
    return content if isinstance(content, str) else "".join(b.get("text", "") for b in content)


def step_for(messages):
    """(position, step) for this history."""
    script, position, newest = None, 0, ""
    for message in messages:
        if message.get("role") == "assistant":
            position += 1
            continue
        for block in blocks(message):
            if block.get("type") == "tool_result":
                newest = plain(block)
            elif "SCRIPT:" in block.get("text", ""):
                text = block["text"]
                script = json.JSONDecoder().raw_decode(text[text.index("SCRIPT:") + 7:].lstrip())[0]
                position = 0
    if script is None:
        return 0, {"text": "No script."}
    step = dict(script[min(position, len(script) - 1)])
    if "expect" in step:
        found = re.search(step["expect"], newest, re.S)
        if not found:
            return position, {"text": f"SCRIPT FAILED at step {position}: expected {step['expect']!r} in {newest[:600]!r}"}
        if "text" in step and found.groups():
            step["text"] = step["text"].replace("$1", found.group(1))
    if "absent" in step and re.search(step["absent"], newest, re.S):
        return position, {"text": f"SCRIPT FAILED at step {position}: did not expect {step['absent']!r} in {newest[:600]!r}"}
    return position, step


def log(**fields):
    with LOCK:
        LOG.write(json.dumps({"t": round(time.time(), 3), **fields}) + "\n")
        LOG.flush()


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def error(self, status, kind, message, **headers):
        data = json.dumps({"type": "error", "error": {"type": kind, "message": message}}).encode()
        self.send_response(status)
        self.send_header("content-type", "application/json")
        self.send_header("content-length", str(len(data)))
        for name, value in headers.items():
            self.send_header(name.replace("_", "-"), value)
        self.end_headers()
        self.wfile.write(data)

    def event(self, kind, **data):
        raw = f"event: {kind}\ndata: {json.dumps({'type': kind, **data})}\n\n".encode()
        self.wfile.write(f"{len(raw):x}\r\n".encode() + raw + b"\r\n")
        self.wfile.flush()

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["content-length"])))
        mode, _, path = self.path.lstrip("/").partition("/")
        position, step = step_for(body.get("messages", []))
        with LOCK:
            SEEN[mode] = SEEN.get(mode, 0) + 1
            count = SEEN[mode]
        log(mode=mode, n=count, position=position, step=step, messages=len(body.get("messages", [])),
            tools=[t.get("name") for t in body.get("tools", [])], system=json.dumps(body.get("system", ""))[-1500:],
            has_key=bool(self.headers.get("x-api-key")))
        if path != "v1/messages":
            return self.error(404, "not_found_error", f"No such path: {path}")
        if mode == "badkey":
            return self.error(401, "authentication_error", "invalid x-api-key")
        if mode == "overloaded":
            return self.error(529, "overloaded_error", "Overloaded")
        if mode == "ratelimit-once" and count == 1:
            return self.error(429, "rate_limit_error", "Rate limited", retry_after="6")
        time.sleep(step.get("wait", 0))
        try:
            self.stream(body, step, position, drop=mode == "drop-once" and count == 1)
        except (ConnectionError, OSError):
            log(mode=mode, n=count, client_gone=True)
            self.close_connection = True

    def stream(self, body, step, position, drop):
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.send_header("transfer-encoding", "chunked")
        self.end_headers()
        usage = {"input_tokens": step.get("tokens", 100), "output_tokens": 1}
        self.event("message_start", message={"id": "msg_fake", "type": "message", "role": "assistant",
                   "model": body.get("model"), "content": [], "stop_reason": None, "stop_sequence": None, "usage": usage})
        block = 0
        if "tool" in step:
            if "say" in step:
                self.event("content_block_start", index=0, content_block={"type": "text", "text": ""})
                self.event("content_block_delta", index=0, delta={"type": "text_delta", "text": step["say"]})
                self.event("content_block_stop", index=0)
                block = 1
            self.event("content_block_start", index=block, content_block={
                "type": "tool_use", "id": f"toolu_fake_{time.time_ns()}", "name": step["tool"], "input": {}})
            raw = json.dumps(step.get("input", {}))
            for at in range(0, len(raw), 64):
                self.event("content_block_delta", index=block, delta={"type": "input_json_delta", "partial_json": raw[at:at + 64]})
        else:
            words = [f"word{i} " for i in range(step["slow"])] if "slow" in step else re.findall(r"\S+\s*", step["text"])
            self.event("content_block_start", index=0, content_block={"type": "text", "text": ""})
            for at, word in enumerate(words):
                if drop and at >= len(words) // 2:
                    self.close_connection = True
                    self.connection.close()
                    return
                self.event("content_block_delta", index=0, delta={"type": "text_delta", "text": word})
                time.sleep(0.02 if "slow" in step else 0.005)
        self.event("content_block_stop", index=block)
        self.event("message_delta", delta={"stop_reason": "tool_use" if "tool" in step else "end_turn", "stop_sequence": None},
                   usage={"output_tokens": 50})
        self.event("message_stop")
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler)
    print(f"fake model on 127.0.0.1:{server.server_address[1]}", flush=True)
    server.serve_forever()
