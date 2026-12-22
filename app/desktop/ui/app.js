import { apply, callSummary, conversation, editorButtons, fromJournal, joinArgs, place, splitArgs } from "./model.js";

const { invoke } = window.__TAURI__.core;
const $ = id => document.getElementById(id);

let chat = conversation();
let editor = { state: null };
let editorBusy = false;
let choices = { settings: {}, providers: [], models: [], key_store: "" };

/** Text is always set as text, never as HTML: much of it comes from a model. */
function element(tag, className, text) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

// ── transcript ───────────────────────────────────────────────────────────────

const drawn = new WeakMap();

function drawRow(row) {
  if (row.kind !== "tool") {
    const text = row.kind === "editor" ? `Editor: ${row.from} → ${row.to} (${row.reason})` : row.text;
    const node = element("div", `row ${row.kind}`, text);
    if (row.stopped) node.append(element("small", "", " [stopped]"));
    return node;
  }
  const node = element("div", `row tool ${row.status}`);
  const details = element("details");
  const head = element("summary");
  const states = { running: "running", done: "done", failed: "failed", unknown: "result not recorded" };
  head.append(element("code", "", callSummary(row.name, row.arguments)), element("span", "status", states[row.status]));
  details.append(head, element("pre", "", JSON.stringify(row.arguments, null, 2)));
  if (row.result) details.append(element("pre", "", row.result));
  node.append(details);
  if (row.progress) node.append(element("div", "progress", row.progress));
  if (row.diagnostics.length) {
    const list = element("ul", "diagnostics");
    for (const d of row.diagnostics) {
      const item = element("li", d.severity);
      item.append(element("code", "", place(d)), ` ${d.severity}${d.code ? ` ${d.code}` : ""}: ${d.message}`);
      list.append(item);
    }
    node.append(list);
  }
  return node;
}

/** Redraws only the rows that changed, so an opened row stays open. */
function drawChat() {
  const box = $("transcript");
  const atEnd = box.scrollHeight - box.scrollTop - box.clientHeight < 60;
  const nodes = chat.rows.map(row => {
    const version = JSON.stringify(row);
    const old = drawn.get(row);
    if (old?.version === version) return old.node;
    const node = drawRow(row);
    if (old?.node.querySelector("details")?.open) node.querySelector("details").open = true;
    drawn.set(row, { version, node });
    return node;
  });
  if (!nodes.length) nodes.push(element("p", "empty", "Ask for a change in C++, in Blueprints, or in both. The run goes on while the editor restarts."));
  if (nodes.length !== box.children.length || nodes.some((node, i) => box.children[i] !== node)) box.replaceChildren(...nodes);
  if (atEnd) box.scrollTop = box.scrollHeight;
  $("send").hidden = chat.running;
  $("stop").hidden = !chat.running;
  $("stop").disabled = chat.stopping;
  $("new-session").disabled = chat.running;
}

// A web view draws no frames while its window is covered or minimised (WKWebView stops them at once),
// so a hidden page draws from a timer. The conversation is then up to date when the window comes back.
let waiting = false;
const draw = () => { if (waiting) { waiting = false; drawChat(); } };
const redraw = () => {
  if (waiting) return;
  waiting = true;
  if (document.hidden) setTimeout(draw);
  else requestAnimationFrame(draw);
};
document.addEventListener("visibilitychange", draw);

// ── editor and notices ───────────────────────────────────────────────────────

function drawEditor() {
  const label = $("editor-state");
  label.textContent = editor.state ? `Editor: ${editor.state}` : "No project";
  label.dataset.state = editor.state ?? "none";
  label.title = editor.crash_log ? `Log: ${editor.crash_log}` : "";
  const buttons = editorButtons(editor.state, editorBusy);
  for (const button of document.querySelectorAll("[data-editor]")) button.disabled = !buttons[button.dataset.editor];
}

let retry = null;

function notice(text, action = null) {
  $("notice").hidden = !text;
  $("notice").firstElementChild.textContent = text.charAt(0).toUpperCase() + text.slice(1);
  retry = action;
  $("notice-save").hidden = $("notice-discard").hidden = !action;
}

async function editorCommand(action, unsaved = "refuse") {
  notice("");
  editorBusy = true;
  drawEditor();
  try {
    await invoke("editor", { action, unsaved });
  } catch (error) {
    // Only a person decides what happens to unsaved work.
    const unsavedWork = unsaved === "refuse" && /^unsaved changes/.test(error);
    notice(`${error}`.replace(" Pass --save or --discard", ""), unsavedWork ? action : null);
  }
  editorBusy = false;
  drawEditor();
}

// ── sessions and runs ────────────────────────────────────────────────────────

async function loadSessions() {
  const sessions = await invoke("list_sessions").catch(() => []);
  $("sessions").replaceChildren(...sessions.map(session => {
    const item = element("li");
    const button = element("button", session.id === chat.session ? "current" : "", session.title);
    button.append(element("small", "", new Date(session.changed * 1000).toLocaleString()));
    button.dataset.session = session.id;
    button.onclick = () => openSession(session.id);
    item.append(button);
    return item;
  }));
}

async function openSession(id) {
  if (chat.running) return notice("Stop the run first.");
  try {
    chat = fromJournal(id, await invoke("read_session", { id }));
    drawChat();
    $("transcript").scrollTop = $("transcript").scrollHeight;
  } catch (error) {
    notice(`${error}`);
  }
  loadSessions();
}

