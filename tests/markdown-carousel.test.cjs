const { test } = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const root = path.join(__dirname, "..");
const appSource = fs.readFileSync(path.join(root, "web/app.js"), "utf8");
const msgSource = fs.readFileSync(path.join(root, "web/messages.js"), "utf8");
const docSource = fs.readFileSync(path.join(root, "web/documents.js"), "utf8");

function createMdHarness(serverBase = "http://192.168.1.110:8787") {
  const ctx = vm.createContext({
    Map, Set, Array, Date, Math, JSON, Number, String, Object, RegExp, Error, URL, URLSearchParams,
    S: { sid: "dev-mac" },
    conns: new Map([["dev-mac", { base: serverBase, s: { id: "dev-mac", token: "tok" } }]]),
    Native: null,
    I: { download: "<svg>dl</svg>" },
    svg: (d) => `<svg class="ico" viewBox="0 0 24 24">${d}</svg>`,
    esc: (s) => String(s ?? "").replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;").replace(/"/g, "&quot;"),
    base: (p) => String(p || "").split(/[\\/]/).pop() || "",
    document: { addEventListener() {} },
    feed: { addEventListener() {} },
    IntersectionObserver: class { observe() {} unobserve() {} disconnect() {} },
    SHEETS: {},
  });
  ctx.window = ctx;
  vm.runInContext(msgSource, ctx);
  const docResStart = docSource.indexOf("window.resolveDocumentPath");
  const docResEnd = docSource.indexOf("async function readMarkdownDocument");
  vm.runInContext(docSource.slice(docResStart, docResEnd), ctx);

  const imgStart = appSource.indexOf("function imageSrc(");
  const mdEnd = appSource.indexOf("// ------------------------------------------------------------- thread meta --");
  vm.runInContext(appSource.slice(imgStart, mdEnd) + "\nglobalThis.md = md; globalThis.imageHTML = imageHTML; globalThis.loadRelayImage = loadRelayImage;", ctx);
  return ctx;
}

test("md() renders 4-backtick carousel blocks with PNG and animated WebP slides instead of 0` placeholders", () => {
  const h = createMdHarness();
  const sample = [
    "# Harkat Showcase",
    "",
    "> [!NOTE]",
    "> Direct APK download",
    "> `12.98 MB` | `154 ms` cold start",
    "",
    "````carousel",
    "![Today Dashboard Dark](/Users/siraj/brain/v4_07_today_dark.png)",
    "<!-- slide -->",
    "![Today Dashboard Light](/Users/siraj/brain/v4_24_today_light.png)",
    "<!-- slide -->",
    "![360 Breathing Loop](/Users/siraj/brain/diaphragmatic_360_breathing.webp)",
    "````",
    "",
    "````carousel",
    "![Preview Image](/Users/siraj/brain/shot.gif)",
    "<!-- slide -->",
    "```python",
    "print('nested 3-backtick code inside 4-backtick carousel')",
    "```",
    "````",
  ].join("\r\n");

  const html = h.md(sample, { server: "dev-mac", directory: "/Users/siraj/brain" });

  // Never leaks dangling backtick placeholders like 0` or 1`.
  assert.doesNotMatch(html, /\b0`|\b1`/);
  assert.doesNotMatch(html, /\[!NOTE\]/);

  // Alert blockquote renders cleanly.
  assert.match(html, /class="md-alert md-alert-note"/);
  assert.match(html, /<div class="md-alert-title">Note<\/div>/);
  assert.match(html, /Direct APK download/);

  // First carousel renders 3 slides with counter and 44x44 Prev/Next controls.
  assert.match(html, /data-carousel-count="3"/);
  assert.match(html, /<span class="md-carousel-count">1 \/ 3<\/span>/);
  assert.match(html, /data-relay-image="\/Users\/siraj\/brain\/v4_07_today_dark\.png"/);
  assert.match(html, /data-relay-image="\/Users\/siraj\/brain\/v4_24_today_light\.png"/);
  assert.match(html, /data-relay-image="\/Users\/siraj\/brain\/diaphragmatic_360_breathing\.webp"/);
  assert.match(html, /<figcaption class="md-carousel-cap">360 Breathing Loop<\/figcaption>/);

  // Second carousel preserves nested 3-backtick code block inside slide 2 alongside GIF slide 1.
  assert.match(html, /data-carousel-count="2"/);
  assert.match(html, /data-relay-image="\/Users\/siraj\/brain\/shot\.gif"/);
  assert.match(html, /<pre><button class="copy">Copy<\/button><code>print\('nested 3-backtick code inside 4-backtick carousel'\)<\/code><\/pre>/);
});

