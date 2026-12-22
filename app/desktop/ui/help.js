// Help and feedback: its menu, the bug report and the small actions.

import { editorName } from "./model.js";
import { $, closeDialogs, closeMenus, confirmBox, h, LATER, later, openDialog, toast, toggleMenu } from "./dom.js";
import { curModel, effortOf, invoke, levelName, MOD, S } from "./state.js";
import { openSettings } from "./settings.js";

const SYSTEMS = { macos: "macOS", windows: "Windows", linux: "Linux" };

/** What a bug report starts with. No paths: a path names its user. */
export function appStatus() {
  const { app, project, editor } = S, model = curModel(), effort = effortOf(model);
  return [["Kismet", `Desktop ${app.version}`], app.plugin && ["Plugin", `KismetAI ${app.plugin}`],
    ["Project", project ? `${project.name}${project.engine ? ` · Unreal Engine ${project.engine}` : ""}` : "none"],
    ["Unreal", `Editor ${editorName(editor.state)}${editor.port ? ` · port ${editor.port}` : ""}`],
    ["Model", model ? `${model.name}${effort ? ` · ${levelName(effort)}` : ""}` : "none connected"],
    [SYSTEMS[app.os] ?? app.os, `${app.os_version ? `${app.os_version} · ` : ""}${app.os === "macos" && app.arch === "aarch64" ? "Apple silicon" : app.arch}`]].filter(Boolean);
}
const statusText = () => appStatus().map(line => line.join(" ")).join("\n");

async function copy(text) {
  try {
    await navigator.clipboard.writeText(text);
  } catch {
    const box = h("textarea", { class: "sr", value: text });
    (document.querySelector(".scrim:not([hidden]) .dialog") ?? document.body).append(box);
    box.select();
    document.execCommand("copy");
    box.remove();
  }
}

/** The report cannot be sent yet. GitHub is the way that works, and the text goes there by the clipboard. */
function drawBug() {
  const text = h("textarea", { id: "bug-text", maxLength: 4000, placeholder: "What went wrong? Steps to reproduce, what you expected, what happened." });
  const later1 = (id, title, small) => h("label", { class: "check" }, h("input", { type: "checkbox", id, disabled: true, title: LATER }), h("span", {}, title, h("small", {}, small)));
  const has = S.chat.rows.some(row => row.kind === "user");
  $("bug-form").replaceChildren(h("h2", { id: "bug-h" }, "Report a bug"),
    h("div", { class: "banner info" }, h("span", {}, "You must be signed in to submit a bug report. Sending from here is not available yet."), later("btn sm", "Sign in")),
    h("div", { class: "field" }, h("label", { for: "bug-text" }, "Description"), text),
    later1("bug-tele", "Include current session telemetry", has ? `Would attach prompts, tool calls, and responses of “${$("title").textContent}”. ${LATER}.` : "No active session."),
    later1("bug-logs", "Include the app and editor logs", `host.log and the last editor log. Keys are never in them. ${LATER}.`),
    h("details", {}, h("summary", {}, "What is always sent"), h("dl", { class: "att" }, appStatus().flatMap(([name, value]) => [h("dt", {}, name), h("dd", {}, value)]))),
    h("p", { id: "bug-msg", role: "status" }),
    h("div", { class: "btns" }, h("button", { class: "btn", onclick: () => closeDialogs("bug") }, "Cancel"),
      h("button", { class: "btn", onclick: async () => {
        await copy(`${text.value.trim()}\n\n${statusText()}`.trim());
        $("bug-msg").textContent = "The description and the versions are copied. Paste them into the page that opens.";
        invoke("open_place", { place: "issue" }).catch(error => { $("bug-msg").textContent = `${error}`; });
      } }, "Copy and open GitHub"),
      later("btn go", "Submit")));
}

export async function help(action) {
  closeMenus();
  switch (action) {
    case "bug":
      drawBug();
      closeDialogs();
      openDialog("bug");
      return $("bug-text").focus();
    case "telemetry": return openSettings("privacy");
    case "shortcuts":
      return confirmBox("Keyboard shortcuts", `Enter sends, or queues while a run is going. Shift+Enter adds a line. / opens the commands. Esc closes a menu or a window. ↑ ↓ move through the files in Review changes. ${MOD}N starts a new session, ${MOD}K searches the sessions, ${MOD}B hides the list, ${MOD}, opens Settings.`, [["Close", null, true]]);
    case "status":
      await copy(statusText());
      return toast("Status copied");
  }
  invoke("open_place", { place: action }).catch(error => toast(`${error}`, "warn"));
}

export function wireHelp() {
  const row = (action, text) => h("button", { class: "row", "data-help": action, onclick: () => help(action) }, text);
  $("open-help").onclick = event => {
    event.stopPropagation();
    $("help-menu").replaceChildren(row("bug", "Report a bug"), row("docs", "Documentation"), row("shortcuts", "Keyboard shortcuts"),
      h("div", { class: "foot" }, later("row", "Check for updates", h("small", {}, S.app.version)), row("news", "What's new")),
      h("div", { class: "foot" }, row("logs", "Open the logs folder"), row("status", "Copy status"), row("telemetry", "Manage telemetry settings")));
    toggleMenu($("help-menu"), $("open-help"), "above");
  };
}
