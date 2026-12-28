"use strict";

// Native Antigravity Swarm view: Overview, Roster, Board, and live steering.

const SWARM_TABS = ["overview", "roster", "board"];
const SWARM_BOARD_LIMIT = 60;
const SWARM_POST_COLLAPSE_LEN = 420;
const SWARM_POLL_ACTIVE_MS = 2500;
const SWARM_POLL_IDLE_MS = 8000;

const SWARM_ICON_SVG = '<svg class="ico" viewBox="0 0 24 24" aria-hidden="true"><circle cx="12" cy="5.5" r="2.5"/><circle cx="6" cy="17.5" r="2.5"/><circle cx="18" cy="17.5" r="2.5"/><path d="M10.8 7.7L7.2 15.3M13.2 7.7l3.6 7.6M8.5 17.5h7"/></svg>';

const swarmCache = new Map(); // server:threadId -> { data, at, pending }
const swarmState = {
  server: "",
  threadId: "",
  provider: "antigravity",
  tab: "overview",
  data: null,
  loading: false,
  loadingEarlier: false,
  sending: false,
  error: "",
  target: "coordinator",
  pickerOpen: false,
  expandedPosts: new Set(),
  tabScroll: { overview: 0, roster: 0, board: 0 },
  pollTimer: 0,
  followUpTimer: 0,
  requestGen: 0,
  lastRenderKey: "",
};

function swarmCacheKey(server, threadId) {
  return `${server}:${threadId}`;
}

function parseSwarmTimeMs(value) {
  if (value == null || value === "") return 0;
  if (typeof value === "number" && Number.isFinite(value)) {
    return value > 0 && value < 1e12 ? value * 1000 : value;
  }
  const str = String(value).trim();
  if (!str) return 0;
  if (/^\d+$/.test(str)) {
    const num = Number(str);
    return num > 0 && num < 1e12 ? num * 1000 : num;
  }
  const parsed = Date.parse(str);
  return Number.isFinite(parsed) ? parsed : 0;
}

function normalizeSwarmMember(raw) {
  const state = String(raw?.state || "").trim().toLowerCase();
  const role = String(raw?.role || "").trim().toLowerCase();
  const name = String(raw?.name || "").trim();
  const killed = Boolean(raw?.killed || state === "killed");
  return {
    name,
    conversationId: String(raw?.conversationId || "").trim(),
    role,
    model: String(raw?.model || "").trim(),
    state: killed ? "killed" : (state || "waiting"),
    activity: String(raw?.activity || "").replace(/\s+/g, " ").trim(),
    workspaceMode: String(raw?.workspaceMode || "").trim(),
    wakeMode: String(raw?.wakeMode || "").trim(),
    unread: Math.max(0, Number(raw?.unread) || 0),
    lastReadSeq: Number(raw?.lastReadSeq) || 0,
    killed,
  };
}

function normalizeSwarmPost(raw) {
  const screenshots = Array.isArray(raw?.screenshots)
    ? raw.screenshots
        .map((item) => typeof item === "string"
          ? { path: item.trim(), caption: "" }
          : { path: String(item?.path || "").trim(), caption: String(item?.caption || "").trim() })
        .filter((item) => item.path)
    : [];
  const mentions = Array.isArray(raw?.mentions)
    ? raw.mentions.map((m) => String(m || "").replace(/^@+/, "").trim()).filter(Boolean)
    : [];
  return {
    seq: Number(raw?.seq) || 0,
    agent: String(raw?.agent || "coordinator").trim(),
    text: String(raw?.text || ""),
    time: raw?.time ?? "",
    timeMs: parseSwarmTimeMs(raw?.time),
    kind: String(raw?.kind || "").trim().toLowerCase(),
    mentions,
    screenshots,
  };
}

function normalizeSwarmSnapshot(res) {
  const rawPlan = res?.plan && typeof res.plan === "object" ? res.plan : null;
  const goal = rawPlan?.goal && typeof rawPlan.goal === "object"
    ? {
        title: String(rawPlan.goal.title || "").trim(),
        line: String(rawPlan.goal.line || "").trim(),
      }
    : null;
  const tasks = rawPlan?.tasks && typeof rawPlan.tasks === "object" ? rawPlan.tasks : {};
  const threads = Array.isArray(rawPlan?.threads)
    ? rawPlan.threads.map((th, idx) => ({
        id: String(th?.id || `group-${idx + 1}`),
        title: String(th?.title || "").trim(),
        goal: String(th?.goal || "").trim(),
        tasks: Array.isArray(th?.tasks) ? th.tasks : [],
      }))
    : [];
  const members = Array.isArray(res?.members)
    ? res.members.map(normalizeSwarmMember).filter((m) => m.name || m.conversationId)
    : [];
  const board = Array.isArray(res?.board)
    ? res.board.map(normalizeSwarmPost).sort((a, b) => a.seq - b.seq)
    : [];
  return {
    hasSwarm: Boolean(res?.hasSwarm),
    swarmId: String(res?.swarmId || "").trim(),
    title: String(res?.title || "").trim(),
    createdAt: res?.createdAt ?? "",
    headSeq: Number(res?.headSeq) || (board.length ? board[board.length - 1].seq : 0),
    hasEarlier: Boolean(res?.hasEarlier),
    plan: (goal || Object.keys(tasks).length || threads.length)
      ? { goal, tasks, threads }
      : null,
    members,
    board,
  };
}

function mergeSwarmSnapshots(prev, incoming, { isEarlier = false } = {}) {
  if (!prev) return incoming;
  const bySeq = new Map();
  for (const post of prev.board || []) bySeq.set(post.seq, post);
  for (const post of incoming.board || []) bySeq.set(post.seq, post);
  const mergedBoard = [...bySeq.values()].sort((a, b) => a.seq - b.seq);

  const prevMinSeq = prev.board?.length ? prev.board[0].seq : Infinity;
  const inMinSeq = incoming.board?.length ? incoming.board[0].seq : Infinity;
  let hasEarlier = incoming.hasEarlier;
  if (!isEarlier && prevMinSeq < inMinSeq) {
    hasEarlier = Boolean(prev.hasEarlier);
  }

  if (isEarlier) {
    return {
      ...prev,
      hasEarlier: Boolean(incoming.hasEarlier),
      board: mergedBoard,
    };
  }
  return {
    ...incoming,
    hasEarlier,
    board: mergedBoard,
  };
}