test("imageHTML() supports both Unix and Windows local paths for relay image loading", () => {
  const h = createMdHarness();
  const winHtml = h.imageHTML("C:\\Users\\siraj\\shots\\demo.webp", "Windows Shot", "dev-mac");
  assert.match(winHtml, /data-relay-image="C:\\Users\\siraj\\shots\\demo\.webp"/);
  assert.match(winHtml, /data-server="dev-mac"/);

  const relMd = h.md("![Relative Shot](final_showcase/demo.webp)", { server: "dev-mac", directory: "/Users/siraj/brain" });
  assert.match(relMd, /data-relay-image="\/Users\/siraj\/brain\/final_showcase\/demo\.webp"/);
});

test("loadRelayImage() tolerates img.decode() rejection on animated WebP/GIF once onload succeeds", async () => {
  const ctx = vm.createContext({
    Map, Set, Array, Date, Math, JSON, Number, String, Object, RegExp, Error, Promise, AbortController,
    setTimeout, clearTimeout,
    URL: { createObjectURL: () => "blob:anim-webp", revokeObjectURL() {} },
    fetch: async () => ({ ok: true, blob: async () => ({ size: 71000, type: "image/webp" }) }),
    S: { sid: "dev-mac" },
    conns: new Map([["dev-mac", { base: "http://192.168.1.110:8787", s: { id: "dev-mac", token: "tok" } }]]),
    Native: null,
    I: { download: "" },
    svg: () => "",
    esc: (s) => String(s ?? ""),
    base: (p) => String(p || "").split("/").pop(),
    document: { addEventListener() {}, createElement: () => ({}) },
    feed: { addEventListener() {} },
    IntersectionObserver: class { observe() {} unobserve() {} disconnect() {} },
  });
  ctx.window = ctx;
  const start = appSource.indexOf("const imageCache = new Map()");
  const end = appSource.indexOf("// Markdown:");
  vm.runInContext(appSource.slice(start, end) + "\nglobalThis.loadRelayImage = loadRelayImage;", ctx);

  const attrs = {};
  const button = {
    disabled: true,
    dataset: {},
    classList: { remove() {}, add() {} },
    querySelector: () => null,
    setAttribute(k, v) { attrs[k] = v; },
  };
  const listeners = {};
  const img = {
    isConnected: true,
    hidden: false,
    complete: false,
    naturalWidth: 0,
    dataset: { server: "dev-mac", relayImage: "/Users/siraj/brain/loop.webp" },
    addEventListener(ev, fn) { listeners[ev] = fn; },
    removeEventListener(ev) { delete listeners[ev]; },
    closest: (sel) => (sel === ".image-preview" ? button : null),
    decode: () => Promise.reject(new Error("EncodingError: animated webp")),
  };
  Object.defineProperty(img, "src", {
    get() { return this._src || ""; },
    set(v) {
      this._src = v;
      this.complete = true;
      this.naturalWidth = 640;
      if (listeners.load) listeners.load();
    },
  });

  await ctx.loadRelayImage(img);
  assert.equal(button.disabled, false);
  assert.equal(button.dataset.image, "blob:anim-webp");
  assert.equal(img.hidden, false);
  assert.equal(attrs["aria-label"], "Open Image");
});

test("md() converts sidecar://swarm links into clickable Swarm UI buttons handled by transcriptClick", () => {
  const h = createMdHarness();
  const html = h.md("Monitor progress: [Open the Swarm UI](sidecar://swarm/swarm_board/?auto_open=false)");
  assert.match(html, /<button type="button" class="link-btn swarm-inline-open" data-open-swarm="sidecar:\/\/swarm\/swarm_board\/\?auto_open=false">Open the Swarm UI<\/button>/);
  assert.doesNotMatch(html, /<code title="sidecar:\/\/swarm/);

  const calls = [];
  const clickCtx = vm.createContext({
    S: { sid: "dev-mac", id: "conv-123", provider: "antigravity", turns: [], open: new Set() },
    window: { openSwarm: (...args) => calls.push(args) },
  });
  const clickStart = appSource.indexOf("function transcriptClick(e)");
  const clickEnd = appSource.indexOf("feed.addEventListener(\"click\", transcriptClick);");
  vm.runInContext(appSource.slice(clickStart, clickEnd), clickCtx);

  const btn = { closest: (sel) => (sel === "[data-open-swarm]" ? btn : null) };
  clickCtx.transcriptClick({ target: btn });
  assert.deepEqual(calls, [["dev-mac", "conv-123", true, "antigravity"]]);
});
