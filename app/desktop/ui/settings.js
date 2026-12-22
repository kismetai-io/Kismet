// The Settings window.

import { joinArgs, splitArgs } from "./model.js";
import { $, closeDialogs, closeMenus, h, isOpen, LATER, later, openDialog, RAW, soon, toast } from "./dom.js";
import { connected, invoke, providerName, S, usable } from "./state.js";
import { drawSend, loadLocal } from "./composer.js";
import { openProjects } from "./projects.js";
import { help } from "./help.js";

const TABS = [["general", "General"], ["models", "Models and accounts"], ["unreal", "Unreal Editor"], ["account", "Kismet account"], ["activity", "Activity"], ["privacy", "Privacy"], ["about", "About"]];
let tab = "models", manage = null, flow = null, filter = "All", query = "", allowed = false;

const row = (title, small, ...controls) => h("div", { class: "setrow" }, h("span", {}, title, [small].flat().filter(Boolean).map(text => h("small", {}, text))), controls);
const label = text => h("div", { class: "label" }, text);
const button = (text, work, className = "btn sm") => h("button", { class: className, onclick: work }, text);
const offSwitch = (name, on = false) => h("button", { class: "sw", role: "switch", "aria-checked": String(on), "aria-label": name, disabled: true, title: LATER }, h("i"));

// ── models and accounts ──────────────────────────────────────────────────────

/** Where a key goes, in the words of the system it runs on. */
const kindOf = p => p.local ? "Local" : p.plan ? "Subscription" : "API key";
const statusText = p => !p.has_key ? `Key from ${p.key_env}.` : p.plan ? "Plan key saved. Usage counts against your plan." : "API key saved. Pay per use.";
const FOUND = "Credentials found, not tested yet.";

function card(p) {
  const on = manage === p.id;
  const field = keyField("newkey", "Paste a new key", () => saveKey(p, field.value));
  return h("div", { class: on ? "pcard dense on" : "pcard dense", "data-provider": p.id },
    h("div", { class: "prow" }, h("span", {}, h("b", {}, p.vendor), p.option && p.option !== "API key" && [" ", h("small", {}, p.option)]), h("small", {}, statusText(p)),
      h("span", { class: "pst Stopped", title: FOUND }, h("span", { class: "dot" }), "Connected"), later("link s40", "Test"),
      button(on ? "Done" : "Manage", () => { manage = on ? null : p.id; draw(); })),
    on && h("div", { class: "pflow" }, p.has_key
      ? h("div", { class: "inline" }, field, button("Save", () => saveKey(p, field.value)), button("Remove key", () => saveKey(p, "", true)))
      : h("small", {}, `The key comes from ${p.key_env}, which is set outside Kismet, so it cannot be removed here.`), later("link", "Test again")));
}

const keyField = (id, what, enter) => h("input", { type: "password", id, placeholder: what, "aria-label": what, ...RAW, onkeydown: event => { if (event.key === "Enter") { event.preventDefault(); enter(); } } });

/** The key goes to the system's key store and nowhere else. It is never read back into this window. */
async function saveKey(p, key, remove = false) {
  if (!remove && !key.trim()) {
    if ($("pnote")) $("pnote").textContent = "Paste a key first.";
    return;
  }
  try {
    await invoke("save_key", { provider: p.id, key: remove ? "" : key.trim() });
    manage = flow = null;
    await loadChoices();
    await useConnected(remove ? null : p);
    toast(`${providerName(p)}: key ${remove ? "removed" : "saved"}`);
  } catch (error) {
    toast(`${error}`, "warn");
  }
  draw();
}

/** When the provider in use has no key, the first one that has takes its place. */
async function useConnected(added) {
  const { settings, providers, models } = S.choices;
  if (usable(providers.find(p => p.id === settings.provider))) return;
  const next = [added && providers.find(p => p.id === added.id), ...providers].find(p => p && usable(p) && models.some(m => m.provider === p.id));
  if (!next) return;
  const model = models.find(m => m.provider === next.id);
  await invoke("save_settings", { settings: { ...settings, provider: next.id, model: model.id, base_url: "" } });
  await loadChoices();
}

