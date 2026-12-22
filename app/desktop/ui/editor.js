// The Unreal Editor of the project: its chip, its menu and the commands to it.

import { editorButtons, editorName } from "./model.js";
import { $, closeMenus, confirmBox, toast } from "./dom.js";
import { invoke, S, short } from "./state.js";
import { drawContext, drawSend } from "./composer.js";
import { drawBanner, drawThread } from "./thread.js";

const BUSY = ["Building", "Launching", "Quitting"];

export function drawEditor() {
  const name = editorName(S.editor.state, S.closing), busy = BUSY.includes(name);
  $("chip-state").className = busy ? `${name} busy` : name;
  $("editor-state").textContent = busy ? `${name}…` : name;
  $("menu-head").textContent = !S.project ? "Open a project first."
    : S.chat.running ? "The agent is using the editor. Stop the run to take over."
    : `The Unreal Editor that Kismet runs for ${S.project.name}${name === "Ready" && S.editor.port ? ` · port ${S.editor.port}` : ""}`;
  const can = editorButtons(S.editor.state, S.editorBusy || S.chat.running);
  for (const button of document.querySelectorAll("[data-editor]")) button.disabled = !can[button.dataset.editor];
  $("open-note").textContent = name === "Ready" ? "Starts Unreal with this project. It is already running." : "Starts Unreal with this project.";
  drawBanner();
  drawContext();
}

/** A new state, from the watcher in the app. */
export function editorEvent(event) {
  const before = S.editor.state;
  S.editor = event;
  S.chat.editor = event.state;
  if (event.state !== "Ready") S.closing = false;
  if (event.state === "Ready" && before !== "Ready") refreshDirty();
  if (event.state === "Down") S.dirty = [];
  // The run may end a moment before the watcher sees that the editor is gone.
  const { end } = S.chat;
  if (event.state === "Crashed" && before !== "Crashed" && end && ["failed", "uncertain"].includes(end.outcome)) end.crashed = true;
  drawEditor();
  drawThread();
}

/** Asks the editor what it holds unsaved. A closed or busy editor cannot say, and the last answer stays. */
export async function refreshDirty() {
  if (S.editor.state !== "Ready") return;
  try {
    const dirty = await invoke("unsaved_assets");
    if (JSON.stringify(dirty) === JSON.stringify(S.dirty)) return;
    S.dirty = dirty;
    S.discarded = S.discarded.filter(asset => !dirty.includes(asset));
  } catch {
    return;
  }
  drawThread();
  document.dispatchEvent(new Event("kismet-dirty"));
}

/** Runs one command. True when it worked. Only a person decides what happens to unsaved work. */
export async function command(action, unsaved = "refuse") {
  closeMenus();
  S.editorBusy = true;
  S.closing = action !== "launch" && S.editor.state === "Ready";
  drawEditor();
  let failed = "";
  try {
    await invoke("editor", { action, unsaved });
  } catch (error) {
    failed = `${error}`;
  }
  S.editorBusy = S.closing = false;
  S.editor = await invoke("editor_now").catch(() => S.editor);
  drawEditor();
  drawSend();
  if (!failed) return true;
  if (unsaved === "refuse" && /^unsaved changes/.test(failed)) askUnsaved(action, []);
  else confirmBox({ launch: "Unreal Editor did not open", quit: "Unreal Editor did not quit", restart: "Unreal Editor was not rebuilt and restarted" }[action],
    failed[0].toUpperCase() + failed.slice(1), [["Close", null, true]]);
  return false;
}

function askUnsaved(action, assets) {
  const names = assets.map(short).join(", ");
  const go = unsaved => async () => {
    if (!await command(action, unsaved)) return;
    if (unsaved === "discard") S.discarded.push(...assets);
    S.dirty = [];
    toast(unsaved === "save" ? `${names || "Changes"} saved` : `Changes${names && ` to ${names}`} discarded`, unsaved === "save" ? "ok" : "warn");
    drawThread();
  };
  confirmBox("Unsaved changes in the editor", `${names || "The editor"} has changes that are not saved. What should happen to them?`,
    [["Cancel"], ["Discard and continue", go("discard")], ["Save and continue", go("save"), true]]);
}

export async function editorAction(action) {
  if (action === "open") return command("launch");
  closeMenus();
  await refreshDirty();
  if (S.editor.state === "Ready" && S.dirty.length) return askUnsaved(action, S.dirty);
  command(action);
}
