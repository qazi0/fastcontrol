const { test } = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const root = path.join(__dirname, "..");
const read = (file) => fs.readFileSync(path.join(root, file), "utf8");
const appSource = read("web/app.js"), panelSource = read("web/panel.js"), htmlSource = read("web/index.html"), cssSource = read("web/style.css"), swSource = read("web/sw.js");

function element(id = "") {
  const classes = new Set(), listeners = {};
  return {
    id, innerHTML: "", scrollTop: 0, scrollHeight: 0, dataset: {}, listeners, parts: {},
    classList: { toggle(name, on) { if (on) classes.add(name); else classes.delete(name); return on; }, contains: (name) => classes.has(name) },
    addEventListener(type, fn) { listeners[type] = fn; },
    querySelector(selector) { const name = /data-part="(\w+)"/.exec(selector)?.[1]; return name ? (this.parts[name] ||= element(name)) : null; },
    contains: () => false,
  };
}
const CAPS = { agents: true, screen: true, voice: true, clipboard: true, freefall: true, speech: ["parakeet", "whisper"] };
const REPORT = {
  rev: 3,
  screen: { available: true, streaming: false, permissions: { screenRecording: true, accessibility: true }, metrics: null },
  settings: { autoSyncClipboard: true, cursorHighlightGlow: true, mouseMode: "trackpad", sttProvider: "parakeet", freefallProvider: "chatgpt:" },
  speech: { available: true, engines: [{ id: "parakeet", label: "Parakeet ANE", ready: true }, { id: "whisper", label: "Whisper", ready: false }] },
  freefall: { available: true, provider: "chatgpt:", providers: [{ id: "chatgpt:", label: "Codex" }, { id: "agy:x", label: "Antigravity" }] },
};
function harness({ native = true, caps = CAPS, ok = true, threads = [], report = REPORT, reply = { ok: true } } = {}) {
  const elements = {}, calls = [], opened = [], toasts = [], bridge = [];
  const get = (id) => (elements[id] ||= element(id));
  const server = { id: "m1", name: "Work Mac", url: "http://192.168.1.101:8787", token: "tok", platform: "darwin" };
  const conn = { s: server, ok, state: ok ? "on" : "off", base: server.url, hostCaps: caps, capabilities: { codex: true, antigravity: true }, byProvider: { antigravity: { threads } }, threads: [], send() {}, connect: (arg) => calls.push(["connect", arg]), call: async (message) => { calls.push(message); return reply; } };
  const Native = native ? {
    screenVersion: () => 1, openScreen: (json) => bridge.push(["openScreen", JSON.parse(json)]), startVoiceCall: (id) => bridge.push(["startVoiceCall", id]), endVoiceCall: () => bridge.push(["endVoiceCall"]),
    startMacDictation: (id) => bridge.push(["startMacDictation", id]), finishMacDictation: () => bridge.push(["finishMacDictation"]),
    getScreenPrefs: () => '{"mouseMode":"direct","cursorHighlight":false,"dictationEngine":"parakeet"}', setScreenPrefs: (json) => bridge.push(["setScreenPrefs", JSON.parse(json)]), getScreenState: () => "",
  } : null;
  const S = { view: "home", servers: [server], machine: "m1", provider: "codex", sid: "", id: "", stick: true };
  const c = vm.createContext({
    Map, Set, Date, Math, JSON, Number, String, Object, Promise, RegExp, Error, URL, AbortSignal, encodeURIComponent, decodeURIComponent,
    Native, S, conns: new Map([["m1", conn]]), PROVIDERS: ["codex", "claude", "antigravity", "grok"], recoveryJobs: new Map(), navStack: [], voiceState: { phase: "idle" }, feed: element("feed"),
    $: get, svg: (d) => `<svg>${d}</svg>`, I: { mac: "MAC", chev: ">", down: "v", copy: "CP", share: "SH", trash: "TR", plus: "+" },
    esc: (s) => String(s ?? "").replace(/</g, "&lt;"), base: (p) => p.split("/").pop(), hostOf: (u) => u, cleanThreadText: (s) => String(s || ""), loadingHTML: (s) => s, nice: (s) => s,
    providerName: (p) => p, providerLogoSVG: (p) => `[${p}]`, serverName: () => "Work Mac", computerDotClass: (x) => (x?.ok ? "on" : "off"), recoveryChoices: () => [{ helper: { s: { id: "m2" } }, peer: { id: "peer-1" } }],
    recoverComputer: (...args) => calls.push(["recover", ...args]), contextUsage: () => null, weeklyQuota: () => ({}), readUsage: async () => null, openUsage: (id) => calls.push(["usage", id]),
    openSheet: (name, opts) => opened.push([name, opts]), closeSheet() {}, copyText() {}, toast: (m) => toasts.push(m), buzz() {}, store: { set() {} }, saveServers() {}, syncConns() {}, syncActiveConns() {}, renderHome() {}, leaveThread() {}, pushNavSnapshot() {},
    currentViewEntry: () => ({ view: S.view }), viewURL: (hash = "") => "/" + hash, show: (view) => { S.view = view; }, scheduleRender() { if (S.view === "panel") c.renderPanel?.(); },
    openThread: (...args) => opened.push(["thread", ...args]), captureReadingPlace: () => ({ top: 40 }), restoreReadingPlace: (_, place) => calls.push(["restore", place]), pauseChatAudio() {},
    history: { pushState: (state, _, url) => calls.push(["push", state, url]), replaceState() {} }, location: { hash: "" }, navigator: { userAgent: "Mac" }, CSS: { escape: (s) => s }, setTimeout: () => 1, clearTimeout() {},
    document: { hidden: false, activeElement: null, documentElement: element("html") }, fetch: async () => ({ ok: true, json: async () => report }),
  });
  c.window = c;
  vm.runInContext(panelSource, c);
  const part = (name) => get("panel-body").parts[name]?.innerHTML || "";
  const click = (selector, dataset, attrs = {}) => get("panel-body").listeners.click({ target: { closest: (s) => (s === selector ? { dataset, getAttribute: (k) => attrs[k] ?? null } : null) } });
  return { c, S, conn, calls, opened, toasts, bridge, get, part, click, settle: () => new Promise(setImmediate) };
}

