// What the window shows, as plain data. No DOM here, so that node can test it.

/** A conversation. `rows` are shown in order. */
export function conversation(session = null, rows = []) {
  return { session, rows, running: false, stopping: false };
}

const lastTool = (chat, test) => chat.rows.findLast(row => row.kind === "tool" && test(row));

/** Applies one event from the app. Returns true when something visible changed. */
export function apply(chat, event) {
  switch (event.event) {
    case "started":
      chat.session = event.session;
      return false;
    case "agent":
      return applyAgent(chat, event.type, event.data ?? {});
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
      if (!chat.running) return false;
      chat.rows.push({ kind: "editor", from: event.from, to: event.to, reason: event.reason });
      return true;
    case "run_end":
      finish(chat, event);
      return true;
  }
  return false;
}

function applyAgent(chat, type, data) {
  switch (type) {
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
        status: "running", result: "", progress: "", diagnostics: [],
      });
      return true;
    case "tool_result": {
      const tool = lastTool(chat, row => row.id === data.tool_use_id);
      if (!tool) return false;
      tool.status = data.is_error ? "failed" : "done";
      tool.result = typeof data.result === "string" ? data.result : JSON.stringify(data.result ?? "");
      tool.progress = "";
      return true;
    }
  }
  return false;
}

function finish(chat, end) {
  chat.running = chat.stopping = false;
  if (end.session) chat.session = end.session;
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

/** A journal, as rows like the live ones. */
export function fromJournal(session, entries) {
  return conversation(session, entries.map(entry => entry.kind === "tool"
    ? { progress: "", diagnostics: diagnosticsIn(entry.result), result: "", ...entry }
    : { ...entry }));
}

/** The build errors inside a stored tool result. */
export function diagnosticsIn(result) {
  const text = String(result ?? "").replace(/^<tool_use_error>|<\/tool_use_error>$/g, "");
  if (!text.startsWith("{")) return [];
  try {
    const parsed = JSON.parse(text);
    return (parsed?.error ?? parsed?.data)?.diagnostics ?? [];
  } catch {
    return [];
  }
}

/** One line that says what a call is about. */
export function callSummary(name, args) {
  if (typeof args?.path === "string" && typeof args.name === "string") return `${name} ${args.path}/${args.name}`;
  const first = ["path", "filter", "pattern", "blueprint", "asset_path", "name", "query", "folder"].find(key => typeof args?.[key] === "string");
  return first ? `${name} ${args[first]}` : name;
}

export function place(diagnostic) {
  return diagnostic.line ? `${diagnostic.file}(${diagnostic.line})` : diagnostic.file ?? "";
}

/** Which editor buttons make sense now. */
export function editorButtons(state, busy) {
  const on = state !== null && !busy;
  return {
    launch: on && (state === "Down" || state === "Crashed"),
    restart: on && (state === "Ready" || state === "Crashed"),
    quit: on && state === "Ready",
  };
}

/** Splits a command line the way a person types it. */
export function splitArgs(text) {
  return [...text.matchAll(/(?:[^\s"]|"[^"]*")+/g)].map(match => match[0].replaceAll('"', ""));
}

export function joinArgs(args) {
  return args.map(arg => /\s/.test(arg) ? `"${arg}"` : arg).join(" ");
}
