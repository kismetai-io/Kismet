// What the window knows, shared by its parts. The page's modules read and write `S`.

import { conversation } from "./model.js";

export const { invoke } = window.__TAURI__.core;
export const MAC = navigator.userAgent.includes("Mac");
export const MOD = MAC ? "⌘" : "Ctrl+";

export const S = {
  chat: conversation(),
  sessions: [],
  project: null, // {path, name, engine}
  editor: { state: null },
  closing: false, // This window asked the editor to quit, and it has not gone yet.
  editorBusy: false,
  dirty: [], // What the editor holds unsaved. Kept after a crash: it is what may be lost.
  discarded: [],
  undo: [], // The recorded changes of the open session.
  choices: { settings: {}, providers: [], models: [], key_store: "" },
  local: {}, // Model ids of the servers on this computer, or null for one that does not run.
  attach: [],
  app: { version: "", os: "", arch: "", key_store: "" },
};

/** "/Game/Doors/BP_Door" as "BP_Door". */
export const short = path => String(path).split(/[\\/]/).at(-1);

// ── models and providers ─────────────────────────────────────────────────────

export const providerOf = id => S.choices.providers.find(p => p.id === id);
/** What to call it: the plan's own name, or the vendor's. */
export const providerName = p => p.plan ? p.name : p.vendor;
export const connected = p => p.has_key || p.from_env;
export const usable = p => Boolean(p) && (connected(p) || p.local && Boolean(S.local[p.id]) || p.custom && p.id === S.choices.settings.provider && Boolean(S.choices.settings.base_url));

/** The models that can be picked now, by provider. A model id typed by hand belongs to the provider in use. */
export function modelsOf(provider) {
  const { settings, models } = S.choices;
  const known = provider.local
    ? (S.local[provider.id] ?? []).map(id => ({ id, name: id, provider: provider.id, context: 0, efforts: [], effort: "", fast: false }))
    : models.filter(m => m.provider === provider.id);
  if (provider.id !== settings.provider || !settings.model || known.some(m => m.id === settings.model)) return known;
  return [{ id: settings.model, name: settings.model, provider: provider.id, context: 0, efforts: [], effort: "", fast: false }, ...known];
}
export const providersNow = () => S.choices.providers.filter(usable);

/** The model in use, or null when its provider is not connected. */
export function curModel() {
  const { provider, model } = S.choices.settings;
  const from = providerOf(provider);
  return usable(from) ? modelsOf(from).find(m => m.id === model) ?? null : null;
}

const LEVELS = { low: "Low", medium: "Medium", high: "High", xhigh: "XHigh", max: "Max" };
export const levelName = level => LEVELS[level] ?? level;
/** The effort in use: the chosen one where the model has it, or the model's own. */
export function effortOf(model) {
  const { effort } = S.choices.settings;
  return model?.efforts?.includes(effort) ? effort : model?.effort && model.efforts?.includes(model.effort) ? model.effort : "";
}
