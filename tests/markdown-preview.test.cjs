const { test } = require("node:test");
const assert = require("node:assert/strict");
const vm = require("node:vm");
const fs = require("node:fs");

const appSource = fs.readFileSync("web/app.js", "utf8");
const messagesSource = fs.readFileSync("web/messages.js", "utf8");
const styleSource = fs.readFileSync("web/style.css", "utf8");
const typesSource = fs.readFileSync("include/types.h", "utf8");
const cmakeSource = fs.readFileSync("CMakeLists.txt", "utf8");

function buildRenderer() {
  const esc = (s) =>
    String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
  const ctx = vm.createContext({
    S: { sid: "m1", view: "home", provider: "codex", agentFilter: "all", machine: "m1", servers: [{ id: "m1", name: "Work Mac" }], open: new Set() },
    I: { download: "<svg></svg>", chev: ">", think: "<svg></svg>", globe: "<svg></svg>", agent: "<svg></svg>", warn: "<svg></svg>", plug: "<svg></svg>", term: "<svg></svg>", edit: "<svg></svg>" },
    esc,
    base: (s) => String(s || "").split(/[\\/]/).filter(Boolean).pop() || "",
    svg: (d) => `<svg>${d}</svg>`,
    ago: () => "1m",
    dur: (ms) => `${ms}ms`,
    serverName: () => "Work Mac",
    providerShortName: () => "Codex",
    providerLogoSVG: () => "",
    shortModel: (m) => m,
    conns: new Map(),
    firstLine: (s) => String(s || "").split("\n")[0],
    outputLines: (s) => esc(s),
    diffLines: (s) => esc(s),
    stepFilePath: (s) => s,
    imagesHTML: () => "",
    audioHTMLs: () => "",
    imageHTML: (p, a) => `<img alt="${esc(a)}" data-path="${esc(p)}">`,
    audioHTML: (p, a) => `<audio data-path="${esc(p)}" aria-label="${esc(a)}"></audio>`,
    window: {},
    Date,
  });
  vm.runInContext(messagesSource, ctx);
  const cleanStart = appSource.indexOf("function cleanThreadText(");
  const cleanEnd = appSource.indexOf("function projectsOf(", cleanStart);
  const audioStart = appSource.indexOf("function audioPath(");
  const audioEnd = appSource.indexOf('document.addEventListener("click", async event => {', audioStart);
  const mdStart = appSource.indexOf("function md(");
  const mdEnd = appSource.indexOf("// ------------------------------------------------------------- thread meta", mdStart);
  const stepStart = appSource.indexOf("function stepHTML(");
  const stepEnd = appSource.indexOf("function turnHTML(", stepStart);
  vm.runInContext(
    appSource.slice(cleanStart, cleanEnd) +
      "\n" +
      appSource.slice(audioStart, audioEnd) +
      "\n" +
      appSource.slice(mdStart, mdEnd) +
      "\n" +
      appSource.slice(stepStart, stepEnd),
    ctx
  );
  return ctx;
}

function stripCodeTags(html) {
  return html.replace(/<pre>[\s\S]*?<\/pre>/g, "").replace(/<code>[\s\S]*?<\/code>/g, "");
}

test("md() renders bold across punctuation, Unicode, code, links, nested stars, and typos", () => {
  const r = buildRenderer();
  assert.match(r.md("**Note:**"), /<b>Note:<\/b>/);
  assert.match(r.md("**foo (bar)**"), /<b>foo \(bar\)<\/b>/);
  assert.match(r.md('**("foo")**'), /<b>\(&quot;foo&quot;\)<\/b>/);
  assert.match(r.md("**foo**:"), /<b>foo<\/b>:/);
  assert.match(r.md("**Resume cafe** and **中文粗体**"), /<b>Resume cafe<\/b> and <b>中文粗体<\/b>/);
  assert.match(r.md("**`fastcontrol`**"), /<b><code>fastcontrol<\/code><\/b>/);
  assert.match(r.md("**`src/*.c` fixed**"), /<b><code>src\/\*\.c<\/code> fixed<\/b>/);
  assert.match(r.md("**[Link](https://example.com)**"), /<b><a href="https:\/\/example\.com" target="_blank" rel="noopener">Link<\/a><\/b>/);
  assert.match(r.md("[**Link**](https://example.com)"), /<a href="https:\/\/example\.com" target="_blank" rel="noopener"><b>Link<\/b><\/a>/);
  assert.match(r.md("[**`fastcontrol`**](https://example.com)"), /<a href="https:\/\/example\.com" target="_blank" rel="noopener"><b><code>fastcontrol<\/code><\/b><\/a>/);
  assert.match(r.md("**[Docs](https://example.com/a*b*c)**"), /<b><a href="https:\/\/example\.com\/a\*b\*c" target="_blank" rel="noopener">Docs<\/a><\/b>/);
  assert.match(r.md("**a * b**"), /<b>a \* b<\/b>/);
  assert.match(r.md("***bold italic***"), /<b><i>bold italic<\/i><\/b>/);
  assert.match(r.md("**bold with *italic* inside**"), /<b>bold with <i>italic<\/i> inside<\/b>/);
  assert.match(r.md("***bold* and more**"), /<b><i>bold<\/i> and more<\/b>/);
  assert.match(r.md("**more and *italic***"), /<b>more and <i>italic<\/i><\/b>/);
  assert.match(r.md("**Note: **details"), /<b>Note:<\/b> details/);
  assert.match(r.md("** Note:**"), /<b>Note:<\/b>/);
  assert.match(r.md("__bold__ and This is __done__."), /<b>bold<\/b> and This is <b>done<\/b>\./);
  assert.equal(r.md("fix __init__.py"), '<p><span class="prose-line">fix __init__.py</span></p>');
});

