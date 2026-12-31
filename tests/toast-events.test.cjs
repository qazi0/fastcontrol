const { test } = require("node:test");
const assert = require("node:assert/strict");
const vm = require("node:vm");
const fs = require("node:fs");

function createToastHarness() {
  const appSrc = fs.readFileSync("web/app.js", "utf8");
  const start = appSrc.indexOf("function onEvent(");
  const end = appSrc.indexOf("const NOTIFY_PREFS_KEY =");
  assert.ok(start > 0 && end > start, "failed to locate event toast block in web/app.js");
  const snippet = appSrc.slice(start, end);

  let nowMs = 100000;
  let nextTimerId = 1;
  const timers = new Map();
  const toasts = [];
  const buzzes = [];

  const S = {
    view: "home",
    provider: "all",
    sid: "srv-a",
    id: "",
    meta: null,
  };
  const conns = new Map();
  const document = { visibilityState: "visible" };

  const ctx = vm.createContext({
    S,
    conns,
    document,
    Native: null,
    Date: { now: () => nowMs },
    Map,
    Array,
    String,
    setTimeout: (fn, delay) => {
      const id = nextTimerId++;
      timers.set(id, { fn, at: nowMs + delay });
      return id;
    },
    clearTimeout: (id) => {
      timers.delete(id);
    },
    shouldNotifyEvent: () => true,
    cleanThreadText: (t) => t,
    stripInlineMarkdown: (t) => t,
    selectProvider: () => {},
    openThread: () => {},
    buzz: (ms) => buzzes.push(ms),
    toast: (msg) => toasts.push({ msg, at: nowMs }),
  });

  vm.runInContext(
    snippet +
      "\nthis.onEvent = onEvent; this.cancelPendingEventToast = cancelPendingEventToast; this.cancelPendingEventToastsForServer = cancelPendingEventToastsForServer; this.pendingEventToasts = pendingEventToasts; this.recentEventToasts = recentEventToasts;",
    ctx
  );

  function advance(ms) {
    nowMs += ms;
    for (;;) {
      let dueId = null;
      let dueAt = Infinity;
      for (const [id, t] of timers) {
        if (t.at <= nowMs && t.at < dueAt) {
          dueAt = t.at;
          dueId = id;
        }
      }
      if (dueId === null) break;
      const entry = timers.get(dueId);
      timers.delete(dueId);
      entry.fn();
    }
  }

  return { ctx, S, conns, document, toasts, buzzes, advance, setNow: (v) => { nowMs = v; } };
}

test("completed toast waits 2000ms and cancels if session resumes running, attention, or swarmActive", () => {
  const h = createToastHarness();
  const srv = {
    s: { id: "srv-a" },
    byProvider: {
      antigravity: {
        threads: [{ id: "conv-1", running: false, attention: false, swarmActive: false }],
      },
    },
  };
  h.conns.set("srv-a", srv);

  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-1", kind: "completed", title: "Hidden Tech and AI Improvements" });
  h.advance(1500);
  assert.equal(h.toasts.length, 0, "must not fire before 2000ms hold elapses");

  // Session resumes working before hold expires
  srv.byProvider.antigravity.threads[0].swarmActive = true;
  h.ctx.cancelPendingEventToast("antigravity", "conv-1");
  h.advance(2000);
  assert.equal(h.toasts.length, 0, "cancelled completed toast must never fire");

  // Also test suppression when cached thread already shows running/swarmActive at event arrival
  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-1", kind: "completed", title: "Hidden Tech and AI Improvements" });
  h.advance(3000);
  assert.equal(h.toasts.length, 0, "must suppress completed toast while cached thread has swarmActive=true");

  // Once truly idle, toast fires after 2000ms
  srv.byProvider.antigravity.threads[0].swarmActive = false;
  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-1", kind: "completed", title: "Hidden Tech and AI Improvements" });
  h.advance(2000);
  assert.equal(h.toasts.length, 1);
  assert.equal(h.toasts[0].msg, "Finished: Hidden Tech and AI Improvements");
});

test("started or attention event cancels pending completed toast immediately", () => {
  const h = createToastHarness();
  const srv = {
    s: { id: "srv-a" },
    byProvider: {
      antigravity: {
        threads: [{ id: "conv-2", running: false, attention: false, swarmActive: false }],
      },
    },
  };
  h.conns.set("srv-a", srv);

  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-2", kind: "completed", title: "Task Alpha" });
  h.advance(500);
  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-2", kind: "started", title: "Task Alpha" });
  h.advance(3000);
  assert.equal(h.toasts.length, 0, "started event must cancel pending completed toast");

  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-2", kind: "completed", title: "Task Alpha" });
  h.advance(500);
  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-2", kind: "attention", title: "Task Alpha" });
  h.advance(3000);
  assert.equal(h.toasts.length, 1, "attention must cancel pending completed and show only Needs You");
  assert.equal(h.toasts[0].msg, "Needs You: Task Alpha");
});