function isMemberWorking(m) {
  return !!m && !m.killed && m.state === "working";
}
function isMemberNeedsInput(m) {
  return !!m && !m.killed && m.state === "needs_input";
}
function isMemberError(m) {
  return !!m && !m.killed && m.state === "error";
}
function isMemberObserver(m) {
  if (!m || m.killed) return false;
  if (m.role === "monitor" || m.role === "narrator" || m.role === "observer") return true;
  return /^(monitor|narrator)(?:[-_]\d+)?$/i.test(m.name);
}

function workingMemberCount(data) {
  if (!data?.members?.length) return 0;
  let count = 0;
  for (const m of data.members) if (isMemberWorking(m)) count++;
  return count;
}

function formatSwarmModel(rawModel, server = swarmState.server) {
  const raw = String(rawModel || "").trim();
  if (!raw) return "";
  const c = conns.get(server);
  const agyModels = c?.byProvider?.antigravity?.models?.models || (S.provider === "antigravity" ? c?.models?.models : null) || [];
  let label = raw;
  if (typeof findModel === "function" && agyModels.length) {
    const matched = findModel(raw, agyModels);
    if (matched) label = typeof modelDisplayName === "function" ? modelDisplayName(raw, agyModels) : (matched.name || raw);
  }
  if (label === raw && /^[a-z0-9._/-]+$/i.test(raw) && raw === raw.toLowerCase() && typeof shortModel === "function") {
    label = shortModel(raw);
  }
  label = label
    .replace(/^Gemini\s+/i, "")
    .replace(/^4\s+(?=[A-Za-z])/, "")
    .replace(/\bXhigh\b/g, "XHigh")
    .replace(/\s*\(([^)]+)\)\s*/g, " $1 ")
    .replace(/\s+/g, " ")
    .trim();
  return label || raw;
}