test("md() renders bold in headings H1-H6, lists, blockquotes, alerts, tables, wrapped lines, and live streaming", () => {
  const r = buildRenderer();

  assert.match(r.md("# **Title**\n##### **Sub Five**\n###### **Sub Six**"), /<h1><b>Title<\/b><\/h1><h4><b>Sub Five<\/b><\/h4><h4><b>Sub Six<\/b><\/h4>/);

  const listHtml = r.md("- **First** item\n- **Wrapped\n  bold** item\n1. **Ordered** item");
  assert.match(listHtml, /<li><b>First<\/b> item<\/li>/);
  assert.match(listHtml, /<li><b>Wrapped<\/b><br><b>bold<\/b> item<\/li>/);
  assert.match(listHtml, /<ol><li><b>Ordered<\/b> item<\/li><\/ol>/);
  assert.doesNotMatch(stripCodeTags(listHtml), /\*\*/);

  const quoteHtml = r.md("> [!NOTE]\n> **Important** detail\n> spans **two\n> lines** cleanly.");
  assert.match(quoteHtml, /md-alert-note/);
  assert.match(quoteHtml, /<b>Important<\/b>/);
  assert.match(quoteHtml, /<b>two<\/b><\/span><span class="prose-line"><b>lines<\/b> cleanly\./);
  assert.doesNotMatch(stripCodeTags(quoteHtml), /\*\*/);

  const tableHtml = r.md("| **Name** | **Status:** |\n| --- | --- |\n| **`web/app.js`** | **Done** |");
  assert.match(tableHtml, /<th scope="col"><b>Name<\/b><\/th>/);
  assert.match(tableHtml, /<th scope="col"><b>Status:<\/b><\/th>/);
  assert.match(tableHtml, /<td><b><code>web\/app\.js<\/code><\/b><\/td>/);
  assert.match(tableHtml, /<td><b>Done<\/b><\/td>/);
  assert.doesNotMatch(stripCodeTags(tableHtml), /\*\*/);

  const wrappedPara = r.md("This is **bold across\ntwo soft-wrapped\nlines** here.");
  assert.match(wrappedPara, /This is <b>bold across<\/b>/);
  assert.match(wrappedPara, /<b>two soft-wrapped<\/b>/);
  assert.match(wrappedPara, /<b>lines<\/b> here\./);
  assert.doesNotMatch(stripCodeTags(wrappedPara), /\*\*/);

  // Streaming prefix sweep must never flash literal ** outside code spans.
  const streamed = "**Summary:** Updated `src/*.c` and **verified** `**kwargs` cleanly.";
  for (let n = 1; n <= streamed.length; n++) {
    const html = r.md(streamed.slice(0, n), { streaming: true });
    assert.doesNotMatch(stripCodeTags(html), /\*\*/, `prefix ${n}: ${streamed.slice(0, n)} => ${html}`);
  }

  // Unclosed or orphaned ** in finished text is stripped without breaking math.
  assert.doesNotMatch(stripCodeTags(r.md("**Unclosed heading\nNext line")), /\*\*/);
  assert.doesNotMatch(stripCodeTags(r.md("Finished summary**")), /\*\*/);
});

