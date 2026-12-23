// node --test desktop/test/model.test.mjs
import assert from "node:assert/strict";
import { test } from "node:test";
import {
  apply, byDay, callSummary, contextUse, CONTINUE, CONTINUE_ALLOWED, conversation, diagnosticsIn, editorButtons, editorName, fromJournal, heldByRefusal, highlight, items, joinArgs,
  openedWhen, place, runLabel, runStep, sessionStatus, splitArgs, stepLabel, shown, summary, tokens, undoable, unrealTime, withFiles, withoutFiles,
} from "../ui/model.js";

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
  assert.equal(place(build.diagnostics[0]), "A.cpp:5");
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
  assert.deepEqual(on("Down"), ["restart", "open"]);
  assert.deepEqual(on("Crashed"), ["restart", "open"]);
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

test("a call is said in words, with the file's name and the lines written", () => {
  assert.deepEqual(stepLabel("write_file", { path: "Source/Game/Answer.h", content: "a\nb\nc\n" }, "done"), { verb: "Wrote", target: "Answer.h", added: 3, removed: 0, badge: "C++" });
  assert.deepEqual(stepLabel("write_file", { path: "Source\\Game\\Answer.h", content: "a" }, "running"), { verb: "Writing", target: "Answer.h", added: 1, removed: 0, badge: "C++" });
  assert.deepEqual(stepLabel("edit_file", { path: "A.cpp" }, "failed"), { verb: "Could not edit", target: "A.cpp", added: 0, removed: 0, badge: "C++" });
  assert.deepEqual(stepLabel("search_files", { pattern: "Sprint" }, "done"), { verb: "Searched for", target: "Sprint", added: 0, removed: 0, badge: "" });
  // Without a pattern it lists files, and says where.
  assert.deepEqual(stepLabel("search_files", { folder: "Source" }, "done"), { verb: "Listed files in", target: "Source", added: 0, removed: 0, badge: "" });
  assert.deepEqual([stepLabel("search_files", { folder: "Source", glob: "*.h" }, "running"), stepLabel("search_files", {}, "failed")].map(l => `${l.verb} ${l.target}`), ["Listing files in Source *.h", "Could not list files in the project"]);
  assert.deepEqual(stepLabel("discover_tools", { tool_name: "project_tools" }, "done"), { verb: "Loaded more tools", target: "", added: 0, removed: 0, badge: "" });
  assert.equal(stepLabel("restart_editor", {}, "running").verb, "Rebuilding and restarting Unreal Editor");
  // A call whose result was never recorded is not called failed.
  assert.equal(stepLabel("restart_editor", {}, "unknown").verb, "Rebuilt and restarted Unreal Editor");
});

test("a call the window has no words for keeps its own name", () => {
  assert.deepEqual(stepLabel("manage_asset", { action: "inspect", asset_path: "/Game/T/BP_X" }, "done"), { verb: "", target: "manage_asset /Game/T/BP_X", added: 0, removed: 0, badge: "" });
  assert.equal(stepLabel("manage_asset", { action: "save", asset_path: "/Game/T/BP_X" }, "done").verb, "Saved");
});

test("sessions are grouped by the day they changed", () => {
  const now = new Date(2026, 11, 22, 15).getTime(), at = (...d) => new Date(...d).getTime() / 1000;
  const groups = byDay([{ id: "a", changed: at(2026, 11, 22, 0, 5) }, { id: "b", changed: at(2026, 11, 21, 23, 59) }, { id: "c", changed: at(2026, 11, 20, 12) }, { id: "d", changed: at(2025, 0, 1) }], now);
  assert.deepEqual(groups.map(g => [g.label, g.sessions.map(s => s.id).join("")]), [["Today", "a"], ["Yesterday", "b"], ["Earlier", "cd"]]);
  assert.deepEqual(byDay([]), []);
});

test("what the editor went through during a restart is shown inside that step", () => {
  const tool = name => ({ kind: "tool", name });
  const editor = to => ({ kind: "editor", from: "Down", to, reason: "x" });
  const rows = [editor("Ready"), tool("restart_editor"), editor("Building"), editor("Launching"), tool("edit_file"), editor("Down")];
  assert.deepEqual(shown(rows).map(s => [s.row.name ?? s.row.kind, s.phases.length]), [["editor", 0], ["restart_editor", 2], ["edit_file", 0], ["editor", 0]]);
});

