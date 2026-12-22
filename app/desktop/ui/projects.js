// The project window, which is also the first screen of a new install.

import { conversation, openedWhen, unrealTime } from "./model.js";
import { $, closeDialogs, h, ICON, isOpen, openDialog, toast } from "./dom.js";
import { invoke, S, short } from "./state.js";
import { drawEditor, refreshDirty } from "./editor.js";
import { drawSend } from "./composer.js";
import { drawThread } from "./thread.js";
import { loadSessions } from "./app.js";

let known = [], found = [], attaching = null, scan = "idle", failed = false;
const picked = new Set();

const matches = entry => {
  const query = $("p-filter").value.trim().toLowerCase();
  return !query || `${entry.name} ${entry.folder}`.toLowerCase().includes(query);
};

function projectRow(p, mine) {
  const busy = attaching === p.path;
  const when = mine ? (p.attached ? "Open now" : openedWhen(p.opened * 1000))
    : p.opened_utc ? `${p.source} · ${openedWhen(unrealTime(p.opened_utc)).replace(/^Opened /, "")}` : p.source;
  return h("div", { class: busy ? "prow busy" : "prow", "data-path": p.path },
    !mine && h("input", { type: "checkbox", "aria-label": `Select ${p.name}`, checked: picked.has(p.path), onchange: event => { event.target.checked ? picked.add(p.path) : picked.delete(p.path); drawProjects(); } }),
    h("button", { class: "pmain", title: p.attached ? "This project is open" : `Open ${p.name}`, onclick: () => open(p.path) }, h("b", {}, p.name), h("small", {}, p.folder)),
    busy ? h("i", { class: "spin" }) : h("span", { class: "pmeta" }, when),
    p.engine && h("span", { class: p.installed ? "tag" : "tag miss" }, `UE ${p.engine}${p.installed ? "" : " not installed"}`),
    p.attached && h("span", { class: "tag cur" }, "Current"),
    mine && h("button", { class: "icon", "aria-label": `Remove ${p.name} from the list`, title: "Remove from the list. The project itself stays.", onclick: () => forget(p) }, ICON.cross()));
}

function drawProjects() {
  for (const path of picked) if (!found.some(p => p.path === path)) picked.delete(path);
  const mine = known.filter(matches), others = found.filter(matches), query = $("p-filter").value.trim(), n = picked.size;
  $("p-head").replaceChildren(...(S.project
    ? [h("h2", { id: "project-h" }, "Projects"), h("p", {}, "Open one of your projects, or add more. Each project keeps its own sessions.")]
    : [$("hero").content.cloneNode(true), h("h2", { id: "project-h" }, "Welcome to Kismet"), h("p", {}, "Choose the Unreal project to work in. You can add several and switch between them at any time.")]));
  $("p-filter").hidden = known.length + found.length < 6 && !query;
  $("p-known-box").hidden = !mine.length;
  $("p-known").replaceChildren(...mine.map(p => projectRow(p, true)));
  $("p-found-box").hidden = !others.length;
  $("p-found").replaceChildren(...others.map(p => projectRow(p, false)));
  $("p-add").disabled = !n;
  $("p-add").textContent = n > 1 ? `Add ${n} projects` : n ? "Add 1 project" : "Add selected";
  $("p-none").hidden = mine.length + others.length > 0;
  $("p-none").textContent = query ? "No project matches the filter." : "No projects yet. Add one, or scan your folders.";
  $("p-scan").disabled = scan === "busy";
  $("p-scan").replaceChildren(...(scan === "busy" ? [h("i", { class: "spin" }), " Scanning…"] : [scan === "done" ? "Scan again" : "Scan my folders"]));
  // macOS asks the user before an app reads Documents for the first time.
  if (scan === "idle") $("p-scan-note").textContent = `Looks through your home folder for .uproject files.${S.app.os === "macos" ? " macOS may ask first whether Kismet may read Documents." : ""}`;
}

/** Without `folders` this reads only what Unreal Editor remembers, so it runs unasked. */
async function find(folders) {
  const now = await invoke("find_projects", { folders });
  // What a walk through the folders found stays until the window is opened again.
  found = [...now, ...found.filter(p => !now.some(n => n.path === p.path))].filter(p => !known.some(k => k.path === p.path));
}

const quietly = work => work.catch(error => toast(`${error}`, "warn"));

