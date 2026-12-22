// The conversation, the banner over it and the review window.

import { items, highlight } from "./model.js";
import { $, badge, chevron, confirmBox, h, ICON, isOpen, later, openDialog, toast, toggleMenu } from "./dom.js";
import { invoke, S, short } from "./state.js";
import { command, refreshDirty } from "./editor.js";
import { drawSend, run } from "./composer.js";

const facts = () => ({ undo: S.undo, dirty: S.dirty, discarded: S.discarded, editor: S.editor.state });
const now = () => items(S.chat, facts());

/** Text in parts: plain, or {code}, {plus}, {minus}, {dim}, {bad}. */
const inline = parts => parts.flatMap((part, i) => [i ? " " : "", ...piece(part)]);
const piece = part => {
  if (typeof part === "string") return [part];
  if (part.code !== undefined) return [badge(part.badge), h("code", {}, part.code)];
  const [name, text] = Object.entries(part)[0];
  return [h("span", { class: name }, text)];
};
const plainParts = parts => parts.flatMap(piece);

function codeView(text) {
  const rows = text.replace(/\n$/, "").split("\n").map((line, i) => h("div", { class: "add" }, h("i", {}, String(i + 1)), h("b", {}, "+"),
    h("span", {}, line ? highlight(line).map(([kind, word]) => kind ? h("span", { class: kind }, word) : word) : " ")));
  return h("div", { class: "code", tabindex: "0" }, rows);
}
const detailView = detail => detail.code !== undefined ? codeView(detail.code) : h("div", { class: "detail" }, plainParts(detail.text));

// ── one item each ────────────────────────────────────────────────────────────

/** Which rows are open. Kept by row, so that a redraw does not close them. */
const opened = new WeakMap();
const slot = item => { if (!opened.has(item.row)) opened.set(item.row, {}); return opened.get(item.row); };
const openOf = item => slot(item)[item.kind] ?? (item.kind === "plan" ? !allDone(item) : Boolean(item.open));
/** Opening a row leaves the view where it is. */
const flip = item => {
  const at = $("scroll").scrollTop;
  slot(item)[item.kind] = !openOf(item);
  drawThread();
  $("scroll").scrollTop = at;
};
const allDone = plan => plan.done >= plan.todos.length;

function bar([quit, build, launch]) {
  const parts = [quit, build, launch].map(n => { const i = h("i"); i.style.flex = String(n); return i; });
  return h("span", { class: "bar", title: `quit ${quit} s, build ${build} s, launch ${launch} s` }, parts);
}

function drawStep(item) {
  const head = [ICON[item.status](), h("span", {}, inline(item.text), item.bar && [" ", bar(item.bar)])];
  if (!item.detail) return h("div", { class: `step ${item.status}` }, head);
  const open = openOf(item);
  const row = h("button", { class: `step ${item.status}`, "aria-expanded": String(open), onclick: () => flip(item) }, head, chevron());
  return open ? [row, detailView(item.detail)] : row;
}

const STAGES = ["Closing editor", "Compiling C++", "Launching editor", "Reconnecting Kismet"];
function drawLive(item) {
  const track = h("i");
  track.style.width = `${(item.at + 0.5) * 25}%`;
  return h("div", { class: "live" },
    h("div", { class: "live-h" }, ICON.run(), h("b", {}, "Rebuilding Unreal Editor"), h("span", { class: "grow" }), h("span", {}, `${item.seconds} s`)),
    h("ul", {}, STAGES.map((label, i) => h("li", { class: i < item.at ? "done" : i === item.at ? "now" : "" },
      h("span", {}, i < item.at ? "✓" : i === item.at ? "●" : "○"), label + (i === item.at ? "…" : "")))),
    h("div", { class: "track" }, track));
}