test("a call of the plugin names its asset and its kind", () => {
  assert.deepEqual(stepLabel("create_asset", { path: "/Game/A", name: "BP_Door" }, "done"), { verb: "Created Blueprint", target: "BP_Door", added: 0, removed: 0, badge: "BP" });
  assert.equal(stepLabel("write_file", { path: "Source/A/Door.cpp", content: "a\n" }, "done").badge, "C++");
  assert.equal(stepLabel("write_file", { path: "Config/DefaultGame.ini", content: "a\n" }, "done").badge, "");
});

test("a tool row says how long the call took", () => {
  const chat = conversation();
  apply(chat, { event: "agent", type: "tool_call", data: { tool_use_id: "1", tool: "restart_editor" } }, 1000);
  apply(chat, { event: "agent", type: "tool_result", data: { tool_use_id: "1", result: "ok" } }, 33400);
  assert.equal(chat.rows[0].seconds, 32);
});

test("the summary counts what the last request changed and whether the C++ was built after it", () => {
  const tool = (name, args, status = "done") => ({ kind: "tool", name, arguments: args, status });
  const rows = [
    { kind: "user", text: "earlier" }, tool("write_file", { path: "Source/Old.h", content: "x\n" }),
    { kind: "user", text: "now" },
    tool("write_file", { path: "Source/A.h", content: "a\nb\n" }),
    tool("write_file", { path: "Source/A.cpp", content: "bad\n" }),
    tool("restart_editor", {}, "failed"),
    tool("edit_file", { path: "Source/A.cpp", old_text: "bad", new_text: "good" }),
    tool("edit_file", { path: "Source/B.cpp", old_text: "x", new_text: "y" }, "failed"),
  ];
  const pending = summary(rows);
  assert.deepEqual(pending.changes.map(c => [c.name, c.kind, c.added, c.removed, c.parts.length]), [["A.h", "C++", 2, 0, 1], ["A.cpp", "C++", 2, 1, 2]]);
  assert.deepEqual([pending.added, pending.removed, pending.build], [4, 1, "pending"]);
  rows.push(tool("restart_editor", {}), tool("create_asset", { path: "/Game/A", name: "BP_A" }));
  const built = summary(rows);
  assert.deepEqual([built.changes.length, built.build, built.changes[2].kind], [3, "built", "BP"]);
  assert.equal(summary([{ kind: "user", text: "q" }, tool("read_file", { path: "a.h" })]), null);
  assert.equal(summary([{ kind: "user", text: "q" }, tool("write_file", { path: "notes.txt", content: "a" })]).build, "");
});

// ── the conversation as shown ────────────────────────────────────────────────

const user = text => ({ kind: "user", text });
const tool = (name, args = {}, status = "done", result = "", more = {}) => ({ kind: "tool", id: name, name, arguments: args, status, result, progress: "", diagnostics: [], ...more });
const view = (rows, end = null, facts = {}, more = {}) => items(Object.assign(conversation("s", rows), { end, ...more }), { undo: [], dirty: [], discarded: [], editor: "Down", ...facts });
const kinds = list => list.map(i => i.kind);
const said = item => item.text.map(p => typeof p === "string" ? p : p.code ?? Object.values(p)[0]).join(" ");
const DECLINED = '<tool_use_error>{"success":false,"error":{"error_code":"DECLINED","message":"The user did not allow it."}}</tool_use_error>';
const outcome = (pkg, saved) => JSON.stringify({ success: true, data: { outcome: { package: pkg, applied_in_memory: true, save_status: saved ? "saved" : "not_saved" } } });
const header = tool("write_file", { path: "Source/A.h", content: "a\nb\n" }, "done", "created");

test("a build that failed and was fixed later is shown as resolved, with the fix", () => {
  const error = { file: "Source/A.cpp", line: 10, severity: "error", message: "undeclared" };
  const failed = tool("restart_editor", {}, "failed", "", { diagnostics: [error] });
  assert.deepEqual([view([user("x"), header, failed])[2].status, said(view([user("x"), header, failed])[2])], ["fail", "Rebuild failed · 1 compile error"]);
  const fix = tool("edit_file", { path: "Source/A.cpp", old_text: "bad", new_text: "good" });
  const step = view([user("x"), header, failed, fix, tool("restart_editor", {}, "done", '{"success":true,"data":{"quit_seconds":3.4,"build_seconds":6.4,"launch_seconds":22.3,"total_seconds":32.1}}')]);
  assert.deepEqual([step[2].status, said(step[2])], ["resolved", "Resolved 1 compile error"]);
  assert.match(JSON.stringify(step[2].detail), /A.cpp:10.*undeclared.*-bad.*\+good/);
  // The edit that fixed it is inside that step, and not a step of its own.
  assert.equal(step.length, 5);
  assert.deepEqual([said(step[3]), step[3].bar], ["Rebuilt and restarted Unreal Editor · 32 s", [3.4, 6.4, 22.3]]);
});

