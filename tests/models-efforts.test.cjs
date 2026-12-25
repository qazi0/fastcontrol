const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const root = path.join(__dirname, "..");
const appSource = fs.readFileSync(path.join(root, "web/app.js"), "utf8");
const newChatSource = fs.readFileSync(path.join(root, "web/new-chat.js"), "utf8");
const agentsSource = fs.readFileSync(path.join(root, "web/agents.js"), "utf8");
const cssSource = fs.readFileSync(path.join(root, "web/style.css"), "utf8");
const swSource = fs.readFileSync(path.join(root, "web/sw.js"), "utf8");

function makeClassList(initial = []) {
  const set = new Set(initial);
  return {
    add: (...names) => names.forEach((n) => n && set.add(n)),
    remove: (...names) => names.forEach((n) => set.delete(n)),
    toggle: (name, force) => {
      if (force === undefined) {
        if (set.has(name)) { set.delete(name); return false; }
        set.add(name); return true;
      }
      if (force) set.add(name); else set.delete(name);
      return !!force;
    },
    contains: (name) => set.has(name),
    toString: () => [...set].join(" "),
  };
}

function makeElement(tag = "div", id = "") {
  const attrs = {};
  return {
    tagName: tag.toUpperCase(),
    id,
    classList: makeClassList(),
    className: "",
    innerHTML: "",
    textContent: "",
    title: "",
    value: "",
    placeholder: "",
    disabled: false,
    dataset: {},
    style: { setProperty(k, v) { this[k] = v; } },
    scrollHeight: 24,
    scrollTop: 0,
    clientWidth: 320,
    offsetWidth: 52,
    setAttribute(k, v) { attrs[k] = String(v); },
    getAttribute(k) { return attrs[k] ?? null; },
    removeAttribute(k) { delete attrs[k]; },
    addEventListener() {},
    focus() {},
    setSelectionRange() {},
    querySelector() { return null; },
    querySelectorAll() { return []; },
    closest() { return null; },
    getBoundingClientRect() { return { left: 0, top: 0, width: 320, height: 72, bottom: 72 }; },
    setPointerCapture() {},
    hasPointerCapture() { return true; },
  };
}

function createComposerContext({ provider = "codex", models = [], byProvider = {}, meta = {} } = {}) {
  const els = {};
  for (const id of ["voice", "stop", "send", "perm-chip", "model-chip", "effort-btn", "input", "slash-menu", "composer"]) {
    els[id] = makeElement(id === "input" ? "textarea" : "button", id);
  }
  const sent = [];
  const applied = [];
  const gauges = [];
  const connection = {
    state: "on",
    ok: true,
    models: models ? { models } : null,
    byProvider,
    threads: [{ cwd: "/work/app" }],
    projects: [{ cwd: "/work/app" }],
    home: "/work",
    capabilities: { codex: true, claude: true, antigravity: true, grok: true },
    send(msg) { sent.push(msg); },
    call: async () => ({ ok: true }),
  };

  const ctx = vm.createContext({
    Map,
    Set,
    Math,
    JSON,
    Array,
    Number,
    Object,
    String,
    RegExp,
    Date,
    Native: null,
    I: { shield: "S", edit: "E", shieldok: "A", lock: "P", rocket: "F", gear: "G", down: "V", check: "C", close: "X" },
    S: {
      provider,
      sid: "m1",
      id: "t1",
      sheet: "effort",
      machine: "m1",
      servers: [{ id: "m1", name: "Studio", url: "http://127.0.0.1:8787" }],
      newAttach: [],
      meta: { running: false, ...meta },
      turns: [],
    },
    $: (id) => els[id] || makeElement("div", id),
    esc: (s) => String(s ?? ""),
    base: (p) => String(p || "").split("/").pop(),
    hostOf: (u) => u,
    ago: () => "1m",
    dur: () => "1s",
    conn: () => connection,
    conns: new Map([["m1", connection]]),
    serverName: () => "Studio",
    providerShortName: (p) => ({ codex: "Codex", claude: "Claude", antigravity: "Antigravity", grok: "Grok" }[p] || "Codex"),
    providerLogoSVG: (co) => `<svg data-co="${co}"></svg>`,
    loadingHTML: (s) => s,
    attHTML: () => "",
    attachmentBatches: new Map(),
    persistAttachmentBatches() {},
    store: { get: (_, d) => d, set() {} },
    gauge: (f) => { gauges.push(f); return `gauge(${f.toFixed(3)})`; },
    matchMedia: () => ({ matches: false }),
    innerHeight: 800,
    voiceState: { phase: "idle" },
    window: {},
    document: { activeElement: null },
    toast() {},
    nice: (s) => s,
    buzz() {},
    closeSheet() {},
    openSheet() {},
    setTimeout: (fn) => fn(),
    requestAnimationFrame: (fn) => fn(),
    mi: (act, _ico, name, d, side) => `<button data-act="${act}">${name}|${d || ""}|${side || ""}</button>`,
    applySettings: (ch, label) => applied.push({ ch, label }),
  });

  const rowStart = appSource.indexOf("function cleanThreadText(");
  const rowEnd = appSource.indexOf("function projectsOf(");
  const compStart = appSource.indexOf("const PERMS =");
  const compEnd = appSource.indexOf('$("perm-chip").onclick');
  const modelSheetStart = appSource.indexOf("  model(sh) {");
  const effortEnd = appSource.indexOf("  diff(sh) {", modelSheetStart);

  vm.runInContext(
    appSource.slice(rowStart, rowEnd) +
      "\n" +
      appSource.slice(compStart, compEnd) +
      "\nconst SHEETS = {\n" +
      appSource.slice(modelSheetStart, effortEnd) +
      "};\nglobalThis.SHEETS = SHEETS;\n" +
      newChatSource,
    ctx
  );

  return { ctx, els, sent, applied, gauges, connection };
}