function readSwarmTabFromHash() {
  const match = String(location.hash || "").match(/^#swarm=(overview|roster|board)$/);
  return match ? match[1] : "";
}

function writeSwarmTabHash(tab) {
  if (S.view !== "swarm") return;
  const nextState = {
    ...(history.state || {}),
    view: "swarm",
    sid: swarmState.server,
    id: swarmState.threadId,
    provider: swarmState.provider,
    tab,
  };
  try {
    history.replaceState(nextState, "", location.pathname + location.search + "#swarm=" + tab);
  } catch {
    try { history.replaceState(nextState, ""); } catch {}
  }
}

// ------------------------------------------------ Thread Header Discovery --

function paintSwarmButton(button, workingCount = 0) {
  if (!button) return;
  const liveDot = workingCount > 0 ? '<span class="dot live-run" aria-hidden="true"></span>' : "";
  button.innerHTML = `${liveDot}${SWARM_ICON_SVG}`;
  button.classList.remove("hidden");
  button.setAttribute(
    "aria-label",
    workingCount > 0 ? `Swarm, ${workingCount} Working` : "Swarm"
  );
}

window.refreshThreadSwarm = async () => {
  const button = $("swarm-btn");
  if (!button) return;
  if (S.view !== "thread" || !S.id || !S.sid) {
    button.classList.add("hidden");
    return;
  }
  const server = S.sid;
  const threadId = S.id;
  const provider = S.provider;
  const threadInfo = typeof findThread === "function" ? findThread(server, threadId, provider) : null;
  const cacheEntry = swarmCache.get(swarmCacheKey(server, threadId));
  const hasSwarm = Boolean(S.meta?.hasSwarm || threadInfo?.hasSwarm || cacheEntry?.data?.hasSwarm);

  if (!hasSwarm) {
    button.classList.add("hidden");
    return;
  }

  const cachedWorking = cacheEntry?.data
    ? workingMemberCount(cacheEntry.data)
    : (Number(S.meta?.swarmWorking || threadInfo?.swarmWorking) || 0);
  paintSwarmButton(button, cachedWorking);

  const c = conns.get(server);
  if (!c?.ok) return;
  const stale = !cacheEntry || (!cacheEntry.pending && Date.now() - cacheEntry.at > 15000);
  if (!stale) return;

  const entry = cacheEntry || { data: null, at: 0, pending: null };
  swarmCache.set(swarmCacheKey(server, threadId), entry);
  entry.pending = c.call({ op: "swarm", provider: "antigravity", id: threadId, limit: SWARM_BOARD_LIMIT }, 15000)
    .then((res) => {
      if (res?.ok) {
        entry.data = normalizeSwarmSnapshot(res);
        entry.at = Date.now();
      }
      return entry;
    })
    .catch(() => entry)
    .finally(() => {
      entry.pending = null;
      if (S.view === "thread" && S.sid === server && S.id === threadId && entry.data?.hasSwarm) {
        paintSwarmButton($("swarm-btn"), workingMemberCount(entry.data));
      }
    });
};

// --------------------------------------------------- Smart Zero-Waste Poll --

function stopSwarmPoll() {
  if (swarmState.pollTimer) {
    clearTimeout(swarmState.pollTimer);
    swarmState.pollTimer = 0;
  }
  if (swarmState.followUpTimer) {
    clearTimeout(swarmState.followUpTimer);
    swarmState.followUpTimer = 0;
  }
}

function scheduleSwarmPoll() {
  if (swarmState.pollTimer) {
    clearTimeout(swarmState.pollTimer);
    swarmState.pollTimer = 0;
  }
  if (S.view !== "swarm") return;
  if (document.visibilityState !== "visible") return;
  if (!swarmState.server || !swarmState.threadId) return;
  const delay = workingMemberCount(swarmState.data) > 0 ? SWARM_POLL_ACTIVE_MS : SWARM_POLL_IDLE_MS;
  swarmState.pollTimer = setTimeout(async () => {
    swarmState.pollTimer = 0;
    if (S.view !== "swarm" || document.visibilityState !== "visible") return;
    await fetchSwarm({ silent: true });
    scheduleSwarmPoll();
  }, delay);
}

// ----------------------------------------------------------- RPC Fetching --

async function fetchSwarm({ silent = false, beforeSeq = null, force = false } = {}) {
  const server = swarmState.server;
  const threadId = swarmState.threadId;
  if (!server || !threadId) return;
  const c = conns.get(server);
  if (!c?.ok) {
    if (!swarmState.data) {
      swarmState.loading = false;
      swarmState.error = "Computer is offline. Reconnect to view this swarm.";
      renderSwarmView();
    }
    return;
  }

  const isEarlier = typeof beforeSeq === "number" && beforeSeq > 0;
  const gen = ++swarmState.requestGen;
  if (isEarlier) {
    swarmState.loadingEarlier = true;
  } else if (!silent || !swarmState.data) {
    swarmState.loading = !swarmState.data;
  }
  const refreshBtn = $("swarm-refresh");
  if (!silent && refreshBtn) refreshBtn.classList.add("spinning");
  if (!silent && !isEarlier && !swarmState.data) renderSwarmView();

  const payload = { op: "swarm", provider: "antigravity", id: threadId, limit: SWARM_BOARD_LIMIT };
  if (isEarlier) payload.beforeSeq = beforeSeq;

  let res;
  try {
    res = await c.call(payload, 15000);
  } catch {
    res = { ok: false, msg: "Could not load swarm" };
  }

  if (refreshBtn) refreshBtn.classList.remove("spinning");
  if (swarmState.server !== server || swarmState.threadId !== threadId) return;
  if (!isEarlier && gen < swarmState.requestGen && !force) return;

  swarmState.loading = false;
  swarmState.loadingEarlier = false;

  if (!res?.ok) {
    swarmState.error = res?.msg || "Could not load swarm data.";
    renderSwarmView();
    return;
  }

  const incoming = normalizeSwarmSnapshot(res);
  const bodyEl = $("swarm-body");
  const prevScrollHeight = isEarlier && bodyEl ? bodyEl.scrollHeight : 0;
  const prevScrollTop = isEarlier && bodyEl ? bodyEl.scrollTop : 0;
  const stickBoardBottom = !isEarlier && swarmState.tab === "board" && bodyEl
    ? (bodyEl.scrollHeight - bodyEl.scrollTop - bodyEl.clientHeight <= 36)
    : false;

  swarmState.data = mergeSwarmSnapshots(swarmState.data, incoming, { isEarlier });
  swarmState.error = "";
  swarmCache.set(swarmCacheKey(server, threadId), {
    data: swarmState.data,
    at: Date.now(),
    pending: null,
  });

  renderSwarmView({ preservePrepend: isEarlier ? { prevScrollHeight, prevScrollTop } : null, stickBoardBottom });

  if (S.view === "swarm" && document.visibilityState === "visible") {
    scheduleSwarmPoll();
  }
}

// ------------------------------------------------------ View Open / Close --

window.openSwarm = (server, threadId, push = true, provider = "antigravity", requestedTab = "") => {
  if (!server || !threadId) return;
  if (!conns.has(server)) {
    toast("That Computer Is No Longer Paired");
    return;
  }
  const sameSwarm = swarmState.server === server && swarmState.threadId === threadId;
  const initialTab = SWARM_TABS.includes(requestedTab)
    ? requestedTab
    : (sameSwarm && SWARM_TABS.includes(swarmState.tab))
      ? swarmState.tab
      : (readSwarmTabFromHash() || "overview");

  if (push && typeof pushNavSnapshot === "function") pushNavSnapshot();

  swarmState.server = server;
  swarmState.threadId = threadId;
  swarmState.provider = provider || "antigravity";
  swarmState.tab = initialTab;
  S.swarmTab = initialTab;
  swarmState.error = "";
  swarmState.loadingEarlier = false;
  swarmState.pickerOpen = false;
  if (!sameSwarm) {
    swarmState.expandedPosts.clear();
    swarmState.tabScroll = { overview: 0, roster: 0, board: 0 };
    swarmState.target = "coordinator";
    swarmState.lastRenderKey = "";
    const inputEl = $("swarm-input");
    if (inputEl) { inputEl.value = ""; autosizeSwarmInput(); }
  }

  const cached = swarmCache.get(swarmCacheKey(server, threadId));
  swarmState.data = cached?.data || null;
  swarmState.loading = !swarmState.data;

  if (push) {
    const entry = { view: "swarm", sid: server, id: threadId, provider: swarmState.provider, tab: initialTab };
    try { history.pushState(entry, "", location.pathname + location.search + "#swarm=" + initialTab); }
    catch { history.pushState(entry, ""); }
  }

  show("swarm");
  syncSwarmTabsUI();
  renderSwarmView({ forceRender: true });
  fetchSwarm({ silent: !!swarmState.data, force: true });
  scheduleSwarmPoll();
};

window.closeSwarmView = () => {
  stopSwarmPoll();
  swarmState.pickerOpen = false;
  const picker = $("swarm-target-picker");
  const targetBtn = $("swarm-target-btn");
  if (picker) picker.classList.add("hidden");
  if (targetBtn) targetBtn.setAttribute("aria-expanded", "false");
};

window.onSwarmReconnect = (connection) => {
  if (!connection || S.view !== "swarm" || swarmState.server !== connection.s.id) return;
  fetchSwarm({ silent: true, force: true });
  scheduleSwarmPoll();
};

// --------------------------------------------------------- Render Helpers --

function renderSwarmHeader() {
  const titleEl = $("swarm-title");
  const subEl = $("swarm-sub");
  if (!titleEl || !subEl) return;
  const data = swarmState.data;
  const threadInfo = typeof findThread === "function" ? findThread(swarmState.server, swarmState.threadId, swarmState.provider) : null;
  const fallbackTitle = (typeof cleanThreadText === "function"
    ? (cleanThreadText(threadInfo?.displayTitle) || cleanThreadText(S.meta?.title) || cleanThreadText(threadInfo?.title))
    : (threadInfo?.title || S.meta?.title)) || "Swarm";
  titleEl.textContent = data?.title || fallbackTitle || "Swarm";

  if (!data) {
    subEl.textContent = "";
    return;
  }
  const members = data.members || [];
  const total = members.length;
  const working = workingMemberCount(data);
  const memberWord = total === 1 ? "Member" : "Members";
  subEl.textContent = working > 0
    ? `${working} Working, ${total} ${memberWord}`
    : `${total} ${memberWord}`;
}
window.renderSwarmHeader = renderSwarmHeader;

function syncSwarmTabsUI() {
  for (const btn of document.querySelectorAll("#swarm-tabs [data-swarm-tab]")) {
    const active = btn.dataset.swarmTab === swarmState.tab;
    btn.classList.toggle("on", active);
    btn.setAttribute("aria-selected", active ? "true" : "false");
  }
}

function setSwarmTab(tab, updateUrl = true) {
  if (!SWARM_TABS.includes(tab) || tab === swarmState.tab) return;
  const bodyEl = $("swarm-body");
  if (bodyEl) swarmState.tabScroll[swarmState.tab] = bodyEl.scrollTop;
  swarmState.tab = tab;
  S.swarmTab = tab;
  syncSwarmTabsUI();
  if (updateUrl) writeSwarmTabHash(tab);
  renderSwarmView({ forceRender: true, restoreTabScroll: true });
}

function swarmExceptionTagHTML(member) {
  if (isMemberNeedsInput(member)) return '<span class="swarm-exc need">Needs Input</span>';
  if (isMemberError(member)) return '<span class="swarm-exc err">Error</span>';
  return "";
}

function swarmLiveDotHTML(member) {
  return isMemberWorking(member) ? '<span class="dot live-run" aria-label="Working"></span>' : "";
}

function swarmSkeletonHTML(tab) {
  if (tab === "board") {
    return `<div class="swarm-skel-feed" role="status" aria-label="Loading Board">
      <div class="swarm-skel-post"><div class="skel-line title"></div><div class="skel-line sub"></div><div class="skel-line sub"></div></div>
      <div class="swarm-skel-post"><div class="skel-line title"></div><div class="skel-line sub"></div></div>
      <div class="swarm-skel-post"><div class="skel-line title"></div><div class="skel-line sub"></div><div class="skel-line sub"></div></div>
    </div>`;
  }
  const rows = [0, 1, 2].map(() =>
    '<div class="skel-row" aria-hidden="true"><span class="skel-lines"><span class="skel-line title"></span><span class="skel-line sub"></span></span><span class="skel-time"></span></div>'
  ).join("");
  if (tab === "overview") {
    return `<div class="swarm-skel-overview" role="status" aria-label="Loading Swarm">
      <div class="swarm-skel-goal"><div class="skel-line title"></div><div class="skel-line sub"></div></div>
      <div class="group swarm-group">${rows}</div>
    </div>`;
  }
  return `<div class="group swarm-group" role="status" aria-label="Loading Roster">${rows}</div>`;
}

function swarmShotHTML(path, caption, server, fallbackCaption = "") {
  const cleanPath = typeof audioPath === "function" ? audioPath(path) : String(path || "").trim();
  const alt = caption || fallbackCaption || "Screenshot";
  const src = typeof imageSrc === "function" ? imageSrc(cleanPath, server) : "";
  let frame = "";
  if (!src) {
    frame = '<div class="swarm-shot-missing">Image Unavailable</div>';
  } else if (cleanPath.startsWith("/")) {
    frame = `<button type="button" class="image-preview swarm-shot-btn" disabled aria-label="Open Screenshot"><img data-relay-image="${esc(cleanPath)}" data-server="${esc(server)}" alt="${esc(alt)}" decoding="async"></button>`;
  } else {
    frame = `<button type="button" class="image-preview swarm-shot-btn" data-image="${esc(src)}" aria-label="Open Screenshot"><img src="${esc(src)}" alt="${esc(alt)}" loading="lazy" decoding="async" referrerpolicy="no-referrer"></button>`;
  }
  const capText = caption || fallbackCaption;
  return `<figure class="swarm-shot">${frame}${capText ? `<figcaption class="swarm-shot-cap">${esc(capText)}</figcaption>` : ""}</figure>`;
}

function collectBoardScreenshots(board) {
  const shots = [];
  for (const post of board || []) {
    if (!post.screenshots?.length) continue;
    for (const s of post.screenshots) {
      if (!s.path) continue;
      shots.push({
        path: s.path,
        caption: s.caption,
        agent: post.agent,
        seq: post.seq,
        timeMs: post.timeMs,
      });
    }
  }
  return shots;
}

// ------------------------------------------------------ Tab 1: Overview --

function overviewWorkerRowHTML(name, member, taskSummary) {
  const canOpen = Boolean(member?.conversationId);
  const roleTag = member?.role === "coordinator" ? '<span class="swarm-role">Coordinator</span>' : "";
  const liveDot = swarmLiveDotHTML(member);
  const excTag = swarmExceptionTagHTML(member);
  const cleanTask = String(taskSummary || "").replace(/\s+/g, " ").trim();
  const activity = member?.activity || "";
  const showActivity = activity && activity.toLowerCase() !== cleanTask.toLowerCase();

  const inner = `<div class="swarm-row-copy">
    <div class="swarm-row-head">
      ${liveDot}
      <span class="swarm-row-name">${esc(name || member?.name || "Member")}</span>
      ${roleTag}
      ${excTag}
    </div>
    ${cleanTask ? `<div class="swarm-row-task">${esc(cleanTask)}</div>` : ""}
    ${showActivity ? `<div class="swarm-row-activity">${esc(activity)}</div>` : ""}
  </div>${canOpen ? I.chev : ""}`;

  if (canOpen) {
    return `<button type="button" class="swarm-row${member?.killed ? " stopped" : ""}" data-swarm-open="${esc(member.conversationId)}" data-swarm-member="${esc(member.name)}">${inner}</button>`;
  }
  return `<div class="swarm-row static${member?.killed ? " stopped" : ""}">${inner}</div>`;
}

function renderOverviewHTML(data) {
  const members = data.members || [];
  const byName = new Map(members.map((m) => [m.name, m]));
  const plan = data.plan;
  let html = "";

  if (plan?.goal && (plan.goal.title || plan.goal.line)) {
    html += `<section class="swarm-goal">
      ${plan.goal.title ? `<h2 class="swarm-goal-title">${esc(plan.goal.title)}</h2>` : ""}
      ${plan.goal.line ? `<p class="swarm-goal-line">${esc(plan.goal.line)}</p>` : ""}
    </section>`;
  }

  const assignedNames = new Set();
  if (plan?.threads?.length) {
    for (const group of plan.threads) {
      const taskItems = (group.tasks || []).map((entry) => {
        if (typeof entry === "string") {
          const name = entry.trim();
          return { name, task: String(plan.tasks?.[name] || "").trim() };
        }
        const name = String(entry?.name || entry?.agent || "").trim();
        const task = String(entry?.task || entry?.summary || plan.tasks?.[name] || "").trim();
        return { name, task };
      }).filter((item) => item.name);

      if (!taskItems.length && !group.title && !group.goal) continue;
      for (const item of taskItems) assignedNames.add(item.name);

      html += `<section class="swarm-section">
        ${group.title ? `<h3 class="swarm-section-title">${esc(group.title)}</h3>` : ""}
        ${group.goal ? `<p class="swarm-section-goal">${esc(group.goal)}</p>` : ""}
        ${taskItems.length
          ? `<div class="group swarm-group">${taskItems.map((item) => overviewWorkerRowHTML(item.name, byName.get(item.name), item.task)).join("")}</div>`
          : ""}
      </section>`;
    }

    const otherActive = members.filter((m) => !assignedNames.has(m.name) && (isMemberWorking(m) || isMemberNeedsInput(m)));
    if (otherActive.length) {
      html += `<section class="swarm-section">
        <h3 class="swarm-section-title">Active Members</h3>
        <div class="group swarm-group">${otherActive.map((m) => overviewWorkerRowHTML(m.name, m, plan?.tasks?.[m.name] || "")).join("")}</div>
      </section>`;
    }
  } else if (members.length) {
    const active = members.filter((m) => isMemberWorking(m) || isMemberNeedsInput(m));
    const idle = members.filter((m) => !m.killed && !isMemberWorking(m) && !isMemberNeedsInput(m));
    const stopped = members.filter((m) => m.killed);

    if (active.length) {
      html += `<section class="swarm-section">
        <h3 class="swarm-section-title">Working</h3>
        <div class="group swarm-group">${active.map((m) => overviewWorkerRowHTML(m.name, m, plan?.tasks?.[m.name] || "")).join("")}</div>
      </section>`;
    }
    if (idle.length) {
      html += `<section class="swarm-section">
        <h3 class="swarm-section-title">${active.length ? "Team" : "Members"}</h3>
        <div class="group swarm-group">${idle.map((m) => overviewWorkerRowHTML(m.name, m, plan?.tasks?.[m.name] || "")).join("")}</div>
      </section>`;
    }
    if (!active.length && !idle.length && stopped.length) {
      html += `<section class="swarm-section">
        <h3 class="swarm-section-title">Stopped</h3>
        <div class="group swarm-group">${stopped.map((m) => overviewWorkerRowHTML(m.name, m, plan?.tasks?.[m.name] || "")).join("")}</div>
      </section>`;
    }
  }

  const shots = collectBoardScreenshots(data.board);
  if (shots.length) {
    html += `<section class="swarm-section">
      <h3 class="swarm-section-title">Screenshots</h3>
      <div class="swarm-gallery">${shots.map((shot) => swarmShotHTML(shot.path, shot.caption, swarmState.server, `${shot.agent} #${shot.seq}`)).join("")}</div>
    </section>`;
  }

  if (!html) {
    html = '<div class="empty"><b>No Swarm Activity Yet</b>Swarm goals, active workers, and screenshots appear here once work starts.</div>';
  }
  return html;
}

// -------------------------------------------------------- Tab 2: Roster --

function rosterMemberRowHTML(member) {
  const canOpen = Boolean(member.conversationId);
  const liveDot = swarmLiveDotHTML(member);
  const roleTag = member.role === "coordinator" ? '<span class="swarm-role">Coordinator</span>' : "";
  const excTag = swarmExceptionTagHTML(member);
  const modelLabel = formatSwarmModel(member.model, swarmState.server);
  const unreadHTML = member.unread > 0 ? `<span class="swarm-unread">Unread ${member.unread}</span>` : "";
  const metaHTML = (modelLabel || unreadHTML)
    ? `<div class="swarm-member-meta">${modelLabel ? `<span class="swarm-model">${esc(modelLabel)}</span>` : ""}${unreadHTML}</div>`
    : "";
  const activityHTML = member.activity
    ? `<div class="swarm-row-activity">${esc(member.activity)}</div>`
    : "";
  const steerHTML = !member.killed && member.name
    ? `<button type="button" class="swarm-steer-btn" data-swarm-steer="${esc(member.name)}" aria-label="Steer ${esc(member.name)}">Steer</button>`
    : "";

  return `<div class="swarm-member-item${canOpen ? " clickable" : ""}${member.killed ? " stopped" : ""}"${canOpen ? ` data-swarm-open="${esc(member.conversationId)}" data-swarm-member="${esc(member.name)}"` : ""}>
    ${canOpen
      ? `<button type="button" class="swarm-member-main" data-swarm-open="${esc(member.conversationId)}" data-swarm-member="${esc(member.name)}">`
      : '<div class="swarm-member-main">'}
      <div class="swarm-row-copy">
        <div class="swarm-row-head">
          ${liveDot}
          <span class="swarm-row-name">${esc(member.name || "Member")}</span>
          ${roleTag}
          ${excTag}
        </div>
        ${metaHTML}
        ${activityHTML}
      </div>
    ${canOpen ? "</button>" : "</div>"}
    ${steerHTML}
    ${canOpen ? `<span class="swarm-member-chev" aria-hidden="true">${I.chev}</span>` : ""}
  </div>`;
}

function renderRosterHTML(data) {
  const members = data.members || [];
  if (!members.length) {
    return '<div class="empty"><b>No Members Yet</b>Coordinator and spawned workers appear here once the swarm starts.</div>';
  }

  const working = [];
  const team = [];
  const observers = [];
  const stopped = [];

  for (const m of members) {
    if (m.killed) {
      stopped.push(m);
    } else if (isMemberWorking(m) || isMemberNeedsInput(m)) {
      working.push(m);
    } else if (isMemberObserver(m)) {
      observers.push(m);
    } else {
      team.push(m);
    }
  }

  const sortRoster = (list) => [...list].sort((a, b) => {
    const aCoord = a.role === "coordinator" ? 0 : 1;
    const bCoord = b.role === "coordinator" ? 0 : 1;
    if (aCoord !== bCoord) return aCoord - bCoord;
    return a.name.localeCompare(b.name);
  });

  const sections = [
    { title: "Working", items: sortRoster(working) },
    { title: "Team", items: sortRoster(team) },
    { title: "Observers", items: sortRoster(observers) },
    { title: "Stopped", items: sortRoster(stopped) },
  ].filter((sec) => sec.items.length > 0);

  return sections.map((sec) => `<section class="swarm-section">
    <h3 class="swarm-section-title">${sec.title}<span class="swarm-sec-n">${sec.items.length}</span></h3>
    <div class="group swarm-group">${sec.items.map(rosterMemberRowHTML).join("")}</div>
  </section>`).join("");
}

// --------------------------------------------------------- Tab 3: Board --

function truncateBoardText(text, limit = SWARM_POST_COLLAPSE_LEN) {
  const raw = String(text || "");
  if (raw.length <= limit) return raw;
  let cut = raw.slice(0, limit);
  const lastBreak = Math.max(cut.lastIndexOf("\n"), cut.lastIndexOf(" "));
  if (lastBreak > Math.floor(limit * 0.6)) cut = cut.slice(0, lastBreak);
  cut = cut.trimEnd();
  const fenceCount = (cut.match(/```/g) || []).length;
  if (fenceCount % 2 === 1) cut += "\n```";
  return cut;
}

