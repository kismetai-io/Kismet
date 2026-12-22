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
// the provider "anthropic" is stored already, because it stores and deletes a fake one.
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
      ...process.env, KISMET_APP_HOME: path.join(work, "home"), KISMET_CONFIG_DIR: path.join(work, "config"), KISMET_TELEMETRY_DISABLE: "1",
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
      ...process.env, KISMET_APP_HOME: path.join(work, "home"), KISMET_CONFIG_DIR: path.join(work, "config"), KISMET_TELEMETRY_DISABLE: "1",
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
const state = wanted => until(`editor state ${wanted}`, async () => (await text("#editor-state")) === `Editor: ${wanted}`, 900);

async function shot(name) {
  if (!WINDOWS) {
    const png = Buffer.from(await fetch(`${debug}/shot`).then(r => r.arrayBuffer()));
    if (!png.length) throw new Error("the window gave no screenshot");
    return fs.writeFileSync(path.join(shots, `${name}.png`), png);
  }
  const { data } = await cdp("Page.captureScreenshot", { format: "png" });
  fs.writeFileSync(path.join(shots, `${name}.png`), Buffer.from(data, "base64"));
}

async function send(words, steps) {
  await type("#prompt", `${words}\n\nSCRIPT: ${JSON.stringify(steps)}`);
  await click("#send");
  await until("a running conversation", () => visible("#stop"), 10);
}

const runEnds = (seconds = 900) => until("end of the run", async () => !await visible("#stop"), seconds);

async function configure({ base, key, args }) {
  await click("#open-settings");
  await until("the settings", () => visible("#settings-dialog"), 10);
  if (base !== undefined) await type("#set-base", base);
  if (args !== undefined) await type("#set-args", args);
  if (key !== undefined) await type("#set-key", key);
}