function flowPanel(open) {
  const p = open.find(x => x.id === flow.id) ?? open[0], out = [];
  if (open.length > 1) {
    out.push(h("small", {}, "Which one do you have?"), h("div", { class: "radios" }, open.map(x =>
      h("label", {}, h("input", { type: "radio", name: "popt", value: x.id, checked: x.id === p.id, onchange: () => { flow.id = x.id; flow.asKey = false; drawList(); } }), ` ${x.option ?? "API key"}`))));
  }
  if (p.local) {
    const found = S.local[p.id];
    out.push(h("p", {}, `No key needed. Start ${p.vendor} and its models appear in the model menu.`),
      h("small", {}, found ? `It is running now: ${found.length} ${found.length === 1 ? "model" : "models"} found.` : "It is not running now."),
      button("Check again", async () => { await loadLocal(); drawList(); }, "link"));
    return h("div", { class: "pflow" }, out);
  }
  if (p.notice) out.push(h("small", {}, p.notice));
  if (p.sign_in && !flow.asKey) {
    out.push(h("div", { class: "inline" }, later("btn go sm", "Sign in"), soon(), p.key_env && button("or paste the plan's key", () => { flow.asKey = true; drawList(); $("pkey").focus(); }, "link")));
    return h("div", { class: "pflow" }, out);
  }
  const what = (p.plan ? "Paste your plan key" : "Paste your key") + (p.key_env ? ` (or set ${p.key_env})` : "");
  const field = keyField("pkey", what, () => saveKey(p, field.value));
  out.push(h("div", { class: "inline" }, field, button("Save", () => saveKey(p, field.value), "btn go sm"),
    p.key_page && button("Get a key", () => invoke("open_place", { place: `key:${p.id}` }).catch(error => toast(`${error}`, "warn")), "link")),
  h("small", { id: "pnote", role: "status" }, `Kept in ${store()}. The key is not tested when you save it.`));
  if (p.custom) out.push(h("small", {}, "Set its address in the message box with ", h("code", {}, `/provider ${p.id} <model> <url>`), "."));
  return h("div", { class: "pflow" }, out);
}

// "the macOS Keychain", or "Windows Credential Manager".
const store = () => S.choices.key_store || "the system's key store";

function addRows() {
  const wanted = query.trim().toLowerCase(), vendors = new Map();
  for (const p of S.choices.providers.filter(p => !connected(p))) vendors.set(p.vendor, [...vendors.get(p.vendor) ?? [], p]);
  const rows = [...vendors].filter(([vendor, open]) => (!wanted || `${vendor} ${open.map(p => `${p.name} ${p.option ?? ""}`).join(" ")}`.toLowerCase().includes(wanted))
    && (filter === "All" || open.some(p => kindOf(p) === filter)));
  return rows.length ? rows.map(([vendor, open]) => {
    const on = flow?.vendor === vendor;
    return h("div", { class: on ? "pcard on" : "pcard", "data-vendor": vendor },
      h("div", { class: "prow" }, h("b", {}, vendor), [...new Set(open.map(kindOf))].sort((a, b) => (b === "Subscription") - (a === "Subscription")).map(kind => h("span", { class: "tag" }, kind)), h("span", { class: "grow" }),
        button(on ? "Close" : open.every(p => p.local) ? "Set up" : "Connect", () => { flow = on ? null : { vendor, id: open[0].id, asKey: false }; drawList(); })),
      on && flowPanel(open));
  }) : [h("p", { class: "none" }, "No provider matches.")];
}

const drawList = () => $("plist")?.replaceChildren(...addRows());