test("a compile error is shown with the compiler's code, when it has one", () => {
  const words = code => view([user("x"), header, tool("restart_editor", {}, "failed", "", { diagnostics: [{ file: "Source/A.cpp", line: 5, severity: "error", ...code, message: "undeclared" }] })])[2]
    .detail.text.map(part => typeof part === "string" ? part : Object.values(part)[0]).join("");
  assert.equal(words({ code: "C2065" }), "A.cpp:5 C2065 undeclared");
  assert.equal(words({}), "A.cpp:5 undeclared");
});

test("the result line counts the changes and names what is not saved", () => {
  const rows = [user("x"), header, tool("restart_editor"), tool("create_asset", { path: "/Game/T", name: "BP_A" }, "done", outcome("/Game/T/BP_A", false))];
  const result = view(rows, { outcome: "partial", error: "" }, { dirty: ["/Game/T/BP_A"] }).at(-1);
  assert.deepEqual([result.kind, result.kept, result.added, result.unsaved], ["result", 2, 2, ["/Game/T/BP_A"]]);
  assert.deepEqual(result.checks.filter(c => c[2] !== "quiet").map(c => c[1]), ["C++ compiled", "Editor stopped", "Blueprint not saved"]);
  const saved = view([...rows, tool("manage_asset", { action: "save", asset_path: "/Game/T/BP_A" }, "done", outcome("/Game/T/BP_A", true))]).at(-1);
  assert.ok(saved.checks.some(c => c[0] === "ok" && c[1] === "Blueprint saved"));
  const discarded = view(rows, null, { discarded: ["/Game/T/BP_A"] }).at(-1);
  assert.ok(discarded.checks.some(c => c[1] === "Blueprint change discarded"));
  // Nothing says that an asset is saved unless something saved it.
  assert.ok(!view(rows).at(-1).checks.some(c => /saved/i.test(c[1])));
});

test("a refused rebuild pauses the task, and resuming it goes on with the same task", () => {
  const rows = [user("x"), header, tool("restart_editor", {}, "failed", DECLINED), { kind: "assistant", text: "I stopped." }];
  const paused = view(rows, { outcome: "completed", error: "" });
  assert.deepEqual(kinds(paused), ["user", "step", "step", "say", "paused"]);
  assert.deepEqual([said(paused[2]), paused[4].why, paused[4].changed], ["Not allowed: rebuild and restart Unreal Editor", "declined", 1]);
  const on = view([...rows, user(CONTINUE_ALLOWED), tool("restart_editor")], { outcome: "completed", error: "" });
  assert.deepEqual(kinds(on), ["user", "step", "step", "say", "step", "step", "result"]);
  assert.equal(said(on[4]), "Rebuild declined, then allowed");
  // Nothing was compiled, so nothing failed to compile, and queued messages wait.
  assert.equal(summary(rows).build, "pending");
  assert.deepEqual([heldByRefusal({ rows }), heldByRefusal({ rows: [...rows, user(CONTINUE_ALLOWED), tool("restart_editor")] })], [true, false]);
  assert.equal(on.at(-1).kept, 1);
});

test("a stopped run offers to go on, and says so once it did", () => {
  const stopped = [user("x"), header, { kind: "info", text: "Stopped" }];
  const paused = view(stopped, { outcome: "cancelled", error: "" }).at(-1);
  assert.deepEqual([paused.kind, paused.why, paused.changed], ["paused", "stop", 1]);
  const left = view(stopped, { outcome: "cancelled", error: "", done: "Stopped by you" });
  assert.deepEqual(kinds(left), ["user", "step", "step", "result"]);
  const on = view([...stopped, user(CONTINUE), { kind: "assistant", text: "Done." }], { outcome: "completed", error: "" });
  assert.deepEqual(kinds(on), ["user", "step", "step", "say", "result"]);
  assert.equal(said(on[2]), "Stopped by you, then continued");
  assert.equal(view(stopped, { outcome: "cancelled", error: "", crashed: true }).at(-1).why, "crash");
});

