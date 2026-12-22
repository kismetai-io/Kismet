// Drives the real window. Model calls go to tests/fake_model.py. No key, no network.
//
// On Windows, clicks, typing and screenshots go through the debugging port of its WebView2, as input events.
// On macOS, WKWebView has no such port: the app itself runs the test's scripts in its page and draws the
// screenshots (desktop/src/debug_macos.rs). A click there is the element's own click(), and typing is an
// insertText command, so what macOS does between the mouse and the page is not tested. The system's file
// dialog is not driven on macOS either: that needs the Accessibility permission.
//
// Usage: node window_test.mjs <kismet-desktop exe> <host .uproject> <empty work folder> [screenshot folder]
//
// Needs Python, and a C++ project with the KismetAI plugin and no editor running. Adds KismetWindowProbe.h and
// .cpp and assets below /Game/KismetWindowTest, and removes both at the end. Refuses to start when a key for
// the provider "anthropic" is stored already, because it stores and deletes a fake one. ANTHROPIC_API_KEY
// is not passed on to the app, so the only key there is the fake one.
import { spawn, execFileSync } from "node:child_process";
import fs from "node:fs";
import net from "node:net";
import path from "node:path";
import { fileURLToPath } from "node:url";

const [exe, uproject, work] = process.argv.slice(2, 5).map(p => path.resolve(p));
const shots = process.argv[5] ? path.resolve(process.argv[5]) : path.join(work, "screens");
fs.mkdirSync(work);
fs.mkdirSync(shots, { recursive: true });
const KEY = "sk-fake-window-do-not-leak-8152";
const project = path.dirname(uproject);
const projectName = path.basename(uproject, ".uproject");
const source = fs.readdirSync(path.join(project, "Source"), { withFileTypes: true })
  .filter(d => d.isDirectory()).map(d => `Source/${d.name}/KismetWindowProbe`)[0];
const content = path.join(project, "Content", "KismetWindowTest");
const sleep = ms => new Promise(done => setTimeout(done, ms));
const failed = [];
const WINDOWS = process.platform === "win32";
const kismetExe = path.join(path.dirname(exe), WINDOWS ? "kismet.exe" : "kismet");
// An editor argument to store. -warp is the software renderer, which Windows has.
const EDITOR_ARG = WINDOWS ? "-warp" : "-nosound";
// What the compiler says about an undeclared name: MSVC has a code for it, clang has not.
const UNDECLARED = WINDOWS ? "C2065" : "undeclared identifier 'Undeclared42'";

const ENV = { ...process.env };
delete ENV.ANTHROPIC_API_KEY;

const freePort = () => new Promise(done => {
  const server = net.createServer().listen(0, "127.0.0.1", () => { const { port } = server.address(); server.close(() => done(port)); });
});

// ── the window ───────────────────────────────────────────────────────────────

let app, socket, replies, errors = [], debug;

async function open() {
  const port = await freePort();
  if (!WINDOWS) return openMac(port);
  app = spawn(exe, [], {
    stdio: "ignore",
    env: {
      ...ENV, KISMET_APP_HOME: path.join(work, "home"), KISMET_CONFIG_DIR: path.join(work, "config"), KISMET_TELEMETRY_DISABLE: "1",
      KISMETAI_TRANSPORT_SCRATCH_ROOT: path.join(work, "scratch"), WEBVIEW2_USER_DATA_FOLDER: path.join(work, "webview"),
      KISMET_DESKTOP_DEBUG_PORT: String(port),
    },
  });
  const page = await until("the window", async () => {
    const pages = await fetch(`http://127.0.0.1:${port}/json`).then(r => r.json()).catch(() => []);
    return pages.find(p => p.type === "page" && p.url.includes("tauri"));
  }, 60);
  socket = new WebSocket(page.webSocketDebuggerUrl);
  replies = new Map();
  await new Promise((done, fail) => { socket.onopen = done; socket.onerror = fail; });
  socket.onmessage = ({ data }) => {
    const message = JSON.parse(data);
    if (message.method === "Runtime.exceptionThrown") errors.push(message.params.exceptionDetails.exception?.description ?? "exception");
    replies.get(message.id)?.(message);
    replies.delete(message.id);
  };
  await cdp("Runtime.enable");
  await until("the page", () => js("document.body?.dataset.ready === 'true'"), 60);
}