function modelsPage() {
  const mine = S.choices.providers.filter(connected);
  const search = h("input", { class: "search", id: "psearch", type: "search", placeholder: "Search providers", "aria-label": "Search providers", value: query, autocomplete: "off", spellcheck: "false" });
  search.oninput = () => { query = search.value; drawList(); };
  const filters = h("div", { class: "seg" }, ["All", "Subscription", "API key", "Local"].map(name => h("button", { "aria-pressed": String(name === filter), onclick: () => { filter = name; draw(); } }, name)));
  return [h("h3", {}, "Models and accounts"), h("p", {}, "Connect what you already pay for. Keys and sign-ins are stored encrypted on this machine and never sent to Kismet."),
    label("Connected"), ...(mine.length ? mine.map(card) : [h("p", { class: "none" }, "Nothing connected yet. Pick a provider below.")]),
    label("Add a provider"), search, h("div", {}, filters), h("div", { id: "plist" }, addRows())];
}

// ── the other pages ──────────────────────────────────────────────────────────

const signedOut = what => h("div", { class: "box" }, row("Sign in to Kismet", `${what} Models run on your own provider either way. Nothing here is required.`, soon(), later("btn sm go", "Sign in or create account")));

const TELEMETRY = [
  ["Crash reports", "Restricted crash metadata.", "Free-form crash text is excluded from automatic telemetry."],
  ["Errors and warnings", "Allowed error categories, status codes and numeric metadata for provider and editor failures. A failed model call also names the provider, model ID and version.", "Free-form error messages and stack traces are not sent."],
  ["Tool call breadcrumbs", "Registered tool names, duration and allowed outcome metadata for agent tool calls.", "Tool arguments and result content are excluded. Metadata helps investigate slow tools and failures."],
  ["Run information", "Generated run IDs, known status values, timing and usage metadata where available.", "Prompts and model replies are not included. This is what the Activity tab is built from."],
];

