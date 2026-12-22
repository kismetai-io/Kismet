// The message box: runs, the queue, attached files, the model, the context ring and the slash commands.

import { apply, contextUse, CONTINUE, CONTINUE_ALLOWED, conversation, heldByRefusal, runLabel, runStep, runTarget, tokens, withFiles } from "./model.js";
import { $, closeMenus, h, ICON, LATER, later, openDialog, toast, toggleMenu } from "./dom.js";
import { connected, curModel, effortOf, invoke, levelName, MAC, modelsOf, providerName, providerOf, providersNow, S, usable } from "./state.js";
import { drawThread, loadUndo } from "./thread.js";
import { drawEditor } from "./editor.js";
import { openSettings } from "./settings.js";
import { loadSessions, newSession } from "./app.js";

// ── runs ─────────────────────────────────────────────────────────────────────

/** Starts a run with a new message, or goes on with the last task: `resume` is "again", or "allowed" after a refused rebuild. */
export async function run({ text = "", files = [], resume = "" }) {
  const { chat } = S;
  if (chat.running) return;
  if (!S.project) return toast("Open a project first", "warn");
  if (!curModel()) {
    if (text) $("prompt").value = text;
    grow();
    toast("Connect a model first", "warn");
    return openSettings("models");
  }
  const prompt = resume ? (resume === "allowed" ? CONTINUE_ALLOWED : CONTINUE) : withFiles(text, files);
  chat.rows.push({ kind: "user", text: prompt });
  Object.assign(chat, { running: true, stopping: false, end: null, started: Date.now(), took: 0, editor: S.editor.state });
  closeMenus();
  drawEditor();
  drawSend();
  drawThread(true);
  try {
    await invoke("start_run", { prompt, session: chat.session, allowRestart: resume === "allowed" });
  } catch (error) {
    apply(chat, { event: "run_end", session: chat.session, outcome: "failed", error: `${error}` });
    await runEnded("failed");
  }
}

/** After a run: what it changed is read again, and the next queued message goes out. */
export async function runEnded(outcome) {
  await Promise.all([loadUndo(), loadSessions()]);
  drawEditor();
  drawSend();
  drawThread();
  if (outcome === "completed" && S.chat.queue.length && !heldByRefusal(S.chat)) run({ text: S.chat.queue.shift() });
}

function stop() {
  S.chat.stopping = true;
  invoke("stop_run");
  drawSend();
}

function submit() {
  const text = $("prompt").value.trim();
  if (!text) return;
  clearPrompt();
  if (text.startsWith("/")) return runCommand(text);
  if (S.chat.running) {
    S.chat.queue.push(text);
    return drawSend();
  }
  const files = S.attach;
  S.attach = [];
  run({ text, files });
}

// ── drawing ──────────────────────────────────────────────────────────────────

function grow() {
  const prompt = $("prompt");
  prompt.style.height = "auto";
  prompt.style.height = `${Math.min(prompt.scrollHeight, 200)}px`;
}

function clearPrompt() {
  $("prompt").value = "";
  $("prompt").style.height = "auto";
  drawSend();
  drawSlash();
}

export function drawSend() {
  const { running, stopping, queue } = S.chat, model = curModel(), effort = effortOf(model);
  $("send").replaceChildren(running ? ICON.square() : ICON.up());
  $("send").setAttribute("aria-label", running ? "Stop" : "Send");
  $("send").title = running ? "Stop. Enter queues a message" : "Send (Enter). Shift+Enter for a new line";
  $("send").disabled = running ? stopping : !$("prompt").value.trim();
  $("composer").classList.toggle("running", running);
  $("chips").replaceChildren(...S.attach.map(file => h("span", { class: "fchip" }, file,
    h("button", { "aria-label": `Remove ${file}`, onclick: () => { S.attach = S.attach.filter(f => f !== file); drawSend(); } }, "✕"))));
  $("queue").replaceChildren(...queue.map((text, i) => h("div", { class: "qrow" }, h("span", {}, text), running && later("link s36", "Steer"),
    h("button", { class: "link s36", onclick: () => { queue.splice(i, 1); drawSend(); } }, "Remove"))),
  ...(queue.length ? [h("small", {}, running ? "Enter to queue" : "Queued messages go out with your next one.")] : []));
  $("model-name").textContent = model ? model.name + (effort ? ` · ${levelName(effort)}` : "") : "Connect a model";
  drawRing();
  drawOver();
  drawRunbar();
  drawContext();
}

