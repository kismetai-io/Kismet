// The window: its session list, its shortcuts and the events from the app.

import { apply, byDay, conversation, fromJournal, sessionStatus } from "./model.js";
import { $, anyOpen, closeDialogs, closeMenus, confirmBox, h, ICON, openDialog, toast, toggleMenu } from "./dom.js";
import { invoke, MAC, S } from "./state.js";
import { drawEditor, editorAction, editorEvent, refreshDirty } from "./editor.js";
import { drawThread, loadUndo, wireReview } from "./thread.js";
import { drawRunbar, drawSend, loadLocal, runEnded, wireComposer } from "./composer.js";
import { loadChoices, openSettings } from "./settings.js";
import { checkEvent, loadProject, openProjects, wireProjects } from "./projects.js";
import { wireHelp } from "./help.js";

// ── sessions ─────────────────────────────────────────────────────────────────

const narrow = matchMedia("(max-width: 900px)");
let renaming = null;

export function drawSessions() {
  const query = $("search").value.trim().toLowerCase(), nodes = [];
  for (const group of byDay(S.sessions.filter(s => !query || s.title.toLowerCase().includes(query)))) {
    nodes.push(h("div", { class: "label" }, group.label), ...group.sessions.map(sessionRow));
  }
  if (!nodes.length) nodes.push(h("div", { class: "none" }, query ? "No session matches." : "No sessions yet."));
  $("sessions").replaceChildren(...nodes);
  const input = $("rename");
  if (input) { input.focus(); input.select(); }
}

function sessionRow(session) {
  const on = session.id === S.chat.session;
  if (renaming === session.id) {
    const input = h("input", { id: "rename", "aria-label": "Session name", value: session.title, autocomplete: "off", spellcheck: "false" });
    input.onkeydown = event => {
      if (event.key === "Enter" && !event.isComposing) rename(session, input.value);
      if (event.key === "Escape") { event.stopPropagation(); renaming = null; drawSessions(); }
    };
    input.onblur = () => { if (renaming === session.id) rename(session, input.value); };
    return h("div", { class: "srow on" }, input);
  }
  const [icon, tip] = sessionStatus(session, on && S.chat.running, S.dirty);
  return h("div", { class: on ? "srow on" : "srow" },
    h("button", { class: "row", "data-id": session.id, "aria-current": on ? "true" : null, onclick: () => openSession(session) },
      h("span", { class: "st", title: tip }, ICON[icon]()), h("span", { class: "t", title: session.title }, session.title), h("span", { class: "sr" }, tip)),
    h("button", { class: "icon more", "aria-label": `Options for ${session.title}`, "aria-haspopup": "true", onclick: event => sessionMenu(event, session) }, ICON.more()));
}

async function rename(session, title) {
  renaming = null;
  if (title.trim() && title.trim() !== session.title) {
    try {
      await invoke("rename_session", { id: session.id, title: title.trim() });
      session.title = title.trim();
    } catch (error) {
      toast(`${error}`, "warn");
    }
  }
  drawSessions();
  drawThread();
}

function sessionMenu(event, session) {
  event.stopPropagation();
  $("session-menu").replaceChildren(
    h("button", { class: "row short", onclick: () => { renaming = session.id; closeMenus(); drawSessions(); } }, "Rename"),
    h("button", { class: "row short danger", onclick: () => remove(session) }, "Delete"));
  toggleMenu($("session-menu"), event.currentTarget, "below");
}

function remove(session) {
  closeMenus();
  if (S.chat.running) return toast(session.id === S.chat.session ? "Stop the run before you delete its session" : "Stop the run before you delete a session", "warn");
  confirmBox(`Delete "${session.title}"?`, "The conversation is removed. Files it changed in the project stay as they are.", [["Cancel"], ["Delete", async () => {
    try {
      await invoke("delete_session", { id: session.id });
      if (S.chat.session === session.id) show(conversation());
    } catch (error) {
      toast(`${error}`, "warn");
    }
    loadSessions();
  }, true]]);
}

export async function loadSessions() {
  S.sessions = await invoke("list_sessions").catch(() => []);
  if (!renaming) drawSessions();
}

function show(chat) {
  S.chat = chat;
  chat.editor = S.editor.state;
  S.undo = [];
  if (narrow.matches) $("app").classList.add("narrow");
  drawSessions();
  drawEditor();
  drawSend();
  drawThread(true);
}

