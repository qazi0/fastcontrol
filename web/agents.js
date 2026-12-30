"use strict";

const agentLists = new Map();
let agentView = null, agentListView = null, agentFrame = 0;

const agentListKey = (server, parent, provider = S.provider) => JSON.stringify([server, provider, parent]);
const PLACEHOLDER_AGENT_TEXT = new Set([
  "",
  "self",
  "worker",
  "subagent",
  "subsession",
  "agent",
  "new conversation",
  "new chat",
  "untitled",
]);

function cleanAgentText(value) {
  const raw = typeof cleanThreadText === "function" ? cleanThreadText(value) : String(value || "");
  return raw.replace(/\s+/g, " ").trim();
}
function isPlaceholderAgentText(value) {
  return PLACEHOLDER_AGENT_TEXT.has(cleanAgentText(value).toLowerCase());
}
function pickAgentText(...values) {
  for (const value of values) {
    const text = cleanAgentText(value);
    if (text && !isPlaceholderAgentText(text)) return text;
  }
  return "";
}
function agentLabel(agent) {
  if (!agent) return "Subsession";
  const name = cleanAgentText(agent.agentName);
  const role = cleanAgentText(agent.role || agent.workerRole || agent.rosterName);
  const displayTitle = cleanAgentText(agent.displayTitle);
  const title = cleanAgentText(agent.title);
  const pathBase = cleanAgentText(base(agent.agentPath));
  const preview = cleanAgentText(agent.preview);
  const activity = cleanAgentText(agent.activity);
  const lastMsg = cleanAgentText(agent.lastMsg);
  const picked = (agent.provider === "claude" || agent.provider === "antigravity" || agent.provider === "grok")
    ? pickAgentText(name, role, displayTitle, title, pathBase, preview, activity, lastMsg)
    : pickAgentText(pathBase, name, role, displayTitle, title, preview, activity, lastMsg);
  if (picked) return picked;
  if (agent.kind === "command") return "Background Command";
  return agent.id ? "Subsession " + String(agent.id).slice(0, 8) : "Subsession";
}
function agentDetail(agent, label = agentLabel(agent)) {
  if (!agent) return "";
  const labelKey = cleanAgentText(label).toLowerCase();
  for (const raw of [agent.activity, agent.lastMsg, agent.preview, agent.title]) {
    const text = cleanAgentText(raw);
    if (!text || isPlaceholderAgentText(text)) continue;
    if (text.toLowerCase() === labelKey) continue;
    return text;
  }
  return "";
}
function agentStateKey(agent) {
  return String(agent?.agentState || "").trim().toLowerCase();
}
function isAgentWaiting(agent) {
  if (!agent) return false;
  const st = agentStateKey(agent);
  return !!agent.attention || st === "waiting" || st === "queued" || st === "blocked" || st === "needs_input" || st === "pending";
}
function isAgentRunning(agent) {
  if (!agent || isAgentWaiting(agent)) return false;
  const st = agentStateKey(agent);
  return !!agent.running || st === "running" || st === "working" || st === "in_progress" || st === "inprogress" || st === "active";
}
function isAgentActive(agent) {
  return isAgentRunning(agent) || isAgentWaiting(agent);
}
function isAgentError(agent) {
  if (!agent || isAgentActive(agent)) return false;
  const st = agentStateKey(agent);
  return st === "failed" || st === "error" || st === "stopped" || st === "cancelled" || st === "killed" || st === "unavailable" || !!agent.lastErr;
}
function agentStatus(agent) {
  if (!agent) return "Done";
  const st = agentStateKey(agent);
  if (agent.attention || st === "blocked" || st === "needs_input") return "Needs You";
  if (st === "waiting") return "Waiting";
  if (st === "queued" || st === "pending") return "Queued";
  if (isAgentRunning(agent)) return "Working";
  if (st === "failed" || st === "error") return "Failed";
  if (st === "stopped" || st === "cancelled" || st === "killed") return "Stopped";
  if (st === "saved") return "Saved";
  if (st === "unavailable") return "Output Unavailable";
  if (agent.lastErr) return "Failed";
  return "Done";
}
function agentSortRank(agent) {
  if (isAgentRunning(agent)) return 0;
  if (isAgentWaiting(agent)) return 1;
  return 2;
}
function sortSubsessions(agents) {
  return [...(agents || [])].sort((a, b) => {
    const rankDiff = agentSortRank(a) - agentSortRank(b);
    if (rankDiff !== 0) return rankDiff;
    const recDiff = (Number(b.recency) || 0) - (Number(a.recency) || 0);
    if (recDiff !== 0) return recDiff;
    return agentLabel(a).localeCompare(agentLabel(b));
  });
}
function agentStatusBadgeHTML(agent, { showFinished = false } = {}) {
  const status = agentStatus(agent);
  if (isAgentRunning(agent)) {
    return `<span class="badge run"><span class="dot" aria-hidden="true"></span>${esc(status)}</span>`;
  }
  if (isAgentWaiting(agent)) {
    const cls = status === "Needs You" ? "badge need" : "badge wait";
    return `<span class="${cls}"><span class="dot" aria-hidden="true"></span>${esc(status)}</span>`;
  }
  if (isAgentError(agent)) {
    return `<span class="badge err">${esc(status)}</span>`;
  }
  if (agentStateKey(agent) === "saved") {
    return `<span class="agent-note">Saved</span>`;
  }
  return showFinished ? `<span class="agent-note">${esc(status)}</span>` : "";
}
function agentSkeletonRowsHTML(count = 3) {
  let html = "";
  for (let i = 0; i < count; i++) {
    html += '<div class="skel-row" aria-hidden="true"><span class="skel-ico"></span><span class="skel-lines"><span class="skel-line title"></span><span class="skel-line sub"></span></span><span class="skel-time"></span></div>';
  }
  return html;
}