const useNow = () => contextUse(S.chat.usage, curModel()?.context);

function drawRing() {
  const { percent } = useNow();
  $("ctx").replaceChildren(ICON.ring(percent, percent >= 85 ? "high" : percent >= 65 ? "mid" : ""), `${percent}%`);
  $("ctx").setAttribute("aria-label", `Context usage ${percent}%`);
}

function drawOver() {
  const { used, size, over } = useNow();
  $("over").hidden = !over;
  if (!over) return;
  $("over").replaceChildren(
    h("p", {}, h("b", {}, "This conversation exceeds the selected model's context window."), h("small", {}, `${tokens(used)} tokens used · ${tokens(size)} available`)),
    later("btn sm", "Compact conversation"),
    h("button", { class: "btn sm go", onclick: event => { event.stopPropagation(); openModelMenu(); } }, "Switch model"),
    h("button", { class: "btn sm", onclick: newSession }, "New session"));
}

export function drawRunbar() {
  const { chat } = S, bar = $("runbar");
  bar.hidden = !chat.running;
  if (!chat.running) return;
  const label = chat.stopping ? "Stopping" : runLabel(chat), waiting = label === "Waiting for your approval", step = runStep(chat);
  const seconds = Math.floor((Date.now() - chat.started) / 1000), time = `${Math.floor(seconds / 60)}:${String(seconds % 60).padStart(2, "0")}`;
  const version = `${label}|${step}`;
  if (bar.dataset.shows !== version || !bar.firstChild) {
    bar.dataset.shows = version;
    bar.className = waiting ? "runbar wait" : "runbar";
    bar.replaceChildren(waiting ? ICON.warn() : ICON.run(), h("b", {}, label), h("span", { class: "grow" }), step && h("span", {}, step), h("span", {}, time));
  }
  bar.lastChild.textContent = time;
}

// ── what Kismet sees in Unreal ───────────────────────────────────────────────

export function drawContext() {
  const ready = S.editor.state === "Ready", target = S.chat.running ? runTarget(S.chat) : "";
  $("uctx").replaceChildren(...target
    ? [ICON.run(), h("span", {}, "Editing"), h("code", {}, target), h("span", { class: "how" }, ready ? "· Editor focus: not available yet" : "· Editor focus: editor not running")]
    : ready ? [ICON.diamond("i-lilac"), h("span", {}, "Unreal Editor is running."), h("span", { class: "how" }, "Following the open Blueprint is not available yet")]
    : [ICON.diamond("i-faint"), h("span", {}, "Unreal Editor is not running. Kismet sees the files on disk only.")]);
}

function drawContextMenu() {
  if (S.editor.state !== "Ready") {
    return $("uctx-menu").replaceChildren(h("div", { class: "head bare" }, "Open the editor to let Kismet work in Blueprints. Until then it reads C++ and assets from disk."));
  }
  const row = (text, small) => later("row", h("span", { class: "ck" }), h("span", {}, text, small && h("small", {}, small)));
  $("uctx-menu").replaceChildren(h("div", { class: "head" }, "Kismet cannot see which Blueprint is open yet. Name it in your message, or attach it."),
    row("Follow the active Blueprint", "Changes when you open another one in Unreal."), row("Pin a Blueprint", "Stays on it whatever is open in Unreal."),
    row("Include the selection", "The nodes selected in the graph."), row("Open it in Unreal"));
}

// ── attached files ───────────────────────────────────────────────────────────

const attach = files => { for (const file of files) if (!S.attach.includes(file)) S.attach.push(file); drawSend(); };

async function attachPaths(paths) {
  if (!paths.length) return;
  try {
    const { inside, outside } = await invoke("project_paths", { paths });
    attach(inside);
    if (outside.length) toast(`Not a file of this project: ${outside.join(", ")}`, "warn");
  } catch (error) {
    toast(`${error}`, "warn");
  }
}

/** Offers what the open session worked on. Everything else is one click further. */
function drawAddMenu() {
  const asFile = path => path.replaceAll("\\", "/");
  const recent = [...new Set(S.chat.rows.filter(r => r.kind === "tool" && r.status === "done")
    .flatMap(r => [["read_file", "write_file", "edit_file"].includes(r.name) ? r.arguments?.path : null, r.arguments?.blueprint, r.arguments?.asset_path])
    .filter(p => typeof p === "string").map(asFile))].slice(-3);
  const pick = work => () => { closeMenus(); work(); $("prompt").focus(); };
  $("add-menu").replaceChildren(h("div", { class: "head" }, "Attach from the project"),
    ...recent.map(file => h("button", { class: "row short", onclick: pick(() => attach([file])) }, h("code", {}, file))),
    h("button", { class: "row short", onclick: pick(async () => attachPaths(await invoke("browse_files").catch(() => []))) }, "Choose files…"));
}