test("gpt-6.3-astra supports 7 efforts (low..persistent) with ascending sort, labels, speedometer, and slider", () => {
  const astraModel = {
    slug: "gpt-6.3-astra",
    name: "GPT-6.3-Astra",
    efforts: ["persistent", "high", "low", "ultra", "xhigh", "medium", "max"],
    defaultEffort: "medium",
  };
  const { ctx, els, gauges, applied } = createComposerContext({
    provider: "codex",
    models: [astraModel],
    meta: { model: "gpt-6.3-astra", effort: "persistent" },
  });

  assert.deepEqual(
    Array.from(ctx.providerEfforts(astraModel, "codex")),
    ["low", "medium", "high", "xhigh", "max", "ultra", "persistent"]
  );
  assert.deepEqual(
    Array.from(ctx.sortEffortsAscending(["persistent", "ultra", "max", "xhigh", "high", "medium", "low", "minimal"])),
    ["minimal", "low", "medium", "high", "xhigh", "max", "ultra", "persistent"]
  );

  // effortName trims and lowercases input and formats all levels including persistent.
  assert.equal(ctx.effortName("  PERSISTENT "), "Persistent");
  assert.equal(ctx.effortName(" Ultra "), "Ultra");
  assert.equal(ctx.effortName("XHIGH"), "Extra High");
  assert.equal(ctx.effortName("minimal"), "Minimal");
  assert.equal(ctx.effortName("   "), "Default");

  // Speedometer traverses all 7 stops monotonically from 0 (low) to 1 (persistent).
  const expectedEfforts = ["low", "medium", "high", "xhigh", "max", "ultra", "persistent"];
  for (const eff of expectedEfforts) {
    ctx.S.meta = { ...ctx.S.meta, effort: eff };
    ctx.renderComposer();
  }
  assert.deepEqual(
    gauges.map((g) => Number(g.toFixed(2))),
    [0, 0.17, 0.33, 0.5, 0.67, 0.83, 1]
  );
  assert.equal(els["effort-btn"].getAttribute("aria-label"), "Intelligence: Persistent");

  // SHEETS.effort walks all 7 stops and commits Persistent cleanly.
  ctx.S.meta = { ...ctx.S.meta, effort: "low" };
  const track = makeElement("div", "eo-track");
  const fill = makeElement("div");
  const knob = makeElement("div");
  const levelOut = makeElement("b", "eo-level");
  const dots = Array.from({ length: 7 }, () => makeElement("span"));
  track.querySelector = (sel) => ({ ".eo-fill": fill, ".eo-knob": knob }[sel] || null);
  track.querySelectorAll = () => dots;
  const effortSheet = makeElement("div", "sheet");
  effortSheet.querySelector = (sel) => ({ "#eo-track": track, "#eo-level": levelOut }[sel] || null);
  ctx.SHEETS.effort(effortSheet);
  const labels = [levelOut.textContent];
  for (let i = 0; i < 6; i++) {
    track.onkeydown({ key: "ArrowRight", preventDefault() {} });
    labels.push(levelOut.textContent);
  }
  assert.deepEqual(labels, ["Low", "Medium", "High", "Extra High", "Max", "Ultra", "Persistent"]);
  track.onkeydown({ key: "Enter" });
  assert.deepEqual(JSON.parse(JSON.stringify(applied[0])), {
    ch: { effort: "persistent" },
    label: "Intelligence: Persistent",
  });
});

