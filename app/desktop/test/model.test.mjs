// node --test desktop/test/model.test.mjs
import assert from "node:assert/strict";
import { test } from "node:test";
import { apply, callSummary, conversation, diagnosticsIn, editorButtons, fromJournal, joinArgs, place, splitArgs } from "../ui/model.js";

const agent = (type, data) => ({ event: "agent", type, data });
const delta = (attempt_id, text) => agent("text_delta", { attempt_id, text });
const ended = (attempt_id, status) => agent("attempt_end", { attempt_id, status });
const call = (id, name, args = {}) => agent("tool_call", { tool_use_id: id, tool: name, args });
const returned = (id, result, is_error = false) => agent("tool_result", { tool_use_id: id, result, is_error });

function play(...events) {
  const chat = conversation();
  chat.running = true;
  events.forEach(event => apply(chat, event));
  return chat;
}

test("streamed text grows one row", () => {
  const chat = play({ event: "started", session: "s1" }, delta("a", "Hel"), delta("a", "lo"), ended("a", "completed"));
  assert.equal(chat.session, "s1");
  assert.deepEqual(chat.rows.map(r => r.text), ["Hello"]);
});

test("the text of a failed attempt is discarded when it is retried", () => {
  const chat = play(delta("a", "Kept"), ended("a", "completed"), delta("b", "Half an ans"), ended("b", "failed"), delta("c", "Whole answer"), ended("c", "completed"));
  assert.deepEqual(chat.rows.map(r => r.text), ["Kept", "Whole answer"]);
});

test("a stopped answer stays and is marked", () => {
  const chat = play(delta("a", "Half"), ended("a", "aborted"), { event: "run_end", outcome: "cancelled" });
  assert.deepEqual(chat.rows.map(r => [r.kind, r.text, r.stopped]), [["assistant", "Half", true], ["info", "Stopped", undefined]]);
  assert.equal(chat.running, false);
});

test("text after a tool call is a new row, in order", () => {
  const chat = play(delta("a", "First"), ended("a", "completed"), call("t", "read_file"), returned("t", "x"), delta("b", "Second"));
  assert.deepEqual(chat.rows.map(r => r.kind), ["assistant", "tool", "assistant"]);
});

test("a build shows its progress, diagnostics and failure in its own row", () => {
  const chat = play(call("t1", "read_file", { path: "A.cpp" }), returned("t1", "1\tint A;"), call("t2", "build_project"),
    { event: "progress", message: "[1/4] Compile" },
    { event: "transition", from: "Down", to: "Building", reason: "building" },
    { event: "diagnostic", file: "Source/A.cpp", line: 5, column: 2, severity: "error", code: "C2065", message: "undeclared" });
  const [read, build] = chat.rows.filter(r => r.kind === "tool");
  assert.equal(build.progress, "[1/4] Compile");
  assert.equal(read.diagnostics.length, 0);
  assert.equal(place(build.diagnostics[0]), "Source/A.cpp(5)");
  apply(chat, returned("t2", "<tool_use_error>{}</tool_use_error>", true));
  assert.deepEqual([read.status, build.status, build.progress], ["done", "failed", ""]);
  assert.equal(chat.rows.at(-1).kind, "editor");
});

test("an object result is shown as JSON", () => {
  const chat = play(call("t", "search_assets"), returned("t", { success: true }));
  assert.deepEqual([chat.rows[0].status, chat.rows[0].result], ["done", '{"success":true}']);
});

test("a call that is open when the run ends has no known result", () => {
  const chat = play(call("t", "build_project"), { event: "run_end", outcome: "failed", session: "s", error: "the host ended" });
  assert.equal(chat.rows[0].status, "unknown");
  assert.equal(chat.rows[1].text, "Failed: the host ended");
});

test("a run that left assets unsaved names them", () => {
  const end = unsaved => play({ event: "run_end", outcome: "partial", session: "s", error: null, unsaved }).rows[0];
  assert.deepEqual(end(["/Game/A", "/Game/B"]), { kind: "info", text: "Changed and not saved yet: /Game/A, /Game/B" });
  assert.deepEqual(end([]), { kind: "error", text: "Ended with open points" });
});

test("editor changes outside a run do not enter the conversation", () => {
  const chat = conversation();
  assert.equal(apply(chat, { event: "transition", from: "Down", to: "Launching", reason: "x" }), false);
  assert.equal(chat.rows.length, 0);
});

test("a resumed session shows stored calls with their diagnostics", () => {
  const result = '<tool_use_error>{"success":false,"error":{"error_code":"BUILD_FAILED","diagnostics":[{"file":"A.cpp","line":5,"severity":"error","message":"m"}]}}</tool_use_error>';
  const chat = fromJournal("s", [
    { kind: "user", text: "go" },
    { kind: "tool", id: "t", name: "build_project", arguments: {}, status: "failed", result },
    { kind: "tool", id: "u", name: "build_project", arguments: {}, status: "unknown" },
  ]);
  assert.equal(chat.rows[1].diagnostics[0].line, 5);
  assert.deepEqual([chat.rows[2].result, chat.rows[2].diagnostics], ["", []]);
  assert.deepEqual(diagnosticsIn("{broken"), []);
  assert.deepEqual(diagnosticsIn("null"), []);
});

test("buttons follow the editor state", () => {
  const on = (state, busy = false) => Object.entries(editorButtons(state, busy)).filter(([, v]) => v).map(([k]) => k);
  assert.deepEqual(on("Down"), ["launch"]);
  assert.deepEqual(on("Crashed"), ["launch", "restart"]);
  assert.deepEqual(on("Ready"), ["restart", "quit"]);
  assert.deepEqual(on("Building"), []);
  assert.deepEqual(on("Ready", true), []);
  assert.deepEqual(on(null), []);
});

test("editor arguments survive a round trip, with spaces", () => {
  const args = ["-warp", "-abslog=C:/My Logs/a.log"];
  assert.deepEqual(splitArgs(joinArgs(args)), args);
  assert.deepEqual(splitArgs("  "), []);
});

test("a call is summed up by what it is about", () => {
  assert.equal(callSummary("edit_file", { path: "A.cpp", old_text: "x" }), "edit_file A.cpp");
  assert.equal(callSummary("create_asset", { path: "/Game", name: "BP_A" }), "create_asset /Game/BP_A");
  assert.equal(callSummary("build_project", {}), "build_project");
});