// ── model, effort and context ────────────────────────────────────────────────

let query = "", typing = "";

async function saveChoice(change) {
  const { settings } = S.choices;
  const next = { ...settings, ...change };
  if (change.provider && change.provider !== settings.provider && change.base_url === undefined) next.base_url = "";
  try {
    await invoke("save_settings", { settings: next });
    S.choices.settings = next;
  } catch (error) {
    toast(`${error}`, "warn");
  }
  drawSend();
}

const windowText = size => size ? tokens(size) : "";

function modelList() {
  const wanted = query.trim().toLowerCase(), current = curModel(), out = [];
  for (const provider of providersNow()) {
    const rows = modelsOf(provider).filter(m => !wanted || `${m.name} ${m.id}`.toLowerCase().includes(wanted));
    const other = !provider.local && !wanted;
    if (!rows.length && !other) continue;
    const kind = provider.local ? "Local · on this machine" : provider.plan ? "Subscription · included in plan" : "API key · pay per use";
    out.push(h("div", { class: "mhead" }, h("b", {}, providerName(provider)), h("span", {}, kind)));
    for (const m of rows) {
      const on = current?.id === m.id && current.provider === m.provider;
      out.push(h("button", { class: "row", "data-model": m.id, onclick: () => { closeMenus(); saveChoice({ provider: m.provider, model: m.id }); } },
        h("span", { class: "ck" }, on && ICON.chosen()), h("span", {}, m.name), h("span", { class: "grow" }), h("small", {}, windowText(m.context))));
    }
    if (other && typing === provider.id) {
      out.push(h("div", { class: "row" }, h("span", { class: "ck" }), h("input", { id: "other-model", placeholder: "Model id", "aria-label": "Model id", autocomplete: "off", spellcheck: "false", autocapitalize: "off", autocorrect: "off",
        onkeydown: event => {
          const id = event.target.value.trim();
          if (event.key !== "Enter" || event.isComposing || !id) return;
          closeMenus();
          saveChoice({ provider: provider.id, model: id });
        } })));
    } else if (other && !rows.some(m => m.context)) {
      out.push(h("button", { class: "row", onclick: () => { typing = provider.id; drawModelMenu(); $("other-model").focus(); } }, h("span", { class: "ck" }), "Other model id"));
    }
  }
  return out.length ? out : [h("p", { class: "none" }, wanted ? "No model matches." : "Nothing connected yet.")];
}

const offSwitch = (label, on) => h("button", { class: "sw", role: "switch", "aria-checked": String(on), "aria-label": label, disabled: true, title: LATER }, h("i"));

function drawModelMenu() {
  const model = curModel(), effort = effortOf(model), thinks = model?.efforts?.length > 0;
  const search = h("input", { class: "search", id: "msearch", type: "search", placeholder: "Search models", "aria-label": "Search models", value: query, autocomplete: "off", spellcheck: "false" });
  const list = h("div", { id: "model-list" }, modelList());
  search.oninput = () => { query = search.value; list.replaceChildren(...modelList()); };
  $("model-menu").replaceChildren(search, list,
    h("div", { class: "foot ctl" },
      thinks ? h("div", { class: "ctlrow" }, h("span", {}, "Thinking", h("small", {}, LATER)), offSwitch("Thinking", true)) : h("small", {}, model ? `${model.name} has no thinking or effort settings.` : "Connect a provider to pick a model."),
      thinks && h("div", { class: "ctlrow" }, h("span", {}, "Effort"), h("div", { class: "seg" }, model.efforts.map(level =>
        h("button", { "data-effort": level, "aria-pressed": String(level === effort), onclick: async () => { await saveChoice({ effort: level }); drawModelMenu(); } }, levelName(level))))),
      model?.fast && h("div", { class: "ctlrow" }, h("span", {}, "Fast mode", h("small", {}, LATER)), offSwitch("Fast mode", false))),
    h("div", { class: "foot" }, h("button", { class: "row short", onclick: () => openSettings("models") }, S.choices.providers.some(connected) ? "Connect another provider" : "Connect a provider")));
}