async function readAgents(server, parent, force = false, provider = S.provider) {
  const prov = provider === "all" ? "codex" : provider;
  const key = agentListKey(server, parent, prov), c = conns.get(server);
  let entry = agentLists.get(key);
  if (!entry) { entry = { agents: [], at: 0, error: "", pending: null }; agentLists.set(key, entry); }
  if (!c?.ok || entry.pending || (!force && Date.now() - entry.at < 4000)) return entry.pending || entry;
  entry.pending = (async () => {
    try {
      const result = await c.call({ op: "agents", id: parent, provider: prov }, 15000);
      if (!result.ok) throw Error(result.msg || "Could Not Load Subsessions");
      entry.agents = result.agents || [];
      entry.error = "";
    } catch {
      entry.error = "Could Not Load Subsessions. Reconnect To This Computer And Try Again.";
    } finally {
      entry.at = Date.now();
      entry.pending = null;
    }
    return entry;
  })();
  return entry.pending;
}

function openAgentSheet({ server, parent, provider = S.provider, agent, listOpts = null, fromSwarm = false }) {
  if (!server || !agent?.id) return;
  const prov = provider === "all" ? (agent.provider || "codex") : provider;
  openSheet("agent", { server, parent, provider: prov, agent, listOpts, fromSwarm });
}

function openAgent(conversationId, opts = {}) {
  if (!conversationId) return;
  const server = opts.server || S.sid;
  const parent = opts.parent != null ? opts.parent : S.id;
  const provider = opts.provider || S.provider || "antigravity";
  const agent = {
    id: conversationId,
    parentId: parent,
    provider,
    agentName: opts.name || opts.agentName || "",
    rosterName: opts.name || opts.rosterName || "",
    role: opts.role || "",
    agentState: opts.state || opts.agentState || "",
    running: opts.state === "working" || !!opts.running,
    attention: opts.state === "needs_input" || !!opts.attention,
    activity: opts.activity || "",
    title: opts.title || "",
  };
  openAgentSheet({ server, parent, provider, agent, listOpts: opts.listOpts || null, fromSwarm: !!opts.fromSwarm });
}