test("Control Panel renders every phone control with one primary button and Title Case labels", async () => {
  const h = harness();
  h.c.openPanel("m1", true);
  await h.settle();
  assert.deepEqual(h.calls.find((x) => x[0] === "push").slice(1).map((x) => x.view || x), ["panel", "/#panel=m1"]);
  assert.match(h.part("act"), /Open Live Screen/);
  assert.equal(h.part("act").match(/btn primary/g).length, 1);
  assert.match(h.part("act"), /Start Voice Call[\s\S]*Dictate To Mac/);
  for (const label of ["Dictation Engine", "Mouse Mode", "Sync Clipboard", "Cursor Highlight", "Freefall Provider"]) assert.ok(h.part("ctl").includes(label), label);
  // Phone preferences win over the computer's copy.
  assert.match(h.part("ctl"), /aria-checked="true" data-seg="mouseMode" data-value="direct"/);
  assert.match(h.part("ctl"), /aria-checked="false" class="switch-row" data-switch="cursorHighlightGlow"/);
  assert.match(h.part("ctl"), /data-value="whisper" disabled/);
  assert.equal(h.part("run"), "", "no Running section when nothing runs");
});

test("older relays and desktop browsers hide screen, voice and phone-only controls", async () => {
  const old = harness({ caps: null });
  old.c.openPanel("m1", true);
  await old.settle();
  assert.equal(old.part("act"), "");
  assert.equal(old.part("ctl"), "");
  assert.match(old.part("con"), /Reconnect/);
  const desktop = harness({ native: false });
  desktop.c.openPanel("m1", true);
  await desktop.settle();
  assert.doesNotMatch(desktop.part("act") + desktop.part("ctl"), /Live Screen|Voice Call|Dictate|Mouse Mode|Cursor Highlight|Dictation Engine/);
  assert.match(desktop.part("ctl"), /Sync Clipboard[\s\S]*Freefall Provider/);
});