async function openModelMenu() {
  query = typing = "";
  drawModelMenu();
  closeMenus();
  $("model-menu").hidden = false;
  await loadLocal();
  if (!$("model-menu").hidden && !query && !typing) drawModelMenu();
}

/** Asks the model servers of this computer what they have. */
export async function loadLocal() {
  S.local = await invoke("local_models").catch(() => ({}));
  drawSend();
}

function drawContextUse() {
  const { used, size, percent } = useNow(), { usage, budget } = S.chat, model = curModel(), menu = $("ctx-menu");
  if (!usage) return menu.replaceChildren(h("small", {}, "No context data yet. Run the agent once, then click here to view the context breakdown."));
  const from = providerOf(S.choices.settings.provider), n = value => Math.round(value).toLocaleString("en-US");
  const cost = from?.plan ? "included in plan" : from?.local ? "local, no cost" : typeof usage.cost_usd === "number" ? `$${usage.cost_usd.toFixed(2)} (estimate)` : "cost not known";
  const track = h("i");
  track.style.width = `${percent}%`;
  const parts = [["System prompt", budget?.system_tokens], ["Tools", budget?.tool_schema_tokens], ["Messages", budget?.message_tokens], ["Output", usage.output], ["Free space", Math.max(0, size - used)]];
  menu.replaceChildren(h("b", { class: "strong" }, model?.name ?? "No model"),
    h("small", {}, `${n(used)}/${tokens(size)} tokens (${percent}%) · ${cost}${usage.turn ? ` · Turn ${usage.turn}` : ""}`),
    h("div", { class: "track" }, track), h("small", {}, "Estimated usage by category"),
    h("div", { class: "usage" }, parts.filter(([, value]) => typeof value === "number").flatMap(([name, value]) => [h("span", {}, name), h("span", {}, n(value))])));
}

// ── slash commands ───────────────────────────────────────────────────────────

const COMMANDS = [
  ["/clear", "Clear chat and start new session"], ["/context", "Show context window usage and cost"],
  ["/effort", "Set effort level (low, medium, high; xhigh, max where the model supports them)"], ["/fastmode", "Toggle fast mode — premium price, faster"],
  ["/help", "Show available commands"], ["/history", "Open session history"], ["/import", "Choose which other-tool configs to import into Kismet"],
  ["/init", "Create or import an AGENTS.md project-context file"], ["/keys", "Open settings to set the API key for the current provider"],
  ["/login", "Sign in to your Kismet account"], ["/logout", "Sign out of your Kismet account"], ["/model", "Switch model (opus, sonnet, sol, gemini, ...)"],
  ["/provider", "List providers, or use one: /provider <id> [model] [base-url]"], ["/share", "Turn sharing your sessions with Kismet on or off"],
  ["/status", "Show server, blueprint, and model info"], ["/update", "Check for a new version of Kismet"],
];
const NOT_YET = new Set(["/fastmode", "/import", "/init", "/share", "/update"]);

const matching = () => /^\/\S*$/.test($("prompt").value) ? COMMANDS.filter(([name]) => name.startsWith($("prompt").value.toLowerCase())) : [];

function drawSlash() {
  const list = matching(), menu = $("slash-menu");
  menu.hidden = !list.length;
  menu.replaceChildren(...list.map(([name, what]) => h("button", { class: "row", "data-cmd": name, onclick: () => { clearPrompt(); runCommand(name); } },
    h("code", {}, name), h("small", {}, NOT_YET.has(name) ? `${what}. ${LATER}.` : what))));
}

/** A box in the conversation that only this window shows. */
function note(content) {
  S.chat.rows.push({ kind: "note", ...content });
  drawThread(true);
}