window.readSubsessions = (server, parent, force = false, provider = S.provider) => readAgents(server, parent, force, provider);
window.peekSubsessions = (server, parent, provider = S.provider) => {
  const prov = provider === "all" ? "codex" : provider;
  return agentLists.get(agentListKey(server, parent, prov)) || null;
};
window.openAgentSheet = openAgentSheet;
window.openAgent = openAgent;
window.openSubsessionFromTree = (server, parent, id, provider = S.provider) => {
  const prov = provider === "all" ? "codex" : provider;
  const entry = agentLists.get(agentListKey(server, parent, prov));
  const agent = entry?.agents?.find(a => a.id === id) || { id, parentId: parent, provider: prov };
  openAgentSheet({ server, parent, provider: prov, agent, listOpts: null });
};
window.subsessionLabel = agentLabel;
window.subsessionDetail = agentDetail;
window.subsessionStatus = agentStatus;
window.isSubsessionRunning = isAgentRunning;
window.isSubsessionWaiting = isAgentWaiting;
window.isSubsessionActive = isAgentActive;
window.isSubsessionError = isAgentError;
window.sortSubsessions = sortSubsessions;
window.subsessionStatusBadgeHTML = agentStatusBadgeHTML;

function paintThreadAgentsButton(button, agents, hintCount = 0) {
  const total = agents.length || hintCount;
  if (!total) {
    button.classList.add("hidden");
    return;
  }
  const runningCount = agents.filter(isAgentRunning).length;
  const waitingCount = agents.filter(isAgentWaiting).length;
  const activeCount = runningCount + waitingCount;
  const liveDot = runningCount > 0
    ? '<span class="dot live-run" aria-hidden="true"></span>'
    : waitingCount > 0
      ? '<span class="dot live-wait" aria-hidden="true"></span>'
      : "";
  button.innerHTML = `${I.agent}${liveDot}`;
  button.classList.remove("hidden");
  button.setAttribute(
    "aria-label",
    activeCount > 0
      ? `Subsessions, ${activeCount} Active, ${total} Total`
      : `Subsessions, ${total} Total`
  );
}

window.refreshThreadAgents = async () => {
  const button = $("agents-btn");
  // The Swarm button already covers these workers; the chat menu still lists them.
  if (S.view !== "thread" || !S.id || window.threadHasSwarm?.()) { button.classList.add("hidden"); return; }
  const server = S.sid, parent = S.id, provider = S.provider;
  const cached = window.peekSubsessions(server, parent, provider);
  const threadInfo = typeof findThread === "function" ? findThread(server, parent, provider) : null;
  const hintCount = Number(threadInfo?.subagentCount) || 0;
  if (cached?.agents?.length || hintCount > 0) {
    paintThreadAgentsButton(button, cached?.agents || [], hintCount);
  }
  const entry = await readAgents(server, parent, false, provider);
  if (S.provider !== provider || S.sid !== server || S.id !== parent || S.view !== "thread") return;
  if (window.threadHasSwarm?.()) { button.classList.add("hidden"); return; }
  paintThreadAgentsButton(button, entry.agents, 0);
};
$("agents-btn").onclick = () => openSheet("agents", { server: S.sid, parent: S.id, provider: S.provider });

function agentRow(agent) {
  const label = agentLabel(agent);
  const detail = agentDetail(agent, label);
  const statusHTML = agentStatusBadgeHTML(agent, { showFinished: false });
  const whenHTML = agent.recency ? `<span class="agent-when">${ago(agent.recency)}</span>` : "";
  const showPath = !!agent.agentPath && agent.agentPath !== label && base(agent.agentPath) !== label;
  const previewHTML = (v) => (typeof renderPreviewInline === "function" ? renderPreviewInline(v) : esc(v));
  const subHTML = (statusHTML || detail)
    ? `<span class="agent-sub">${statusHTML}${detail ? `<span class="agent-preview">${previewHTML(detail)}</span>` : ""}</span>`
    : "";
  return `<button type="button" class="agent-row" data-open-agent="${esc(agent.id)}">${agent.kind === "command" ? I.term : I.agent}<span class="agent-copy"><span class="agent-row-head"><span class="agent-name">${previewHTML(label)}</span>${whenHTML}</span>${subHTML}${showPath ? `<span class="agent-path">${esc(agent.agentPath)}</span>` : ""}</span>${I.chev}</button>`;
}