function drawPlan(item) {
  const all = allDone(item), n = item.todos.length, icon = all ? ICON.ok() : item.active ? ICON.run() : ICON.stop();
  if (!openOf(item)) {
    return h("button", { class: `step ${all ? "ok" : "stop"}`, "aria-expanded": "false", onclick: () => flip(item) }, icon,
      h("span", {}, all ? `Completed all ${n} steps${item.seconds ? ` · ${item.seconds} s` : ""}` : `Plan · ${item.done} of ${n} steps done${item.declined ? " · rebuild declined" : ""}`), chevron());
  }
  const line = (text, i) => {
    const at = i === item.done, no = item.declined && at, now = at && item.active && !no;
    const [name, mark] = i < item.done ? ["done", "✓"] : now ? ["now", "●"] : no ? ["no", "■"] : item.declined ? ["skip", "–"] : ["", "○"];
    return h("li", { class: name }, h("span", {}, mark), text + (no ? " · declined" : ""));
  };
  return h("div", { class: "live plan" },
    h("button", { class: "live-h", "aria-expanded": "true", onclick: () => flip(item) }, icon, h("b", {}, "Plan"), h("span", { class: "grow" }), h("span", {}, `${Math.min(item.done, n)} of ${n}`), chevron()),
    h("ul", {}, item.todos.map(line)));
}

const pin = on => ICON.pin(on);
/** `on`: with the connection. Without it: how it was before. */
const graphRows = (links, on) => links.map(([[outPin, from], [inPin, to]]) => h("div", { class: "g-row" },
  h("div", { class: "un ev" }, h("div", { class: "un-h" }, h("small", {}, outPin), from), h("div", { class: "un-b" }, h("span"), pin(on))),
  h("div", { class: on ? "wire" : "gap" }),
  h("div", { class: "un" }, h("div", { class: "un-h" }, h("small", {}, inPin), to), h("div", { class: "un-b" }, pin(on), pin(false)))));
const connections = n => n === 1 ? "+ New connection" : `+ ${n} new connections`;

const drawGraph = item => h("div", { class: "graph" },
  h("div", { class: "g-head" }, h("span", {}, badge("BP"), h("code", {}, item.asset), ` · ${item.where}`), h("span", { class: "grow" }), later("link", "Open in Unreal")),
  h("div", { class: "g-body" }, graphRows(item.links, true), h("div", { class: "g-note" }, connections(item.links.length))));

const files = n => n === 1 ? "1 file" : `${n} files`;

function drawAsk() {
  const answer = choice => async () => {
    const tool = S.chat.rows.findLast(row => row.ask === "waiting");
    if (tool) Object.assign(tool, { ask: choice, started: Date.now() });
    drawThread();
    await invoke("answer_approval", { answer: choice }).catch(error => toast(`${error}`, "warn"));
    drawSend();
  };
  return h("div", { class: "askc", role: "group", "aria-label": "Approval needed" },
    h("p", {}, h("b", {}, "Rebuild and restart Unreal Editor?"), h("small", {}, "Kismet will quit the editor, compile the C++ and open it again. About 30 s.")),
    h("div", { class: "acts" }, h("button", { class: "btn sm go", "data-ask": "allow", onclick: answer("allow") }, "Allow for this task"),
      h("button", { class: "btn sm", "data-ask": "always", onclick: answer("always") }, `Always allow in ${S.project?.name ?? "this project"}`),
      h("button", { class: "btn sm", "data-ask": "deny", onclick: answer("deny") }, "Don't allow")));
}

const PAUSED = {
  crash: "Unreal Editor crashed while the agent was working.", stop: "Stopped by you.",
  stored: "Stopped before it finished.", error: "Stopped by an error.",
};