async function runCommand(text) {
  const [typed, ...rest] = text.split(/\s+/), name = typed.toLowerCase(), arg = rest.join(" ").toLowerCase(), model = curModel();
  if (NOT_YET.has(name)) return toast(`${name}: ${LATER.toLowerCase()}`, "warn");
  switch (name) {
    case "/clear": return newSession();
    case "/context":
      drawContextUse();
      closeMenus();
      $("ctx-menu").hidden = false;
      return;
    case "/effort": {
      if (!model?.efforts.length) return note({ parts: [`${model?.name ?? "This model"} has no effort settings.`] });
      if (model.efforts.includes(arg)) return saveChoice({ effort: arg }).then(() => toast(`Effort: ${levelName(arg)}`));
      return note({ parts: [`Effort is ${levelName(effortOf(model)) || "the model's own"}. ${model.name} supports: ${model.efforts.join(", ")}.`] });
    }
    case "/help": return note({ facts: COMMANDS });
    case "/history":
      $("app").classList.remove("narrow");
      return $("search").focus();
    case "/keys": return openSettings("models");
    case "/login": return openDialog("signin");
    case "/logout": return toast("Not signed in", "warn");
    case "/model": {
      const hit = arg && providersNow().flatMap(modelsOf).find(m => m.name.toLowerCase().includes(arg) || m.id.toLowerCase().includes(arg));
      if (!hit) return openModelMenu();
      await saveChoice({ provider: hit.provider, model: hit.id });
      return toast(`Model: ${hit.name}`);
    }
    case "/provider": return chooseProvider(rest);
    case "/status": return note({ facts: [
      ["server", `Unreal Editor ${S.editor.state === "Down" || !S.editor.state ? "stopped" : S.editor.state.toLowerCase()}${S.editor.port ? ` · port ${S.editor.port}` : ""}`],
      ["blueprint", S.editor.state === "Ready" ? "following the open Blueprint is not available yet" : "none, the editor is not running"],
      ["model", model ? model.name + (effortOf(model) ? ` · ${levelName(effortOf(model))}` : "") : "none connected"], ["project", S.project?.name ?? "none"]] });
  }
  toast("Unknown command. /help lists them.", "warn");
}

/** "/provider custom-openai my-model http://localhost:8080": the only way to name an address of one's own. */
async function chooseProvider([id, model, address = ""]) {
  const provider = providerOf(id);
  if (!provider) {
    const names = providersNow().flatMap((p, i) => [i ? ", " : "", { code: p.id }]);
    return note({ parts: [`${id ? `There is no provider "${id}". ` : ""}Connected providers: `, ...(names.length ? names : ["none"]), ". Use one with ", { code: "/provider <id> [model] [base-url]" }, "."] });
  }
  const chosen = model ?? modelsOf(provider)[0]?.id;
  if (!chosen) return note({ parts: ["Name a model too: ", { code: `/provider ${id} <model>${provider.custom ? " <url>" : ""}` }, "."] });
  if (provider.custom && !address) return note({ parts: ["Name its address too: ", { code: `/provider ${id} ${chosen} <url>` }, "."] });
  if (address && !/^https?:\/\/\S+$/.test(address)) return note({ parts: ["The address must start with http:// or https://."] });
  await saveChoice({ provider: id, model: chosen, base_url: address });
  toast(usable(provider) ? `Model: ${curModel()?.name ?? chosen}` : `${providerName(provider)} is chosen. Add its key in Settings.`, usable(provider) ? "ok" : "warn");
}

// ── wiring ───────────────────────────────────────────────────────────────────

export function wireComposer() {
  const menu = (button, id, draw) => {
    $(button).onclick = event => { event.stopPropagation(); draw(); toggleMenu($(id), $(button)); };
    $(id).onclick = event => event.stopPropagation();
  };
  menu("uctx", "uctx-menu", drawContextMenu);
  menu("add", "add-menu", drawAddMenu);
  menu("ctx", "ctx-menu", drawContextUse);
  $("slash-menu").onclick = event => event.stopPropagation();
  $("model-menu").onclick = event => event.stopPropagation();
  $("model").onclick = event => { event.stopPropagation(); if ($("model-menu").hidden) openModelMenu(); else closeMenus(); };
  $("prompt").oninput = () => { grow(); drawSend(); drawSlash(); };
  $("prompt").onkeydown = event => {
    if (event.key === "Tab" && matching().length) {
      event.preventDefault();
      $("prompt").value = `${matching()[0][0]} `;
      return drawSlash();
    }
    if (event.key !== "Enter" || event.shiftKey || event.isComposing) return;
    event.preventDefault();
    if (S.chat.running && (MAC ? event.metaKey : event.ctrlKey)) return toast(`Steering a run is not available yet. Enter queues the message.`, "warn");
    submit();
  };
  $("send").onclick = event => {
    event.stopPropagation();
    closeMenus();
    S.chat.running ? stop() : submit();
  };
  const { listen } = window.__TAURI__.event, over = on => $("composer").classList.toggle("drop", on);
  listen("tauri://drag-enter", () => over(true));
  listen("tauri://drag-leave", () => over(false));
  listen("tauri://drag-drop", ({ payload }) => { over(false); if (S.project) attachPaths(payload.paths); });
}
