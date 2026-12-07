const { test } = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const root = path.resolve(__dirname, "..");
const appSource = fs.readFileSync(path.join(root, "web/app.js"), "utf8");
const agentsSource = fs.readFileSync(path.join(root, "web/agents.js"), "utf8");
const relayTransportSource = fs.readFileSync(
  path.join(root, "android/app/src/main/java/net/siraj/fastcontrol/RelayTransport.kt"),
  "utf8"
);
const mainActivitySource = fs.readFileSync(
  path.join(root, "android/app/src/main/java/net/siraj/fastcontrol/MainActivity.kt"),
  "utf8"
);
const watchServiceSource = fs.readFileSync(
  path.join(root, "android/app/src/main/java/net/siraj/fastcontrol/RelayWatchService.kt"),
  "utf8"
);

function createConnEnv(servers, options = {}) {
  const sockets = [];
  const timers = new Map();
  const intervals = new Map();
  const docListeners = new Map();
  const winListeners = new Map();
  const fetchCalls = [];
  const nativeWatchCalls = [];
  let nextId = 0;

  class Socket {
    constructor(url) {
      this.url = url;
      this.readyState = 0;
      this.sent = [];
      this.closed = false;
      sockets.push(this);
    }
    close() { this.closed = true; this.readyState = 3; }
    send(text) { this.sent.push(JSON.parse(text)); }
    open() { this.readyState = 1; this.onopen?.(); }
    drop() { this.readyState = 3; this.closed = true; this.onclose?.(); }
    message(value) { this.onmessage?.({ data: JSON.stringify(value) }); }
  }

  class NativeSocket {
    constructor(server, base) {
      this.url = base.replace(/^http/, "ws") + "/ws";
      this.server = server;
      this.base = base;
      this.readyState = 0;
      this.isNative = true;
      this.sent = [];
      this.closed = false;
      sockets.push(this);
    }
    close() { this.closed = true; this.readyState = 3; }
    send(text) { this.sent.push(JSON.parse(text)); }
    open() { this.readyState = 1; this.onopen?.(); }
    drop() { this.readyState = 3; this.closed = true; this.onclose?.(); }
    message(value) { this.onmessage?.({ data: JSON.stringify(value) }); }
  }

  const state = {
    provider: "codex",
    view: options.view || "home",
    sid: options.sid || "",
    id: options.id || "",
    servers,
    machine: options.machine ?? null,
    sheet: null,
    meta: null,
  };
  const conns = new Map();
  const doc = {
    visibilityState: "visible",
    addEventListener: (ev, fn) => docListeners.set(ev, fn),
    querySelectorAll: () => [],
  };
  const win = {
    addEventListener: (ev, fn) => winListeners.set(ev, fn),
  };

  const ctx = vm.createContext({
    Native: options.Native ?? {
      setRunningServers: (json) => nativeWatchCalls.push(JSON.parse(json)),
      openRelaySocket: options.nativeSocket ? () => {} : undefined,
      startVoice: options.startVoice ? () => {} : undefined,
    },
    WebSocket: Socket,
    PinnedRelaySocket: NativeSocket,
    URL,
    Set,
    Map,
    Date,
    JSON,
    Math,
    AbortSignal,
    fetch: async (url) => { fetchCalls.push(url); return { status: 204 }; },
    setTimeout: (fn, delay) => { const id = ++nextId; timers.set(id, { fn, delay }); return id; },
    clearTimeout: (id) => timers.delete(id),
    setInterval: (fn, delay) => { const id = ++nextId; intervals.set(id, { fn, delay }); return id; },
    clearInterval: (id) => intervals.delete(id),
    store: { get: (k, d) => d, set() {} },
    S: state,
    conns,
    window: win,
    document: doc,
    scheduleRender: () => {},
    saveServers: () => {},
    mark: () => {},
    serverName: (id) => state.servers.find((s) => s.id === id)?.name || "Mac",
    hostOf: (url) => { try { return new URL(url).hostname; } catch { return url; } },
    speechCapability: () => { fetchCalls.push("/transcribe"); },
  });

  const start = appSource.indexOf("function computerStatus(");
  const end = appSource.indexOf("function onEvent(", start);
  vm.runInContext(appSource.slice(start, end) + ";globalThis.Conn=Conn;", ctx);
  ctx.syncConns();

  return {
    ctx, state, conns, sockets, timers, intervals, doc, win, docListeners, winListeners, fetchCalls, nativeWatchCalls,
    fire(delay) {
      const entry = [...timers.entries()].find(([, t]) => t.delay === delay);
      assert.ok(entry, `missing timer ${delay}; active=${[...timers.values()].map((t) => t.delay).join(",")}`);
      timers.delete(entry[0]);
      entry[1].fn();
    },
  };
}