function drawPaused(item) {
  const button = (text, work, main) => h("button", { class: main ? "btn sm go" : "btn sm", onclick: work }, text);
  const { why, changed, gone } = item, no = why === "declined";
  if (item.check) {
    return h("div", { class: "askc bad", role: "group", "aria-label": "Files changed" },
      h("p", {}, h("b", {}, "The task's files have changed"), h("small", {}, `${gone.join(" and ")} ${gone.length === 1 ? "was reverted and is" : "were reverted and are"} required to continue.`)),
      h("div", { class: "acts" }, button("Restore and resume", () => restoreAndResume(item), true), button("Review changes", () => openReview(item)),
        button("Cancel", () => { S.chat.end.check = false; drawThread(); })));
  }
  const did = [item.steps ? `${item.done} of ${item.steps} planned steps are done` : "", changed ? `${item.source ? files(changed).replace(" ", " C++ ") : files(changed)} ${changed === 1 ? "is" : "are"} saved on disk` : ""].filter(Boolean).join(", and ");
  const small = no ? "You declined the rebuild, so Blueprints cannot use the new C++ yet. Resume allows the rebuild and carries on."
    : [item.error && item.error.replace(/[^.!?]$/, "$&."), did && `${did[0].toUpperCase()}${did.slice(1)}.`, why === "stop" && !item.assets && (changed ? "Nothing else was touched." : "Nothing was changed."), item.assets && "Blueprint changes are in the editor."].filter(Boolean).join(" ");
  const revertable = item.files.some(f => f.state === "changed");
  const closed = why === "crash" && S.editor.state !== "Ready";
  return h("div", { class: why === "crash" || why === "error" ? "askc bad" : "askc", role: "group", "aria-label": "Run stopped" },
    h("p", {}, h("b", {}, no ? `Task stopped · ${files(changed)} changed · Not compiled` : PAUSED[why]), small && h("small", {}, small)),
    h("div", { class: "acts" }, item.changes.length > 0 && button("Review changes", () => openReview(item), no),
      button(why === "crash" ? (closed ? "Reopen editor and resume" : "Resume") : no ? "Resume" : "Continue", () => resume(item), !no),
      revertable && button(no ? "Revert" : "Revert what was done", () => revertRun(item)),
      !no && button("Leave it here", () => { S.chat.end.done = why === "crash" ? "Stopped after the editor crash" : why === "stop" ? "Stopped by you" : "Stopped"; drawThread(); })));
}

const MARK = { ok: "✓", no: "✕", todo: "○" };
const checkView = ([kind, label]) => h("span", { class: kind }, h("b", {}, MARK[kind]), ` ${label}`);
const brief = ([kind, label]) => { const text = label.replace(/^(C\+\+|Blueprint) /, ""); return checkView([kind, text[0].toUpperCase() + text.slice(1)]); };

function drawResult(item) {
  if (item.allReverted) {
    return h("section", { class: "result" }, h("div", { class: "rsum checks" }, ICON.stop(), h("span", { class: "todo" }, "Reverted. The files are back as they were. Rebuild and restart to bring the editor in line.")));
  }
  const open = openOf(item);
  return h("section", { class: "result", "aria-label": "Result" },
    h("div", { class: "rsum checks" }, (item.checks.some(c => c[1] === "C++ did not compile") ? ICON.fail : ICON.ok)(),
      h("button", { class: "link", "aria-expanded": String(open), onclick: () => flip(item) }, `${item.kept} ${item.kept === 1 ? "change" : "changes"}`),
      item.added > 0 && h("span", { class: "plus" }, `+${item.added}`), item.checks.filter(c => c[2] !== "quiet").map(brief)),
    h("span", { class: "grow" }),
    h("div", { class: "acts" }, h("button", { class: "btn sm", "data-r": "review", onclick: () => openReview(item) }, "Review changes"),
      item.unsaved.length > 0 && h("button", { class: "btn sm", "data-r": "save", onclick: () => saveAssets(item.unsaved) }, "Save Blueprint"),
      later("btn sm", "Open in Unreal"),
      h("button", { class: "icon s40", "aria-label": "More actions", "aria-haspopup": "true", onclick: event => resultMenu(event, item) }, ICON.more())),
    open && h("div", { class: "rmore" },
      h("div", { class: "files" }, item.changes.flatMap(c => [h("code", {}, badge(c.kind), c.name), h("span", {}, c.note)])),
      h("div", { class: "checks" }, item.checks.map(checkView))));
}

function resultMenu(event, item) {
  event.stopPropagation();
  const able = item.files.some(f => f.state === "changed");
  $("result-menu").replaceChildren(
    h("button", { class: "row", onclick: () => flip(item) }, `${openOf(item) ? "Hide" : "Show"} changed files`),
    h("button", { class: "row danger", disabled: !able, title: able ? null : "None of these changes can be reverted from here", onclick: () => {
      const mine = item.files.filter(f => f.state === "changed"), one = mine.length === 1, assets = item.changes.some(c => c.kind === "BP");
      confirmBox(`Revert "${item.title}"?`, `${mine.length} changed ${one ? "file goes" : "files go"} back to how ${one ? "it was" : "they were"} before this task.${assets ? " Blueprint changes stay. Undo those in Unreal Editor." : ""}`,
        [["Cancel"], ["Revert", () => setReverted(mine, true).then(ok => ok && toast("Reverted")), true]]);
    } }, "Revert…"));
  toggleMenu($("result-menu"), event.currentTarget, "above");
}