test("a waiting call asks, and the answer stays as a line", () => {
  const chat = play(call("t", "restart_editor"), { event: "approval", tool: "restart_editor" });
  const facts = { undo: [], dirty: [], discarded: [], editor: "Ready" };
  assert.deepEqual(kinds(items(chat, facts)), ["ask"]);
  assert.equal(runLabel(chat), "Waiting for your approval");
  chat.rows[0].ask = "allow";
  assert.deepEqual(kinds(items(chat, facts)), ["allowed", "live"]);
  assert.equal(runLabel(chat), "Rebuilding Unreal Editor");
});

test("the live rebuild follows the editor", () => {
  const chat = play(call("t", "restart_editor"));
  const at = () => items(chat, { editor: "Ready" }).at(-1).at;
  chat.rows[0].editor = "Ready";
  assert.equal(at(), 0);
  for (const [to, stage] of [["Down", 1], ["Building", 1], ["Launching", 2], ["Ready", 3]]) {
    apply(chat, { event: "transition", from: "x", to, reason: "x" });
    assert.equal(at(), stage, to);
  }
});

test("the agent's list of steps is one card that follows its latest state", () => {
  const todos = done => ({ todos: ["a", "b"].map((content, i) => ({ content, status: i < done ? "completed" : "pending" })) });
  const list = view([user("x"), tool("update_todos", todos(0)), header, tool("update_todos", todos(1))], null, {}, { running: true });
  assert.deepEqual(kinds(list), ["user", "plan", "step"]);
  assert.deepEqual([list[1].done, list[1].todos], [1, ["a", "b"]]);
  assert.equal(runStep(conversation("s", [user("x"), tool("update_todos", todos(1))])), "Step 2 of 2");
  assert.equal(runStep(conversation("s", [user("x")])), "");
});

test("only connections that were made are drawn", () => {
  const edit = result => tool("edit_blueprint", { blueprint: "/Game/BP_D", operations: [{ action: "connect", source_node: "E", source_pin: "then", target_node: "F", target_pin: "execute" }, { action: "delete_node", node: "G" }] }, "done", result);
  const graph = view([user("x"), edit('{"success":true}')])[2];
  assert.deepEqual([graph.kind, graph.asset, graph.links], ["graph", "BP_D", [[["then", "E"], ["execute", "F"]]]]);
  assert.ok(!kinds(view([user("x"), edit('{"success":true,"data":{"results":[{"success": false}]}}')])).includes("graph"));
});

test("a reverted file says so everywhere, and a file changed later cannot be reverted", () => {
  const undo = state => [{ turn: 0, files: [{ path: "Source/A.h", state }] }];
  const [, step, result] = view([user("x"), header], null, { undo: undo("reverted") });
  assert.deepEqual([step.status, step.text[0], result.allReverted], ["stop", "Reverted ·", true]);
  const two = [{ turn: 0, files: [{ path: "a", state: "edited" }] }, { turn: 1, files: [{ path: "a", state: "changed" }] }];
  assert.deepEqual(undoable([0, 1], two), [{ path: "a", turns: [0, 1], state: "changed" }]);
  assert.deepEqual(undoable([0], two), [{ path: "a", turns: [0], state: "edited" }]);
});

test("attached files travel with the message and come out of it again", () => {
  assert.deepEqual(withoutFiles(withFiles("Look", ["Source/A.h", "/Game/BP_D"])), { text: "Look", files: ["Source/A.h", "/Game/BP_D"] });
  assert.equal(withFiles("Look", []), "Look");
  assert.deepEqual(withoutFiles("Look"), { text: "Look", files: [] });
});

test("coloured code is still the same code", () => {
  for (const line of ['\tUPROPERTY(EditAnywhere, Category = "A // b")', "#include \"A.h\"", "return x; // done", "", "class FOO_API AThing : public AActor"]) {
    assert.equal(highlight(line).map(p => p[1]).join(""), line);
  }
  assert.deepEqual(highlight("int32 A;")[0], ["k", "int32"]);
});

test("the context ring measures against the chosen model", () => {
  assert.deepEqual(contextUse({ context_used: 48200, context_window: 100 }, 1000000), { used: 48200, size: 1000000, percent: 5, over: false });
  assert.deepEqual(contextUse({ context_used: 300, context_window: 0 }, 200), { used: 300, size: 200, percent: 100, over: true });
  assert.deepEqual(contextUse(null, 200), { used: 0, size: 200, percent: 0, over: false });
  assert.deepEqual([tokens(999), tokens(48200), tokens(1050000)], ["999", "48.2k", "1.05M"]);
});