function paintAgentList(opts, entry) {
  if (S.sheet !== "agents" || agentListView !== opts) return;
  const list = $("agent-list"), top = list.scrollTop;
  const focused = document.activeElement?.dataset.openAgent;
  if (entry.pending && !entry.at && !entry.agents.length) {
    list.innerHTML = `<div class="agent-group" role="status" aria-label="Loading Subsessions">${agentSkeletonRowsHTML(3)}</div>`;
    return;
  }
  const active = sortSubsessions(entry.agents.filter(isAgentActive));
  const finished = sortSubsessions(entry.agents.filter(a => !isAgentActive(a)));
  const section = (label, agents) => agents.length
    ? `<section class="agent-sec"><h3 class="agent-section"><span>${label}</span><span class="n">${agents.length}</span></h3><div class="agent-group">${agents.map(agentRow).join("")}</div></section>`
    : "";
  list.innerHTML = entry.error
    ? `<div class="empty"><p>${esc(entry.error)}</p><button type="button" class="btn" data-agent-refresh>Try Again</button></div>`
    : entry.agents.length
      ? section("Active", active) + section("Finished", finished)
      : '<div class="empty"><b>No Subsessions Yet</b>Subagents and swarm workers for this chat appear here.</div>';
  list.scrollTop = top;
  if (focused) list.querySelector(`[data-open-agent="${CSS.escape(focused)}"]`)?.focus({ preventScroll: true });
}
async function refreshAgentList(opts, force = false) {
  paintAgentList(opts, await readAgents(opts.server, opts.parent, force, opts.provider));
}

SHEETS.agents = (sh, opts) => {
  opts.provider ||= S.provider;
  agentListView = opts;
  const heading = opts.provider === "claude" ? "Background Work" : "Subsessions";
  sh.innerHTML = `<header class="diff-head"><button type="button" class="icon-btn" data-agent-back aria-label="Back">${svg('<path d="M15 5l-7 7 7 7"/>')}</button><h2>${heading}</h2><button type="button" class="icon-btn" data-agent-refresh aria-label="Refresh Subsessions">${svg('<path d="M20 8a8 8 0 10.2 7M20 3v5h-5"/>')}</button></header><main id="agent-list" class="scroll agent-list"><div class="agent-group" role="status" aria-label="Loading Subsessions">${agentSkeletonRowsHTML(3)}</div></main>`;
  sh.onclick = event => {
    if (event.target.closest("[data-agent-back]")) {
      if (opts.backAgent) openAgentSheet(opts.backAgent);
      else closeSheet();
      return;
    }
    if (event.target.closest("[data-agent-refresh]")) { refreshAgentList(opts, true); return; }
    const row = event.target.closest("[data-open-agent]");
    if (!row) return;
    const prov = opts.provider === "all" ? "codex" : opts.provider;
    const agent = agentLists.get(agentListKey(opts.server, opts.parent, prov))?.agents.find(a => a.id === row.dataset.openAgent);
    if (agent) openAgentSheet({ server: opts.server, parent: opts.parent, provider: prov, agent, listOpts: opts });
  };
  const cached = window.peekSubsessions(opts.server, opts.parent, opts.provider);
  if (cached?.at) paintAgentList(opts, cached);
  refreshAgentList(opts);
};

window.agentStepHTML = (item, turn, key) => `<div class="step" data-entry="${esc(key)}"><button type="button" class="step-h agent-link" data-agent-id="${esc(item.agentId || "")}" data-agent-path="${esc(item.agentPath || "")}" data-agent-parent="${esc(turn.agentParent || S.id)}" data-agent-provider="${esc(turn.agentProvider || S.provider)}">${item.agentKind === "command" ? I.term : I.agent}<span class="lbl">${item.agentKind === "command" ? "Background" : item.agentKind === "workflow" ? "Workflow" : "Subsession"} ${typeof renderPreviewInline === "function" ? renderPreviewInline(item.title || item.agentPath || "") : esc(item.title || item.agentPath || "")}</span>${I.chev}</button></div>`;
document.addEventListener("click", async event => {
  const button = event.target.closest("[data-agent-parent]");
  if (!button) return;
  const server = S.sid, parent = button.dataset.agentParent, provider = button.dataset.agentProvider || S.provider;
  const entry = await readAgents(server, parent, false, provider);
  if (!button.isConnected || S.sid !== server || S.provider !== provider) return;
  const matches = entry.agents.filter(a => button.dataset.agentId ? (a.id === button.dataset.agentId || a.agentId === button.dataset.agentId || a.toolId === button.dataset.agentId) : a.agentPath === button.dataset.agentPath);
  const listOpts = { server, parent, provider };
  if (agentView) listOpts.backAgent = { server: agentView.server, parent: agentView.parent, provider: agentView.provider, agent: agentView.info, listOpts: agentView.listOpts };
  if (matches.length === 1) openAgentSheet({ server, parent, provider, agent: matches[0], listOpts });
  else openSheet("agents", listOpts);
});

