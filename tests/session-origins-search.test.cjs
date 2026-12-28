const test = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");

const root = path.join(__dirname, "..");
const htmlSource = fs.readFileSync(path.join(root, "web/index.html"), "utf8");
const cssSource = fs.readFileSync(path.join(root, "web/style.css"), "utf8");
const appSource = fs.readFileSync(path.join(root, "web/app.js"), "utf8");
const orgSource = fs.readFileSync(path.join(root, "web/organization.js"), "utf8");
const agentsSource = fs.readFileSync(path.join(root, "web/agents.js"), "utf8");

test("Home separates user vs collapsed CLI And Automated, supports All Agents, descending projects, and collapsible subsessions", () => {
  assert.match(appSource, /const HOME_PROJECTS_LIMIT = 3;/);
  assert.match(appSource, /if \(provider === "all"\) return "All Agents";/);
  assert.match(appSource, /CLI And Automated/);
  assert.match(appSource, /op:\s*"search"/);
  assert.match(appSource, /if \(!ms \|\| ms < 946684800000\) return "";/);
  assert.match(appSource, /function threadModelBadge\(/);
  assert.match(appSource, /function sessionDiffStats\(/);
  assert.match(appSource, /function renderChangesChip\(/);
  assert.match(htmlSource, /id="changes-chip"/);
  assert.match(cssSource, /\.composer-bar \.changes-chip/);
  assert.match(cssSource, /\.row-model\s*\{/);
  assert.match(cssSource, /\.tree-toggle\s*\{/);
  assert.match(orgSource, /window\.expandedTrees/);
  assert.match(orgSource, /window\.handleTreeInteraction/);
  assert.match(orgSource, /data-tree-toggle=/);
  assert.match(agentsSource, /isPlaceholderAgentText/);
  assert.match(agentsSource, /window\.readSubsessions/);
  const swarmSource = fs.readFileSync(path.join(root, "web/swarm.js"), "utf8");
  assert.match(swarmSource, /op:\s*"swarm"/);
  // Guardrail: zero em or en dashes in modified web files.
  for (const [name, src] of [["index.html", htmlSource], ["style.css", cssSource], ["app.js", appSource], ["organization.js", orgSource], ["agents.js", agentsSource], ["swarm.js", swarmSource]]) {
    assert.ok(!/[\u2013\u2014]/.test(src), `unexpected em/en dash in ${name}`);
  }
});