test("md() preserves literal ** in fenced code, inline code, and math, and escapes XSS payloads", () => {
  const r = buildRenderer();

  const fenced = r.md("```python\ndef f(**kwargs):\n    return 2**8\n```");
  assert.match(fenced, /<pre><button class="copy">Copy<\/button><code>def f\(\*\*kwargs\):\n    return 2\*\*8<\/code><\/pre>/);
  assert.doesNotMatch(fenced, /<b>/);

  assert.match(r.md("Use `**kwargs` and `2**8` and ``a `**b**` c``."), /<code>\*\*kwargs<\/code> and <code>2\*\*8<\/code> and <code>a `\*\*b\*\*` c<\/code>/);
  assert.doesNotMatch(r.md("Use `**kwargs` and `2**8`."), /<b>/);

  assert.equal(r.md("Value is 2**8 and 2**8 + 2**16 and x**2 + y**2 and 2 ** 8"), '<p><span class="prose-line">Value is 2**8 and 2**8 + 2**16 and x**2 + y**2 and 2 ** 8</span></p>');

  const xss = r.md('**<img onerror=alert(1)>** and **"><script>alert(1)</script>**');
  assert.doesNotMatch(xss, /<img|<script/);
  assert.match(xss, /<b>&lt;img onerror=alert\(1\)&gt;<\/b>/);
  assert.match(xss, /<b>&quot;&gt;&lt;script&gt;alert\(1\)&lt;\/script&gt;<\/b>/);
});

test("renderPreviewInline() and stripInlineMarkdown() handle bold, truncation, code, math, and XSS", () => {
  const r = buildRenderer();

  assert.equal(r.renderPreviewInline("**Summary:** **foo (bar)** and __done__."), "<strong>Summary:</strong> <strong>foo (bar)</strong> and <strong>done</strong>.");
  assert.equal(r.renderPreviewInline("**`fastcontrol`** fixed"), "<strong><code>fastcontrol</code></strong> fixed");
  assert.equal(r.renderPreviewInline("***Important*** update"), "<strong><em>Important</em></strong> update");
  assert.equal(r.renderPreviewInline("**a * b**"), "<strong>a * b</strong>");
  assert.equal(r.renderPreviewInline("fix __init__.py"), "fix __init__.py");
  assert.equal(r.renderPreviewInline("2**8 + 2**16 and 2 ** 8"), "2**8 + 2**16 and 2 ** 8");
  assert.equal(r.renderPreviewInline("Check `**kwargs` usage"), "Check <code>**kwargs</code> usage");

  // Truncated / orphaned ** at start or end of clipped previews never leak.
  assert.equal(r.renderPreviewInline("**Summary: fixed the Mac build..."), "Summary: fixed the Mac build...");
  assert.equal(r.renderPreviewInline("...fixed the Mac build**"), "...fixed the Mac build");
  assert.equal(r.renderPreviewInline("Hello **"), "Hello ");
  assert.equal(r.renderPreviewInline("**"), "");
  assert.equal(r.renderPreviewInline("***Clipped heading..."), "Clipped heading...");

  // XSS-proof: HTML escaped before <strong> injection.
  const xssPreview = r.renderPreviewInline("**<img onerror=alert(1)>**");
  assert.equal(xssPreview, "<strong>&lt;img onerror=alert(1)&gt;</strong>");
  assert.doesNotMatch(xssPreview, /<img/);

  // Plain-text stripping for headers, toasts, and Notifications.
  assert.equal(r.stripInlineMarkdown("**Release v0.8.0:** fixed **all** bugs"), "Release v0.8.0: fixed all bugs");
  assert.equal(r.stripInlineMarkdown("**Truncated title..."), "Truncated title...");
  assert.equal(r.stripInlineMarkdown("Check `**kwargs` and 2**8 in __init__.py"), "Check `**kwargs` and 2**8 in __init__.py");

  // threadRow renders <strong> in title, lastMsg, and lastErr with zero leaked **.
  const row = r.threadRow({
    id: "t1",
    sid: "m1",
    provider: "codex",
    title: "**Release** Prep",
    lastMsg: "**Summary:** Fixed the build...",
    recency: Date.now(),
  });
  assert.match(row, /<div class="t"><strong>Release<\/strong> Prep<\/div>/);
  assert.match(row, /<span class="msg"><strong>Summary:<\/strong> Fixed the build\.\.\.<\/span>/);
  assert.doesNotMatch(stripCodeTags(row), /\*\*/);

  const errRow = r.threadRow({
    id: "t2",
    sid: "m1",
    provider: "codex",
    title: "**Unclosed title",
    lastErr: "**Error:** timed out**",
    recency: Date.now(),
  });
  assert.match(errRow, /<div class="t">Unclosed title<\/div>/);
  assert.match(errRow, /<span class="msg err"><strong>Error:<\/strong> timed out<\/span>/);
  assert.doesNotMatch(stripCodeTags(errRow), /\*\*/);

  // stepHTML reasoning headers strip/render bold cleanly even when streaming unclosed **.
  const reason1 = r.stepHTML({ k: "reasoning", text: "**Checking `src/*.c` files**\nDetails here" }, { key: "k1" }, "k1:0", false);
  assert.match(reason1, /Checking <code>src\/\*\.c<\/code> files/);
  assert.doesNotMatch(stripCodeTags(reason1), /\*\*/);

  const reason2 = r.stepHTML({ k: "reasoning", text: "**Streaming unclosed thought..." }, { key: "k1" }, "k1:1", true);
  assert.match(reason2, /Streaming unclosed thought\.\.\./);
  assert.doesNotMatch(stripCodeTags(reason2), /\*\*/);
});