test("suppresses toasts when viewing thread or swarm even with provider=all", () => {
  const h = createToastHarness();
  const srv = { s: { id: "srv-a" }, byProvider: {} };
  h.conns.set("srv-a", srv);

  h.S.provider = "all";
  h.S.view = "swarm";
  h.S.id = "conv-swarm";
  h.ctx.onEvent(srv, { provider: "antigravity", id: "conv-swarm", kind: "completed", title: "Swarm Session" });
  h.advance(3000);
  assert.equal(h.toasts.length, 0, "must suppress completed toast while viewing swarm screen");

  h.S.view = "thread";
  h.ctx.onEvent(srv, { provider: "codex", id: "conv-swarm", kind: "attention", title: "Swarm Session" });
  assert.equal(h.toasts.length, 0, "must suppress attention toast while viewing thread with S.provider=all");
});

test("20s cooldown deduplicates rapid flaps and duplicate multi-host connections", () => {
  const h = createToastHarness();
  const srvA = { s: { id: "srv-a" }, byProvider: {} };
  const srvB = { s: { id: "srv-b" }, byProvider: {} };
  h.conns.set("srv-a", srvA);
  h.conns.set("srv-b", srvB);

  h.ctx.onEvent(srvA, { provider: "antigravity", id: "conv-dup", kind: "completed", title: "Shared Session" });
  h.advance(2000);
  assert.equal(h.toasts.length, 1);

  // Second host reports the exact same completion 1s later: must be deduped
  h.advance(1000);
  h.ctx.onEvent(srvB, { provider: "antigravity", id: "conv-dup", kind: "completed", title: "Shared Session" });
  h.advance(2000);
  assert.equal(h.toasts.length, 1, "duplicate completion within 20s across hosts must be suppressed");

  // After 20s cooldown expires, a genuine new completion can toast again
  h.advance(18000);
  h.ctx.onEvent(srvA, { provider: "antigravity", id: "conv-dup", kind: "completed", title: "Shared Session" });
  h.advance(2000);
  assert.equal(h.toasts.length, 2, "completion after 20s cooldown should toast again");
});

test("Conn close, pause, or server removal cancels pending timers and blocks stale toasts", () => {
  const h = createToastHarness();
  const srvA = { s: { id: "srv-a" }, dead: false, paused: false, byProvider: {} };
  const srvB = { s: { id: "srv-b" }, dead: false, paused: false, byProvider: {} };
  h.conns.set("srv-a", srvA);
  h.conns.set("srv-b", srvB);

  // 1. Server pause cancels only that server's pending timer; other server still delivers
  h.ctx.onEvent(srvA, { provider: "antigravity", id: "conv-a", kind: "completed", title: "Alpha" });
  h.ctx.onEvent(srvB, { provider: "antigravity", id: "conv-b", kind: "completed", title: "Beta" });
  assert.equal(h.ctx.pendingEventToasts.size, 2);
  srvA.paused = true;
  h.ctx.cancelPendingEventToastsForServer("srv-a");
  assert.equal(h.ctx.pendingEventToasts.size, 1);
  h.advance(2500);
  assert.equal(h.toasts.length, 1);
  assert.equal(h.toasts[0].msg, "Finished: Beta");

  // 2. Server removed from conns mid-hold (even without explicit cancel) is blocked at delivery time
  srvA.paused = false;
  h.ctx.onEvent(srvA, { provider: "antigravity", id: "conv-removed", kind: "completed", title: "Removed Host" });
  h.conns.delete("srv-a");
  h.advance(2500);
  assert.equal(h.toasts.length, 1, "removed server must never deliver stale completed toast");

  // 3. Dead connection blocks delivery even on immediate events
  srvB.dead = true;
  h.ctx.onEvent(srvB, { provider: "antigravity", id: "conv-dead", kind: "attention", title: "Dead Host" });
  assert.equal(h.toasts.length, 1, "dead connection must never deliver toast");

  // 4. Verify web/app.js Conn.pause() and Conn.close() both invoke cancelPendingEventToastsForServer
  const appSrc = fs.readFileSync("web/app.js", "utf8");
  assert.match(appSrc, /pause\(\)\s*\{[^}]*cancelPendingEventToastsForServer\(this\.s\?\.id\)/);
  assert.match(appSrc, /close\(\)\s*\{[^}]*cancelPendingEventToastsForServer\(this\.s\?\.id\)/);
});