test("single-active-server switching defaults to first server, pauses inactive Macs, and connects all only when All Computers selected", () => {
  const servers = [
    { id: "m1", name: "Mac 1", url: "http://192.168.1.10:8787", token: "t1" },
    { id: "m2", name: "Mac 2", url: "http://192.168.1.11:8787", token: "t2" },
  ];
  const h = createConnEnv(servers, { machine: null });

  assert.equal(h.state.machine, "m1");
  assert.equal(h.conns.get("m1").paused, false);
  assert.equal(h.conns.get("m2").paused, true);
  assert.equal(h.sockets.length, 1);
  assert.ok(h.sockets[0].url.startsWith("ws://192.168.1.10:8787"));

  // Switching to All Computers connects both.
  h.state.machine = "all";
  h.ctx.syncActiveConns(false);
  assert.equal(h.conns.get("m1").paused, false);
  assert.equal(h.conns.get("m2").paused, false);
  assert.equal(h.sockets.length, 2);

  // Entering thread view on m2 pauses m1 immediately.
  h.state.view = "thread";
  h.state.sid = "m2";
  h.ctx.syncActiveConns(false);
  assert.equal(h.conns.get("m1").paused, true);
  assert.equal(h.conns.get("m2").paused, false);
});

test("onAndroidBackground pauses all sockets immediately and onAndroidForeground resumes only active server", () => {
  const servers = [
    { id: "m1", name: "Mac 1", url: "http://192.168.1.10:8787", token: "t1" },
    { id: "m2", name: "Mac 2", url: "http://192.168.1.11:8787", token: "t2" },
  ];
  const h = createConnEnv(servers, { machine: "m1" });
  h.sockets[0].open();

  h.win.onAndroidBackground();
  assert.equal(h.conns.get("m1").paused, true);
  assert.equal(h.conns.get("m2").paused, true);
  assert.equal(h.sockets[0].closed, true);

  h.win.onAndroidForeground();
  assert.equal(h.conns.get("m1").paused, false);
  assert.equal(h.conns.get("m2").paused, true);
  assert.equal(h.sockets.length, 2);
});

test("browser hiddenTimer pauses after 3s and pagehide/freeze pause immediately", () => {
  const h = createConnEnv([{ id: "m1", name: "Mac 1", url: "http://192.168.1.10:8787", token: "t1" }], { machine: "m1" });
  h.sockets[0].open();

  h.doc.visibilityState = "hidden";
  h.docListeners.get("visibilitychange")();
  assert.equal(h.conns.get("m1").paused, false);
  h.fire(3000);
  assert.equal(h.conns.get("m1").paused, true);

  h.doc.visibilityState = "visible";
  h.docListeners.get("visibilitychange")();
  assert.equal(h.conns.get("m1").paused, false);

  h.winListeners.get("pagehide")();
  assert.equal(h.conns.get("m1").paused, true);

  h.win.onAndroidForeground();
  assert.equal(h.conns.get("m1").paused, false);
  h.docListeners.get("freeze")();
  assert.equal(h.conns.get("m1").paused, true);
});

test("probeAuth runs at most once per disconnect episode, backoff caps at 30s, and attach does not eager-fetch /transcribe", () => {
  const h = createConnEnv(
    [{ id: "m1", name: "Mac 1", url: "http://192.168.1.10:8787", token: "t1" }],
    { machine: "m1", startVoice: true }
  );
  // First failure triggers probeAuth once.
  h.fire(3500);
  assert.equal(h.fetchCalls.length, 1);
  assert.ok(h.fetchCalls[0].includes("/auth?"));

  // Subsequent failures in same disconnect episode do NOT re-run probeAuth, and backoff grows to 30000ms.
  let delay = 300;
  for (let i = 0; i < 8; i++) {
    h.fire(delay);
    h.fire(3500);
    delay = Math.min(delay * 2, 30000);
  }
  assert.equal(h.fetchCalls.length, 1);
  assert.equal(h.conns.get("m1").backoff, 30000);

  // Opening socket does NOT eager-fetch /transcribe.
  h.fire(30000);
  h.sockets.at(-1).open();
  assert.equal(h.fetchCalls.filter((u) => u.includes("/transcribe")).length, 0);
});

