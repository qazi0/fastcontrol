const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const root = path.join(__dirname, "..");
const appSource = fs.readFileSync(path.join(root, "web/app.js"), "utf8");
const cssSource = fs.readFileSync(path.join(root, "web/style.css"), "utf8");

function buildHarness(provider = "claude", meta = { mode: "live", readOnly: false }) {
  const calls = [];
  const sent = [];
  const copied = [];
  const toasts = [];
  const opened = [];
  const timers = [];

  const connection = {
    async call(msg) {
      calls.push(msg);
      return { ok: true, thread: "forked-thread-99" };
    },
    send(msg) {
      sent.push(msg);
    },
  };

  const iconsStart = appSource.indexOf("const svg =");
  const iconsEnd = appSource.indexOf("// Agent logo paths");
  const durStart = appSource.indexOf("function dur(ms)");
  const durEnd = appSource.indexOf("let toastTimer;");
  const clickStart = appSource.indexOf("function turnLastAssistantText(");
  const clickEnd = appSource.indexOf('feed.addEventListener("click", transcriptClick);');
  const turnStart = appSource.indexOf("function turnHTML(");
  const turnEnd = appSource.indexOf("function outputLines(");

  const snippet = [
    appSource.slice(iconsStart, iconsEnd),
    "this.I = I;",
    appSource.slice(durStart, durEnd),
    appSource.slice(clickStart, clickEnd),
    appSource.slice(turnStart, turnEnd),
  ].join("\n");

  const ctx = vm.createContext({
    esc: (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c])),
    loadingHTML: (label) => `<span class="loading-state">${label}</span>`,
    hiddenTool: () => false,
    entryHTML: (h) => h,
    stepHTML: () => "",
    messageHTML: (t) => t,
    imagesHTML: () => "",
    audioHTMLs: () => "",
    responseState: (t, it, i) => ({ key: `${t.key}:${i}` }),
    diffPillHTML: () => '<button class="diff-pill">1 File</button>',
    turnDiffStats: () => ({ files: 1, add: 2, del: 0, hasAny: true }),
    rememberTranscriptScroll() {},
    restoreTranscriptScroll() {},
    captureReadingPlace: () => null,
    restoreReadingPlace() {},
    renderTurn() {},
    requestDiff() {},
    openSheet() {},
    closeSheet() {},
    loadRelayImage() {},
    selectProvider() {},
    openThread: (sid, id, push) => opened.push({ sid, id, push }),
    copyText: (txt) => copied.push(txt),
    toast: (m) => toasts.push(m),
    nice: (m) => String(m || ""),
    conns: new Map([["s1", connection]]),
    conn: () => connection,
    history: { replaceState() {} },
    voiceState: { phase: "idle" },
    S: {
      sid: "s1",
      id: "chat-orig-1",
      provider,
      meta,
      turns: [],
      open: new Set(),
      sheet: null,
    },
    window: {},
    setTimeout: (fn, ms) => { timers.push({ fn, ms }); return timers.length; },
    clearTimeout() {},
  });

  vm.runInContext(snippet, ctx);
  return { ctx, calls, sent, copied, toasts, opened, timers };
}

