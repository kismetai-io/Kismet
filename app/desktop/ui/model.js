// What the window shows, as plain data. No DOM here, so that node can test it.

/** A conversation. `rows` are shown in order. */
export function conversation(session = null, rows = []) {
  return { session, rows, running: false, stopping: false, editor: null, started: 0, queue: [], usage: null, budget: null, end: null };
}

const lastTool = (chat, test) => chat.rows.findLast(row => row.kind === "tool" && test(row));

/** Applies one event from the app. Returns true when something visible changed. */
export function apply(chat, event, now = Date.now()) {
  switch (event.event) {
    case "started":
      chat.session = event.session;
      return false;
    case "agent":
      return applyAgent(chat, event.type, event.data ?? {}, now);
    case "diagnostic": {
      // The runtime makes one call at a time, so it belongs to the open one.
      const tool = lastTool(chat, row => row.status === "running");
      if (!tool) return false;
      tool.diagnostics.push({ file: event.file, line: event.line, severity: event.severity, code: event.code, message: event.message });
      return true;
    }
    case "note":
    case "progress": {
      const tool = lastTool(chat, row => row.status === "running");
      if (tool) tool.progress = event.message;
      return Boolean(tool);
    }
    case "transition":
      chat.editor = event.to;
      if (!chat.running) return false;
      chat.rows.push({ kind: "editor", from: event.from, to: event.to, reason: event.reason, at: now });
      return true;
    case "approval": {
      const tool = lastTool(chat, row => row.status === "running");
      if (!tool) return false;
      tool.ask = "waiting";
      return true;
    }
    case "run_end":
      finish(chat, event);
      if (chat.started) chat.took = now - chat.started;
      return true;
  }
  return false;
}

function applyAgent(chat, type, data, now) {
  switch (type) {
    case "token_stats":
      chat.usage = data;
      return true;
    case "context_budget":
      chat.budget = data.after ?? null;
      return true;
    case "text_delta": {
      const last = chat.rows.at(-1);
      if (last?.kind === "assistant" && last.attempt === data.attempt_id && last.open) last.text += data.text;
      else chat.rows.push({ kind: "assistant", text: data.text, attempt: data.attempt_id, open: true });
      return true;
    }
    case "attempt_end": {
      const mine = row => row.kind === "assistant" && row.open && row.attempt === data.attempt_id;
      // The text of a failed attempt is sent again by the next one. A stopped answer stays.
      if (data.status !== "completed" && data.status !== "aborted") chat.rows = chat.rows.filter(row => !mine(row));
      chat.rows.filter(mine).forEach(row => { row.open = false; row.stopped = data.status === "aborted"; });
      return true;
    }
    case "tool_call":
      chat.rows.push({
        kind: "tool", id: data.tool_use_id, name: data.tool, arguments: data.args ?? {},
        status: "running", result: "", progress: "", diagnostics: [], started: now, editor: chat.editor,
      });
      return true;
    case "tool_result": {
      const tool = lastTool(chat, row => row.id === data.tool_use_id);
      if (!tool) return false;
      tool.status = data.is_error ? "failed" : "done";
      tool.result = typeof data.result === "string" ? data.result : JSON.stringify(data.result ?? "");
      tool.progress = "";
      if (tool.started) tool.seconds = Math.round((now - tool.started) / 1000);
      return true;
    }
  }
  return false;
}

function finish(chat, end) {
  chat.running = chat.stopping = false;
  if (end.session) chat.session = end.session;
  chat.end = { outcome: end.outcome, error: end.error ?? "", crashed: chat.editor === "Crashed", done: "" };
  for (const row of chat.rows) {
    if (row.kind === "tool" && row.status === "running") row.status = "unknown";
    if (row.kind === "assistant" && row.open) { row.open = false; row.stopped = true; }
  }
  if (end.outcome === "partial" && !end.error && end.unsaved?.length) {
    chat.rows.push({ kind: "info", text: `Changed and not saved yet: ${end.unsaved.join(", ")}` });
  } else if (end.outcome !== "completed") {
    const what = { cancelled: "Stopped", waiting_for_user: "Waiting for your answer", partial: "Ended with open points",
      uncertain: "Ended, and the effect of one call is not known" }[end.outcome] ?? "Failed";
    const kind = ["cancelled", "waiting_for_user"].includes(end.outcome) ? "info" : "error";
    chat.rows.push({ kind, text: end.error ? `${what}: ${end.error}` : what });
  }
}

/** A journal, as rows like the live ones. `stopped`: its last run did not end with an answer. */
export function fromJournal(session, entries, stopped = false) {
  const chat = conversation(session, entries.filter(entry => entry.kind !== "usage").map(entry => entry.kind === "tool"
    ? { progress: "", diagnostics: diagnosticsIn(entry.result), result: "", ...entry }
    : { ...entry }));
  chat.usage = entries.findLast(entry => entry.kind === "usage") ?? null;
  const last = chat.rows.at(-1);
  if (stopped) chat.end = { outcome: "stored", error: last?.kind === "error" ? last.text : "", crashed: false, done: "" };
  return chat;
}