export async function openProjects() {
  found = [];
  scan = "idle";
  picked.clear();
  $("checks").replaceChildren();
  $("p-filter").value = "";
  $("proj-path").value = S.project?.path ?? "";
  $("proj-path").placeholder = S.app.os === "windows" ? "C:\\Projects\\MyGame\\MyGame.uproject" : "/Users/Shared/Projects/MyGame/MyGame.uproject";
  document.body.classList.toggle("first", !S.project);
  known = await invoke("projects").catch(() => []);
  drawProjects();
  if (!isOpen("project")) openDialog("project");
  await quietly(find(false));
  drawProjects();
}

async function forget(p) {
  await quietly(invoke("remove_project", { path: p.path }).then(list => { known = list; }));
  await quietly(find(false));
  drawProjects();
  toast(`${p.name} removed from the list`);
}

async function add(paths) {
  if (!paths.length) return;
  const before = known.length;
  await quietly(invoke("add_projects", { paths }).then(list => { known = list; }));
  found = found.filter(p => !known.some(k => k.path === p.path));
  drawProjects();
  const added = known.length - before;
  if (added) toast(added > 1 ? `${added} projects added` : `${short(paths[0]).replace(/\.uproject$/i, "")} added`);
}

/** One line of the check, as the core reports it. */
export function checkEvent({ ok, name, detail }) {
  failed ||= !ok;
  $("checks").append(h("dt", { class: ok ? "ok" : "missing" }, ok ? "✓" : "✕"), h("dt", { class: "name" }, name), h("dd", {}, detail));
}

async function open(path) {
  if (S.chat.running) return toast("Stop the run first.", "warn");
  if (attaching) return;
  if (path === S.project?.path) return closeDialogs();
  attaching = path;
  failed = false;
  $("checks").replaceChildren();
  $("proj-go").disabled = true;
  drawProjects();
  let error = "";
  await invoke("attach", { path }).catch(e => { error = `${e}`; });
  attaching = null;
  $("proj-go").disabled = false;
  if (error) {
    // A missing part has its own line already, with what to do about it.
    if (!failed) checkEvent({ ok: false, name: "project", detail: error });
    drawProjects();
    return $("checks").scrollIntoView({ block: "nearest" });
  }
  S.chat = conversation();
  S.undo = [];
  S.dirty = [];
  S.discarded = [];
  S.attach = [];
  await loadProject();
  known = await invoke("projects").catch(() => known);
  found = found.filter(p => !known.some(k => k.path === p.path));
  drawProjects();
  // Long enough to read the last line of the check.
  setTimeout(() => { closeDialogs("project"); toast(`${S.project.name} is open`); }, matchMedia("(prefers-reduced-motion: reduce)").matches ? 0 : 450);
}

/** Reads which project is attached and everything the window shows about it. */
export async function loadProject() {
  const path = await invoke("attached_project");
  const engine = path ? await invoke("attached_engine").catch(() => null) : null;
  S.project = path ? { path, engine, name: short(path).replace(/\.uproject$/i, "") } : null;
  $("project-name").textContent = S.project?.name ?? "No project";
  $("project-sub").textContent = !path ? "Choose a project" : engine ? `Unreal Engine ${engine} · change project` : "Change project";
  $("open-project").title = path ?? "";
  document.body.classList.toggle("first", !path);
  S.editor = path ? await invoke("editor_now").catch(() => ({ state: null })) : { state: null };
  S.app = await invoke("about").catch(() => S.app);
  await Promise.all([loadSessions(), refreshDirty()]);
  drawEditor();
  drawSend();
  drawThread(true);
}

export function wireProjects() {
  $("open-project").onclick = openProjects;
  $("p-filter").oninput = drawProjects;
  $("p-add").onclick = () => add([...picked]);
  $("p-browse").onclick = async () => add(await invoke("browse_projects").catch(() => []));
  $("p-scan").onclick = async () => {
    scan = "busy";
    drawProjects();
    $("p-scan-note").textContent = "Looking in your home folder…";
    const before = found.length;
    await quietly(find(true));
    scan = "done";
    drawProjects();
    const more = found.length - before;
    $("p-scan-note").textContent = more > 0 ? `Found ${more} more project${more > 1 ? "s" : ""}.` : "Nothing new was found.";
  };
  $("project").querySelector("form").onsubmit = event => {
    event.preventDefault();
    const path = $("proj-path").value.trim();
    if (path) open(path);
  };
}