test("offline computers lead with Reconnect and SSH recovery", () => {
  const h = harness({ ok: false });
  h.c.openPanel("m1", true);
  assert.match(h.part("act"), /btn primary" data-do="reconnect"/);
  assert.match(h.part("act"), /Restart Via Work Mac/);
  assert.equal(h.part("ctl") + h.part("run"), "");
  h.click("[data-do]", { do: "reconnect" });
  assert.deepEqual(h.calls.at(-1), ["connect", true]);
  h.click("[data-do]", { do: "recover", helper: "m2", peer: "peer-1" });
  assert.deepEqual(h.calls.at(-1), ["recover", "m1", "m2", "peer-1"]);
});

test("Running lists Needs You first and opens a swarm on its Graph tab", async () => {
  const h = harness({ threads: [{ id: "a", title: "Swarm Work", running: true, hasSwarm: true, swarmWorking: 4, turnAt: 9 }, { id: "b", title: "Approve Me", attention: true, turnAt: 1 }, { id: "c", title: "Idle" }] });
  const swarms = [];
  h.c.openSwarm = (...args) => swarms.push(args);
  h.c.openPanel("m1", true);
  await h.settle();
  const html = h.part("run");
  assert.ok(html.indexOf("Approve Me") < html.indexOf("Swarm Work"));
  assert.match(html, /Swarm, 4 Working/);
  assert.doesNotMatch(html, /Idle/);
  h.click("[data-run]", { run: "a", provider: "antigravity", swarm: "1" });
  assert.deepEqual(h.opened.at(-1), ["thread", "m1", "a", true, "antigravity"]);
  assert.deepEqual(swarms[0], ["m1", "a", true, "antigravity", "graph"]);
});

test("a refused setting returns to its old value, and older revisions never win", async () => {
  const h = harness({ reply: { ok: false, msg: "Read Only" } });
  h.c.openPanel("m1", true);
  await h.settle();
  h.click("[data-switch]", { switch: "autoSyncClipboard" }, { "aria-checked": "true" });
  assert.match(h.part("ctl"), /aria-checked="false" class="switch-row" data-switch="autoSyncClipboard"/, "moves at once");
  await h.settle();
  assert.deepEqual(JSON.parse(JSON.stringify(h.calls.find((x) => x.op === "controlPanelSet"))), { op: "controlPanelSet", autoSyncClipboard: false });
  assert.match(h.part("ctl"), /aria-checked="true" class="switch-row" data-switch="autoSyncClipboard"/);
  assert.equal(h.toasts.at(-1), "Read Only");
  h.c.onControlPanel(h.conn, { ...REPORT, t: "controlPanel", rev: 2, settings: { ...REPORT.settings, autoSyncClipboard: false } });
  assert.match(h.part("ctl"), /aria-checked="true" class="switch-row" data-switch="autoSyncClipboard"/);
  // A restarted relay counts from 1 again, so a new hello clears the old revision.
  h.c.onHostHello(h.conn);
  h.c.onControlPanel(h.conn, { ...REPORT, t: "controlPanel", rev: 1, settings: { ...REPORT.settings, autoSyncClipboard: false } });
  assert.match(h.part("ctl"), /aria-checked="false" class="switch-row" data-switch="autoSyncClipboard"/);
});

test("a stream on another device shows whole numbers", async () => {
  const h = harness({ report: { ...REPORT, screen: { ...REPORT.screen, streaming: true, metrics: { fps: 59.8, rttMs: 3.42 } } } });
  h.c.openPanel("m1", true);
  await h.settle();
  assert.match(h.part("act"), /60 FPS 3 ms/);
});

test("Live Screen opens with its origin, and covering the page keeps the reading place", async () => {
  const h = harness();
  h.S.view = "thread"; h.S.sid = "m1"; h.S.id = "t1"; h.S.stick = false;
  h.c.openLiveScreen("m1");
  assert.deepEqual(h.bridge.at(-1), ["openScreen", { server: "m1", base: "http://192.168.1.101:8787", origin: { view: "thread", label: "Back To Chat" } }]);
  h.c.onScreenState({ v: 1, covered: true, phase: "opening" });
  assert.equal(h.S.covered, true);
  assert.equal(h.c.document.documentElement.classList.contains("page-hidden"), true);
  h.c.onScreenState({ v: 1, covered: false, phase: "idle" });
  assert.equal(h.S.covered, false);
  assert.deepEqual(h.calls.at(-1), ["restore", { top: 40 }]);
  h.c.onVoiceCallState({ v: 1, server: "m1", active: true, listening: true });
  assert.match(h.get("callbar").innerHTML, /Listening[\s\S]*End Voice Call/);
  h.c.onVoiceCallState({ v: 1, active: false });
  assert.equal(h.get("callbar").classList.contains("hidden"), true);
});

test("shell wiring, service worker and design tokens follow DESIGN.md", () => {
  for (const id of ["panel", "panel-head", "panel-body", "hostbar", "callbar", "screen-btn", "swarm-screen"]) assert.ok(htmlSource.includes(`id="${id}"`), id);
  assert.ok(htmlSource.indexOf('id="t-ring"') > htmlSource.indexOf('id="composer-bar"'), "context ring sits beside the composer");
  assert.ok(htmlSource.indexOf('src="usage.js"') < htmlSource.indexOf('src="panel.js"'));
  assert.doesNotMatch(appSource, /connection\(sh,|data-connection|confirm\(/);
  assert.match(swSource, /"panel\.js"/);
  assert.match(swSource, /caches\.delete\(key\)/);
  assert.match(swSource, /!SHELL_URLS\.has\(/);
  for (const [, value] of cssSource.matchAll(/font-size:\s*([^;}]+)/g)) assert.match(value, /^(var\(--t-(title|read|body|meta)\)|0|inherit !important|0\.875em|14px|clamp\(20px, 6vw, 26px\))$/, `font-size ${value}`);
  for (const [, value] of cssSource.matchAll(/border-radius:\s*([^;}]+)/g)) assert.match(value, /^((var\(--r-(sm|md|lg|full)\)|0)( (var\(--r-(sm|md|lg|full)\)|0)){0,3}|50%|inherit|2px|4px)$/, `border-radius ${value}`);
  for (const [, prop, value] of cssSource.matchAll(/[;{\s](gap|padding|margin|row-gap|column-gap)(?:-\w+)*:\s*([^;}]+)/g)) {
    for (const [, px] of value.matchAll(/(?<![\w.])-?(\d+)px/g)) assert.ok([0, 2, 4, 8, 10, 12, 16, 24, 32, 48, 56, 104].includes(Number(px)), `${prop}: ${value}`);
  }
  assert.doesNotMatch(cssSource, /gradient\(|text-transform:\s*uppercase|letter-spacing/);
  for (const [name, text] of [["panel.js", panelSource], ["DESIGN.md", read("DESIGN.md")], ["panel.test.cjs", read("tests/panel.test.cjs")]]) assert.ok(!/[\u2013\u2014]/.test(text), `${name} must not contain em or en dashes`);
});