/** The build errors inside a stored tool result. */
export function diagnosticsIn(result) {
  const parsed = parse(result);
  return (parsed?.error ?? parsed?.data)?.diagnostics ?? [];
}

const plain = result => String(result ?? "").replace(/^<tool_use_error>|<\/tool_use_error>$/g, "");

/** A tool's result, when it is a JSON object. */
function parse(result) {
  const text = plain(result);
  if (!text.startsWith("{")) return null;
  try {
    return JSON.parse(text);
  } catch {
    return null;
  }
}

/** One line that says what a call is about. */
export function callSummary(name, args) {
  if (typeof args?.path === "string" && typeof args.name === "string") return `${name} ${args.path}/${args.name}`;
  const first = ["path", "filter", "pattern", "blueprint", "asset_path", "name", "query", "folder"].find(key => typeof args?.[key] === "string");
  return first ? `${name} ${args[first]}` : name;
}

const base = path => String(path).split(/[\\/]/).at(-1);
const lines = text => typeof text === "string" && text ? text.replace(/\n$/, "").split("\n").length : 0;
const isSource = path => /\.(h|hpp|cpp|inl|cs)$/i.test(path);

/** [while it runs, when it is done, when it failed, the argument that names what it is about] */
const STEPS = {
  write_file: ["Writing", "Wrote", "Could not write", "path"],
  edit_file: ["Editing", "Edited", "Could not edit", "path"],
  read_file: ["Reading", "Read", "Could not read", "path"],
  read_blueprint: ["Reading Blueprint", "Read Blueprint", "Could not read Blueprint", "asset"],
  search_files: ["Searching for", "Searched for", "Could not search for", "pattern"],
  restart_editor: ["Rebuilding and restarting Unreal Editor", "Rebuilt and restarted Unreal Editor", "Unreal Editor was not rebuilt and restarted"],
  build_project: ["Building the project", "Built the project", "The project did not build"],
  run_tests: ["Running tests", "Ran tests", "Tests failed"],
  editor_status: ["Checking Unreal Editor", "Checked Unreal Editor", "Could not check Unreal Editor"],
  // Tools of the plugin, which the running editor carries out.
  update_todos: ["Planning", "Planned", "Could not plan"],
  ask_user: ["Asking you", "Asked you", "Could not ask you"],
  create_asset: ["Creating Blueprint", "Created Blueprint", "Could not create Blueprint", "asset"],
  compile_blueprint: ["Compiling", "Compiled", "Could not compile", "asset"],
  write_blueprint: ["Writing nodes into", "Wrote nodes into", "Could not write nodes into", "asset"],
  edit_blueprint: ["Editing", "Edited", "Could not edit", "asset"],
  insert_node: ["Adding a node to", "Added a node to", "Could not add a node to", "asset"],
  search_assets: ["Searching assets", "Searched assets", "Could not search assets", "query"],
  read_logs: ["Reading the editor log", "Read the editor log", "Could not read the editor log"],
  discover_tools: ["Loading more tools", "Loaded more tools", "Could not load more tools"],
};

const ASSET_ACTIONS = {
  save: ["Saving", "Saved", "Could not save", "asset"], duplicate: ["Duplicating", "Duplicated", "Could not duplicate", "asset"],
  rename: ["Renaming", "Renamed", "Could not rename", "asset"], move: ["Moving", "Moved", "Could not move", "asset"],
  delete: ["Deleting", "Deleted", "Could not delete", "asset"],
};

/** The asset a call of the plugin is about: its name, without the folder. */
function assetName(args) {
  if (typeof args?.path === "string" && typeof args.name === "string") return args.name;
  const key = ["asset_path", "blueprint", "blueprint_path", "path", "name"].find(k => typeof args?.[k] === "string");
  return key ? base(args[key]) : "";
}

const OTHER_ASSET = ["Creating", "Created", "Could not create", "asset"];
/** search_files without a pattern lists files. */
const LISTING = ["Listing files in", "Listed files in", "Could not list files in", "place"];
const listed = args => [args?.folder, args?.glob].filter(part => typeof part === "string" && part).join(" ") || "the project";
const isBlueprint = args => !args?.asset_type || /blueprint/i.test(args.asset_type);

/** A call in words: what is done, to what, of which kind, and for a changed file how many lines. */
export function stepLabel(name, args, status) {
  const known = name === "manage_asset" ? ASSET_ACTIONS[args?.action] : name === "create_asset" && !isBlueprint(args) ? OTHER_ASSET
    : name === "search_files" && typeof args?.pattern !== "string" ? LISTING : STEPS[name];
  if (!known) return { verb: "", target: callSummary(name, args), added: 0, removed: 0, badge: "" };
  const [running, done, failed, key] = known;
  const target = key === "asset" ? assetName(args) : key === "place" ? listed(args)
    : key && typeof args?.[key] === "string" ? (key === "path" ? base(args[key]) : args[key]) : "";
  const { added, removed } = status === "failed" ? { added: 0, removed: 0 } : written(name, args);
  const badge = !target ? "" : key === "asset" ? "BP" : key === "path" && isSource(target) ? "C++" : "";
  return { verb: { running, failed }[status] ?? done, target, added, removed, badge };
}