function paintAgentViewer(more = false, animate = true) {
  const view = agentView, root = $("agent-feed");
  if (!view || !root || S.sheet !== "agent") return;
  const place = (!view.stick || more) ? captureReadingPlace(root) : null;
  rememberTranscriptScroll(root);
  const existing = new Map([...root.querySelectorAll(":scope > .turn")].map(node => [node.dataset.key, node]));
  const nodes = [];
  if (view.meta?.hasOlder) {
    const older = document.createElement("button"); older.className = "load-earlier"; older.dataset.agentMore = "1"; older.textContent = "Load Earlier"; nodes.push(older);
  }
  for (const turn of view.turns) {
    const el = existing.get(turn.key) || document.createElement("div"); el.className = "turn"; el.dataset.key = turn.key;
    const items = (turn.items || []).map(item => item?.asks?.length ? { ...item, text: [item.text, ...item.asks.map(ask => `**${ask.title}**\n\n${(ask.options || []).map((option, i) => `- ${option}${ask.descriptions?.[i] ? ": " + ask.descriptions[i] : ""}`).join("\n")}`)].filter(Boolean).join("\n\n") } : item);
    renderTurn(el, { ...turn, items, key: "agent:" + view.id + ":" + turn.key, originalKey: turn.key, agentParent: view.id, agentProvider: view.provider }, animate && !!view.loaded && !more); nodes.push(el);
  }
  for (const request of view.meta?.requests || []) {
    const pInline = (v) => (typeof renderPreviewInline === "function" ? renderPreviewInline(v) : esc(v));
    const block = document.createElement("aside"); block.className = "agent-request"; block.dataset.entry = "agent:" + view.id + ":request:" + request.id;
    block.innerHTML = `<b>${pInline(request.title || "Waiting For Input In Parent Chat")}</b>${request.body ? `<pre>${esc(request.body)}</pre>` : ""}${(request.questions || []).map(question => `<div class="md">${md(question.question || "")}<ul>${(question.options || []).map(option => `<li>${pInline(option.label || option)}</li>`).join("")}</ul></div>`).join("")}`;
    nodes.push(block);
  }
  if (!nodes.length) { const empty = document.createElement("div"); empty.className = "empty"; empty.textContent = "No Messages Yet"; nodes.push(empty); }
  reconcileChildren(root, nodes);
  if (place) restoreReadingPlace(root, place);
  else if (view.stick) root.scrollTop = root.scrollHeight;
  restoreTranscriptScroll(root);
  queueImages(root);
  root.dataset.cwd = view.meta?.cwd || "";
  const titleEl = $("sheet")?.querySelector?.(".agent-head h2");
  if (titleEl && view.meta) {
    const merged = { ...view.info, ...view.meta };
    if (view.info?.rosterName) merged.agentName = view.info.rosterName;
    else if (!view.meta.agentName && view.info?.agentName) merged.agentName = view.info.agentName;
    const nextTitle = agentLabel(merged);
    if (nextTitle) titleEl.textContent = typeof stripInlineMarkdown === "function" ? stripInlineMarkdown(nextTitle) : nextTitle;
  }
  const connected = conns.get(view.server)?.ok;
  const waiting = !!view.meta?.requests?.length;
  const connObj = conns.get(view.server);
  const agentModels = connObj?.byProvider?.[view.provider]?.models?.models || (S.provider === view.provider ? connObj?.models?.models : null) || [];
  const modelText = view.meta?.model ? (typeof modelDisplayName === "function" ? modelDisplayName(view.meta.model, agentModels) : shortModel(view.meta.model)) : "";
  const effortKey = String(view.meta?.effort || "").trim().toLowerCase();
  const effortText = effortKey ? (typeof effortName === "function" ? effortName(effortKey) : ({ minimal: "Minimal", low: "Low", medium: "Medium", high: "High", xhigh: "Extra High", max: "Max", ultra: "Ultra", persistent: "Persistent" }[effortKey] || effortKey.replace(/(^|[\s-])\w/g, c => c.toUpperCase()))) : "";
  const statusObj = { running: view.meta?.running, attention: waiting, agentState: view.meta?.agentState };
  const statusLabel = connected ? (waiting ? "Waiting For Input In Parent Chat" : agentStatus(statusObj)) : "Offline";
  const statusClass = connected && isAgentRunning(statusObj) ? "agent-status-live" : connected && isAgentWaiting(statusObj) ? "agent-status-wait" : "";
  const safeEsc = typeof esc === "function" ? esc : (s) => String(s || "").replace(/[&<>"]/g, (ch) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[ch]));
  const statusParts = [
    modelText ? `<span>${safeEsc(modelText)}</span>` : "",
    effortText ? `<span>${safeEsc(effortText)}</span>` : "",
    statusLabel ? `<span${statusClass ? ` class="${statusClass}"` : ""}>${safeEsc(statusLabel)}</span>` : "",
  ].filter(Boolean);
  const statusEl = $("agent-status");
  if (statusEl) {
    if ("innerHTML" in statusEl) statusEl.innerHTML = statusParts.join("");
    else statusEl.textContent = [modelText, effortText, statusLabel].filter(Boolean).join(" ");
  }
  $("agent-working").classList.toggle("hidden", !connected || waiting || !isAgentRunning(statusObj));
  view.loaded = true;
}
window.agentIsFollowing = () => !!agentView?.stick;
window.refreshAgentTranscript = () => paintAgentViewer(false, false);
window.followAgentResponses = () => { const root = $("agent-feed"); if (root && agentView?.stick) root.scrollTop = root.scrollHeight; };
function dirtyAgentViewer() {
  if (!agentFrame) agentFrame = requestAnimationFrame(() => { agentFrame = 0; paintAgentViewer(); });
}
window.onAgentMessage = (connection, message, provider) => {
  const view = agentView;
  if (!view || provider !== view.provider || connection.s.id !== view.server || message.id !== view.id) return false;
  switch (message.t) {
    case "open": view.meta = message.meta; view.turns = message.turns || []; paintAgentViewer(message.more); return true;
    case "meta": view.meta = message.meta; dirtyAgentViewer(); return true;
    case "turn": { const index = view.turns.findIndex(t => t.key === message.turn.key); if (index >= 0) view.turns[index] = message.turn; else view.turns.push(message.turn); dirtyAgentViewer(); return true; }
    case "head": {
      const turn = view.turns.find(t => t.key === message.key);
      if (turn) {
        if (message.status !== undefined) turn.status = message.status;
        if (message.durationMs !== undefined) turn.durationMs = message.durationMs;
        if (message.error !== undefined || message.status !== undefined) turn.error = message.error;
        if (message.hasDiff != null) turn.hasDiff = message.hasDiff;
      }
      dirtyAgentViewer();
      return true;
    }
    case "item": { const turn = view.turns.find(t => t.key === message.key); if (turn) turn.items[message.idx] = message.item; dirtyAgentViewer(); return true; }
    default: return false;
  }
};
window.disposeAgentViewer = () => {
  if (!agentView) return;
  const isMainThread = S.id === agentView.id && S.sid === agentView.server && S.provider === agentView.provider;
  if (!isMainThread) conns.get(agentView.server)?.send({ op: "close", id: agentView.id, provider: agentView.provider });
  const root = $("agent-feed"); if (root) clearAudio(root);
  for (const key of responses.keys()) if (key.startsWith("agent:" + agentView.id + ":")) responses.delete(key);
  agentView = null; cancelAnimationFrame(agentFrame); agentFrame = 0;
};
window.reconnectAgentViewer = connection => {
  const view = agentView;
  if (view?.server === connection.s.id) connection.call({ op: "agentOpen", id: view.id, parent: view.parent, provider: view.provider }, 15000);
};
SHEETS.agent = async (sh, opts) => {
  window.disposeAgentViewer();
  const prov = opts.provider === "all" ? (opts.agent?.provider || "codex") : (opts.provider || S.provider);
  const view = agentView = { server: opts.server, parent: opts.parent, provider: prov, id: opts.agent.id, info: opts.agent, listOpts: opts.listOpts || null, meta: null, turns: [], stick: true };
  if (opts.agent.kind === "command") S.open.add("agent:" + view.id + ":background-output:output");
  const backLabel = view.listOpts ? "Back To Subsessions" : opts.fromSwarm ? "Back To Swarm" : "Back";
  const footerNote = opts.fromSwarm ? "Swarm Member" : "Managed By The Parent Chat";
  sh.innerHTML = `<header class="diff-head agent-head"><button type="button" class="icon-btn" data-agent-back aria-label="${backLabel}">${svg('<path d="M15 5l-7 7 7 7"/>')}</button><div class="head-text"><h2>${esc(agentLabel(opts.agent))}</h2><div class="h-sub" id="agent-status">Read Only</div></div><button type="button" class="icon-btn" data-agent-children aria-label="View Child Subsessions">${I.agent}</button></header><main id="agent-feed" class="scroll feed agent-feed"><div class="empty">${loadingHTML("Loading Subsession")}</div></main><div id="agent-working" class="agent-working hidden" role="status"><span class="thinking">Thinking</span></div><footer class="agent-footer">Read Only<span>${footerNote}</span></footer>`;
  const root = $("agent-feed");
  root.dataset.server = view.server; root.dataset.thread = view.id;
  bindTranscriptScroll(root, view);
  root.addEventListener("load", () => { if (view.stick) root.scrollTop = root.scrollHeight; }, true);
  root.addEventListener("click", event => {
    if (event.target.closest("[data-agent-more]")) { event.target.closest("[data-agent-more]").innerHTML = loadingHTML("Loading Earlier Messages"); conns.get(view.server)?.send({ op: "more", id: view.id, provider: view.provider }); return; }
    transcriptClick(event);
  });
  sh.onclick = event => {
    if (event.target.closest("[data-agent-back]")) {
      if (view.listOpts) openSheet("agents", view.listOpts);
      else closeSheet();
    } else if (event.target.closest("[data-agent-children]")) {
      openSheet("agents", { server: view.server, parent: view.id, provider: view.provider, backAgent: opts });
    }
  };
  const result = await conns.get(view.server)?.call({ op: "agentOpen", id: view.id, parent: view.parent, provider: view.provider }, 15000);
  if (agentView !== view || S.sheet !== "agent") return;
  if (!result?.ok) root.innerHTML = `<div class="empty"><b>Subsession Is Unavailable</b>${esc(result?.msg || "Reconnect To This Computer And Try Again")}</div>`;
};

setInterval(() => {
  if (document.hidden || S.covered) return;
  if (S.view === "thread") {
    const cached = S.sid && S.id ? window.peekSubsessions(S.sid, S.id, S.provider) : null;
    const subagentCount = cached?.agents?.length || 0;
    const hasActiveSubagent = !!cached?.agents?.some(isAgentActive);
    if (S.meta?.running || subagentCount > 0 || hasActiveSubagent) window.refreshThreadAgents();
  }
  if (agentView && (isAgentActive(agentView.meta) || ((S.view === "thread" || S.view === "swarm") && S.meta?.running))) {
    dirtyAgentViewer();
  }
  if (S.sheet === "agents" && agentListView) {
    const sheetCached = window.peekSubsessions(agentListView.server, agentListView.parent, agentListView.provider);
    const parentThread = typeof findThread === "function" ? findThread(agentListView.server, agentListView.parent, agentListView.provider) : null;
    const sheetActive = !!parentThread?.running || (S.view === "thread" && S.id === agentListView.parent && !!S.meta?.running) || !!sheetCached?.agents?.some(isAgentActive);
    if (sheetActive) refreshAgentList(agentListView);
  }
  if ((S.view === "home" || S.view === "project") && window.expandedTrees?.size) {
    let refreshed = 0;
    for (const treeKey of window.expandedTrees) {
      if (refreshed >= 4) break;
      const parts = treeKey.split(":");
      if (parts.length < 3) continue;
      const server = parts[0], prov = parts[1], parentId = parts.slice(2).join(":");
      const cached = window.peekSubsessions(server, parentId, prov);
      const parentThread = typeof findThread === "function" ? findThread(server, parentId, prov) : null;
      if (parentThread?.running || cached?.agents?.some(isAgentActive)) {
        refreshed++;
        readAgents(server, parentId, false, prov).then(() => {
          if (S.view === "home" || S.view === "project") scheduleRender();
        });
      }
    }
  }
}, 4000);