function drawNote(item) {
  const text = item.facts ? h("dl", {}, item.facts.flatMap(([name, value]) => [h("dt", {}, name), h("dd", {}, value)])) : plainParts(item.parts);
  return h("div", { class: "info" }, text);
}

const DRAW = {
  user: item => h("div", { class: "user" }, item.text, item.files.length > 0 && h("div", { class: "chips" }, item.files.map(f => h("span", { class: "fchip" }, f)))),
  say: item => h("p", { class: "say" }, item.text), step: drawStep, live: drawLive, plan: drawPlan, graph: drawGraph, ask: drawAsk,
  allowed: item => h("div", { class: "step ok" }, ICON.ok(), h("span", {}, `${item.always ? `Allowed in ${S.project?.name} from now on` : "Allowed for this task"}: rebuild and restart Unreal Editor`)),
  paused: drawPaused, result: drawResult, info: drawNote, note: drawNote,
};

// ── the whole of it ──────────────────────────────────────────────────────────

const IDEAS = ["Add a sprint ability to the player pawn", "Explain what the player pawn does", "Find why the project does not compile"];
let empty = { name: null, node: null };
function emptyState() {
  const name = S.project?.name ?? "";
  if (empty.name !== name) {
    const idea = text => h("button", { onclick: () => { $("prompt").value = text; drawSend(); $("prompt").focus(); } }, text);
    empty = { name, node: h("div", { class: "empty" }, $("hero").content.cloneNode(true),
      h("h2", {}, name ? `What should change in ${name}?` : "Open a project to begin"), name && h("div", { class: "ideas" }, IDEAS.map(idea))) };
  }
  return empty.node;
}

const drawn = new WeakMap();
/** Draws an item again only when it says something new, so that focus, selection and scrolling stay. */
function nodesOf(item) {
  if (item.kind === "live") item.seconds = Math.max(0, Math.round((Date.now() - item.started) / 1000));
  const { row, ...rest } = item, open = openOf(item);
  const version = JSON.stringify([rest, open, S.project?.name, item.kind === "paused" && S.editor.state]);
  if (!drawn.has(row)) drawn.set(row, {});
  const old = drawn.get(row)[item.kind];
  if (old?.version === version) return old.nodes;
  const nodes = [DRAW[item.kind](item)].flat();
  drawn.get(row)[item.kind] = { version, nodes };
  return nodes;
}

let box = null;
export function drawThread(follow = false) {
  const scroll = $("scroll");
  const atEnd = follow || scroll.scrollHeight - scroll.scrollTop - scroll.clientHeight < 60;
  const { chat } = S;
  const known = S.sessions.find(s => s.id && s.id === chat.session)?.title, first = chat.rows.find(r => r.kind === "user")?.text.split("\n")[0];
  $("title").textContent = known ?? first ?? (chat.rows.length ? "Commands" : "New session");
  const list = now();
  if (!list.length) {
    if ($("thread").firstChild !== emptyState()) $("thread").replaceChildren(emptyState());
    return;
  }
  if (!box?.isConnected) $("thread").replaceChildren(box = h("div", { class: "thread" }));
  const nodes = list.flatMap(nodesOf);
  nodes.forEach((node, i) => { if (box.children[i] !== node) box.insertBefore(node, box.children[i] ?? null); });
  while (box.children.length > nodes.length) box.lastChild.remove();
  if (atEnd) scroll.scrollTop = scroll.scrollHeight;
  if (isOpen("review")) drawReview();
}

// ── changes: save, revert, resume ────────────────────────────────────────────

export async function loadUndo() {
  const { session } = S.chat;
  S.undo = session ? await invoke("undo_list", { session }).catch(() => []) : [];
}

async function saveAssets(assets) {
  if (S.editor.state !== "Ready") return toast("The editor is not running, so there is nothing to save yet.", "warn");
  try {
    for (const asset of assets) await invoke("save_asset", { asset });
    toast(`${assets.map(short).join(", ")} saved`);
  } catch (error) {
    toast(`${error}`, "warn");
  }
  await refreshDirty();
}