const PAGES = {
  general: () => [h("h3", {}, "General"),
    row("Project context file", "AGENTS.md tells the agent about this project. Same as /init.", soon(), later("btn sm", "Create or import")),
    row("Configs from other tools", "Choose which other-tool configs to import into Kismet. Same as /import.", soon(), later("btn sm", "Import")),
    row("Updates", `Kismet Desktop ${S.app.version}`, soon(), later("btn sm", "Check for updates"))],
  models: modelsPage,
  unreal: () => {
    const args = h("input", { type: "text", id: "set-args", value: joinArgs(S.choices.settings.editor_args ?? []), placeholder: "-nosound", "aria-label": "Editor arguments", ...RAW });
    args.onchange = () => saveArgs(args.value);
    return [h("h3", {}, "Unreal Editor"),
      row("Project", S.project ? `${S.project.name}${S.project.engine ? ` · Unreal Engine ${S.project.engine}` : ""}` : "No project", button(S.project ? "Change project" : "Choose a project", () => { closeDialogs(); openProjects(); })),
      row("Editor arguments", "For editors that Kismet starts.", args),
      row("Unsaved assets", "Kismet never discards unsaved assets without asking you."),
      row("When Kismet quits", "The editor keeps running. Kismet finds it again the next time it starts."),
      ...(allowed ? [row("Rebuild and restart", `Always allowed in ${S.project?.name}. The agent does not ask first.`, button("Ask again", async () => { await invoke("ask_again").catch(error => toast(`${error}`, "warn")); allowed = false; draw(); }))] : [])];
  },
  account: () => [h("h3", {}, "Kismet account"), signedOut("A free account lets you send bug reports from here, see your activity and manage your devices.")],
  activity: () => [h("h3", {}, "Activity"), signedOut("Activity is kept with your Kismet account.")],
  privacy: () => [h("h3", {}, "Privacy"), label("Shared sessions"),
    h("div", { class: "box" }, row("Share sessions with Kismet", [
      "If you turn this on, each session is uploaded after a run: your prompts, the assistant's replies, and tool calls with their results. File paths and secrets are removed first. The system prompt, images and API keys are not sent, and the results of tools that read source code or logs are left out.",
      "We use shared sessions to find where the assistant fails and to build tests that evaluate it. This is off unless you turn it on. Turning it off stops new uploads from all your devices. Sessions already shared stay until you delete them below."],
    h("div", { class: "seg" }, ["On", "Off", "Off for this project"].map(name => h("button", { disabled: true, title: LATER, "aria-pressed": String(name === "Off") }, name))), soon()),
    h("div", { class: "setrow" }, h("span", {}, h("small", {}, "No shared sessions.")))),
    label("Telemetry"),
    h("p", { class: "hint" }, "Each switch controls new telemetry in that category after you acknowledge the notice. Disabling a category does not erase existing records. Device connection activity can still update last-seen information. Local diagnostics and reports you explicitly submit are separate."),
    h("p", { class: "hint warn" }, `Telemetry is tied to a Kismet account. Without one, nothing is sent. ${LATER} in this app.`),
    h("div", { class: "box" }, TELEMETRY.map(([title, what, detail]) => row(title, [what, detail], offSwitch(title)))),
    label("On this machine"),
    h("div", { class: "box" }, row("Keys and sign-ins", `Stored encrypted on this machine, in ${store()}, and never sent to Kismet.`, button("Manage", () => show("models"))))],
  about: () => [h("h3", {}, "About"),
    row(`Kismet Desktop ${S.app.version}`, S.project && S.app.plugin ? `Plugin KismetAI ${S.app.plugin} in ${S.project.name}` : "No project with the plugin is open"),
    row("Updates", "Updates never install on their own.", soon(), later("btn sm", "Check for updates"), button("What's new", () => help("news"))),
    row("Documentation", "", button("Open", () => help("docs"))),
    row("Report a bug", "Sent to the Kismet team from here. Needs a Kismet account.", button("Report a bug", () => help("bug"))),
    row("Logs", `~/.kismet-app/host.log and ${S.project?.name ?? "the project"}/Saved/KismetAI`, button("Open the logs folder", () => help("logs"))),
    row("Status", "Versions, editor state and model, as text. No keys, no prompts.", button("Copy status", () => help("status"))),
    row("Telemetry", "Crash reports, errors and run details such as model, duration and outcome. Your prompts and the replies are not included.", button("Manage telemetry settings", () => show("privacy")))],
};

async function saveArgs(text) {
  const settings = { ...S.choices.settings, editor_args: splitArgs(text) };
  try {
    await invoke("save_settings", { settings });
    S.choices.settings = settings;
  } catch (error) {
    toast(`${error}`, "warn");
  }
}

/** Redraws the window. The button that had the focus is a new one then, so it is given the focus again. */
function draw() {
  const had = document.activeElement?.closest("#settings button")?.textContent;
  $("set-tabs").replaceChildren(...TABS.map(([id, text]) => h("button", { class: id === tab ? "row on" : "row", "data-tab": id, "aria-current": id === tab ? "page" : null, onclick: () => show(id) }, text)));
  $("set-page").replaceChildren(...PAGES[tab]());
  if (had && !document.activeElement?.closest("#settings")) [...$("settings").querySelectorAll("button:not(:disabled)")].find(b => b.textContent === had)?.focus({ preventScroll: true });
}

function show(id) {
  tab = id;
  draw();
  $("set-page").scrollTop = 0;
}

export async function loadChoices() {
  S.choices = await invoke("get_settings");
  drawSend();
}

export async function openSettings(name = tab) {
  tab = name;
  manage = flow = null;
  query = "";
  filter = "All";
  closeMenus();
  draw();
  if (!isOpen("settings")) openDialog("settings");
  const [about, always] = await Promise.all([invoke("about").catch(() => S.app), invoke("restart_allowed").catch(() => false), loadChoices().catch(() => {}), loadLocal()]);
  S.app = about;
  allowed = always;
  // What was typed while the answers came in stays.
  if (isOpen("settings") && !flow && !manage && !query && document.activeElement?.tagName !== "INPUT") draw();
}