function renderBoardPostHTML(post) {
  const timeText = post.timeMs ? ago(post.timeMs) : "";
  const mentionsHTML = post.mentions?.length
    ? `<div class="swarm-mentions">${post.mentions.map((name) => `<span class="swarm-mention">@${esc(name)}</span>`).join("")}</div>`
    : "";

  const isLong = post.text.length > SWARM_POST_COLLAPSE_LEN;
  const isExpanded = swarmState.expandedPosts.has(post.seq);
  const shownText = isLong && !isExpanded ? truncateBoardText(post.text) : post.text;
  const bodyHTML = shownText
    ? `<div class="md swarm-post-body">${md(shownText, { server: swarmState.server })}</div>`
    : "";
  const moreHTML = isLong
    ? `<button type="button" class="swarm-more-btn" data-swarm-toggle-post="${post.seq}">${isExpanded ? "Show Less" : "Show More"}</button>`
    : "";
  const shotsHTML = post.screenshots?.length
    ? `<div class="swarm-post-shots">${post.screenshots.map((s) => swarmShotHTML(s.path, s.caption, swarmState.server)).join("")}</div>`
    : "";

  return `<article class="swarm-post" data-swarm-seq="${post.seq}">
    <header class="swarm-post-head">
      <span class="swarm-post-author">${esc(post.agent)}</span>
      <span class="swarm-post-seq">#${post.seq}</span>
      ${timeText ? `<span class="swarm-post-time">${esc(timeText)}</span>` : ""}
    </header>
    ${mentionsHTML}
    ${bodyHTML}
    ${moreHTML}
    ${shotsHTML}
  </article>`;
}