async function send() {
  const prompt = $("prompt").value.trim();
  if (!prompt || chat.running) return;
  notice("");
  chat.rows.push({ kind: "user", text: prompt });
  chat.running = true;
  drawChat();
  try {
    await invoke("start_run", { prompt, session: chat.session });
    $("prompt").value = "";
  } catch (error) {
    apply(chat, { event: "run_end", outcome: "failed", error: `${error}` });
    redraw();
  }
}

// ── attach ───────────────────────────────────────────────────────────────────

async function showProject() {
  const path = await invoke("attached_project");
  $("project-name").textContent = path ? path.split(/[\\/]/).at(-1).replace(/\.uproject$/i, "") : "No project";
  $("project-name").title = path ?? "";
  $("change-project").textContent = path ? "Change…" : "Attach…";
  if (path) $("attach-path").value = path;
  editor = path ? await invoke("editor_now").catch(() => ({ state: null })) : { state: null };
  drawEditor();
  await loadSessions();
  return path;
}

async function attach() {
  $("checks").replaceChildren();
  $("attach-error").hidden = true;
  $("attach-go").disabled = true;
  try {
    await invoke("attach", { path: $("attach-path").value });
    chat = conversation();
    drawChat();
    await showProject();
    $("attach-cancel").textContent = "Done";
  } catch (error) {
    $("attach-error").textContent = `${error}`;
    $("attach-error").hidden = false;
  }
  $("attach-go").disabled = false;
}

// ── settings ─────────────────────────────────────────────────────────────────

function showProvider() {
  const id = $("set-provider").value;
  const provider = choices.providers.find(p => p.id === id);
  $("models").replaceChildren(...choices.models.filter(m => m.provider === id).map(m => {
    const option = element("option", "", m.name);
    option.value = m.id;
    return option;
  }));
  $("set-key").value = "";
  // "Windows Credential Manager", or "the macOS Keychain".
  const store = choices.key_store;
  $("key-state").textContent = provider?.has_key ? `A key is stored in ${store}. Leave this empty to keep it.`
    : provider?.local ? "A local server needs no key." : `Stored in ${store}, not in a file.`;
  $("delete-key").hidden = !provider?.has_key;
  $("set-base").placeholder = provider?.base_url ?? "";
}

async function openSettings() {
  choices = await invoke("get_settings");
  $("set-provider").replaceChildren(...choices.providers.map(p => {
    const option = element("option", "", p.option && p.option !== "API key" ? `${p.name} (${p.option})` : p.name);
    option.value = p.id;
    return option;
  }));
  const { provider, model, base_url, editor_args } = choices.settings;
  $("set-provider").value = provider;
  $("set-model").value = model;
  $("set-base").value = base_url;
  $("set-args").value = joinArgs(editor_args);
  $("settings-error").hidden = true;
  showProvider();
  if (!$("settings-dialog").open) $("settings-dialog").showModal();
}

async function saveSettings(key) {
  const settings = {
    provider: $("set-provider").value, model: $("set-model").value.trim(), base_url: $("set-base").value.trim(),
    editor_args: splitArgs($("set-args").value),
  };
  try {
    if (!settings.model) throw "Choose a model.";
    await invoke("save_settings", { settings, key });
    $("set-key").value = "";
    return true;
  } catch (error) {
    $("settings-error").textContent = `${error}`;
    $("settings-error").hidden = false;
    return false;
  }
}

// ── wiring ───────────────────────────────────────────────────────────────────

for (const button of document.querySelectorAll("[data-editor]")) button.onclick = () => editorCommand(button.dataset.editor);
$("notice-save").onclick = () => editorCommand(retry, "save");
$("notice-discard").onclick = () => editorCommand(retry, "discard");
$("notice-close").onclick = () => notice("");
$("composer").onsubmit = event => { event.preventDefault(); send(); };
$("prompt").onkeydown = event => {
  if (event.key === "Enter" && !event.shiftKey && !event.isComposing) { event.preventDefault(); send(); }
};
$("stop").onclick = () => { chat.stopping = true; drawChat(); invoke("stop_run"); };
$("new-session").onclick = () => { chat = conversation(); drawChat(); loadSessions(); $("prompt").focus(); };
$("change-project").onclick = () => {
  $("checks").replaceChildren();
  $("attach-error").hidden = true;
  $("attach-cancel").textContent = "Close";
  $("attach-dialog").showModal();
};
$("attach-browse").onclick = async () => { const path = await invoke("browse"); if (path) $("attach-path").value = path; };
$("attach-go").onclick = attach;
$("attach-path").onkeydown = event => { if (event.key === "Enter") { event.preventDefault(); attach(); } };
$("open-settings").onclick = openSettings;
$("set-provider").onchange = () => {
  $("set-model").value = choices.models.find(m => m.provider === $("set-provider").value)?.id ?? "";
  $("set-base").value = "";
  showProvider();
};
$("settings-save").onclick = async () => { if (await saveSettings($("set-key").value.trim() || null)) $("settings-dialog").close(); };
$("delete-key").onclick = async () => { if (await saveSettings("")) openSettings(); };

await window.__TAURI__.event.listen("kismet", ({ payload }) => {
  if (payload.event === "editor") {
    editor = payload;
    drawEditor();
  } else if (payload.event === "check") {
    const item = element("li", payload.ok ? "ok" : "missing");
    item.append(element("b", "", payload.name), element("span", "", `${payload.ok ? "" : "Missing: "}${payload.detail}`));
    $("checks").append(item);
  } else {
    if (apply(chat, payload)) redraw();
    if (payload.event === "run_end" || payload.event === "started") loadSessions();
  }
});
drawChat();
if (!await showProject()) $("attach-dialog").showModal();
document.body.dataset.ready = "true";