test("usage in a journal is not a row", () => {
  const chat = fromJournal("s", [user("x"), { kind: "usage", context_used: 10 }, { kind: "usage", context_used: 20 }], true);
  assert.deepEqual([chat.rows.length, chat.usage.context_used, chat.end.outcome], [1, 20, "stored"]);
});

test("a project says when it was opened", () => {
  const now = new Date(2026, 11, 22, 15).getTime(), ago = days => new Date(2026, 11, 22 - days, 10).getTime();
  assert.deepEqual([0, 1, 3, 7, 21, 80].map(d => openedWhen(ago(d), now)),
    ["Opened today", "Opened yesterday", "Opened 3 days ago", "Opened 1 week ago", "Opened 3 weeks ago", "Opened in October"]);
  assert.equal(openedWhen(0, now), "Not opened yet");
  assert.equal(new Date(unrealTime("2026.05.10-09.34.21")).toISOString(), "2026-05-10T09:34:21.000Z");
  assert.equal(unrealTime(""), 0);
});

test("the mark of a session", () => {
  assert.equal(sessionStatus({ stopped: true }, true, [])[0], "run");
  assert.equal(sessionStatus({ stopped: true }, false, [])[0], "warn");
  assert.equal(sessionStatus({ unsaved: ["/Game/A"] }, false, ["/Game/A"])[0], "review");
  assert.equal(sessionStatus({ unsaved: ["/Game/A"] }, false, [])[0], "done");
  assert.deepEqual([editorName("Down"), editorName("Ready", true), editorName("Crashed"), editorName(null)], ["Stopped", "Quitting", "Crashed", "Stopped"]);
});

test("a Blueprint that was read gives its nodes their names", () => {
  const read = tool("read_blueprint", { blueprint: "/Game/BP_D" }, "done", JSON.stringify({ success: true, data: { description: "## BP_D\n\n### Nodes (2 total)\n\nK2Node_Event_1: Event BeginPlay\nK2Node_CallFunction_0: Open Door\n" } }));
  const edit = tool("edit_blueprint", { blueprint: "/Game/BP_D", operations: [{ action: "connect", source_node: "K2Node_Event_1", source_pin: "then", target_node: "K2Node_CallFunction_0", target_pin: "execute" }] }, "done", '{"success":true}');
  const list = view([user("x"), read, edit]);
  assert.equal(said(list[2]), "Connected BeginPlay to Open Door");
  assert.deepEqual(list[3].links, [[["Event", "BeginPlay"], ["Function", "Open Door"]]]);
});

test("a compile that applied nothing does not undo what is known to be saved", () => {
  const edit = tool("edit_blueprint", { blueprint: "/Game/BP_D", operations: [] }, "done", outcome("/Game/BP_D", true));
  const compile = tool("compile_blueprint", { blueprint: "/Game/BP_D" }, "done", '{"success":true,"data":{"outcome":{"applied_in_memory":false,"compile_status":"succeeded","save_status":"not_requested","package":"/Game/BP_D"},"errors":0,"warnings":0}}');
  assert.deepEqual(view([user("x"), edit, compile]).at(-1).checks.filter(c => c[0] === "ok").map(c => c[1]), ["Blueprint compiled", "Blueprint saved"]);
});

test("a save right after the creation is part of that step", () => {
  const list = view([user("x"), tool("create_asset", { path: "/Game/T", name: "BP_A", parent_class: "/Script/G.AThing" }, "done", outcome("/Game/T/BP_A", false)),
    tool("manage_asset", { action: "save", asset_path: "/Game/T/BP_A" }, "done", outcome("/Game/T/BP_A", true))]);
  assert.deepEqual([kinds(list), said(list[1])], [["user", "step", "result"], "Created Blueprint BP_A"]);
});

test("a new file counts the lines it has in the end", () => {
  const made = summary([user("x"), tool("write_file", { path: "a.cpp", content: "a\nb\n" }, "done", "created"), tool("edit_file", { path: "a.cpp", old_text: "b", new_text: "c" })]);
  assert.deepEqual([made.added, made.removed], [2, 0]);
});

test("a run stopped at the question is stopped, not refused", () => {
  const open = tool("restart_editor", {}, "failed", DECLINED.replace("DECLINED", "STOPPED"));
  const list = view([user("x"), header, open, { kind: "info", text: "Stopped" }], { outcome: "cancelled", error: "" });
  assert.deepEqual([kinds(list), list.at(-1).why], [["user", "step", "paused"], "stop"]);
});