function renderBoardHTML(data) {
  const posts = data.board || [];
  let html = "";
  if (data.hasEarlier) {
    html += `<button type="button" class="load-earlier swarm-load-earlier" data-swarm-earlier${swarmState.loadingEarlier ? " disabled" : ""}>${swarmState.loadingEarlier ? "Loading Earlier" : "Load Earlier"}</button>`;
  }
  if (!posts.length) {
    html += '<div class="empty"><b>No Board Posts Yet</b>Briefs, updates, and coordination messages appear here.</div>';
    return html;
  }
  html += `<div class="swarm-board">${posts.map((post) => renderBoardPostHTML(post)).join("")}</div>`;
  return html;
}

// ------------------------------------------------------ Steer Target Bar --

function swarmTargetLabel(target) {
  if (!target || target === "coordinator") return "Coordinator";
  if (target === "all") return "@all";
  return "@" + target;
}

function swarmTargetChoices() {
  const choices = [
    { id: "coordinator", label: "Coordinator" },
    { id: "all", label: "@all" },
  ];
  const seen = new Set(["coordinator", "all"]);
  for (const m of swarmState.data?.members || []) {
    if (m.killed || !m.name || seen.has(m.name)) continue;
    seen.add(m.name);
    choices.push({ id: m.name, label: "@" + m.name });
  }
  return choices;
}