/** Takes text files back, or puts them back. The core refuses a file that was changed since. */
async function setReverted(list, on) {
  const { session } = S.chat;
  const turns = [...new Set(list.flatMap(f => f.turns))].sort((a, b) => on ? b - a : a - b);
  let error = "";
  for (const turn of turns) {
    const paths = list.filter(f => f.turns.includes(turn)).map(f => f.path);
    error = await invoke("undo_set", { session, turn, paths, revert: on }).then(() => "", e => `${e}`);
    if (error) break;
  }
  await loadUndo();
  drawThread();
  if (error) toast(error, "warn");
  return !error;
}

async function revertRun(item) {
  const mine = item.files.filter(f => f.state === "changed"), one = mine.length === 1;
  if (!await setReverted(mine, true)) return;
  S.chat.end ??= {};
  S.chat.end.done = `Stopped. ${files(mine.length)} written by this task ${one ? "was" : "were"} reverted`;
  drawThread();
  toast("Reverted");
}

async function resume(item) {
  if (item.gone.length) {
    S.chat.end ??= {};
    S.chat.end.check = true;
    return drawThread(true);
  }
  if (item.why === "crash" && S.editor.state !== "Ready" && !await command("launch")) return;
  run({ resume: item.why === "declined" ? "allowed" : "again" });
}

async function restoreAndResume(item) {
  if (!await setReverted(item.files.filter(f => f.state === "reverted"), false)) return;
  S.chat.end.check = false;
  resume({ ...item, gone: [] });
}

// ── the banner ───────────────────────────────────────────────────────────────

let bannerFor = "";
export function drawBanner() {
  const crashed = S.editor.state === "Crashed", names = S.dirty.map(short).join(", "), n = S.dirty.length;
  const version = crashed ? `${names}|${S.editor.crash_log}` : "";
  $("banner").hidden = !crashed;
  if (version === bannerFor) return;
  bannerFor = version;
  if (!crashed) return;
  const log = h("pre", { class: "detail", id: "crash-log", hidden: true });
  const show = h("button", { class: "link", onclick: async () => {
    if (!log.textContent) log.textContent = await invoke("crash_text").catch(error => `${error}`);
    log.hidden = !log.hidden;
    show.textContent = log.hidden ? "Show crash log" : "Hide crash log";
  } }, "Show crash log");
  $("banner").replaceChildren(h("p", {}, h("b", {}, "Unreal Editor crashed."), " ", n
    ? `Your C++ changes are saved on disk. ${n} unsaved Blueprint ${n === 1 ? "change" : "changes"} (${names}) may need recovery when the editor is back.`
    : "Everything Kismet wrote is saved on disk, so nothing was lost."),
  h("button", { class: "btn go", onclick: () => command("launch") }, "Reopen editor"), show, log);
}

// ── review ───────────────────────────────────────────────────────────────────

let shownReview = { row: null, kind: "", at: 0, version: "" };
const reviewed = () => now().find(item => item.row === shownReview.row && item.kind === shownReview.kind);

export function openReview(item) {
  shownReview = { row: item.row, kind: item.kind, at: 0, version: "" };
  drawReview();
  openDialog("review");
}

const kindOf = change => change.isNew ? "New" : "Modified";
const size = change => change.kind === "BP" ? "" : [change.added && `+${change.added}`, change.removed && `−${change.removed}`].filter(Boolean).join(" ");
const signed = (sign, text) => text.replace(/\n$/, "").split("\n").map(line => sign + line).join("\n");

function whatChanged(change) {
  if (change.graph) {
    const { links } = change.graph, n = links.length;
    return [h("div", { class: "cap" }, "Before"), h("div", { class: "graph" }, h("div", { class: "g-body" }, graphRows(links, false))),
      h("div", { class: "cap" }, `After · ${n === 1 ? "1 connection" : `${n} connections`} added`), h("div", { class: "graph" }, h("div", { class: "g-body" }, graphRows(links, true)))];
  }
  if (change.kind === "BP") return h("div", { class: "detail" }, "Made in Unreal Editor. Look at it there.");
  return change.parts.map(part => part.whole
    ? change.kind ? codeView(part.added) : h("div", { class: "detail" }, part.added)
    : h("div", { class: "detail" }, part.removed && h("span", { class: "minus" }, signed("-", part.removed)), part.removed && part.added && "\n", part.added && h("span", { class: "plus" }, signed("+", part.added))));
}