const written = (name, args) => ({
  added: name === "write_file" ? lines(args?.content) : name === "edit_file" ? lines(args?.new_text) : 0,
  removed: name === "edit_file" ? lines(args?.old_text) : 0,
});

const PHASED = new Set(["restart_editor", "build_project"]);

/** The rows as shown: what the editor went through during a build or a restart belongs to that step. */
export function shown(rows) {
  const out = [];
  for (const row of rows) {
    const last = out.at(-1);
    if (row.kind === "editor" && last?.row.kind === "tool" && PHASED.has(last.row.name)) last.phases.push(row);
    else out.push({ row, phases: [] });
  }
  return out;
}

/** What the plugin says a call did to a package: {package, applied_in_memory, save_status}. */
const outcomeOf = row => parse(row.result)?.data?.outcome;

/**
 * What the last request changed, from the calls that succeeded: the files with their texts, the assets,
 * and whether the C++ was built after its last change. Null when it changed nothing.
 */
export function summary(rows, names = nodeNames(rows)) {
  const start = rows.findLastIndex(row => row.kind === "user" && !isContinue(row.text));
  const changes = new Map();
  let build = "";
  const asset = (path, isNew) => {
    const change = changes.get(path) ?? { name: base(path), path, kind: "BP", isNew: false, saved: false, added: 0, removed: 0, parts: [] };
    change.isNew ||= isNew;
    changes.set(path, change);
    return change;
  };
  for (const row of rows.slice(start + 1)) {
    if (row.kind !== "tool") continue;
    const args = row.arguments ?? {};
    if (PHASED.has(row.name)) {
      // A refused rebuild compiled nothing.
      if (build && row.status !== "running" && !declined(row) && !UNANSWERED.test(row.result ?? "")) build = row.status === "done" ? "built" : "failed";
      continue;
    }
    if (row.status !== "done") continue;
    if ((row.name === "write_file" || row.name === "edit_file") && typeof args.path === "string") {
      const change = changes.get(args.path) ?? { name: base(args.path), path: args.path, kind: isSource(args.path) ? "C++" : "", isNew: false, saved: true, added: 0, removed: 0, parts: [] };
      const whole = row.name === "write_file";
      if (whole && !change.parts.length) change.isNew = /^created\b/i.test(row.result ?? "");
      const part = { whole, removed: whole ? "" : args.old_text ?? "", added: (whole ? args.content : args.new_text) ?? "" };
      // A file written whole starts again. What was cut from a new file was never there before.
      change.added = (whole ? 0 : change.added) + lines(part.added) - (change.isNew ? lines(part.removed) : 0);
      change.removed = whole ? 0 : change.removed + (change.isNew ? 0 : lines(part.removed));
      change.parts.push(part);
      changes.set(args.path, change);
      if (change.kind) build = "pending";
      continue;
    }
    const outcome = outcomeOf(row);
    if (row.name === "create_asset" && assetName(args)) asset(`${args.path ?? ""}/${assetName(args)}`, true);
    else if (outcome?.package && outcome.applied_in_memory) asset(outcome.package, false);
    const known = changes.get(outcome?.package ?? args.asset_path);
    if (known) {
      if (row.name === "manage_asset" && args.action === "save") known.saved = true;
      // A call that applied nothing, such as a compile, says "not saved" and means itself.
      else if (outcome?.applied_in_memory) known.saved = outcome.save_status === "saved";
      if (["succeeded", "failed"].includes(outcome?.compile_status)) known.compiled = outcome.compile_status;
      const links = connections(row, names);
      if (links.length) known.graph = { where: args.graph || "EventGraph", links: [...known.graph?.links ?? [], ...links] };
    }
  }
  if (!changes.size) return null;
  const list = [...changes.values()];
  return { changes: list, added: list.reduce((n, c) => n + c.added, 0), removed: list.reduce((n, c) => n + c.removed, 0), build };
}

/** The nodes that a read of a Blueprint named: "BP_Door:K2Node_Event_0" is "Event BeginPlay". */
function nodeNames(rows) {
  const names = new Map();
  for (const row of rows) {
    if (row.name !== "read_blueprint" || row.status !== "done") continue;
    const list = parse(row.result)?.data?.description?.split("### Nodes")[1] ?? "";
    for (const [, id, title] of list.matchAll(/^(\w+): (.+)$/gm)) names.set(`${assetName(row.arguments)}:${id}`, title);
  }
  return names;
}