async function saveSettings() {
  await click("#settings-save");
  await until("closed settings", async () => !await visible("#settings-dialog"), 10);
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
const OK = String.raw`"success":\s*true`;

let keyStored = false;
try {
  // After a failed build an editor starts with a message box about missing modules.
  execFileSync(kismetExe, ["--project", uproject, "build"],
    { env: { ...process.env, KISMET_APP_HOME: path.join(work, "home") }, stdio: "ignore" });
  await open();

  await step("a first start asks for a project, and a wrong path is refused", async () => {
    expect(await visible("#attach-dialog"), "no attach dialog");
    await type("#attach-path", path.join(work, "None.uproject"));
    await click("#attach-go");
    await until("an error", () => visible("#attach-error"), 20);
  });

  if (!WINDOWS) {
    console.log("SKIP Browse takes a file from the system's dialog: not driven on macOS");
    await type("#attach-path", uproject);
  } else await step("Browse takes a file from the Windows dialog", async () => {
    await click("#attach-browse");
    const script = path.join(path.dirname(fileURLToPath(import.meta.url)), "pick_file.ps1");
    execFileSync("powershell", ["-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script, String(app.pid), uproject], { stdio: ["ignore", "ignore", "pipe"] });
    await until("the chosen path", async () => (await js("document.querySelector('#attach-path').value")) === uproject, 10);
  });

  await step("attach lists every check", async () => {
    await click("#attach-go");
    await until("the project name", async () => (await text("#project-name")) === projectName, 60);
    const checks = await js("[...document.querySelectorAll('#checks li')].map(li => [li.className, li.querySelector('b').textContent])");
    expect(checks.length === 6 && checks.every(([c]) => c === "ok"), JSON.stringify(checks));
    await shot("1-attach");
    await click("#attach-cancel");
    return checks.map(([, name]) => name).join(", ");
  });

  await step("settings store the key outside the app's files", async () => {
    await click("#open-settings");
    await until("the settings", () => visible("#settings-dialog"), 10);
    expect(!await visible("#delete-key"), "a key is stored already, so this test will not run");
    keyStored = true;
    await js("document.querySelector('#settings-dialog button[value=cancel]').click()");
    await configure({ base: `${base}/ok`, key: KEY, args: EDITOR_ARG });
    await shot("2-settings");
    await saveSettings();
    await click("#open-settings");
    await until("the stored key", () => visible("#delete-key"), 10);
    expect(await js("document.querySelector('#set-key').value") === "", "the window got the key back");
    expect(await js("document.querySelector('#set-args').value") === EDITOR_ARG, "the editor arguments are gone");
    await saveSettings();
  });

  await step("the Launch button starts the editor", async () => {
    await state("Down");
    await click("[data-editor=launch]");
    await state("Launching");
    expect(!await js("[...document.querySelectorAll('[data-editor]')].some(b => !b.disabled)"), "a button is enabled during the launch");
    await state("Ready");
  });

  await step("one run edits C++, gets a compile error, fixes it, restarts the editor and uses the new class", async () => {
    await send("Add an actor class with an Answer function that returns 42, and make a Blueprint from it.", [
      { say: "I'll add the class, then restart the editor so that Blueprints can use it.", tool: "write_file", input: { path: `${source}.h`, content: HEADER } },
      { tool: "write_file", input: { path: `${source}.cpp`, content: SOURCE }, expect: "created" },
      { tool: "restart_editor", expect: "created" },
      { tool: "edit_file", input: { path: `${source}.cpp`, old_text: "Undeclared42", new_text: "42" }, expect: UNDECLARED },
      { tool: "restart_editor", expect: "edited" },
      { tool: "create_asset", input: { asset_type: "Blueprint", name: "BP_Probe", path: "/Game/KismetWindowTest", parent_class: "KismetWindowProbe" }, expect: OK },
      { tool: "manage_asset", input: { action: "save", asset_path: "/Game/KismetWindowTest/BP_Probe" }, expect: OK },
      { text: "Done. The class compiles, the editor is back, and BP_Probe is a saved Blueprint of it.", expect: "Saved '" }]);
    await until("the diagnostic", () => visible(".diagnostics .error"), 300);
    const diagnostic = await text(".diagnostics .error");
    expect(diagnostic.includes(`${source}.cpp(5)`) && diagnostic.includes(UNDECLARED), diagnostic);
    await state("Building");
    await shot("3-run-building");
    await runEnds();
    const last = await js("document.querySelector('#transcript').lastElementChild.innerText");
    expect(last.startsWith("Done."), last);
    expect(await text("#editor-state") === "Editor: Ready", "the editor is not Ready");
    const rows = await js("[...document.querySelectorAll('.row.tool')].map(r => r.className.split(' ').at(-1))");
    expect(rows.join() === "done,done,failed,done,done,done,done", rows.join());
    await shot("4-run-done");
    return diagnostic;
  });

  await step("the Stop button ends a streaming answer within 2 seconds", async () => {
    await send("Tell me a long story.", [{ slow: 2000 }]);
    await until("streamed text", async () => (await js("document.querySelector('#transcript').lastElementChild.innerText")).includes("word5"), 30);
    const start = Date.now();
    await click("#stop");
    await runEnds(10);
    const took = (Date.now() - start) / 1000;
    expect(took < 2, `it took ${took} s`);
    expect((await text("#transcript")).trimEnd().endsWith("Stopped"), "not marked as stopped");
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
    await click("#sessions button");
    await until("the stored rows", () => js("document.querySelectorAll('.row.tool').length === 7"), 10);
    expect((await text(".diagnostics .error")).includes(UNDECLARED), "the stored diagnostic is gone");
    await send("Is the Blueprint still there?", [
      { tool: "search_assets", input: { query: "BP_Probe" } }, { text: "Yes, $1 is there.", expect: "(BP_Probe)" }]);
    await runEnds(60);
    expect((await text("#transcript")).trimEnd().endsWith("Yes, BP_Probe is there."), "no answer");
    expect(await js("document.querySelectorAll('#sessions li').length > 0 && document.querySelectorAll('#sessions .current').length === 1"), "the session is not marked");
    const squashed = await js(`[...document.querySelectorAll("#transcript > .row")]
      .filter(r => r.scrollHeight > r.clientHeight + 2 && r.clientHeight < 200).map(r => r.innerText.slice(0, 40))`);
    expect(!squashed.length, `rows are cut off: ${squashed.join(" | ")}`);
    await shot("6-resumed");
  });

  await step("the text of a dropped attempt is discarded", async () => {
    await configure({ base: `${base}/drop-once` });
    await saveSettings();
    await click("#new-session");
    await send("Say something.", [{ text: "This answer arrives whole on the second attempt." }]);
    // Every text that was ever on screen.
    // One expression: the macOS side takes nothing else.
    await js(`(() => { window.seen = new Set(); window.watch = setInterval(() =>
      document.querySelectorAll(".row.assistant").forEach(r => window.seen.add(r.innerText)), 5); return 0; })()`);
    await runEnds(60);
    const rows = await js("[...document.querySelectorAll('.row.assistant')].map(r => r.innerText)");
    expect(rows.length === 1 && rows[0] === "This answer arrives whole on the second attempt.", JSON.stringify(rows));
    return `${await js("clearInterval(window.watch), window.seen.size")} states of the text were on screen`;
  });

  await step("Quit asks about unsaved work, and Discard quits", async () => {
    await configure({ base: `${base}/ok` });
    await saveSettings();
    await send("Make another one.", [
      { tool: "create_asset", input: { asset_type: "Blueprint", name: "BP_Unsaved", path: "/Game/KismetWindowTest", parent_class: "Actor" } }, { text: "Made.", expect: OK }]);
    await runEnds(60);
    const end = (await text("#transcript")).trimEnd();
    expect(end.endsWith("Changed and not saved yet: /Game/KismetWindowTest/BP_Unsaved"), end.slice(-200));
    await click("[data-editor=quit]");
    await until("an answer to the quit", async () => await visible("#notice") || (await text("#editor-state")) === "Editor: Down", 200);
    expect(await visible("#notice"), "the editor quit without a question about the unsaved asset");
    const asked = await text("#notice span");
    expect(asked.startsWith("Unsaved changes") && await visible("#notice-save"), asked);
    expect(await text("#editor-state") === "Editor: Ready", "the editor quit without an answer");
    await shot("7-unsaved");
    await click("#notice-discard");
    await state("Down");
    return asked;
  });

  await step("a stored key can be deleted", async () => {
    await configure({});
    await click("#delete-key");
    await until("no stored key", async () => await visible("#settings-dialog") && !await visible("#delete-key"), 10);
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