function drawReview() {
  const item = reviewed(), changes = item?.changes ?? [];
  const { at } = shownReview, change = changes[at];
  const file = change && item.files.find(f => f.path === change.path.replaceAll("\\", "/"));
  const version = JSON.stringify([changes, at, file, S.chat.running]);
  if (version === shownReview.version) return;
  shownReview.version = version;
  if (!change) return $("review-body").replaceChildren(h("p", {}, "This session changed nothing."));
  const bp = change.kind === "BP", gone = change.reverted;
  const entry = (c, i) => h("button", { class: i === at ? "row on" : "row", "aria-current": String(i === at), onclick: () => goTo(i) }, badge(c.kind), h("span", { class: "t" }, c.name),
    h("small", {}, c.reverted ? "Reverted" : kindOf(c), !c.reverted && size(c) && [" · ", h("span", { class: c.added ? "plus" : "minus" }, size(c))]));
  const undo = () => {
    if (bp) return later("btn sm", "Revert this Blueprint change");
    const able = file?.state === "changed" && !S.chat.running;
    return h("button", { class: "btn sm", disabled: !able, title: able ? null : S.chat.running ? "Stop the run first" : file ? "The file was changed again after this task" : "Kismet has no copy from before this change", onclick: () => revertOne(changes, change, file) }, "Revert this file");
  };
  $("review-body").replaceChildren(h("div", { class: "rev" },
    h("div", { class: "rev-list" }, changes.map(entry), h("div", { class: "rev-hint" }, `${at + 1} of ${changes.length} · ↑ ↓ to move between files`)),
    h("div", { class: "rev-pane" },
      h("div", { class: "prow" }, h("code", {}, change.path), h("span", { class: "tag" }, `${kindOf(change)} ${bp ? "Blueprint" : "file"}`), h("span", { class: "grow" }),
        h("small", {}, gone ? "reverted" : !bp ? "saved on disk" : change.unsaved ? "not saved" : change.saved ? "saved" : "")),
      gone && h("div", { class: "revb" }, ICON.stop(), h("b", {}, "Reverted"), h("span", {}, "The file is back as it was before the task. Below is what the task had written."), h("span", { class: "grow" }),
        h("button", { class: "btn sm", onclick: () => setReverted([file], false).then(ok => ok && toast(`${change.name} restored`)) }, "Undo revert")),
      h("div", { class: gone ? "rev-what gone" : "rev-what" }, whatChanged(change)),
      h("div", { class: "acts" }, !gone && undo(), bp && later("btn sm", "Open in Unreal")))));
}

function goTo(at) {
  shownReview.at = at;
  drawReview();
  $("review-body").querySelector(".rev-list .on")?.focus();
}

function revertOne(changes, change, file) {
  const go = () => setReverted([file], true).then(ok => ok && toast(`${change.name} reverted`));
  const needs = other => /\.h$/.test(change.name) || /\.cpp$/.test(change.name) && other.kind === "BP";
  const names = changes.filter(c => c !== change && !c.reverted && c.kind && needs(c)).map(c => c.name), one = names.length === 1;
  if (!names.length) return go();
  confirmBox(`Revert ${change.name}?`, `${names.join(" and ")} ${one ? "depends" : "depend"} on it. The project may not compile until you revert ${one ? "that" : "those"} too or restore this file. You can undo the revert from this window.`,
    [["Cancel"], ["Revert anyway", go, true]]);
}

export function wireReview() {
  document.addEventListener("keydown", event => {
    if (!isOpen("review") || isOpen("confirm") || !["ArrowDown", "ArrowUp", "j", "k"].includes(event.key)) return;
    const to = shownReview.at + (event.key === "ArrowDown" || event.key === "j" ? 1 : -1);
    if (to < 0 || to >= (reviewed()?.changes.length ?? 0)) return;
    event.preventDefault();
    goTo(to);
  });
  $("rev-max").onclick = () => {
    const on = $("review").classList.toggle("max");
    $("rev-max").setAttribute("aria-label", on ? "Restore the review window" : "Maximize the review window");
    $("rev-max").title = on ? "Restore" : "Maximize";
  };
}