test("Active effort is never pinned to index 0 before catalog loads or when missing from model efforts, and empty efforts never draw a full gauge", () => {
  // 1. Before catalog loads on Codex with persistent active: uses full fallback and gauge is 1.0 (not 0).
  const preLoad = createComposerContext({
    provider: "codex",
    models: [],
    meta: { model: "gpt-6.3-astra", effort: "persistent" },
  });
  preLoad.ctx.renderComposer();
  assert.equal(preLoad.gauges.at(-1), 1);
  assert.equal(preLoad.els["effort-btn"].getAttribute("aria-label"), "Intelligence: Persistent");

  // SHEETS.effort before catalog loads also starts at Persistent (index 6), not Low (index 0).
  const track = makeElement("div", "eo-track");
  const fill = makeElement("div");
  const knob = makeElement("div");
  const levelOut = makeElement("b", "eo-level");
  const dots = Array.from({ length: 7 }, () => makeElement("span"));
  track.querySelector = (sel) => ({ ".eo-fill": fill, ".eo-knob": knob }[sel] || null);
  track.querySelectorAll = () => dots;
  const effortSheet = makeElement("div", "sheet");
  effortSheet.querySelector = (sel) => ({ "#eo-track": track, "#eo-level": levelOut }[sel] || null);
  preLoad.ctx.SHEETS.effort(effortSheet);
  assert.equal(levelOut.textContent, "Persistent");
  assert.equal(track.getAttribute("aria-valuenow"), "6");

  // 2. Active effort missing from provider fallback before catalog loads (e.g. Antigravity with max):
  // included sorted into effective efforts instead of pinning to index 0 (Default).
  const agPreLoad = createComposerContext({
    provider: "antigravity",
    models: [],
    meta: { model: "gemini-helium", effort: "max" },
  });
  agPreLoad.ctx.renderComposer();
  assert.equal(agPreLoad.gauges.at(-1), 1);

  const agTrack = makeElement("div", "eo-track");
  const agFill = makeElement("div");
  const agKnob = makeElement("div");
  const agLevel = makeElement("b", "eo-level");
  const agDots = Array.from({ length: 6 }, () => makeElement("span"));
  agTrack.querySelector = (sel) => ({ ".eo-fill": agFill, ".eo-knob": agKnob }[sel] || null);
  agTrack.querySelectorAll = () => agDots;
  const agSheet = makeElement("div", "sheet");
  agSheet.querySelector = (sel) => ({ "#eo-track": agTrack, "#eo-level": agLevel }[sel] || null);
  agPreLoad.ctx.SHEETS.effort(agSheet);
  assert.equal(agLevel.textContent, "Max");
  assert.equal(agTrack.getAttribute("aria-valuenow"), "5");

  // 3. Active effort missing from a loaded model's efforts list (e.g. persistent on stale list):
  // included sorted instead of pinning to Low.
  const staleCatalog = createComposerContext({
    provider: "codex",
    models: [{ slug: "gpt-6.3-astra", name: "GPT-6.3-Astra", efforts: ["low", "medium", "high", "xhigh"] }],
    meta: { model: "gpt-6.3-astra", effort: "persistent" },
  });
  staleCatalog.ctx.renderComposer();
  assert.equal(staleCatalog.gauges.at(-1), 1);

  // 4. Model with empty efforts (automatic): gauge is 0, never 100% full.
  const autoModel = createComposerContext({
    provider: "antigravity",
    models: [{ slug: "gemini-pro-orchestrator", name: "Orchestrator (Carbon)", efforts: [] }],
    meta: { model: "gemini-pro-orchestrator", effort: "" },
  });
  autoModel.ctx.renderComposer();
  assert.equal(autoModel.gauges.at(-1), 0);
});