async function openMac(port) {
  app = spawn(exe, [], {
    stdio: "ignore",
    env: {
      ...ENV, KISMET_APP_HOME: path.join(work, "home"), KISMET_CONFIG_DIR: path.join(work, "config"), KISMET_TELEMETRY_DISABLE: "1",
      KISMETAI_TRANSPORT_SCRATCH_ROOT: path.join(work, "scratch"), KISMET_DESKTOP_DEBUG_PORT: String(port),
    },
  });
  debug = `http://127.0.0.1:${port}`;
  await until("the page", () => js("document.body?.dataset.ready === 'true'").catch(() => false), 60);
  await js(`(() => { window.pageErrors = []; addEventListener("error", e => pageErrors.push(e.message));
    addEventListener("unhandledrejection", e => pageErrors.push(String(e.reason?.stack ?? e.reason))); return 0; })()`);
}

/** Before the page goes away: on macOS its errors are kept in the page. */
async function collectErrors() {
  if (!WINDOWS) errors.push(...await js("window.pageErrors.splice(0)"));
}

let next = 0;
function cdp(method, params = {}) {
  return new Promise((done, fail) => {
    const id = ++next;
    replies.set(id, message => message.error ? fail(new Error(`${method}: ${message.error.message}`)) : done(message.result));
    socket.send(JSON.stringify({ id, method, params }));
  });
}

async function js(expression) {
  if (!WINDOWS) {
    const answer = await fetch(`${debug}/eval`, { method: "POST", body: expression }).then(r => r.json());
    if (answer.error) throw new Error(answer.error);
    return answer.value;
  }
  const { result, exceptionDetails } = await cdp("Runtime.evaluate", { expression, awaitPromise: true, returnByValue: true });
  if (exceptionDetails) throw new Error(exceptionDetails.exception?.description ?? exceptionDetails.text);
  return result.value;
}

async function until(what, test, seconds) {
  const end = Date.now() + seconds * 1000;
  for (;;) {
    const value = await test();
    if (value) return value;
    if (Date.now() > end) throw new Error(`no ${what} after ${seconds} s`);
    await sleep(50);
  }
}

/** A mouse click in the middle of the element. Fails when something covers it. */
async function click(selector) {
  const at = await until(`enabled ${selector}`, () => js(`(() => {
    const e = document.querySelector(${JSON.stringify(selector)});
    if (!e || e.disabled || !e.getClientRects().length) return null;
    e.scrollIntoView({ block: "nearest" });
    const r = e.getBoundingClientRect(), x = r.x + r.width / 2, y = r.y + r.height / 2;
    const hit = document.elementFromPoint(x, y);
    return hit && (e.contains(hit) || hit.contains(e)) ? { x, y } : null;
  })()`), 10);
  if (!WINDOWS) return js(`(() => { const e = document.querySelector(${JSON.stringify(selector)}); e.focus(); e.click(); return 0; })()`);
  for (const type of ["mousePressed", "mouseReleased"]) await cdp("Input.dispatchMouseEvent", { type, ...at, button: "left", clickCount: 1 });
}

async function type(selector, text) {
  await click(selector);
  await js("document.activeElement.select?.()");
  if (text && !WINDOWS) await js(`document.execCommand("insertText", false, ${JSON.stringify(text)})`);
  else if (text) await cdp("Input.insertText", { text });
  else await js("document.activeElement.value = ''");
}