function renderSwarmSteerBar() {
  const labelEl = $("swarm-target-label");
  const pickerEl = $("swarm-target-picker");
  const btnEl = $("swarm-target-btn");
  if (!labelEl || !pickerEl || !btnEl) return;

  labelEl.textContent = swarmTargetLabel(swarmState.target);
  btnEl.setAttribute("aria-expanded", swarmState.pickerOpen ? "true" : "false");
  pickerEl.classList.toggle("hidden", !swarmState.pickerOpen);

  if (swarmState.pickerOpen) {
    const choices = swarmTargetChoices();
    pickerEl.innerHTML = choices.map((item) => {
      const selected = item.id === swarmState.target;
      return `<button type="button" class="swarm-target-opt${selected ? " on" : ""}" role="option" aria-selected="${selected ? "true" : "false"}" data-swarm-pick-target="${esc(item.id)}">${esc(item.label)}</button>`;
    }).join("");
  }
  syncSwarmSendButton();
}

function syncSwarmSendButton() {
  const inputEl = $("swarm-input");
  const sendBtn = $("swarm-send");
  if (!inputEl || !sendBtn) return;
  const hasText = inputEl.value.trim().length > 0;
  sendBtn.disabled = swarmState.sending || !hasText;
  sendBtn.textContent = swarmState.sending ? "Sending" : "Send";
}