test("Claude opus-5-6, sonnet-5-6, and fable-5-2 are never shadowed by default alias in badges, composer, or sheets", () => {
  const claudeModels = [
    { slug: "default", resolved: "claude-opus-5-6", name: "Default (recommended)", efforts: ["low", "medium", "high", "xhigh", "max"] },
    { slug: "opus", resolved: "claude-opus-5-6", name: "Opus", efforts: ["low", "medium", "high", "xhigh", "max"] },
    { slug: "fable", resolved: "claude-fable-5-2", name: "Fable", efforts: ["low", "medium", "high", "xhigh", "max"] },
    { slug: "sonnet", resolved: "claude-sonnet-5-6", name: "Sonnet", efforts: ["low", "medium", "high", "xhigh", "max"] },
    { slug: "haiku", resolved: "claude-haiku-5-5", name: "Haiku", efforts: ["low", "medium", "high", "xhigh", "max"] },
  ];
  const { ctx, els } = createComposerContext({
    provider: "claude",
    models: claudeModels,
    byProvider: { claude: { models: { models: claudeModels } } },
    meta: { model: "claude-opus-5-6", effort: "max" },
  });

  assert.equal(ctx.findModel("claude-opus-5-6", claudeModels).slug, "opus");
  assert.equal(ctx.findModel("claude-sonnet-5-6", claudeModels).slug, "sonnet");
  assert.equal(ctx.findModel("claude-fable-5-2", claudeModels).slug, "fable");
  assert.equal(ctx.findModel("default", claudeModels).slug, "default");

  assert.equal(ctx.modelDisplayName("claude-opus-5-6", claudeModels), "Opus 5.6");
  assert.equal(ctx.modelDisplayName("claude-sonnet-5-6", claudeModels), "Sonnet 5.6");
  assert.equal(ctx.modelDisplayName("claude-fable-5-2", claudeModels), "Fable 5.2");

  // Composer chip displays Opus 5.6, never Default (recommended).
  ctx.renderComposer();
  assert.equal(els["model-chip"].title, "Opus 5.6");
  assert.doesNotMatch(els["model-chip"].innerHTML, /Default/);

  // Model sheet checks Opus 5.6 row, not Default row.
  const modelSheet = makeElement("div", "sheet");
  ctx.SHEETS.model(modelSheet);
  assert.match(modelSheet.innerHTML, /data-act="m:default">Default \(recommended\)\|\|<\/button>/);
  assert.match(modelSheet.innerHTML, /data-act="m:opus">Opus 5\.6\|\|C<\/button>/);

  // Thread row badge shows Opus 5.6 with Claude company icon.
  const badge = ctx.threadModelBadge({ sid: "m1", model: "claude-opus-5-6" }, "claude");
  assert.match(badge, /title="Opus 5\.6"/);
  assert.match(badge, /data-co="claude"/);
  assert.doesNotMatch(badge, /Default/);
});

test("shortModel and sessionModelLabel handle [1m], -thinking, -max, -YYYYMMDD, mid-string versions, and raw lowercase slugs", () => {
  const { ctx } = createComposerContext();

  assert.equal(ctx.shortModel("claude-opus-5-6"), "Opus 5.6");
  assert.equal(ctx.shortModel("claude-opus-5-6[1m]"), "Opus 5.6");
  assert.equal(ctx.shortModel("claude-fable-5-2[1m]"), "Fable 5.2");
  assert.equal(ctx.shortModel("claude-fable-5-2-thinking"), "Fable 5.2 Thinking");
  assert.equal(ctx.shortModel("claude-opus-5-6-max"), "Opus 5.6 Max");
  assert.equal(ctx.shortModel("claude-opus-5-6-20261201"), "Opus 5.6");
  assert.equal(ctx.shortModel("claude-opus-5-6-20261201[1m]"), "Opus 5.6");
  assert.equal(ctx.shortModel("gpt-6.3-astra"), "6.3 Astra");
  assert.equal(ctx.shortModel("gpt-6.3-astra-20261201"), "6.3 Astra");
  assert.equal(ctx.shortModel("gemini-helium"), "Gemini Helium");
  assert.equal(ctx.shortModel("gemini-3-5-pro"), "Gemini 3.5 Pro");
  assert.equal(ctx.shortModel("gemini-3.8-flash"), "Gemini 3.8 Flash");
  assert.equal(ctx.shortModel("gpt-oss-120b-medium"), "GPT OSS 120B Medium");
  assert.equal(ctx.shortModel("grok-4.7-build-fast"), "Grok 4.7 Fast");

  assert.equal(ctx.sessionModelLabel({ slug: "gpt-6.3-astra", name: "gpt-6.3-astra" }), "6.3 Astra");
  assert.equal(ctx.sessionModelLabel({ slug: "gpt-6.3-astra", name: "GPT-6.3-Astra" }), "GPT-6.3-Astra");
  assert.equal(ctx.sessionModelLabel({ slug: "claude-opus-5-6", name: "claude-opus-5-6" }), "Opus 5.6");
});