/** One end of a connection: [what it is, its name]. A node that was not read keeps its id, beside the pin. */
function end(row, names, node, pin) {
  const title = names.get(`${assetName(row.arguments)}:${node}`);
  if (!title) return [pin ?? "", node];
  return /^K2Node_\w*Event/.test(node) ? ["Event", title.replace(/^Event /, "")] : [/^K2Node_CallFunction/.test(node) ? "Function" : pin ?? "", title];
}

/** The connections an edit made: [[kind, node], [kind, node]]. None when a part of the edit failed. */
function connections(row, names) {
  if (row.name !== "edit_blueprint" || row.status !== "done" || /"success":\s*false/.test(row.result)) return [];
  const made = (row.arguments?.operations ?? []).filter?.(o => o.action === "connect" && o.source_node && o.target_node) ?? [];
  return made.map(o => [end(row, names, o.source_node, o.source_pin), end(row, names, o.target_node, o.target_pin)]);
}

// ── the conversation as shown ────────────────────────────────────────────────

export const CONTINUE = "Continue where you stopped.";
export const CONTINUE_ALLOWED = `${CONTINUE} The rebuild is allowed now.`;
const isContinue = text => text === CONTINUE || text === CONTINUE_ALLOWED;

const FILES = "\n\nFiles to look at first:\n";
/** A message with its attached files, as it goes to the agent. */
export const withFiles = (text, files) => files.length ? text + FILES + files.map(f => `- ${f}`).join("\n") : text;
/** The same, taken apart again. */
export function withoutFiles(text) {
  const at = text.lastIndexOf(FILES);
  const rest = at < 0 ? [] : text.slice(at + FILES.length).split("\n");
  return rest.length && rest.every(l => l.startsWith("- ")) ? { text: text.slice(0, at), files: rest.map(l => l.slice(2)) } : { text, files: [] };
}

const count = (n, one, many = `${one}s`) => `${n} ${n === 1 ? one : many}`;
const nice = text => { const parsed = parse(text); return parsed?.error?.message ?? (parsed ? JSON.stringify(parsed, null, 2) : plain(text)); };
const cut = text => text.length > 20000 ? `${text.slice(0, 20000)}\n…` : text;
const errorLines = row => row.diagnostics.filter(d => d.severity === "error")
  .flatMap((d, i) => [...(i ? ["\n"] : []), { dim: place(d) }, " ", ...(d.code ? [{ dim: d.code }, " "] : []), { bad: d.message }]);
const signed = (sign, text) => text ? text.replace(/\n$/, "").split("\n").map(line => `${sign}${line}`).join("\n") : "";
const replaced = args => [{ minus: signed("-", args.old_text) }, args.old_text && args.new_text ? (/\n./.test(args.old_text + args.new_text) ? "\n" : "  ") : "", { plus: signed("+", args.new_text) }].filter(part => typeof part !== "object" || Object.values(part)[0]);

/** What a step says when it is opened: {code} for a whole source file, or {text} in parts. */
function detailOf(row) {
  const args = row.arguments ?? {};
  if (row.status === "failed") return { text: [{ bad: cut(nice(row.result)) }] };
  if (row.name === "write_file") return isSource(args.path ?? "") ? { code: args.content ?? "" } : { text: [cut(args.content ?? "")] };
  if (row.name === "edit_file") return { text: replaced(args) };
  if (row.name === "ask_user") return { text: [(args.questions ?? []).map?.(q => [q.question, ...(q.options ?? []).map(o => `  ${o.label ?? o}`)].join("\n")).join("\n\n") ?? ""] };
  const data = parse(row.result)?.data;
  if (row.name === "read_blueprint" && data?.description) return { text: [cut(data.description.trim())] };
  if (row.name === "compile_blueprint" && data?.errors === 0) return { text: [data.warnings ? `No errors, ${count(data.warnings, "warning")}.` : "No errors, no warnings."] };
  if (data?.outcome?.summary && (STEPS[row.name] || ASSET_ACTIONS[args.action])) {
    return { text: [[row.name === "create_asset" && args.parent_class && `Parent class: ${String(args.parent_class).split(".").at(-1)}`, data.outcome.summary].filter(Boolean).join("\n")] };
  }
  const words = row.result ? cut(nice(row.result)) : "";
  return { text: STEPS[row.name] || ASSET_ACTIONS[args.action] ? [words] : [{ dim: JSON.stringify(args, null, 2) }, words && `\n${words}`] };
}

const seconds = (label, n, more = "") => `${label.padEnd(17)}${n.toFixed(1).padStart(5)} s${more}`;

/** Where a rebuild is: 0 closing, 1 compiling, 2 launching, 3 reconnecting. */
export function rebuildStage(row, phases) {
  const to = phases.at(-1)?.to;
  if (to === "Ready") return 3;
  if (to === "Launching" || phases.some(p => p.to === "Building") && to !== "Building") return 2;
  return to || row.editor !== "Ready" ? 1 : 0;
}