function autosizeSwarmInput() {
  const inputEl = $("swarm-input");
  if (!inputEl) return;
  inputEl.style.height = "auto";
  inputEl.style.height = Math.min(inputEl.scrollHeight, 120) + "px";
}

function applySteerTarget(name, { prefill = false } = {}) {
  const target = name || "coordinator";
  swarmState.target = target;
  swarmState.pickerOpen = false;
  renderSwarmSteerBar();
  const inputEl = $("swarm-input");
  if (!inputEl) return;
  if (prefill) {
    const stripped = inputEl.value.replace(/^@\S+\s*/, "");
    inputEl.value = target === "coordinator" ? stripped : `@${target} ${stripped}`;
    autosizeSwarmInput();
    syncSwarmSendButton();
  }
  inputEl.focus();
  const end = inputEl.value.length;
  try { inputEl.setSelectionRange(end, end); } catch {}
}

// ------------------------------------------------------ Main View Render --

function computeSwarmRenderKey() {
  return JSON.stringify([
    swarmState.server,
    swarmState.threadId,
    swarmState.tab,
    swarmState.loading,
    swarmState.loadingEarlier,
    swarmState.error,
    [...swarmState.expandedPosts].sort((a, b) => a - b),
    swarmState.data,
  ]);
}

function renderSwarmView({ forceRender = false, preservePrepend = null, stickBoardBottom = false, restoreTabScroll = false } = {}) {
  if (S.view !== "swarm") return;
  renderSwarmHeader();
  renderSwarmSteerBar();

  const bodyEl = $("swarm-body");
  if (!bodyEl) return;

  const renderKey = computeSwarmRenderKey();
  if (!forceRender && renderKey === swarmState.lastRenderKey) return;
  swarmState.lastRenderKey = renderKey;

  const currentTop = bodyEl.scrollTop;
  let html = "";
  if (swarmState.loading && !swarmState.data) {
    html = swarmSkeletonHTML(swarmState.tab);
  } else if (swarmState.error && !swarmState.data) {
    html = `<div class="empty"><b>Could Not Load Swarm</b><p>${esc(swarmState.error)}</p><div class="empty-actions"><button type="button" class="btn" data-swarm-retry>Try Again</button></div></div>`;
  } else if (!swarmState.data || !swarmState.data.hasSwarm) {
    html = '<div class="empty"><b>No Swarm For This Chat</b>Start a swarm in this thread to inspect its plan, roster, and shared board.</div>';
  } else {
    const notice = swarmState.error
      ? `<div class="swarm-inline-notice" role="status"><span>${esc(swarmState.error)}</span><button type="button" class="swarm-retry-inline" data-swarm-retry>Retry</button></div>`
      : "";
    if (swarmState.tab === "overview") html = notice + renderOverviewHTML(swarmState.data);
    else if (swarmState.tab === "roster") html = notice + renderRosterHTML(swarmState.data);
    else html = notice + renderBoardHTML(swarmState.data);
  }

  bodyEl.innerHTML = html;

  if (preservePrepend) {
    const delta = bodyEl.scrollHeight - preservePrepend.prevScrollHeight;
    bodyEl.scrollTop = Math.max(0, preservePrepend.prevScrollTop + delta);
  } else if (stickBoardBottom) {
    bodyEl.scrollTop = bodyEl.scrollHeight;
  } else if (restoreTabScroll) {
    bodyEl.scrollTop = swarmState.tabScroll[swarmState.tab] || 0;
  } else {
    bodyEl.scrollTop = currentTop;
  }

  if (typeof queueImages === "function") queueImages(bodyEl);
}

// --------------------------------------------------- Member Open & Steer --

function openSwarmMemberById(conversationId, memberName = "") {
  const members = swarmState.data?.members || [];
  const member = members.find((m) => (conversationId && m.conversationId === conversationId) || (memberName && m.name === memberName));
  const targetId = conversationId || member?.conversationId || "";
  if (!targetId) {
    toast("Transcript Not Available Yet");
    return;
  }
  if (typeof window.openAgent === "function") {
    window.openAgent(targetId, {
      server: swarmState.server,
      parent: swarmState.threadId,
      provider: "antigravity",
      name: member?.name || memberName || "",
      role: member?.role || "",
      state: member?.state || "",
      activity: member?.activity || "",
      fromSwarm: true,
    });
  }
}