const text = selector => js(`document.querySelector(${JSON.stringify(selector)})?.innerText ?? ""`);
const visible = selector => js(`Boolean(document.querySelector(${JSON.stringify(selector)})?.getClientRects().length)`);
const state = wanted => until(`editor state ${wanted}`, async () => (await text("#editor-state")) === wanted, 900);
/** A click on the button that shows exactly this text. */
async function press(scope, label) {
  await until(`"${label}" in ${scope}`, () => js(`(() => {
    document.querySelectorAll("[data-pressed]").forEach(e => e.removeAttribute("data-pressed"));
    const e = [...document.querySelectorAll(${JSON.stringify(`${scope} button`)})].find(b => b.textContent.trim() === ${JSON.stringify(label)} && b.getClientRects().length);
    e?.setAttribute("data-pressed", "");
    return Boolean(e);
  })()`), 10);
  await click("[data-pressed]");
}
async function enter(selector) {
  if (!WINDOWS) return js(`(() => { document.querySelector(${JSON.stringify(selector)}).dispatchEvent(new KeyboardEvent("keydown", { key: "Enter", bubbles: true, cancelable: true })); return 0; })()`);
  for (const type of ["keyDown", "keyUp"]) await cdp("Input.dispatchKeyEvent", { type, key: "Enter", code: "Enter", windowsVirtualKeyCode: 13, text: type === "keyDown" ? "\r" : undefined });
}
/** The editor's commands are in the menu under its state. */
const editorMenu = async action => { await click("#editor-chip"); await click(`[data-editor=${action}]`); };

async function shot(name) {
  if (!WINDOWS) {
    const png = Buffer.from(await fetch(`${debug}/shot`).then(r => r.arrayBuffer()));
    if (!png.length) throw new Error("the window gave no screenshot");
    return fs.writeFileSync(path.join(shots, `${name}.png`), png);
  }
  const { data } = await cdp("Page.captureScreenshot", { format: "png" });
  fs.writeFileSync(path.join(shots, `${name}.png`), Buffer.from(data, "base64"));
}

const script = (words, steps) => `${words}\n\nSCRIPT: ${JSON.stringify(steps)}`;
const running = () => visible("#runbar");

async function send(words, steps) {
  await type("#prompt", script(words, steps));
  await click("#send");
  await until("a running conversation", running, 10);
}

const runEnds = (seconds = 900) => until("end of the run", async () => !await running(), seconds);
const steps = () => js("[...document.querySelectorAll('#thread .step')].map(r => r.innerText.replace(/\\s+/g, ' ').trim())");
const lastSay = async () => (await js("[...document.querySelectorAll('#thread .say')].at(-1)?.innerText ?? ''")).trim();
/** The last result card says all of this. What the editor holds unsaved is asked after the run, so it comes a moment later. */
async function card(...parts) {
  let words = "";
  await until(`result card with ${parts.join(", ")}`, async () => {
    words = await js("[...document.querySelectorAll('#thread .result')].at(-1)?.innerText ?? ''");
    return parts.every(part => words.includes(part));
  }, 10).catch(error => { throw new Error(`${error.message}, it says: ${words}`); });
}

async function openSettings(tab) {
  await click("#open-settings");
  await click(`[data-tab=${tab}]`);
}
const closeSettings = async () => { await click("#settings [data-close]"); await until("closed settings", async () => !await visible("#settings"), 10); };

/** The model server's address, by the command that names one. */
async function useServer(mode) {
  await type("#prompt", `/provider anthropic claude-opus-5-5 ${base}/${mode}`);
  await click("#send");
  await until("the saved address", () => js(`window.__TAURI__.core.invoke("get_settings").then(s => s.settings.base_url === ${JSON.stringify(`${base}/${mode}`)})`), 10);
}

function expect(condition, what) {
  if (!condition) throw new Error(what);
}

async function step(name, work) {
  const start = Date.now();
  try {
    const note = await work();
    console.log(`PASS ${name} (${((Date.now() - start) / 1000).toFixed(0)} s)${note ? `: ${note}` : ""}`);
  } catch (error) {
    failed.push(name);
    console.log(`FAIL ${name}: ${error.message}`);
    await shot(`failed-${failed.length}`).catch(() => {});
    // The steps build on each other.
    throw error;
  }
}

// ── the test ─────────────────────────────────────────────────────────────────

const server = spawn(WINDOWS ? "python" : "python3", [path.join(path.dirname(fileURLToPath(import.meta.url)), "../../tests/fake_model.py"), "0", path.join(work, "requests.jsonl")]);
const base = `http://${(await new Promise(done => server.stdout.once("data", done))).toString().trim().split(" ").at(-1)}`;