test("native PinnedRelaySocket skips redundant JS ping interval while browser sockets use 30s interval", () => {
  const nativeEnv = createConnEnv(
    [{ id: "m1", name: "Mac 1", url: "https://192.168.1.10:8787", pin: "a".repeat(64), token: "t1" }],
    { machine: "m1", nativeSocket: true }
  );
  nativeEnv.sockets[0].open();
  assert.equal(nativeEnv.intervals.size, 0);

  const webEnv = createConnEnv(
    [{ id: "m1", name: "Mac 1", url: "http://192.168.1.10:8787", token: "t1" }],
    { machine: "m1", nativeSocket: false }
  );
  webEnv.sockets[0].open();
  assert.equal(webEnv.intervals.size, 1);
  assert.equal([...webEnv.intervals.values()][0].delay, 30000);
});

test("hello.running and activity.running sync active watch server IDs to Native.setRunningServers", () => {
  const h = createConnEnv(
    [{ id: "m1", name: "Mac 1", url: "http://192.168.1.10:8787", token: "t1" }],
    { machine: "m1" }
  );
  h.sockets[0].open();
  h.sockets[0].message({ t: "hello", desktop: true, running: 2, addrs: [] });
  assert.deepEqual(h.nativeWatchCalls.at(-1), ["m1"]);

  h.sockets[0].message({ t: "activity", running: 0 });
  assert.deepEqual(h.nativeWatchCalls.at(-1), []);
});

test("agents.js 4s interval does not poll op:agents when thread is idle and has no subagents", () => {
  const calls = [];
  let intervalFn = null;
  const ctx = vm.createContext({
    S: { view: "thread", sid: "m1", id: "t1", provider: "codex", sheet: null, meta: { running: false } },
    conns: new Map([["m1", { ok: true, call: async (m) => { calls.push(m); return { ok: true, agents: [] }; } }]]),
    $: () => ({ classList: { add() {}, toggle() {} }, setAttribute() {}, innerHTML: "", onclick: null }),
    I: { agent: "", term: "", chev: "" },
    SHEETS: {},
    document: { hidden: false, addEventListener() {} },
    window: {},
    setInterval: (fn) => { intervalFn = fn; return 1; },
    Date,
    Map,
    JSON,
  });
  vm.runInContext(agentsSource, ctx);
  assert.equal(typeof intervalFn, "function");

  // Idle thread with 0 subagents: should NOT poll.
  intervalFn();
  assert.equal(calls.length, 0);

  // Active running thread: SHOULD poll.
  ctx.S.meta.running = true;
  intervalFn();
  assert.equal(calls.length, 1);
  assert.equal(calls[0].op, "agents");
});

test("Android Kotlin files implement native background pauseAll, 2.5s stop runnable, and turn-scoped RelayWatchService", () => {
  assert.match(relayTransportSource, /fun pauseAll\(\)/);
  assert.match(relayTransportSource, /close\(1000,\s*"background"\)/);
  assert.match(relayTransportSource, /http\.connectionPool\.evictAll\(\)/);

  const bgIdx = mainActivitySource.indexOf("window.onAndroidBackground");
  const pauseIdx = mainActivitySource.indexOf("webView.onPause()");
  assert.ok(bgIdx > 0 && pauseIdx > bgIdx, "onAndroidBackground must run before webView.onPause()");
  assert.match(mainActivitySource, /BACKGROUND_PAUSE_DELAY_MS\s*=\s*2_500L/);
  assert.match(mainActivitySource, /relayTransport\.pauseAll\(\)/);
  assert.match(mainActivitySource, /window\.onAndroidForeground/);
  assert.match(mainActivitySource, /fun setRunningServers\(/);

  assert.match(watchServiceSource, /IDLE_GRACE_MS\s*=\s*30_000L/);
  assert.match(watchServiceSource, /DISCOVERY_BURST_MS\s*=\s*20_000L/);
  assert.match(watchServiceSource, /"activity"/);
  assert.match(watchServiceSource, /return START_NOT_STICKY/);
  assert.doesNotMatch(watchServiceSource, /return START_STICKY/);
});
