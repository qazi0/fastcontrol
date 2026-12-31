const { test } = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const root = path.join(__dirname, "..");
const read = (file) => fs.readFileSync(path.join(root, file), "utf8");
const appSource = read("web/app.js"), panelSource = read("web/panel.js"), htmlSource = read("web/index.html"), cssSource = read("web/style.css"), swSource = read("web/sw.js");

function element(id = "") {
  const classes = new Set(), listeners = {}, attrs = {};
  return {
    id, innerHTML: "", scrollTop: 0, scrollHeight: 0, dataset: {}, listeners, attrs, parts: {}, disabled: false,
    setAttribute(k, v) { attrs[k] = String(v); },
    getAttribute(k) { return attrs[k] ?? null; },
    classList: {
      add(name) { classes.add(name); },
      remove(name) { classes.delete(name); },
      toggle(name, on) { if (on === undefined) { if (classes.has(name)) { classes.delete(name); return false; } classes.add(name); return true; } if (on) classes.add(name); else classes.delete(name); return on; },
      contains: (name) => classes.has(name),
    },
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
function harness({ native = true, caps = CAPS, ok = true, threads = [], report = REPORT, reply = { ok: true }, platform = "darwin", name = "Work Mac" } = {}) {
  const elements = {}, calls = [], opened = [], toasts = [], bridge = [];
  const get = (id) => (elements[id] ||= element(id));
  const server = { id: "m1", name, url: "http://192.168.1.101:8787", token: "tok", platform };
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
    currentViewEntry: () => ({ view: S.view }), viewURL: (hash = "") => "/" + hash, show: (view) => { S.view = view; }, scheduleRender() { if (S.view === "panel") c.renderPanel?.(); else if (S.view === "home") c.renderHomeChrome?.(); },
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
  for (const id of ["panel", "panel-head", "panel-body", "computer-switch", "home-screen-btn", "home-shell", "home-nav", "home-side", "home-dock", "dock-call", "dock-dictate", "dock-controls", "callbar", "screen-btn", "swarm-screen"]) assert.ok(htmlSource.includes(`id="${id}"`), id);
  assert.ok(!htmlSource.includes('id="hostbar"'), "legacy hostbar replaced by Option A top Screen button");
  assert.ok(!htmlSource.includes('id="provider-switch"'), "top bar agent picker removed from Home");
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

test("Refined Option A Home Screen icon button states, All Computers fallback, and dock layout", async () => {
  // 1. Android ready: top Screen icon button is ready (inline with Search/Settings); all 4 dock keys are balanced neutral.
  const h = harness();
  h.c.renderHomeChrome();
  await h.settle();
  const screenBtn = h.get("home-screen-btn");
  const askBtn = h.get("ask");
  assert.equal(screenBtn.classList.contains("hidden"), false);
  assert.equal(screenBtn.classList.contains("ready"), true);
  assert.equal(screenBtn.dataset.homeScreenAct, "screen");
  assert.doesNotMatch(screenBtn.innerHTML, />Screen</, "icon-only inline with Search and Settings");
  assert.equal(askBtn.classList.contains("primary"), false);
  assert.equal(h.get("dock-call").classList.contains("hidden"), false);
  assert.equal(h.get("dock-dictate").classList.contains("hidden"), false);
  assert.equal(h.get("dock-controls").classList.contains("hidden"), false);
  assert.equal(h.get("home-dock").classList.contains("compact-pair"), false);

  // Clicking top Screen icon opens Live Screen directly.
  screenBtn.listeners.click();
  assert.deepEqual(h.bridge.at(-1), ["openScreen", { server: "m1", base: "http://192.168.1.101:8787", origin: { view: "home", label: "Back To Home" } }]);

  // 2. All Computers mode (with 2+ computers) targets last-selected Mac in one tap.
  h.S.servers.push({ id: "m2", name: "Dev Mac", url: "http://192.168.1.110:8787", token: "tok2", platform: "darwin" });
  h.S.machine = "all";
  h.S.lastMac = "m1";
  h.c.renderHomeChrome();
  assert.equal(screenBtn.dataset.homeScreenTarget, "m1");
  assert.match(screenBtn.attrs["aria-label"], /Work Mac/);
  assert.match(h.get("computer-switch").innerHTML, /All Computers/);

  // 3. Permission missing shifts Screen icon to amber dot, opens Control Panel, and offers Restart FastControl.
  const permFetches = [];
  const perm = harness({ report: { ...REPORT, screen: { ...REPORT.screen, permissions: { screenRecording: false, accessibility: true } } } });
  perm.c.fetch = async (url, init) => { permFetches.push([url, init?.method || "GET"]); return { ok: true, json: async () => ({ ...REPORT, screen: { ...REPORT.screen, permissions: { screenRecording: false, accessibility: true } } }) }; };
  perm.c.renderHomeChrome();
  await perm.settle();
  assert.equal(perm.get("home-screen-btn").classList.contains("ready"), false);
  assert.equal(perm.get("home-screen-btn").dataset.homeScreenAct, "panel");
  assert.match(perm.get("home-screen-btn").innerHTML, /dot wait/);
  assert.match(perm.get("home-side").innerHTML, /then restart FastControl so macOS applies it/);
  assert.match(perm.get("home-side").innerHTML, /data-do="restart-relay"[^>]*>.*Restart FastControl/);
  assert.equal((perm.get("home-side").innerHTML.match(/class="btn primary"/g) || []).length, 1);
  perm.c.openPanel("m1", true);
  await perm.settle();
  assert.match(perm.part("act"), /then restart FastControl so macOS applies it/);
  assert.match(perm.part("act"), /data-do="restart-relay"[^>]*>.*Restart FastControl/);
  perm.click("[data-do]", { do: "restart-relay" });
  await perm.settle();
  assert.ok(permFetches.some(([u, m]) => u.endsWith("/api/relay/restart") && m === "POST"));

  // 4. Offline shows red dot and triggers reconnect on click.
  const off = harness({ ok: false });
  off.c.renderHomeChrome();
  assert.equal(off.get("home-screen-btn").classList.contains("hidden"), false);
  assert.equal(off.get("home-screen-btn").classList.contains("ready"), false);
  assert.equal(off.get("home-screen-btn").dataset.homeScreenAct, "reconnect");
  assert.match(off.get("home-screen-btn").innerHTML, /dot off/);
  assert.match(off.get("home-screen-btn").attrs["aria-label"], /Reconnect/);
  off.get("home-screen-btn").listeners.click();
  assert.deepEqual(off.calls.at(-1), ["connect", true]);

  // 5. Desktop browser hides Screen, Voice Call, and Dictate, and makes New Chat primary.
  const desktop = harness({ native: false });
  desktop.c.renderHomeChrome();
  await desktop.settle();
  assert.equal(desktop.get("home-screen-btn").classList.contains("hidden"), true);
  assert.equal(desktop.get("dock-call").classList.contains("hidden"), true);
  assert.equal(desktop.get("dock-dictate").classList.contains("hidden"), true);
  assert.equal(desktop.get("dock-controls").classList.contains("hidden"), false);
  assert.equal(desktop.get("ask").classList.contains("primary"), true);
  assert.equal(desktop.get("home-dock").classList.contains("compact-pair"), true);

  // 6. Legacy host without capabilities hides Screen, Voice Call, and Dictate, and makes New Chat primary.
  const legacy = harness({ caps: null });
  legacy.c.renderHomeChrome();
  assert.equal(legacy.get("home-screen-btn").classList.contains("hidden"), true);
  assert.equal(legacy.get("dock-call").classList.contains("hidden"), true);
  assert.equal(legacy.get("dock-dictate").classList.contains("hidden"), true);
  assert.equal(legacy.get("ask").classList.contains("primary"), true);
});

test("Home Running ignores agent filter while Recent honors S.agentFilter", () => {
  const agThreads = [
    { id: "sw1", title: "Active Swarm", running: true, hasSwarm: true, swarmWorking: 3, turnAt: 50, recency: 50, cwd: "/p/proj" },
    { id: "ag2", title: "Old Antigravity", running: false, recency: 30, cwd: "/p/proj" },
  ];
  const codexThreads = [
    { id: "cx1", title: "Running Codex", running: true, turnAt: 40, recency: 40, cwd: "/p/app" },
    { id: "cx2", title: "Recent Codex", running: false, recency: 35, cwd: "/p/app" },
  ];
  const elements = {};
  const get = (id) => (elements[id] ||= element(id));
  const server = { id: "m1", name: "m5p", url: "http://192.168.1.101:8787", token: "tok" };
  const conn = {
    s: server, ok: true, state: "on", helloReceived: true,
    capabilities: { codex: true, claude: true, antigravity: true, grok: false },
    byProvider: { antigravity: { threads: agThreads, projects: [] }, codex: { threads: codexThreads, projects: [] }, claude: { threads: [], projects: [] }, grok: { threads: [], projects: [] } },
    threads: codexThreads, projects: [],
  };
  const S = {
    view: "home", servers: [server], machine: "m1", lastMac: "m1", provider: "codex", agentFilter: "codex",
    query: "", searchRemote: [], searchPending: false, showAllProjects: false, showAllCliProjects: false,
    cliOpen: false, cliRecentLimit: 20, pinnedClosed: false, recentLimit: 40,
  };
  const ctx = vm.createContext({
    Map, Set, Array, Date, Math, JSON, Number, String, Object, URL, URLSearchParams,
    Native: null, S, conns: new Map([["m1", conn]]), PROVIDERS: ["codex", "claude", "antigravity", "grok"],
    $: get, I: { mac: "M", chev: ">", down: "v", folder: "F", qr: "Q" },
    esc: (s) => String(s ?? "").replace(/</g, "&lt;"), base: (p) => String(p || "").split("/").pop(),
    ago: () => "1m", dur: () => "5s", serverName: () => "m5p", hostOf: (u) => u,
    providerName: (p) => ({ codex: "Codex", claude: "Claude Code", antigravity: "Antigravity", grok: "Grok" }[p] || p),
    providerShortName: (p) => p, providerLogoSVG: (p) => `[${p}]`, providerSupported: (p) => p !== "grok",
    computerDotClass: () => "on", store: { get: (_, d) => d, set() {} },
    syncActiveConns() {}, triggerSearch() {}, openSheet() {}, openThread() {}, openProject() {}, openNativeGroup() {},
    activateConcreteProvider() {}, loadingHTML: (s) => s, shortModel: (m) => m,
    history: { replaceState() {} }, location: { href: "http://127.0.0.1:8787/", search: "" },
    setInterval() { return 1; }, clearTimeout() {}, setTimeout() { return 1; },
    document: { visibilityState: "visible" },
  });
  ctx.window = ctx;
  const start = appSource.indexOf("// All threads visible under the current machine");
  const end = appSource.indexOf("// ---------------------------------------------------------------- project --");
  vm.runInContext(appSource.slice(start, end) + "\nglobalThis.renderHome = renderHome; globalThis.setAgentFilter = setAgentFilter;", ctx);

  ctx.renderHome();
  const codexHtml = get("home-list").innerHTML;
  // Running shows BOTH Antigravity Active Swarm and Running Codex despite agentFilter === "codex".
  assert.match(codexHtml, /Active Swarm[\s\S]*Swarm, 3 Working/);
  assert.match(codexHtml, /Running Codex/);
  // Recent honors agentFilter === "codex" (shows Recent Codex, hides Old Antigravity).
  assert.match(codexHtml, /Recent Codex/);
  assert.doesNotMatch(codexHtml, /Old Antigravity/);
  // Recent uses themed sheet trigger button (never native <select>) and omits vanity counts.
  assert.match(codexHtml, /data-open-agent-filter/);
  assert.doesNotMatch(codexHtml, /<select[^>]*data-home-filter/);
  assert.ok(codexHtml.indexOf("Running") < codexHtml.indexOf("Recent"));
  assert.ok(codexHtml.indexOf("Recent") < codexHtml.indexOf("Projects"));

  // Switching filter to "all" reveals Old Antigravity in Recent too.
  ctx.setAgentFilter("all");
  const allHtml = get("home-list").innerHTML;
  assert.match(allHtml, /Old Antigravity/);
  assert.match(allHtml, /Recent Codex/);
});

test("Windows hosts hide Voice Call and Freefall controls, block call clicks, and use Computer tooltips", async () => {
  const winCaps = { agents: true, screen: true, voice: true, clipboard: true, freefall: false, speech: ["whisper"] };
  const winReport = {
    rev: 4,
    platform: "windows",
    capabilities: winCaps,
    screen: { available: true, streaming: false, permissions: { screenRecording: true, accessibility: true }, metrics: null },
    settings: { autoSyncClipboard: true, cursorHighlightGlow: true, mouseMode: "trackpad", sttProvider: "whisper", freefallProvider: "chatgpt:" },
    speech: { available: true, engines: [{ id: "whisper", label: "Whisper", ready: true }] },
    freefall: { available: false, provider: "chatgpt:", providers: [{ id: "chatgpt:", label: "Codex" }] },
  };
  const h = harness({ platform: "windows", name: "OMEN PC", caps: winCaps, report: winReport });
  h.c.openPanel("m1", true);
  await h.settle();

  // Voice Call and Freefall Provider stay strictly hidden on Windows.
  assert.match(h.part("act"), /Open Live Screen/);
  assert.doesNotMatch(h.part("act"), /Voice Call|data-do="call"/);
  assert.match(h.part("act"), /Dictate To Computer/);
  assert.doesNotMatch(h.part("act"), /Dictate To Mac/);
  assert.doesNotMatch(h.part("ctl"), /Freefall Provider/);
  assert.doesNotMatch(h.part("con"), /Copy Recovery Command/);

  // Tooltips say Computer, never Mac.
  assert.match(h.part("ctl"), /Copies Text Between the Phone and the Computer/);
  assert.match(h.part("ctl"), /Marks the Computer Pointer on Live Screen/);
  assert.match(h.part("ctl"), /Runs on This Computer/);
  assert.doesNotMatch(h.part("ctl"), /the Mac|Mac Pointer/);

  // Programmatic Voice Call click is blocked and never invokes Native.startVoiceCall.
  h.click("[data-do]", { do: "call" });
  assert.equal(h.bridge.filter((x) => x[0] === "startVoiceCall").length, 0);
  assert.equal(h.toasts.at(-1), "Freefall Is Unavailable On This Computer");

  // Home dock hides Voice Call on Windows and labels Dictate for Computer.
  h.S.view = "home";
  h.c.renderHomeChrome();
  assert.equal(h.get("dock-call").classList.contains("hidden"), true);
  assert.equal(h.get("dock-dictate").classList.contains("hidden"), false);
  assert.equal(h.get("dock-dictate").attrs["aria-label"], "Dictate To Computer");

  // Even if hostCaps.freefall is stale true, control-panel freefall.available=false hides Voice Call and Freefall Provider.
  const stale = harness({
    platform: "windows",
    name: "OMEN PC",
    caps: { ...winCaps, freefall: true },
    report: { ...winReport, capabilities: { ...winCaps, freefall: false }, freefall: { available: false, providers: [{ id: "chatgpt:", label: "Codex" }] } },
  });
  stale.c.openPanel("m1", true);
  await stale.settle();
  assert.doesNotMatch(stale.part("act"), /Voice Call|data-do="call"/);
  assert.doesNotMatch(stale.part("ctl"), /Freefall Provider/);

  // Native rejection error emitted via onVoiceCallState clears callbar and surfaces toast.
  h.c.onVoiceCallState({ v: 1, server: "m1", active: false, listening: false, running: false, text: "", error: "Freefall Is Unavailable On This Computer" });
  assert.equal(h.get("callbar").classList.contains("hidden"), true);
  assert.equal(h.toasts.at(-1), "Freefall Is Unavailable On This Computer");
});

test("macOS desktop client exposes Open Live Screen on right rail, Open In Full Screen switch, and hides phone-only controls", async () => {
  const winCaps = { agents: true, screen: true, voice: true, clipboard: true, freefall: false, speech: ["whisper"] };
  const winReport = {
    rev: 5,
    platform: "windows",
    capabilities: winCaps,
    screen: { available: true, streaming: false, permissions: { screenRecording: true, accessibility: true }, metrics: null },
    settings: { autoSyncClipboard: true, cursorHighlightGlow: false, mouseMode: "trackpad", sttProvider: "whisper", freefallProvider: "chatgpt:" },
    speech: { available: true, engines: [{ id: "whisper", label: "Whisper", ready: true }] },
    freefall: { available: false, provider: "chatgpt:", providers: [] },
  };
  const h = harness({ platform: "windows", name: "OMEN", caps: winCaps, report: winReport });
  h.c.Native.clientPlatform = () => "macos";
  h.c.Native.screenVersion = () => 2;

  h.c.openPanel("m1", true);
  await h.settle();

  const ctl = h.part("ctl");
  assert.match(ctl, /Open In Full Screen/);
  assert.match(ctl, /Stream Audio/);
  assert.match(ctl, /Copies Text Between This Mac and the Computer/);
  assert.doesNotMatch(ctl, /Mouse Mode/);
  assert.doesNotMatch(ctl, /Dictation Engine/);

  // Toggling Open In Full Screen and Stream Audio updates local screenPrefs without mutating host settings over WS.
  const callsBefore = h.calls.length;
  h.click("[data-switch]", { switch: "openFullScreen" }, { "aria-checked": "true" });
  h.click("[data-switch]", { switch: "streamAudio" }, { "aria-checked": "false" });
  assert.equal(h.calls.length, callsBefore);
  assert.equal(h.bridge.some((x) => x[0] === "setScreenPrefs" && x[1].openFullScreen === false), true);
  assert.equal(h.bridge.some((x) => x[0] === "setScreenPrefs" && x[1].streamAudio === true), true);

  // Desktop Home right rail renders Open Live Screen as the single filled primary button.
  h.S.view = "home";
  h.c.renderHomeChrome();
  const sideHtml = h.get("home-side").innerHTML;
  assert.match(sideHtml, /class="btn primary" data-do="screen"[^>]*>.*Open Live Screen/);
  assert.match(sideHtml, /class="btn" data-do="new-chat"[^>]*>.*New Chat/);
  assert.equal((sideHtml.match(/class="btn primary"/g) || []).length, 1);

  // Viewing the local Mac itself ("this-mac") hides Open Live Screen, top screen icon, and remote-only controls.
  const selfH = harness({ platform: "darwin", name: "Siraj's MacBook Pro", caps: CAPS, report: REPORT });
  selfH.c.Native.clientPlatform = () => "macos";
  selfH.c.Native.localServerId = () => "m1";
  selfH.c.Native.screenVersion = () => 2;
  selfH.S.view = "home";
  selfH.c.renderHomeChrome();
  assert.equal(selfH.get("home-screen-btn").classList.contains("hidden"), true);
  assert.doesNotMatch(selfH.get("home-side").innerHTML, /Open Live Screen/);
  assert.match(selfH.get("home-side").innerHTML, /class="btn primary" data-do="new-chat"/);
  selfH.c.openPanel("m1", true);
  await selfH.settle();
  assert.doesNotMatch(selfH.part("act"), /Open Live Screen/);
  assert.doesNotMatch(selfH.part("ctl"), /Open In Full Screen|Cursor Highlight|Sync Clipboard/);

  // Android hosts use independent streamAudioAndroid preference (defaulting false even if desktop streamAudio is true).
  const androidH = harness({
    platform: "android",
    name: "SM-A736B",
    caps: { screen: true, clipboard: true, codex: false, claude: false, antigravity: false, grok: false },
    report: { screen: { available: true, permissions: {} }, host: { platform: "android" } },
  });
  androidH.c.Native.clientPlatform = () => "macos";
  androidH.c.Native.screenVersion = () => 2;
  androidH.c.window.onScreenPrefs({ openFullScreen: true, streamAudio: true, streamAudioAndroid: false });
  androidH.c.openPanel("m1", true);
  await androidH.settle();
  const androidCtl = androidH.part("ctl");
  assert.match(androidCtl, /aria-checked="false"[^>]*data-switch="streamAudio"/);
  androidH.click("[data-switch]", { switch: "streamAudio" }, { "aria-checked": "false" });
  assert.equal(androidH.bridge.some((x) => x[0] === "setScreenPrefs" && x[1].streamAudioAndroid === true && x[1].streamAudio === true), true);
  assert.match(androidH.part("ctl"), /aria-checked="true"[^>]*data-switch="streamAudio"/);
});

test("Home Running holds recently finished sessions briefly without duplicating Recent before gliding them out", () => {
  const timers = [];
  let nextTimerId = 1;
  const elements = {};
  const get = (id) => (elements[id] ||= element(id));
  const threads = [
    { id: "t1", title: "Active Session", running: true, turnAt: 50, recency: 50, cwd: "/p/app", origin: "app" },
    { id: "t2", title: "Older Recent", running: false, recency: 20, cwd: "/p/app", origin: "app" },
  ];
  const conn = {
    s: { id: "m1", name: "Work Mac", url: "http://127.0.0.1:8787" },
    ok: true,
    state: "on",
    byProvider: { codex: { threads } },
    threads,
  };
  const S = { view: "home", servers: [conn.s], machine: "m1", provider: "codex", agentFilter: "all", recentLimit: 6, query: "", searchRemote: [], pinnedClosed: false, cliOpen: false };
  const ctx = vm.createContext({
    Map, Set, Date, Math, JSON, Number, String, Object, Array, RegExp, Error,
    S, conns: new Map([["m1", conn]]), PROVIDERS: ["codex", "claude", "antigravity", "grok"],
    $: get, I: { down: "v", chev: ">", folder: "F", qr: "Q" }, Native: null,
    esc: (s) => String(s ?? ""), base: (p) => p.split("/").pop(), ago: () => "1m", dur: () => "5s",
    cleanThreadText: (s) => String(s || ""), providerName: (p) => p, providerLogoSVG: () => "",
    serverName: () => "Work Mac", renderMachines() {},
    requestAnimationFrame: (fn) => fn(),
    setTimeout: (fn, ms) => { const id = nextTimerId++; timers.push({ id, fn, ms, cleared: false }); return id; },
    clearTimeout: (id) => { const t = timers.find((x) => x.id === id); if (t) t.cleared = true; },
    scheduleRender: () => ctx.renderHome(),
    allThreads: () => threads.map((t) => ({ ...t, sid: "m1", provider: "codex" })),
    threadRow: (t) => `<button class="row" data-id="${t.id}">${t.title}</button>`,
    nativeGroupRow: () => "",
    threadMatchesQuery: () => false,
    loadingHTML: (s) => s,
    store: { set() {} },
  });
  ctx.window = ctx;
  const start = appSource.indexOf("function homeRunningKey(");
  const end = appSource.indexOf('$("home-list").addEventListener(');
  vm.runInContext(appSource.slice(start, end), ctx);

  // 1. Initially Active Session is in Running, Older Recent in Recent.
  ctx.renderHome();
  let html = get("home-list").innerHTML;
  assert.match(html, /home-running-wrap[\s\S]*Active Session[\s\S]*home-below-running[\s\S]*Older Recent/);

  // 2. Active Session finishes -> calmly held in Running (is-held, no live dot) and NOT duplicated in Recent.
  threads[0].running = false;
  ctx.renderHome();
  html = get("home-list").innerHTML;
  assert.match(html, /class="panel-row is-held"[^>]*data-run-key="m1:codex:t1"/);
  assert.equal((html.match(/Active Session/g) || []).length, 1);

  // 3. Fade timer fires -> enters soft settling opacity.
  const fade = timers.find((t) => !t.cleared && t.ms === 1500);
  assert.ok(fade);
  fade.fn();
  html = get("home-list").innerHTML;
  assert.match(html, /class="panel-row is-held is-settling"/);

  // 4. Drop timer fires -> moves cleanly out of Running into Recent.
  const drop = timers.find((t) => !t.cleared && t.ms === 1800);
  assert.ok(drop);
  drop.fn();
  html = get("home-list").innerHTML;
  assert.doesNotMatch(html, /home-running-wrap/);
  assert.match(html, /home-below-running[\s\S]*Active Session/);
});