/** How a finished rebuild or build reads. `fixed`: a later one worked, after these edits. */
function buildStep(row, fixed) {
  const errors = row.diagnostics.filter(d => d.severity === "error").length;
  const restart = row.name === "restart_editor";
  if (row.status === "failed" && fixed && errors) {
    const edits = fixed.flatMap((edit, i) => [i ? "\n" : " ", ...replaced(edit)]);
    return { status: "resolved", text: [`Resolved ${count(errors, "compile error")}`], detail: { text: [...errorLines(row), ...(edits.length ? ["\n", { dim: "Fixed by:" }, ...edits] : [])] } };
  }
  if (row.status === "failed") {
    return { status: "fail", text: [`${restart ? "Rebuild" : "Build"} failed${errors ? ` · ${count(errors, "compile error")}` : ""}`],
      detail: { text: errors ? errorLines(row) : [{ bad: cut(nice(row.result)) }] }, open: true };
  }
  const took = parse(row.result)?.data ?? {};
  const total = took.total_seconds ?? took.seconds ?? row.seconds;
  const step = { status: "ok", text: [(restart ? "Rebuilt and restarted Unreal Editor" : "Built the project") + (total ? ` · ${Math.round(total)} s` : "")], detail: null };
  if (restart && took.launch_seconds !== undefined) {
    const { quit_seconds: quit = 0, build_seconds: build = 0, launch_seconds: launch } = took;
    step.bar = [quit, build, launch];
    step.detail = { text: [[...(quit ? [seconds("Closing editor", quit)] : []), seconds("Compiling C++", build), seconds("Launching editor", launch, ", ready")].join("\n")] };
  }
  return step;
}

const DECLINED = /"error_code":\s*"DECLINED"/;
/** The run was stopped while it waited for the approval: there is nothing to show. */
const UNANSWERED = /"error_code":\s*"STOPPED"/;
const declined = row => row.kind === "tool" && DECLINED.test(row.result ?? "");
/** Whether the last task waits because its rebuild was refused. */
export function heldByRefusal(chat) {
  const task = chat.rows.slice(chat.rows.findLastIndex(r => r.kind === "user") + 1);
  const last = task.findLast(r => r.kind === "tool" && r.name === "restart_editor");
  return Boolean(last && declined(last));
}

/** The edits between a build and the next one. */
function fixes(later) {
  const next = later.findIndex(r => r.kind === "tool" && PHASED.has(r.name));
  return later.slice(0, Math.max(next, 0)).filter(r => r.kind === "tool" && r.name === "edit_file" && r.status === "done");
}

function toolItem(row, phases, later) {
  if (declined(row)) return { kind: "step", status: "stop", text: ["Not allowed: rebuild and restart Unreal Editor"] };
  if (row.ask === "waiting" && row.status === "running") return { kind: "ask" };
  if (row.name === "restart_editor" && row.status === "running") return { kind: "live", at: rebuildStage(row, phases), started: row.started };
  if (PHASED.has(row.name) && (row.status === "done" || row.status === "failed")) {
    const fixed = later.some(r => r.kind === "tool" && PHASED.has(r.name) && r.status === "done");
    return { kind: "step", ...buildStep(row, fixed ? fixes(later).map(r => r.arguments) : null) };
  }
  const label = stepLabel(row.name, row.arguments, row.status);
  const text = [label.verb, label.target && { code: label.target, badge: label.badge },
    row.status !== "running" && label.added && { plus: `+${label.added}` }, row.status !== "running" && label.removed && { minus: `−${label.removed}` },
    row.status === "unknown" && { dim: "· result not recorded" }, row.status === "running" && row.progress && { dim: `· ${row.progress}` }].filter(Boolean);
  const detail = row.status === "running" || row.status === "unknown" ? null : detailOf(row);
  return { kind: "step", status: { done: "ok", failed: "fail", unknown: "stop", running: "run" }[row.status], text, detail, path: row.arguments?.path,
    open: row.name === "ask_user" };
}

const EDITOR_WORDS = { Ready: ["ok", "Unreal Editor is ready"], Crashed: ["fail", "Unreal Editor crashed"], Down: ["stop", "Unreal Editor closed"],
  Launching: ["ok", "Unreal Editor is starting"], Building: ["ok", "The project is being compiled"] };

/** One request and what followed it, up to the next one. A request to go on belongs to the one it continues. */
function groups(rows) {
  const out = [];
  let turn = -1;
  for (const row of rows) {
    if (row.kind === "user") turn++;
    if (!out.length || row.kind === "user" && !isContinue(row.text)) out.push({ rows: [], turns: [] });
    const group = out.at(-1);
    group.rows.push(row);
    if (turn >= 0 && !group.turns.includes(turn)) group.turns.push(turn);
  }
  return out;
}

