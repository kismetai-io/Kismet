#!/usr/bin/env python3
"""A local stand-in for Anthropic's POST /v1/messages. Standard library only, listens on 127.0.0.1.

Usage: fake_model_server.py <port> <request_log.jsonl>

The first part of the URL path picks the behaviour, so base URL http://127.0.0.1:<port>/ratelimit-once
makes the first request fail:

  ok              stream an answer
  ratelimit-once  429 with retry-after, then ok
  overloaded      529 every time
  badkey          401 every time
  drop-once       close the connection in the middle of the answer, then ok

Answers come from the request itself: the code word only if the history holds it, the blueprint value
only if the tool result does. A client that loses either gets a wrong answer, not a canned pass.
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
FILLER = "Stripes make a lighthouse stand out by day against cliffs, snow or sky. "


def blocks(message):
    content = message.get("content", "")
    return [{"type": "text", "text": content}] if isinstance(content, str) else content


def plan(body):
    """The content blocks and stop reason for this request."""
    messages = body.get("messages", [])
    users = [b for m in messages if m.get("role") == "user" for b in blocks(m)]
    asked = " ".join(b.get("text", "") for b in users if b.get("type") == "text")
    results = json.dumps([b.get("content") for b in users if b.get("type") == "tool_result"])
    if "OpenAngle" in asked:
        value = re.search(r"137\.5", results)
        if value:
            return [("text", f"The default value of OpenAngle is {value.group()}.")], "end_turn"
        if results != "[]":
            return [("text", "The tool result did not contain the value.")], "end_turn"
        return [("text", "I will read the blueprint."),
                ("tool_use", "read_blueprint", {"blueprint": "/Game/BP_Door"})], "tool_use"
    word = re.search(r"remember the code word ([A-Z]+-\d+)", asked, re.I)
    if "Which code word" in asked:
        return [("text", word.group(1) if word else "I do not know.")], "end_turn"
    return [("text", FILLER * 25 + (word.group(1) if word else "No code word."))], "end_turn"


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
        with LOCK:
            SEEN[mode] = SEEN.get(mode, 0) + 1
            count = SEEN[mode]
            LOG.write(json.dumps({
                "t": round(time.time(), 3), "mode": mode, "n": count, "path": path, "model": body.get("model"),
                "stream": body.get("stream"), "messages": len(body.get("messages", [])),
                "tools": len(body.get("tools", [])), "system_chars": len(json.dumps(body.get("system", ""))),
                "has_key": bool(self.headers.get("x-api-key")), "version": self.headers.get("anthropic-version"),
            }) + "\n")
            LOG.flush()
        if path != "v1/messages":
            return self.error(404, "not_found_error", f"No such path: {path}")
        if mode == "badkey":
            return self.error(401, "authentication_error", "invalid x-api-key")
        if mode == "overloaded":
            return self.error(529, "overloaded_error", "Overloaded")
        if mode == "ratelimit-once" and count == 1:
            return self.error(429, "rate_limit_error", "Rate limited", retry_after="1")
        try:
            self.stream(body, drop=mode == "drop-once" and count == 1)
        except (ConnectionError, OSError):
            with LOCK:
                LOG.write(json.dumps({"t": round(time.time(), 3), "mode": mode, "n": count, "client_gone": True}) + "\n")
                LOG.flush()
            self.close_connection = True

    def stream(self, body, drop):
        parts, stop = plan(body)
        self.send_response(200)
        self.send_header("content-type", "text/event-stream")
        self.send_header("transfer-encoding", "chunked")
        self.end_headers()
        usage = {"input_tokens": 100, "output_tokens": 1}
        self.event("message_start", message={"id": "msg_fake", "type": "message", "role": "assistant",
                   "model": body.get("model"), "content": [], "stop_reason": None, "stop_sequence": None, "usage": usage})
        self.event("ping")
        for index, part in enumerate(parts):
            if part[0] == "text":
                self.event("content_block_start", index=index, content_block={"type": "text", "text": ""})
                words = re.findall(r"\S+\s*", part[1])
                for at, word in enumerate(words):
                    if drop and at >= len(words) // 2:
                        self.close_connection = True
                        self.connection.close()
                        return
                    self.event("content_block_delta", index=index, delta={"type": "text_delta", "text": word})
                    time.sleep(0.01)
            else:
                self.event("content_block_start", index=index,
                           content_block={"type": "tool_use", "id": "toolu_fake_1", "name": part[1], "input": {}})
                raw = json.dumps(part[2])
                for at in range(0, len(raw), 7):
                    self.event("content_block_delta", index=index,
                               delta={"type": "input_json_delta", "partial_json": raw[at:at + 7]})
            self.event("content_block_stop", index=index)
        self.event("message_delta", delta={"stop_reason": stop, "stop_sequence": None}, usage={"output_tokens": 50})
        self.event("message_stop")
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()


print(f"fake model server on 127.0.0.1:{sys.argv[1]}", flush=True)
ThreadingHTTPServer(("127.0.0.1", int(sys.argv[1])), Handler).serve_forever()