const HEADER = `#pragma once
#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "KismetWindowProbe.generated.h"

UCLASS(Blueprintable)
class AKismetWindowProbe : public AActor
{
	GENERATED_BODY()
public:
	UFUNCTION(BlueprintPure, Category = "Probe")
	int32 Answer() const;
};
`;
const SOURCE = `#include "KismetWindowProbe.h"

int32 AKismetWindowProbe::Answer() const
{
	return Undeclared42;
}
`;
/** The answer to the question. It is not in the stored session, so a reopened one does not show it. */
const ALLOWED = /^Allowed for this task: rebuild and restart Unreal Editor$/;
/** The rows of that run: the failed rebuild and its fix are one row. */
const MADE = [/^Wrote C\+\+\s?KismetWindowProbe\.h \+\d+$/, /^Wrote C\+\+\s?KismetWindowProbe\.cpp \+\d+$/, ALLOWED, /^Resolved 1 compile error$/,
  /^Rebuilt and restarted Unreal Editor · \d+ s$/, /^Created Blueprint BP\s?BP_Probe$/];
const OK = String.raw`"success":\s*true`;

let keyStored = false;
try {
  // After a failed build an editor starts with a message box about missing modules.
  execFileSync(kismetExe, ["--project", uproject, "build"],
    { env: { ...process.env, KISMET_APP_HOME: path.join(work, "home") }, stdio: "ignore" });
  await open();

  await step("a first start asks for a project, and a wrong path is refused", async () => {
    await until("the welcome", async () => (await text("#project-h")) === "Welcome to Kismet", 10);
    await click("#p-path summary");
    await type("#proj-path", path.join(work, "None.uproject"));
    await click("#proj-go");
    await until("an error", () => visible("#checks dt.missing"), 20);
    expect(await visible("#project"), "the window closed after an error");
  });

  if (!WINDOWS) {
    console.log("SKIP Add projects takes a file from the system's dialog: not driven on macOS");
    await type("#proj-path", uproject);
  } else await step("Add projects takes a file from the Windows dialog", async () => {
    await click("#p-browse");
    const picker = path.join(path.dirname(fileURLToPath(import.meta.url)), "pick_file.ps1");
    execFileSync("powershell", ["-NoProfile", "-ExecutionPolicy", "Bypass", "-File", picker, String(app.pid), uproject], { stdio: ["ignore", "ignore", "pipe"] });
    await until("the chosen project", async () => (await js("document.querySelector('#p-known [data-path]')?.dataset.path")) === uproject, 10);
  });

  await step("attach lists every check, and the window closes", async () => {
    await click(WINDOWS ? "#p-known .pmain" : "#proj-go");
    await until("the project name", async () => (await js("document.querySelector('#project-name').textContent")) === projectName, 60);
    await shot("1-attach");
    const checks = await js("[...document.querySelectorAll('#checks dt.name')].map(d => [d.previousElementSibling.className, d.textContent])");
    expect(checks.length === 6 && checks.every(([c]) => c === "ok"), JSON.stringify(checks));
    await until("the closed window", async () => !await visible("#project"), 5);
    return checks.map(([, name]) => name).join(", ");
  });

  await step("settings store the key outside the app's files", async () => {
    await openSettings("models");
    expect(!await visible("[data-provider=anthropic]"), "a key is stored already, so this test will not run");
    keyStored = true;
    await press('[data-vendor="Anthropic"]', "Connect");
    await type("#pkey", KEY);
    await press('[data-vendor="Anthropic"]', "Save");
    await until("the stored key", () => visible("[data-provider=anthropic]"), 10);
    expect(!await js(`document.documentElement.outerHTML.includes(${JSON.stringify(KEY)}) || [...document.querySelectorAll("input")].some(i => i.value.includes(${JSON.stringify(KEY)}))`), "the window kept the key");
    expect(!await js(`window.__TAURI__.core.invoke("get_settings").then(s => JSON.stringify(s).includes(${JSON.stringify(KEY)}))`), "the window got the key back");
    await click("[data-tab=unreal]");
    await type("#set-args", EDITOR_ARG);
    await js("document.activeElement.blur()");
    await shot("2-settings");
    await closeSettings();
    await openSettings("unreal");
    expect(await js("document.querySelector('#set-args').value") === EDITOR_ARG, "the editor arguments are gone");
    await closeSettings();
    await useServer("ok");
  });

  await step("Open Unreal Editor in the editor menu starts the editor", async () => {
    await state("Stopped");
    await editorMenu("open");
    await state("Launching…");
    expect(!await js("[...document.querySelectorAll('[data-editor]')].some(b => !b.disabled)"), "a button is enabled during the launch");
    await state("Ready");
  });

  let made = [];
  await step("one run asks before a rebuild, gets a compile error, fixes it, restarts the editor and uses the new class", async () => {
    await send("Add an actor class with an Answer function that returns 42, and make a Blueprint from it.", [
      { say: "I'll add the class, then restart the editor so that Blueprints can use it.", tool: "write_file", input: { path: `${source}.h`, content: HEADER } },
      { tool: "write_file", input: { path: `${source}.cpp`, content: SOURCE }, expect: "created" },
      { tool: "restart_editor", expect: "created" },
      { tool: "edit_file", input: { path: `${source}.cpp`, old_text: "Undeclared42", new_text: "42" }, expect: UNDECLARED },
      { tool: "restart_editor", expect: "edited" },
      { tool: "create_asset", input: { asset_type: "Blueprint", name: "BP_Probe", path: "/Game/KismetWindowTest", parent_class: "KismetWindowProbe" }, expect: OK },
      { tool: "manage_asset", input: { action: "save", asset_path: "/Game/KismetWindowTest/BP_Probe" }, expect: OK },
      { text: "Done. The class compiles, the editor is back, and BP_Probe is a saved Blueprint of it.", expect: "Saved '" }]);
    await until("the question", () => visible("[data-ask=allow]"), 60);
    expect(await text("#runbar b") === "Waiting for your approval" && await text("#editor-state") === "Ready", "the editor did not wait for the answer");
    await click("[data-ask=allow]");
    await until("the diagnostic", () => visible("#thread .step.fail + .detail"), 300);
    const diagnostic = await text("#thread .step.fail + .detail");
    expect(diagnostic.includes("KismetWindowProbe.cpp:5") && diagnostic.includes(UNDECLARED), diagnostic);
    await state("Building…");
    expect(!await visible("[data-ask]"), "one task asked twice");
    await shot("3-run-building");
    await runEnds();
    const last = await lastSay();
    expect(last.startsWith("Done."), last);
    // Under the answer: two files and a Blueprint, and the C++ was built after its last change.
    await card("3 changes", "Compiled", "Saved");
    expect(await text("#editor-state") === "Ready", "the editor is not Ready");
    made = await steps();
    expect(!await visible("#thread .step.fail") && MADE.length === made.length && MADE.every((want, i) => want.test(made[i])), made.join(" | "));
    await shot("4-run-done");
    return diagnostic;
  });

  await step("the Stop button ends a streaming answer within 2 seconds", async () => {
    await send("Tell me a long story.", [{ slow: 2000 }]);
    await until("streamed text", async () => (await lastSay()).includes("word5"), 30);
    const start = Date.now();
    await click("#send[aria-label=Stop]");
    await runEnds(10);
    const took = (Date.now() - start) / 1000;
    expect(took < 2, `it took ${took} s`);
    expect((await text("#thread .askc")).startsWith("Stopped by you."), "not marked as stopped");
    await shot("5-stopped");
    return `${took.toFixed(2)} s`;
  });

  await step("a stored session opens and goes on, after the app was closed", async () => {
    await collectErrors();
    app.kill();
    await sleep(1000);
    await open();
    expect(await text("#project-name") === projectName, "the project is not attached any more");
    await state("Ready"); // The editor outlived the app.
    await click("#sessions .srow .row");
    await until("the stored rows", async () => { const rows = await steps(); return made.filter(row => !ALLOWED.test(row)).every((row, i) => rows[i] === row); }, 10);
    await press("#thread", "Resolved 1 compile error");
    expect((await text("#thread .step[aria-expanded=true] + .detail")).includes(UNDECLARED), "the stored diagnostic is gone");
    await send("Is the Blueprint still there?", [
      { tool: "search_assets", input: { query: "BP_Probe" } }, { text: "Yes, $1 is there.", expect: "(BP_Probe)" }]);
    await runEnds(60);
    expect(await lastSay() === "Yes, BP_Probe is there.", "no answer");
    expect(await js("document.querySelectorAll('#sessions .srow').length > 0 && document.querySelectorAll('#sessions .srow.on').length === 1"), "the session is not marked");
    const squashed = await js(`[...document.querySelectorAll("#thread .thread > *")]
      .filter(r => r.scrollHeight > r.clientHeight + 2 && r.clientHeight < 200).map(r => r.innerText.slice(0, 40))`);
    expect(!squashed.length, `rows are cut off: ${squashed.join(" | ")}`);
    await shot("6-resumed");
  });

  const cpp = path.join(project, `${source}.cpp`);
  await step("Revert puts a file back, and Undo revert brings the change again", async () => {
    await click("#new-session");
    await send("Make the answer 7.", [
      { tool: "edit_file", input: { path: `${source}.cpp`, old_text: "return 42;", new_text: "return 7;" } }, { text: "Changed.", expect: "edited" }]);
    await runEnds(60);
    await card("1 change", "Not compiled");
    await press("#thread .result", "Review changes");
    await press("#review", "Revert this file");
    await until("the old text", () => fs.readFileSync(cpp, "utf8").includes("return 42;"), 10);
    await press("#review", "Undo revert");
    await until("the new text", () => fs.readFileSync(cpp, "utf8").includes("return 7;"), 10);
    await press("#review", "Done");
    await click("#thread .result [aria-label='More actions']");
    await press("#result-menu", "Revert…");
    await press("#confirm", "Revert");
    await until("the reverted card", async () => (await text("#thread .result")).startsWith("Reverted."), 10);
    expect(fs.readFileSync(cpp, "utf8").includes("return 42;"), "the file was not put back");
  });

  await step("a refused rebuild does not run and holds the queue, and Resume allows it", async () => {
    await click("#new-session");
    await send("Add a comment and rebuild.", [
      { tool: "edit_file", input: { path: `${source}.cpp`, old_text: "return 42;", new_text: "return 42; // the answer" } },
      { tool: "restart_editor", expect: "edited" }, { text: "I stopped before the rebuild.", expect: "DECLINED" },
      { tool: "restart_editor" }, { text: "Rebuilt.", expect: OK }]);
    await until("the question", () => visible("[data-ask=deny]"), 60);
    await type("#prompt", script("And then this.", [{ text: "This was queued." }]));
    await enter("#prompt"); // The button is Stop during a run.
    await until("the queued message", () => visible("#queue .qrow"), 5);
    await click("[data-ask=deny]");
    await runEnds(60);
    await until("the held task", async () => (await text("#thread .askc")).startsWith("Task stopped · 1 file changed · Not compiled"), 10);
    await sleep(500);
    expect(await visible("#queue .qrow") && !await running(), "the queued message went out while the task waits");
    expect(await text("#editor-state") === "Ready", "the editor was closed");
    await shot("8-declined");
    await press("#thread .askc", "Resume");
    await until("the queued message's answer", async () => await lastSay() === "This was queued." && !await running(), 600);
    expect((await js("[...document.querySelectorAll('#thread .say')].map(e => e.innerText)")).includes("Rebuilt."), "the resumed task did not end");
    expect(!await visible("#queue .qrow") && !await visible("#thread .askc"), "something still waits");
  });

  await step("a session is renamed and deleted", async () => {
    const titles = () => js("[...document.querySelectorAll('#sessions .srow .t')].map(e => e.textContent)");
    const before = await titles();
    await click("#sessions .srow.on .more");
    await press("#session-menu", "Rename");
    await type("#rename", "Window test session");
    await click("#prompt");
    await until("the new name", async () => (await titles()).includes("Window test session") && await text("#title") === "Window test session", 10);
    await click("#sessions .srow.on .more");
    await press("#session-menu", "Delete");
    expect((await text("#confirm-h")) === 'Delete "Window test session"?', await text("#confirm-h"));
    await press("#confirm", "Delete");
    await until("one session less", async () => (await titles()).length === before.length - 1, 10);
    expect(!(await titles()).includes("Window test session") && fs.readFileSync(cpp, "utf8").includes("// the answer"), "the wrong thing was deleted");
  });

  await step("the text of a dropped attempt is discarded", async () => {
    await useServer("drop-once");
    await click("#new-session");
    await send("Say something.", [{ text: "This answer arrives whole on the second attempt." }]);
    // Every text that was ever on screen.
    // One expression: the macOS side takes nothing else.
    await js(`(() => { window.seen = new Set(); window.watch = setInterval(() =>
      document.querySelectorAll("#thread .say").forEach(r => window.seen.add(r.innerText)), 5); return 0; })()`);
    await runEnds(60);
    const rows = await js("[...document.querySelectorAll('#thread .say')].map(r => r.innerText)");
    expect(rows.length === 1 && rows[0] === "This answer arrives whole on the second attempt.", JSON.stringify(rows));
    return `${await js("clearInterval(window.watch), window.seen.size")} states of the text were on screen`;
  });

  await step("Quit asks about unsaved work, and Discard quits", async () => {
    await useServer("ok");
    await send("Make another one.", [
      { tool: "create_asset", input: { asset_type: "Blueprint", name: "BP_Unsaved", path: "/Game/KismetWindowTest", parent_class: "Actor" } }, { text: "Made.", expect: OK }]);
    await runEnds(60);
    await card("1 change", "Not saved", "Save Blueprint");
    await editorMenu("quit");
    await until("an answer to the quit", async () => await visible("#confirm") || (await text("#editor-state")) === "Stopped", 200);
    expect(await visible("#confirm"), "the editor quit without a question about the unsaved asset");
    const asked = `${await text("#confirm-h")}: ${await text("#confirm-p")}`;
    expect(asked.startsWith("Unsaved changes") && asked.includes("BP_Unsaved") && (await text("#confirm-b")).includes("Save and continue"), asked);
    expect(await text("#editor-state") === "Ready", "the editor quit without an answer");
    await shot("7-unsaved");
    await press("#confirm", "Discard and continue");
    await state("Stopped");
    return asked;
  });

  await step("a stored key can be deleted", async () => {
    await openSettings("models");
    await press("[data-provider=anthropic]", "Manage");
    await press("[data-provider=anthropic]", "Remove key");
    await until("no stored key", async () => await visible('[data-vendor="Anthropic"]') && !await visible("[data-provider=anthropic]"), 10);
    keyStored = false;
  });

  await step("the page had no errors", async () => { await collectErrors(); expect(!errors.length, errors.join("\n")); });
} catch (error) {
  if (!failed.length) { failed.push("start"); console.log(`FAIL start: ${error.message}`); }
}

