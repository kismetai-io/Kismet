// The page's building blocks: elements, icons, menus, windows and the toast.

export const $ = id => document.getElementById(id);

/** Attributes whose property wants something else than the text in the page. */
const AS_WRITTEN = new Set(["role", "list", "spellcheck", "autocorrect", "autocapitalize"]);
/** For fields that hold paths, keys and names. */
export const RAW = { autocomplete: "off", autocorrect: "off", autocapitalize: "off", spellcheck: "false" };

/**
 * An element. `props` are properties and attributes; `class` is the class list. Children are nodes or text.
 * Text is always set as text, never as HTML: much of it comes from a model.
 */
export function h(tag, props = {}, ...children) {
  const node = document.createElement(tag);
  for (const [name, value] of Object.entries(props)) {
    if (value === undefined || value === null || value === false) continue;
    if (name === "class") node.className = value;
    else if (name.startsWith("on") || name in node && !AS_WRITTEN.has(name)) node[name] = value;
    else node.setAttribute(name, value);
  }
  node.append(...children.flat().filter(c => c !== null && c !== undefined && c !== false && c !== ""));
  if (tag === "button" && !props.type) node.type = "button";
  return node;
}

function drawing(size, className, attributes, shapes, box = "0 0 24 24") {
  const make = (tag, all) => {
    const node = document.createElementNS("http://www.w3.org/2000/svg", tag);
    for (const [name, value] of Object.entries(all)) node.setAttribute(name, value);
    return node;
  };
  const svg = make("svg", { width: size, height: size, viewBox: box, fill: "none", "aria-hidden": "true", ...attributes });
  if (className) svg.setAttribute("class", className);
  svg.append(...shapes.map(([tag, all]) => make(tag, all)));
  return svg;
}

const line = (d, className, size = 14, width = 2.6) => drawing(size, className,
  { stroke: "currentColor", "stroke-width": width, "stroke-linecap": "round", "stroke-linejoin": "round" }, [["path", { d }]]);
const TICK = "M5 12l5 5 9-10", CROSS = "M6 6l12 12M18 6L6 18";
const SPARK = "M12 3v18M4.2 7.5l15.6 9M19.8 7.5l-15.6 9";
const filled = { fill: "currentColor" };

export const ICON = {
  ok: () => line(TICK, "i-ok"), resolved: () => line(TICK, "i-ok"),
  fail: () => line(CROSS, "i-fail"),
  stop: () => drawing(14, "i-stop", filled, [["rect", { x: 6, y: 6, width: 12, height: 12, rx: 2 }]]),
  run: () => drawing(14, "kspin", { stroke: "currentColor", "stroke-width": 3, "stroke-linecap": "round" }, [["path", { d: SPARK }]]),
  up: () => line("M12 19V5M6 11l6-6 6 6", "", 18, 2.4),
  square: () => drawing(14, "", filled, [["rect", { x: 5, y: 5, width: 14, height: 14, rx: 2 }]]),
  more: () => drawing(16, "", filled, [5, 12, 19].map(cx => ["circle", { cx, cy: 12, r: 2 }])),
  review: () => drawing(12, "i-lilac", { stroke: "currentColor", "stroke-width": 3 }, [["circle", { cx: 12, cy: 12, r: 8 }]]),
  warn: () => line("M12 6v8M12 18v.5", "i-bad", 14, 3),
  info: () => line("M12 11v6M12 7v.5", "i-lilac", 14, 3),
  done: () => line(TICK, "i-ok", 12, 3),
  chosen: () => line(TICK, "i-ok", 14, 3),
  cross: () => line(CROSS, "", 14, 2),
  diamond: className => drawing(12, className, { stroke: "currentColor", "stroke-width": 2.6, "stroke-linejoin": "round" }, [["path", { d: "M12 3l9 9-9 9-9-9z" }]]),
  pin: on => drawing(11, on ? "pin" : "pin off", {}, [["path", { d: "M1.5 1.5h4.5l4.5 4.5-4.5 4.5H1.5z", "stroke-width": 1.5, "stroke-linejoin": "round" }]], "0 0 12 12"),
  ring: (percent, className) => {
    const circle = { cx: 9, cy: 9, r: 7, "stroke-width": 3 }, round = 2 * Math.PI * 7;
    return drawing(18, `ring ${className}`, { stroke: "currentColor" }, [["circle", circle], ["circle", { ...circle, "stroke-dasharray": `${round * percent / 100} ${round}` }]], "0 0 18 18");
  },
};
export const chevron = () => h("span", { class: "chev" }, line("M9 6l6 6-6 6", "", 12));