async function openSession(session) {
  if (S.chat.running) return toast("Stop the run before you switch sessions", "warn");
  if (session.id === S.chat.session) return;
  try {
    show(fromJournal(session.id, await invoke("read_session", { id: session.id }), session.stopped));
  } catch (error) {
    return toast(`${error}`, "warn");
  }
  await loadUndo();
  drawThread(true);
}

export function newSession() {
  if (S.chat.running) return toast("Stop the run before you start a new session", "warn");
  show(conversation());
  $("prompt").focus();
}

// ── drawing on events ────────────────────────────────────────────────────────

// A web view draws no frames while its window is covered or minimised (WKWebView stops them at once),
// so a hidden page draws from a timer. The conversation is then up to date when the window comes back.
let waiting = false;
const draw = () => { if (waiting) { waiting = false; drawThread(); drawSend(); } };
const redraw = () => {
  if (waiting) return;
  waiting = true;
  if (document.hidden) setTimeout(draw);
  else requestAnimationFrame(draw);
};
document.addEventListener("visibilitychange", draw);

function onEvent(event) {
  if (event.event === "editor") return editorEvent(event);
  if (event.event === "check") return checkEvent(event);
  if (apply(S.chat, event)) redraw();
  if (event.event === "started") loadSessions();
  if (event.event === "run_end") {
    refreshDirty();
    runEnded(event.outcome);
  }
}

// ── wiring ───────────────────────────────────────────────────────────────────

function wire() {
  wireComposer();
  wireProjects();
  wireReview();
  wireHelp();
  $("editor-chip").onclick = event => {
    event.stopPropagation();
    toggleMenu($("editor-menu"), $("editor-chip"));
    $("editor-chip").setAttribute("aria-expanded", String(!$("editor-menu").hidden));
  };
  $("editor-menu").onclick = event => event.stopPropagation();
  for (const button of document.querySelectorAll("[data-editor]")) button.onclick = () => editorAction(button.dataset.editor);
  for (const button of document.querySelectorAll("[data-close]")) button.onclick = () => closeDialogs();
  for (const scrim of document.querySelectorAll(".scrim")) scrim.onclick = event => { if (event.target === scrim) closeDialogs(); };
  $("new-session").onclick = newSession;
  $("search").oninput = drawSessions;
  $("open-settings").onclick = () => openSettings();
  $("account").onclick = () => openDialog("signin");
  $("toggle-side").onclick = () => $("app").classList.toggle("narrow");
  const fit = () => $("app").classList.toggle("narrow", narrow.matches);
  narrow.addEventListener("change", fit);
  fit();
  const grip = $("grip");
  grip.onpointerdown = event => {
    grip.setPointerCapture(event.pointerId);
    grip.classList.add("on");
    grip.onpointermove = move => document.documentElement.style.setProperty("--side-w", `${Math.max(200, Math.min(440, move.clientX))}px`);
    grip.onpointerup = () => { grip.onpointermove = null; grip.classList.remove("on"); };
  };
  document.addEventListener("click", closeMenus);
  document.addEventListener("kismet-dirty", () => { if (!renaming) drawSessions(); });
  document.addEventListener("keydown", event => {
    if (event.key === "Escape") {
      closeMenus();
      return $("confirm").hidden ? closeDialogs() : closeDialogs("confirm");
    }
    if (!(MAC ? event.metaKey : event.ctrlKey) || event.altKey || anyOpen()) return;
    const action = { n: newSession, k: () => { $("app").classList.remove("narrow"); $("search").focus(); },
      b: () => $("app").classList.toggle("narrow"), ",": () => openSettings() }[event.key.toLowerCase()];
    if (!action) return;
    event.preventDefault();
    action();
  });
  addEventListener("focus", refreshDirty);
  setInterval(() => {
    if (!S.chat.running) return;
    drawRunbar();
    if (S.chat.rows.some(row => row.name === "restart_editor" && row.status === "running")) redraw();
  }, 500);
}

wire();
await window.__TAURI__.event.listen("kismet", ({ payload }) => onEvent(payload));
await loadChoices().catch(error => toast(`${error}`, "warn"));
await loadProject();
if (!S.project) await openProjects();
document.body.dataset.ready = "true";
loadLocal();