if (keyStored) {
  // Only after a failure: the test stored it, so the test removes it.
  const remove = WINDOWS ? ["cmdkey", ["/delete:KismetApp/anthropic"]] : ["security", ["delete-generic-password", "-s", "KismetApp", "-a", "anthropic"]];
  try { execFileSync(...remove, { stdio: "ignore" }); } catch { /* it was not stored yet */ }
}
app?.kill();
server.kill();
await sleep(1000);
if (failed.length) {
  // The editor that this test started may still be there.
  const env = { ...process.env, KISMET_APP_HOME: path.join(work, "home"), KISMET_CONFIG_DIR: path.join(work, "config") };
  try { execFileSync(kismetExe, ["quit", "--discard"], { env, stdio: "ignore" }); } catch { /* it is not Ready */ }
}
for (const extension of [".h", ".cpp"]) fs.rmSync(path.join(project, source + extension), { force: true });
fs.rmSync(content, { recursive: true, force: true });
const files = folder => fs.readdirSync(folder, { recursive: true, withFileTypes: true }).filter(e => e.isFile()).map(e => path.join(e.parentPath, e.name));
const leaks = [...files(work), ...files(path.join(project, "Saved", "KismetAI"))].filter(file => {
  try { return fs.readFileSync(file).includes(KEY); } catch { return false; }
});
if (leaks.length) failed.push("key leak");
console.log(`${leaks.length ? "FAIL" : "PASS"} the key is in no file ${leaks.join(" ")}`);
console.log(`${failed.length} failed`);
process.exit(failed.length ? 1 : 0);