test("version constants sync to 0.8.0 and Settings About section follows DESIGN.md", () => {
  assert.match(typesSource, /#define RELAY_VERSION_STR "0\.8\.0"/);
  assert.match(cmakeSource, /project\(fastcontrol VERSION 0\.8\.0 LANGUAGES C\)/);

  const renderMacs = (nativeBridge) => {
    const ctx = vm.createContext({
      Native: nativeBridge,
      S: { servers: [], sheet: "macs", connectionID: "" },
      conns: new Map(),
      URL,
      Date,
      encodeURIComponent,
      esc: (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c])),
      hostOf: (u) => new URL(u).hostname,
      loadingHTML: (lbl) => lbl,
      mi: (act, ico, title, sub) => `<button data-act="${act}">${title}|${sub}</button>`,
      I: { trash: "", chev: "<svg class=\"chev\"></svg>", plug: "", copy: "", gear: "", download: "" },
      recoveryChoices: () => [],
      recoveryJobs: new Map(),
      serverName: () => "Mac",
      document: { querySelectorAll: () => [] },
    });
    const statusStart = appSource.indexOf("function computerStatus(");
    const statusEnd = appSource.indexOf("const CONNECT_TIMEOUT_MS", statusStart);
    const sheetStart = appSource.indexOf("  macs(sh) {");
    const sheetEnd = appSource.indexOf("// ------------------------------------------------------- Android intents --", sheetStart);
    vm.runInContext(
      appSource.slice(statusStart, statusEnd) +
        "\nconst sheets = {\n" +
        appSource.slice(sheetStart, sheetEnd) +
        "\nglobalThis.sheets = sheets;",
      ctx
    );
    const sh = { innerHTML: "", querySelector: () => ({ dataset: {} }) };
    ctx.sheets.macs(sh);
    return sh.innerHTML;
  };

  // Fallback when running in web browser (Native === null).
  const webHtml = renderMacs(null);
  assert.match(webHtml, /<h3>About<\/h3>/);
  assert.match(webHtml, /FastControl<span class="d">v0\.8\.0<\/span>/);
  assert.match(webHtml, /<a class="mi about-link" href="https:\/\/github\.com\/qazi0\/fastcontrol" target="_blank" rel="noopener noreferrer">[\s\S]*GitHub<span class="d">github\.com\/qazi0\/fastcontrol<\/span>[\s\S]*<\/a>/);

  // Dynamic Native.appVersion() normalized to single v prefix.
  const nativeHtml = renderMacs({ appVersion: () => "0.8.0" });
  assert.match(nativeHtml, /FastControl<span class="d">v0\.8\.0<\/span>/);
  const prefixedHtml = renderMacs({ appVersion: () => "v0.8.0" });
  assert.match(prefixedHtml, /FastControl<span class="d">v0\.8\.0<\/span>/);
  assert.doesNotMatch(prefixedHtml, /vv0\.8\.0/);

  // Guardrails: Ubuntu ships only 400, 500, 700 (never 600 or 650), zero em/en dashes.
  assert.doesNotMatch(styleSource, /font-weight:\s*(?:600|650)\b/);
  for (const file of [
    "web/app.js",
    "web/panel.js",
    "web/organization.js",
    "web/agents.js",
    "web/swarm.js",
    "web/style.css",
    "include/types.h",
    "CMakeLists.txt",
    "tests/markdown-preview.test.cjs",
  ]) {
    const content = fs.readFileSync(file, "utf8");
    assert.ok(!/[\u2013\u2014]/.test(content), `${file} must not contain em or en dashes`);
  }
});