test("Turn footer renders Copy icon and Fork button on completed turns with DESIGN.md targets", () => {
  assert.match(cssSource, /\.turn-act\s*\{[^}]*min-width:\s*44px;[^}]*min-height:\s*44px;/);
  assert.match(cssSource, /\.turn-act\.icon-only\s*\{[^}]*width:\s*44px;/);

  const { ctx } = buildHarness("claude", { mode: "live", readOnly: false });
  const t1 = {
    key: "u-turn-1",
    status: "completed",
    durationMs: 4200,
    items: [
      { k: "user", text: "Hello" },
      { k: "assistant", text: "First part" },
      { k: "cmd", title: "ls" },
      { k: "assistant", text: "Final reply for turn one." },
    ],
  };
  const t2 = {
    key: "u-turn-2",
    status: "completed",
    durationMs: 300,
    items: [
      { k: "user", text: "Second" },
      { k: "assistant", text: "Final reply for turn two." },
    ],
  };
  const t3Running = {
    key: "u-turn-3",
    status: "inProgress",
    items: [
      { k: "user", text: "Working" },
      { k: "assistant", text: "Streaming..." },
    ],
  };
  ctx.S.turns = [t1, t2, t3Running];

  const html1 = ctx.turnHTML(t1);
  assert.match(html1, /data-copy-turn="u-turn-1"/);
  assert.match(html1, /aria-label="Copy Message"/);
  assert.match(html1, /data-fork-turn="u-turn-1"/);
  assert.match(html1, /title="Fork Chat From This Turn"/);
  assert.match(html1, /Worked For 4s/);

  const html2 = ctx.turnHTML(t2);
  assert.match(html2, /data-copy-turn="u-turn-2"/);
  assert.match(html2, /data-fork-turn="u-turn-2"/);
  assert.doesNotMatch(html2, /Worked For 0s/);

  const html3 = ctx.turnHTML(t3Running);
  assert.doesNotMatch(html3, /data-copy-turn/);
  assert.doesNotMatch(html3, /data-fork-turn/);

  // Read-only subagent turns keep Copy but hide Fork.
  const htmlSub = ctx.turnHTML({ ...t1, agentParent: "chat-orig-1" });
  assert.match(htmlSub, /data-copy-turn="u-turn-1"/);
  assert.doesNotMatch(htmlSub, /data-fork-turn/);
});

test("Clicking Copy copies last assistant message and clicking Fork sends turnKey/turnId and opens fork", async () => {
  const { ctx, calls, sent, copied, opened, timers } = buildHarness("codex", { mode: "live", readOnly: false });
  const t1 = {
    key: "cx-turn-1",
    turnId: "turn-abc-1",
    status: "completed",
    items: [
      { k: "user", text: "Check files" },
      { k: "assistant", text: "Intermediate note." },
      { k: "assistant", text: "Exact final message to copy." },
    ],
  };
  const t2 = {
    key: "cx-turn-2",
    turnId: "turn-abc-2",
    status: "completed",
    items: [
      { k: "user", text: "Next" },
      { k: "assistant", text: "Turn 2 reply." },
    ],
  };
  ctx.S.turns = [t1, t2];

  const copyBtn = {
    dataset: { copyTurn: "cx-turn-1" },
    innerHTML: ctx.I.copy,
    isConnected: true,
    classList: {
      set: new Set(),
      add(c) { this.set.add(c); },
      remove(c) { this.set.delete(c); },
      contains(c) { return this.set.has(c); },
    },
    closest(sel) { return sel === "[data-copy-turn]" ? this : null; },
  };
  ctx.transcriptClick({ target: copyBtn });
  assert.deepEqual(copied, ["Exact final message to copy."]);
  assert.ok(copyBtn.classList.contains("copied"));
  assert.equal(copyBtn.innerHTML, ctx.I.check);
  assert.equal(timers.length, 1);
  timers[0].fn();
  assert.ok(!copyBtn.classList.contains("copied"));
  assert.equal(copyBtn.innerHTML, ctx.I.copy);

  const forkBtn = {
    dataset: { forkTurn: "cx-turn-1", forkTurnId: "turn-abc-1" },
    innerHTML: `${ctx.I.fork}<span>Fork</span>`,
    disabled: false,
    isConnected: true,
    classList: { contains: () => false },
    closest(sel) { return sel === "[data-fork-turn]" ? this : null; },
  };
  ctx.transcriptClick({ target: forkBtn });
  await new Promise((r) => setImmediate(r));
  assert.equal(calls.length, 1);
  assert.deepEqual(JSON.parse(JSON.stringify(calls[0])), {
    op: "fork",
    id: "chat-orig-1",
    provider: "codex",
    turnKey: "cx-turn-1",
    turnId: "turn-abc-1",
  });
  assert.deepEqual(JSON.parse(JSON.stringify(sent)), [{ op: "threads", provider: "codex" }]);
  assert.deepEqual(opened, [{ sid: "s1", id: "forked-thread-99", push: true }]);
});