test("modelCompanyKey recognizes Claude, Gemini/Antigravity, and OpenAI codenames without false positives", () => {
  const { ctx } = createComposerContext();

  // Claude codenames
  assert.equal(ctx.modelCompanyKey("fable", "codex"), "claude");
  assert.equal(ctx.modelCompanyKey("claude-fable-5-2", "codex"), "claude");
  assert.equal(ctx.modelCompanyKey("mythos", "codex"), "claude");
  assert.equal(ctx.modelCompanyKey("mythos-5", "codex"), "claude");

  // Gemini / Antigravity codenames
  assert.equal(ctx.modelCompanyKey("helium", "codex"), "antigravity");
  assert.equal(ctx.modelCompanyKey("gemini-helium-high", "codex"), "antigravity");
  assert.equal(ctx.modelCompanyKey("hydrogen", "codex"), "antigravity");
  assert.equal(ctx.modelCompanyKey("neon", "codex"), "antigravity");
  assert.equal(ctx.modelCompanyKey("carbon", "codex"), "antigravity");
  assert.equal(ctx.modelCompanyKey("orchestrator", "codex"), "antigravity");
  assert.equal(ctx.modelCompanyKey("Orchestrator (Neon)", "codex"), "antigravity");

  // OpenAI / Codex codenames
  assert.equal(ctx.modelCompanyKey("astra", "claude"), "codex");
  assert.equal(ctx.modelCompanyKey("gpt-6.3-astra", "claude"), "codex");
  assert.equal(ctx.modelCompanyKey("sol", "claude"), "codex");
  assert.equal(ctx.modelCompanyKey("6.2-sol", "claude"), "codex");
  assert.equal(ctx.modelCompanyKey("luna", "claude"), "codex");
  assert.equal(ctx.modelCompanyKey("terra", "claude"), "codex");

  // Word-boundary check: "sol" inside "console-model" should not misclassify as Codex when provider is grok.
  assert.equal(ctx.modelCompanyKey("console-model", "grok"), "grok");
});

test("threadModelBadge isolates provider catalogs in All Agents view", () => {
  const codexModels = [
    { slug: "shared-slug", name: "Codex Polluted Name" },
    { slug: "gpt-6.3-astra", name: "GPT-6.3-Astra" },
  ];
  const claudeModels = [
    { slug: "opus", resolved: "claude-opus-5-6", name: "Opus" },
  ];

  // In All Agents view, conn.models holds codex models, while claude has no byProvider entry for shared-slug.
  const { ctx } = createComposerContext({
    provider: "all",
    models: codexModels,
    byProvider: {
      claude: { models: { models: claudeModels } },
    },
  });

  // Thread belongs to grok (no byProvider.grok catalog): must NOT pull codexModels from c.models.
  const grokBadge = ctx.threadModelBadge({ sid: "m1", model: "shared-slug" }, "grok");
  assert.doesNotMatch(grokBadge, /Codex Polluted Name/);
  assert.match(grokBadge, /title="Shared Slug"/);

  // Thread belongs to claude: uses byProvider.claude catalog.
  const claudeBadge = ctx.threadModelBadge({ sid: "m1", model: "claude-opus-5-6" }, "claude");
  assert.match(claudeBadge, /title="Opus 5\.6"/);

  // In single-provider view (S.provider === prov), fallback to c.models is permitted.
  ctx.S.provider = "codex";
  const codexBadge = ctx.threadModelBadge({ sid: "m1", model: "gpt-6.3-astra" }, "codex");
  assert.match(codexBadge, /title="GPT-6\.3-Astra"/);
});

test("Responsive effort label CSS, sw cache v33, and zero em/en dashes guardrail", () => {
  assert.match(cssSource, /\.eo-label\s*\{[^}]*font-size:\s*clamp\(20px,\s*6vw,\s*26px\);/);
  assert.match(swSource, /const CACHE = "fastcontrol-v33";/);
  assert.doesNotMatch(appSource, /const EFFORT_D\s*=/);

  const selfSource = fs.readFileSync(__filename, "utf8");
  for (const [name, text] of [
    ["web/app.js", appSource],
    ["web/new-chat.js", newChatSource],
    ["web/agents.js", agentsSource],
    ["web/style.css", cssSource],
    ["web/sw.js", swSource],
    ["tests/models-efforts.test.cjs", selfSource],
  ]) {
    assert.equal(text.includes("\u2014"), false, `${name} must not contain em dashes`);
    assert.equal(text.includes("\u2013"), false, `${name} must not contain en dashes`);
  }
});