async function submitSwarmSteer(event) {
  event.preventDefault();
  if (swarmState.sending) return;
  const inputEl = $("swarm-input");
  if (!inputEl) return;
  const raw = inputEl.value.trim();
  if (!raw) return;

  const c = conns.get(swarmState.server);
  if (!c?.ok) {
    toast("Computer Is Offline");
    return;
  }

  let text = raw;
  if (!/^@\S+/.test(raw)) {
    if (swarmState.target === "all") text = `@all ${raw}`;
    else if (swarmState.target && swarmState.target !== "coordinator") text = `@${swarmState.target} ${raw}`;
  }

  const swarmId = swarmState.data?.swarmId || swarmState.threadId;
  swarmState.sending = true;
  syncSwarmSendButton();

  let res;
  try {
    res = await c.call({
      op: "send",
      provider: "antigravity",
      id: swarmId,
      text,
    }, 60000);
  } catch {
    res = { ok: false, msg: "Could not send message" };
  }

  swarmState.sending = false;
  if (!res?.ok) {
    syncSwarmSendButton();
    toast(nice(res?.msg || "Could Not Send Message"));
    return;
  }

  inputEl.value = "";
  autosizeSwarmInput();
  syncSwarmSendButton();
  fetchSwarm({ silent: true, force: true });
  clearTimeout(swarmState.followUpTimer);
  swarmState.followUpTimer = setTimeout(() => {
    swarmState.followUpTimer = 0;
    if (S.view === "swarm" && document.visibilityState === "visible") {
      fetchSwarm({ silent: true, force: true });
    }
  }, 1200);
}

// -------------------------------------------------------- Event Bindings --

$("swarm-btn")?.addEventListener("click", () => {
  if (!S.sid || !S.id) return;
  window.openSwarm(S.sid, S.id, true, S.provider || "antigravity");
});

$("swarm-refresh")?.addEventListener("click", () => {
  fetchSwarm({ silent: false, force: true });
});

$("swarm-tabs")?.addEventListener("click", (event) => {
  const btn = event.target.closest("[data-swarm-tab]");
  if (!btn) return;
  setSwarmTab(btn.dataset.swarmTab, true);
});

$("swarm-body")?.addEventListener("click", (event) => {
  const target = event.target;

  const retryImg = target.closest(".image-preview.image-error");
  if (retryImg && typeof loadRelayImage === "function") {
    retryImg.classList.remove("image-error");
    retryImg.querySelector(".image-state")?.remove();
    const img = retryImg.querySelector("img");
    if (img) {
      img.hidden = false;
      retryImg.disabled = true;
      loadRelayImage(img);
    }
    return;
  }

  const imageBtn = target.closest("[data-image]");
  if (imageBtn && typeof openSheet === "function") {
    const img = imageBtn.querySelector("img");
    openSheet("image", {
      src: imageBtn.dataset.image,
      path: img?.dataset.relayImage,
      server: img?.dataset.server || swarmState.server,
    });
    return;
  }

  if (target.classList.contains("copy")) {
    const code = target.parentElement?.querySelector("code")?.textContent;
    if (code != null && typeof copyText === "function") copyText(code);
    return;
  }

  if (target.closest("[data-swarm-retry]")) {
    fetchSwarm({ silent: false, force: true });
    return;
  }

  const earlierBtn = target.closest("[data-swarm-earlier]");
  if (earlierBtn && !swarmState.loadingEarlier) {
    const posts = swarmState.data?.board || [];
    const earliestSeq = posts.length ? posts[0].seq : 0;
    if (earliestSeq > 0) {
      earlierBtn.disabled = true;
      earlierBtn.textContent = "Loading Earlier";
      fetchSwarm({ silent: true, beforeSeq: earliestSeq, force: true });
    }
    return;
  }

  const togglePost = target.closest("[data-swarm-toggle-post]");
  if (togglePost) {
    const seq = Number(togglePost.dataset.swarmTogglePost);
    if (swarmState.expandedPosts.has(seq)) swarmState.expandedPosts.delete(seq);
    else swarmState.expandedPosts.add(seq);
    renderSwarmView({ forceRender: true });
    return;
  }

  const steerBtn = target.closest("[data-swarm-steer]");
  if (steerBtn) {
    event.stopPropagation();
    applySteerTarget(steerBtn.dataset.swarmSteer, { prefill: true });
    return;
  }

  const openEl = target.closest("[data-swarm-open]");
  if (openEl) {
    openSwarmMemberById(openEl.dataset.swarmOpen, openEl.dataset.swarmMember || "");
  }
});

$("swarm-target-btn")?.addEventListener("click", () => {
  swarmState.pickerOpen = !swarmState.pickerOpen;
  renderSwarmSteerBar();
});

$("swarm-target-picker")?.addEventListener("click", (event) => {
  const opt = event.target.closest("[data-swarm-pick-target]");
  if (!opt) return;
  applySteerTarget(opt.dataset.swarmPickTarget, { prefill: false });
});

$("swarm-steer")?.addEventListener("submit", submitSwarmSteer);

$("swarm-input")?.addEventListener("input", () => {
  autosizeSwarmInput();
  syncSwarmSendButton();
});

$("swarm-input")?.addEventListener("keydown", (event) => {
  if (event.key === "Escape" && swarmState.pickerOpen) {
    event.preventDefault();
    swarmState.pickerOpen = false;
    renderSwarmSteerBar();
    return;
  }
  if (event.key === "Enter" && !event.shiftKey && matchMedia("(pointer: fine)").matches) {
    event.preventDefault();
    $("swarm-steer")?.requestSubmit();
  }
});

document.addEventListener("click", (event) => {
  if (!swarmState.pickerOpen) return;
  if (event.target.closest("#swarm-target-btn, #swarm-target-picker")) return;
  swarmState.pickerOpen = false;
  renderSwarmSteerBar();
});

document.addEventListener("visibilitychange", () => {
  if (document.visibilityState !== "visible") {
    stopSwarmPoll();
    return;
  }
  if (S.view === "swarm") {
    fetchSwarm({ silent: true, force: true });
    scheduleSwarmPoll();
  }
});
window.addEventListener("pagehide", stopSwarmPoll);
document.addEventListener("freeze", stopSwarmPoll);