/** The text files of a group that can be taken back or put back: path, state, and the runs that changed it. */
export function undoable(turns, undo) {
  const files = new Map();
  for (const { turn, files: changed } of undo.filter(u => turns.includes(u.turn))) {
    for (const { path, state } of changed) files.set(path, [...files.get(path) ?? [], { turn, state }]);
  }
  return [...files].map(([path, runs]) => ({ path, turns: runs.map(r => r.turn),
    state: runs[0].state === "reverted" ? "reverted" : runs.at(-1).state === "changed" ? "changed" : "edited" }));
}

/**
 * The conversation as shown. `facts`: undo (the recorded changes), dirty (what the editor has unsaved),
 * discarded (what the user threw away), editor (its state).
 */
export function items(chat, facts) {
  const all = groups(chat.rows);
  return all.flatMap((group, i) => groupItems(chat, group, i === all.length - 1, facts));
}

function groupItems(chat, group, last, facts) {
  const files = undoable(group.turns, facts.undo ?? []);
  const stateOf = path => files.find(f => f.path === String(path ?? "").replaceAll("\\", "/"))?.state;
  const working = last && chat.running;
  const todos = group.rows.filter(r => r.kind === "tool" && r.name === "update_todos" && Array.isArray(r.arguments?.todos)).at(-1)?.arguments.todos;
  const refused = group.rows.findLast(r => r.kind === "tool" && r.name === "restart_editor");
  const no = !working && refused && declined(refused);
  const names = nodeNames(chat.rows), inside = new Set();
  const out = [];
  let planned = false;
  const list = shown(group.rows);
  list.forEach(({ row, phases }, i) => {
    const push = item => out.push({ row, ...item });
    const ending = i === list.length - 1 && last && chat.end;
    if (row.kind === "user") {
      if (!isContinue(row.text)) push({ kind: "user", ...withoutFiles(row.text) });
      else if (row.text === CONTINUE_ALLOWED) push({ kind: "step", status: "stop", text: ["Rebuild declined, then allowed"] });
    }
    else if (row.kind === "assistant") push({ kind: "say", text: row.text });
    else if (row.kind === "note") push(row);
    else if (row.kind === "editor") { const [status, text] = EDITOR_WORDS[row.to] ?? ["ok", `Unreal Editor: ${row.to}`]; push({ kind: "step", status, text: [text] }); }
    else if (row.kind === "info" || row.kind === "error") {
      if (ending) return;
      const on = list[i + 1]?.row;
      if (on?.kind === "user" && isContinue(on.text)) push({ kind: "step", status: "stop", text: [row.text === "Stopped" ? "Stopped by you, then continued" : `${row.text}. Then continued`] });
      else push({ kind: "step", status: row.kind === "error" ? "fail" : "stop", text: [row.text === "Stopped" ? "Stopped by you" : row.text] });
    }
    else if (row.name === "update_todos") {
      if (planned || !todos) return;
      planned = true;
      const done = todos.filter(t => t.status === "completed").length;
      push({ kind: "plan", todos: todos.map(t => t.content), done, active: working, declined: Boolean(no), seconds: last && !working && chat.took ? Math.round(chat.took / 1000) : 0 });
    }
    else if (!inside.has(row)) {
      const later = group.rows.slice(group.rows.indexOf(row) + 1);
      const item = toolItem(row, phases, later);
      // What fixed a build is said in the build's own step, and a save right after "Created" in that one.
      if (item.status === "resolved") for (const edit of fixes(later)) if (stateOf(edit.arguments?.path) !== "reverted") inside.add(edit);
      const [next] = later, made = `${row.arguments?.path}/${row.arguments?.name}`;
      if (row.name === "create_asset" && row.status === "done" && next?.name === "manage_asset" && next.status === "done" && next.arguments?.action === "save" && next.arguments.asset_path === made) {
        inside.add(next);
        item.detail.text.push("\nSaved.");
      }
      if (item.kind === "step" && ["write_file", "edit_file"].includes(row.name) && row.status === "done" && stateOf(row.arguments?.path) === "reverted") {
        item.status = "stop";
        item.text = ["Reverted ·", ...item.text];
      }
      if (UNANSWERED.test(row.result ?? "")) return;
      if (row.ask === "allow" || row.ask === "always") push({ kind: "allowed", always: row.ask === "always" });
      const links = connections(row, names);
      if (links.length === 1 && row.arguments.operations.length === 1) item.text = ["Connected", { code: links[0][0][1] }, "to", { code: links[0][1][1] }];
      push(item);
      if (links.length) push({ kind: "graph", asset: assetName(row.arguments), where: row.arguments.graph || "EventGraph", links });
    }
  });
  if (working) return out;
  const sum = summary(group.rows, names);
  const paused = last && chat.end && !["completed", "partial", "waiting_for_user", "uncertain"].includes(chat.end.outcome) || last && no;
  const texts = sum?.changes.filter(c => c.kind !== "BP") ?? [];
  if (paused && !chat.end?.done) {
    const gone = files.filter(f => f.state === "reverted").map(f => base(f.path));
    const why = no ? "declined" : chat.end.crashed ? "crash" : chat.end.outcome === "cancelled" ? "stop" : chat.end.outcome === "stored" && !chat.end.error ? "stored" : "error";
    out.push({ kind: "paused", why, error: chat.end?.error ?? "", files, gone, changed: texts.length, source: texts.every(c => c.kind === "C++"), assets: (sum?.changes.length ?? 0) - texts.length,
      done: todos?.filter(t => t.status === "completed").length ?? 0, steps: todos?.length ?? 0, check: Boolean(chat.end?.check && gone.length),
      changes: sum ? result(sum, files, last, facts).changes : [], row: chat.end ?? group.rows[0] });
    return out;
  }
  if (last && chat.end?.done) out.push({ kind: "step", status: "stop", text: [chat.end.done], row: chat.end });
  if (last && chat.end && !paused) {
    const row = chat.rows.at(-1);
    const covered = chat.end.outcome === "partial" && !chat.end.error && sum;
    if (["info", "error"].includes(row.kind) && !covered) out.push({ kind: "info", parts: [row.text], row });
  }
  if (sum) out.push({ kind: "result", ...result(sum, files, last, facts), files, title: withoutFiles(group.rows[0].text ?? "").text, row: group.rows[0] });
  return out;
}