/** The mark of a C++ file or a Blueprint. */
export const badge = kind => kind ? h("span", { class: `fi ${kind === "BP" ? "bp" : "cpp"}` }, kind) : null;

export const LATER = "Not available yet";
/** A control of the design that nothing stands behind yet. */
export const later = (className, ...children) => h("button", { class: className, disabled: true, title: LATER }, ...children);
export const soon = () => h("span", { class: "soon" }, LATER);

// ── menus and windows ────────────────────────────────────────────────────────

export function closeMenus() {
  for (const menu of document.querySelectorAll(".menu")) menu.hidden = true;
  $("editor-chip").setAttribute("aria-expanded", "false");
}

/** Opens a menu, or closes it when it is open. `beside` places it next to a button: "below" or "above". */
export function toggleMenu(menu, button, beside) {
  const open = menu.hidden;
  closeMenus();
  if (!open) return;
  menu.hidden = false;
  if (!beside) return;
  const at = button.getBoundingClientRect();
  menu.style.left = `${Math.max(8, Math.min(at.left, innerWidth - menu.offsetWidth - 10))}px`;
  if (beside === "below") menu.style.top = `${Math.min(at.bottom + 4, innerHeight - menu.offsetHeight - 8)}px`;
  else menu.style.bottom = `${innerHeight - at.top + 4}px`;
}

let opener = null;
export const isOpen = id => !$(id).hidden;
export const anyOpen = () => Boolean(document.querySelector(".scrim:not([hidden])"));

export function openDialog(id) {
  if (!anyOpen()) opener = document.activeElement;
  $(id).hidden = false;
  $("app").inert = true;
  $(id).querySelector(".go:not(:disabled), input:not(:disabled), select, button:not(:disabled)")?.focus();
}

/** Closes every window, or one. The first screen of a new install stays until there is a project. */
export function closeDialogs(only) {
  for (const scrim of document.querySelectorAll(".scrim")) {
    if (only && scrim.id !== only || scrim.id === "project" && document.body.classList.contains("first")) continue;
    scrim.hidden = true;
  }
  if (anyOpen()) return;
  $("app").inert = false;
  if (opener?.isConnected) opener.focus();
  opener = null;
}

/** `buttons`: [label, what it does, whether it is the main one]. */
export function confirmBox(title, body, buttons) {
  $("confirm-h").textContent = title;
  $("confirm-p").textContent = body;
  $("confirm-b").replaceChildren(...buttons.map(([label, work, main]) => h("button", { class: main ? "btn go" : "btn", onclick: () => { closeDialogs("confirm"); work?.(); } }, label)));
  openDialog("confirm");
}

let toastTimer = 0;
export function toast(text, kind = "ok") {
  document.querySelector(".toast")?.remove();
  clearTimeout(toastTimer);
  const node = h("div", { class: "toast", role: "status" }, ICON[kind](), h("span", {}, text));
  const box = $("composer").getBoundingClientRect();
  const top = [$("runbar"), $("over"), $("composer")].find(x => !x.hidden).getBoundingClientRect().top;
  node.style.bottom = `${innerHeight - top + 10}px`;
  node.style.left = `${box.left + box.width / 2}px`;
  document.body.append(node);
  toastTimer = setTimeout(() => node.remove(), 2600);
}