/** The line under an answer: what changed, and what was checked. */
function result(sum, files, last, { dirty = [], discarded = [], editor = null }) {
  const reverted = path => files.find(f => f.path === path.replaceAll("\\", "/"))?.state === "reverted";
  const unsaved = [];
  const changes = sum.changes.map(change => {
    if (change.kind !== "BP") return { ...change, reverted: reverted(change.path), note: reverted(change.path) ? "Reverted" : [change.added && `+${change.added}`, change.removed && `−${change.removed}`].filter(Boolean).join(" ") };
    const open = dirty.includes(change.path);
    if (open) unsaved.push(change.path);
    const state = open ? " · not saved" : discarded.includes(change.path) ? null : change.saved ? " · saved" : "";
    return { ...change, unsaved: open, reverted: false, note: state === null ? "Change discarded" : (change.isNew ? "Created" : "Modified") + state };
  });
  const checks = [];
  if (sum.build) checks.push({ built: ["ok", "C++ compiled"], failed: ["no", "C++ did not compile"], pending: ["todo", "C++ not compiled"] }[sum.build]);
  const assets = changes.filter(c => c.kind === "BP");
  if (assets.some(c => c.compiled === "failed")) checks.push(["no", "Blueprint did not compile"]);
  else if (!sum.build && assets.length && assets.every(c => c.compiled)) checks.push(["ok", "Blueprint compiled"]);
  if (last && editor) checks.push(editor === "Ready" ? ["ok", "Editor ready", "quiet"] : ["todo", `Editor ${editorName(editor).toLowerCase()}`]);
  if (unsaved.length) checks.push(["todo", "Blueprint not saved"]);
  else if (assets.some(c => c.note === "Change discarded")) checks.push(["no", "Blueprint change discarded"]);
  else if (assets.length && assets.every(c => c.saved)) checks.push(["ok", "Blueprint saved"]);
  checks.push(["todo", "Playtest not run", "quiet"]);
  const kept = changes.filter(c => !c.reverted);
  return { changes, checks, unsaved, kept: kept.length, added: kept.reduce((n, c) => n + c.added, 0), allReverted: changes.length > 0 && !kept.length };
}

/** What the run is doing now, in one line. */
export function runLabel(chat) {
  const last = chat.rows.at(-1);
  const tool = lastTool(chat, row => row.status === "running");
  if (tool?.ask === "waiting") return "Waiting for your approval";
  if (tool?.name === "restart_editor") return "Rebuilding Unreal Editor";
  if (tool) { const { verb, target } = stepLabel(tool.name, tool.arguments, "running"); return `${verb} ${target}`.trim(); }
  if (last?.kind === "assistant" && last.open) return "Answering";
  return chat.rows.slice(chat.rows.findLastIndex(r => r.kind === "user") + 1).some(r => r.kind === "tool") ? "Thinking" : "Reading the project";
}

/** What the running call works on, or "". */
export function runTarget(chat) {
  const tool = lastTool(chat, row => row.status === "running" && /^(write|edit|insert|create|manage|layout)_/.test(row.name));
  return tool ? stepLabel(tool.name, tool.arguments, "running").target : "";
}

/** "Step 2 of 4", from the agent's own plan. */
export function runStep(chat) {
  const start = chat.rows.findLastIndex(r => r.kind === "user" && !isContinue(r.text));
  const todos = chat.rows.slice(start + 1).findLast(r => r.name === "update_todos" && Array.isArray(r.arguments?.todos))?.arguments.todos;
  if (!todos?.length) return "";
  return `Step ${Math.min(todos.filter(t => t.status === "completed").length + 1, todos.length)} of ${todos.length}`;
}

/** The words of one line of C++, with a class for each: c comment, s string, m macro, k keyword, t type. */
export function highlight(line) {
  const word = /(\/\/.*$)|("(?:[^"\\]|\\.)*")|(^\s*#\w+)|\b(UCLASS|USTRUCT|UENUM|UINTERFACE|UPROPERTY|UFUNCTION|GENERATED_BODY|TEXT)\b|\b(class|struct|enum|public|private|protected|static|virtual|override|void|int32|float|double|bool|return|if|else|for|while|const|nullptr|true|false|this)\b|\b([AUF][A-Z]\w+)\b/g;
  const out = [];
  let at = 0;
  for (const m of line.matchAll(word)) {
    if (m.index > at) out.push(["", line.slice(at, m.index)]);
    out.push([m[1] ? "c" : m[2] ? "s" : m[3] || m[4] ? "m" : m[5] ? "k" : "t", m[0]]);
    at = m.index + m[0].length;
  }
  if (at < line.length) out.push(["", line.slice(at)]);
  return out;
}

/** 48200 as "48.2k". */
export const tokens = n => n >= 1e6 ? `${(n / 1e6).toFixed(2).replace(/\.?0+$/, "")}M` : n >= 1000 ? `${(n / 1000).toFixed(1).replace(/\.0$/, "")}k` : String(n);

/** How full the context is. `size` is the window of the model that is chosen now. */
export function contextUse(usage, size) {
  const used = usage?.context_used ?? 0, total = size || usage?.context_window || 0;
  return { used, size: total, percent: total ? Math.min(100, Math.round(used / total * 100)) : 0, over: total > 0 && used > total };
}

/** When a project was last opened, in words. `at` is in milliseconds. */
export function openedWhen(at, now = Date.now()) {
  if (!at) return "Not opened yet";
  const start = ms => { const d = new Date(ms); return new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime(); };
  const days = Math.round((start(now) - start(at)) / 86400000);
  if (days <= 0) return "Opened today";
  if (days === 1) return "Opened yesterday";
  if (days < 7) return `Opened ${days} days ago`;
  if (days < 35) return `Opened ${count(Math.floor(days / 7), "week")} ago`;
  const date = new Date(at), year = date.getFullYear() === new Date(now).getFullYear() ? "" : ` ${date.getFullYear()}`;
  return `Opened in ${date.toLocaleString("en-US", { month: "long" })}${year}`;
}

/** Unreal's "2026.05.10-09.34.21" (UTC) in milliseconds, or 0. */
export function unrealTime(text) {
  const parts = /^(\d+)\.(\d+)\.(\d+)-(\d+)\.(\d+)\.(\d+)/.exec(text ?? "")?.slice(1).map(Number);
  return parts ? Date.UTC(parts[0], parts[1] - 1, ...parts.slice(2)) : 0;
}

/** What the mark of a session says: [icon, words]. */
export function sessionStatus(session, running, dirty) {
  if (running) return ["run", "Running"];
  if (session.stopped) return ["warn", "Stopped before it finished"];
  return session.unsaved?.some(asset => dirty.includes(asset)) ? ["review", "Has unsaved changes to review"] : ["done", "Done"];
}

/** Sessions under "Today", "Yesterday" and "Earlier", in the order given. `changed` is in seconds. */
export function byDay(sessions, now = Date.now()) {
  const day = ms => { const d = new Date(ms); return new Date(d.getFullYear(), d.getMonth(), d.getDate()).getTime(); };
  const today = day(now), yesterday = day(today - 1);
  const groups = [];
  for (const session of sessions) {
    const at = day(session.changed * 1000);
    const label = at >= today ? "Today" : at >= yesterday ? "Yesterday" : "Earlier";
    if (groups.at(-1)?.label !== label) groups.push({ label, sessions: [] });
    groups.at(-1).sessions.push(session);
  }
  return groups;
}

export function place(diagnostic) {
  return diagnostic.line ? `${base(diagnostic.file)}:${diagnostic.line}` : base(diagnostic.file ?? "");
}

/** The state as the window calls it. `closing`: this window has asked the editor to quit. */
export function editorName(state, closing = false) {
  return closing && state === "Ready" ? "Quitting" : state === "Down" || !state ? "Stopped" : state;
}

/** Which editor actions make sense now. `busy`: a command or an agent run is active. */
export function editorButtons(state, busy) {
  const on = Boolean(state) && !busy;
  const closed = state === "Down" || state === "Crashed";
  return { restart: on && (closed || state === "Ready"), quit: on && state === "Ready", open: on && closed };
}

/** Splits a command line the way a person types it. */
export function splitArgs(text) {
  return [...text.matchAll(/(?:[^\s"]|"[^"]*")+/g)].map(match => match[0].replaceAll('"', ""));
}

export function joinArgs(args) {
  return args.map(arg => /\s/.test(arg) ? `"${arg}"` : arg).join(" ");
}
