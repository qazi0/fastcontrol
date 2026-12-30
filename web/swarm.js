"use strict";

// Native Antigravity Swarm view: Overview, Board, Members, Graph, and live steering.

const SWARM_TABS = ["overview", "board", "members", "graph"];
const SWARM_BOARD_LIMIT = 60;
const SWARM_POST_COLLAPSE_LEN = 360;
const SWARM_POLL_ACTIVE_MS = 2500;
const SWARM_POLL_IDLE_MS = 8000;
const SWARM_COLOR_SLOTS = 8; // 0=gold(coordinator), 1=blue, 2=violet, 3=teal, 4=orange, 5=rose, 6=emerald, 7=sky(@all)

const SWARM_ICON_SVG = '<svg class="ico" viewBox="0 0 24 24" aria-hidden="true"><circle cx="12" cy="5.5" r="2.5"/><circle cx="6" cy="17.5" r="2.5"/><circle cx="18" cy="17.5" r="2.5"/><path d="M10.8 7.7L7.2 15.3M13.2 7.7l3.6 7.6M8.5 17.5h7"/></svg>';
const SWARM_CHECK_SVG = '<svg class="ico sm" viewBox="0 0 24 24" aria-hidden="true"><path d="M5 12.5l4.5 4.5L19 7.5"/></svg>';
const SWARM_SEARCH_SVG = '<svg class="ico sm" viewBox="0 0 24 24" aria-hidden="true"><circle cx="11" cy="11" r="7"/><path d="M20 20l-3.5-3.5"/></svg>';
const SWARM_FILTER_SVG = '<svg class="ico sm" viewBox="0 0 24 24" aria-hidden="true"><path d="M4 6h16M7 12h10M10 18h4"/></svg>';

const SWARM_MONTHS = ["Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"];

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
  tasksExpanded: true,
  expandedThreads: new Set(),
  expandedPosts: new Set(),
  boardSearch: "",
  boardFilter: "",
  boardFilterOpen: false,
  boardAutoScrolled: false,
  highlightSeq: 0,
  graphSelected: "",
  graphFlowPaused: false,
  tabScroll: { overview: 0, board: 0, members: 0, graph: 0 },
  pollTimer: 0,
  followUpTimer: 0,
  highlightTimer: 0,
  graphRaf: 0,
  graphRuntime: null,
  requestGen: 0,
  lastRenderKey: "",
};

function normalizeSwarmTab(tab) {
  const t = String(tab || "").trim().toLowerCase();
  if (t === "roster") return "members";
  return SWARM_TABS.includes(t) ? t : "";
}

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
  const isoLike = /^\d{4}-\d{2}-\d{2}\s+\d{2}:\d{2}/.test(str) ? str.replace(/\s+/, "T") : str;
  const parsed = Date.parse(isoLike);
  return Number.isFinite(parsed) ? parsed : 0;
}

function formatSwarmStamp(ms) {
  if (!ms) return "";
  const d = new Date(ms);
  if (Number.isNaN(d.getTime())) return "";
  const diff = Date.now() - ms;
  if (diff >= 0 && diff < 60 * 1000) return "Now";
  if (diff >= 0 && diff < 60 * 60 * 1000) return `${Math.floor(diff / 60000)}m`;
  const hh = d.getHours();
  const mm = String(d.getMinutes()).padStart(2, "0");
  return `${d.getDate()} ${SWARM_MONTHS[d.getMonth()]}, ${hh}:${mm}`;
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
  if (!m) return false;
  if (m.role === "monitor" || m.role === "narrator" || m.role === "observer") return true;
  return /^(monitor|narrator)(?:[-_]\d+)?$/i.test(m.name);
}
function isObserverName(name) {
  return /^(monitor|narrator)(?:[-_]\d+)?$/i.test(String(name || "").trim());
}

function workingMemberCount(data) {
  if (!data?.members?.length) return 0;
  let count = 0;
  for (const m of data.members) if (isMemberWorking(m)) count++;
  return count;
}

// ------------------------------------------ Deterministic Member Identity --

function swarmNameHash(name) {
  let h = 2166136261;
  const str = String(name || "").toLowerCase();
  for (let i = 0; i < str.length; i++) {
    h ^= str.charCodeAt(i);
    h = Math.imul(h, 16777619);
  }
  return h >>> 0;
}

function buildMemberColorMap(data) {
  const map = new Map();
  map.set("coordinator", 0);
  map.set("all", 7);

  const names = new Set();
  for (const m of data?.members || []) {
    const k = String(m.name || "").trim().toLowerCase();
    if (k && k !== "coordinator" && k !== "all") names.add(k);
  }
  for (const k of Object.keys(data?.plan?.tasks || {})) {
    const lk = k.trim().toLowerCase();
    if (lk && lk !== "coordinator" && lk !== "all") names.add(lk);
  }
  const sorted = [...names].sort();
  const workerSlots = [1, 2, 3, 4, 5, 6, 7];
  sorted.forEach((name, idx) => {
    map.set(name, workerSlots[idx % workerSlots.length]);
  });
  return map;
}

function memberColorSlot(name, colorMap) {
  const key = String(name || "").replace(/^@+/, "").trim().toLowerCase();
  if (!key || key === "coordinator") return 0;
  if (key === "all") return 7;
  if (colorMap && colorMap.has(key)) return colorMap.get(key);
  return 1 + (swarmNameHash(key) % (SWARM_COLOR_SLOTS - 1));
}

function swarmAvatarSVG(name, slot, size = 24) {
  const key = String(name || "").replace(/^@+/, "").trim().toLowerCase();
  const isCoord = key === "coordinator";
  const variant = swarmNameHash(key) % 3;
  // Crisp 12x12 pixel-bee/bot sprite matching Antigravity Desktop agent glyphs.
  let body = "";
  if (isCoord) {
    // Coordinator crown bot
    body = '<rect x="3" y="2" width="1" height="2" fill="currentColor"/><rect x="5" y="1" width="2" height="3" fill="currentColor"/><rect x="8" y="2" width="1" height="2" fill="currentColor"/><rect x="2" y="4" width="8" height="6" rx="1" fill="currentColor"/><rect x="4" y="6" width="1" height="2" fill="var(--bg)"/><rect x="7" y="6" width="1" height="2" fill="var(--bg)"/><rect x="4" y="10" width="4" height="1" fill="currentColor"/>';
  } else if (variant === 0) {
    // Winged worker bee-bot
    body = '<rect x="1" y="5" width="2" height="2" fill="currentColor" opacity="0.65"/><rect x="9" y="5" width="2" height="2" fill="currentColor" opacity="0.65"/><rect x="4" y="2" width="1" height="2" fill="currentColor"/><rect x="7" y="2" width="1" height="2" fill="currentColor"/><rect x="3" y="4" width="6" height="6" rx="1" fill="currentColor"/><rect x="4" y="6" width="1" height="2" fill="var(--bg)"/><rect x="7" y="6" width="1" height="2" fill="var(--bg)"/>';
  } else if (variant === 1) {
    // Visor worker bot
    body = '<rect x="5" y="2" width="2" height="2" fill="currentColor"/><rect x="2" y="4" width="8" height="6" rx="1" fill="currentColor"/><rect x="3" y="6" width="6" height="2" fill="var(--bg)"/><rect x="4" y="6" width="1" height="2" fill="currentColor"/><rect x="7" y="6" width="1" height="2" fill="currentColor"/><rect x="3" y="10" width="2" height="1" fill="currentColor"/><rect x="7" y="10" width="2" height="1" fill="currentColor"/>';
  } else {
    // Antenna bee-bot
    body = '<rect x="3" y="2" width="2" height="1" fill="currentColor"/><rect x="7" y="2" width="2" height="1" fill="currentColor"/><rect x="4" y="3" width="4" height="1" fill="currentColor"/><rect x="2" y="4" width="8" height="6" rx="1" fill="currentColor"/><rect x="4" y="6" width="1" height="2" fill="var(--bg)"/><rect x="7" y="6" width="1" height="2" fill="var(--bg)"/><rect x="5" y="8" width="2" height="1" fill="var(--bg)" opacity="0.7"/>';
  }
  return `<span class="swarm-av" data-sw-c="${slot}" style="width:${size}px;height:${size}px" aria-hidden="true"><svg viewBox="0 0 12 12" shape-rendering="crispEdges">${body}</svg></span>`;
}

function swarmHandleHTML(name, colorMap, { clickable = true, prefix = "@" } = {}) {
  const clean = String(name || "").replace(/^@+/, "").trim();
  if (!clean) return "";
  const slot = memberColorSlot(clean, colorMap);
  const label = `${prefix}${clean}`;
  if (clickable) {
    return `<button type="button" class="swarm-at" data-sw-c="${slot}" data-swarm-at="${esc(clean)}">${esc(label)}</button>`;
  }
  return `<span class="swarm-at" data-sw-c="${slot}">${esc(label)}</span>`;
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

// ----------------------------------------- Derived Board Summaries & State --

function cleanBoardPreviewLine(rawText) {
  const lines = String(rawText || "").split(/\r?\n/);
  for (const line of lines) {
    let s = line.trim();
    if (!s || /^```/.test(s) || /^[-*_]{3,}$/.test(s)) continue;
    s = s.replace(/^(?:@[a-zA-Z0-9._-]+\s+)+/, "");
    s = s.replace(/^\[(?:done|blocked|wip|status|update|note)\]\s*/i, "");
    s = s.replace(/^#+\s+/, "");
    s = s.replace(/^[-*]\s+/, "");
    s = typeof stripInlineMarkdown === "function" ? stripInlineMarkdown(s) : s.replace(/\*\*([^*]+)\*\*/g, "$1").replace(/`([^`]+)`/g, "$1");
    s = s.replace(/\s+/g, " ").trim();
    if (s) return s;
  }
  return "";
}

function buildSwarmDerived(data) {
  const members = data?.members || [];
  const board = data?.board || [];
  const plan = data?.plan || null;
  const byName = new Map();
  for (const m of members) byName.set(m.name, m);

  const latestPostByAgent = new Map();
  const postCountByAgent = new Map();
  const mentionCountByAgent = new Map();
  let coordinatorDoneSeq = 0;

  for (const post of board) {
    const agent = post.agent || "coordinator";
    latestPostByAgent.set(agent, post);
    postCountByAgent.set(agent, (postCountByAgent.get(agent) || 0) + 1);
    if (agent === "coordinator" && /^\s*(?:@\S+\s+)*\[done\]/i.test(post.text)) {
      coordinatorDoneSeq = Math.max(coordinatorDoneSeq, post.seq);
    }
    const seenM = new Set();
    for (const m of post.mentions || []) {
      if (!m || m === agent || seenM.has(m)) continue;
      seenM.add(m);
      mentionCountByAgent.set(m, (mentionCountByAgent.get(m) || 0) + 1);
    }
  }

  // Build unified task list (excluding observer tasks like monitor when deliverable tasks exist)
  const taskEntries = [];
  const taskSeen = new Set();
  const rawTaskMap = plan?.tasks || {};
  const taskKeys = Object.keys(rawTaskMap);
  const nonObserverTaskKeys = taskKeys.filter((k) => !isObserverName(k) && !isMemberObserver(byName.get(k)));
  const useKeys = nonObserverTaskKeys.length ? nonObserverTaskKeys : taskKeys;

  for (const name of useKeys) {
    if (taskSeen.has(name)) continue;
    taskSeen.add(name);
    taskEntries.push({
      name,
      title: String(rawTaskMap[name] || "").trim() || name,
    });
  }
  // If plan.tasks is absent, fall back to thread tasks or non-observer workers
  if (!taskEntries.length && plan?.threads?.length) {
    for (const th of plan.threads) {
      for (const entry of th.tasks || []) {
        const name = typeof entry === "string" ? entry.trim() : String(entry?.name || entry?.agent || "").trim();
        if (!name || taskSeen.has(name) || isObserverName(name)) continue;
        taskSeen.add(name);
        const title = typeof entry === "string" ? name : (String(entry?.task || entry?.summary || "").trim() || name);
        taskEntries.push({ name, title });
      }
    }
  }

  const tasks = taskEntries.map((entry) => {
    const m = byName.get(entry.name) || null;
    const latest = latestPostByAgent.get(entry.name) || null;
    const postedDone = Boolean(latest && /^\s*(?:@\S+\s+)*\[done\]/i.test(latest.text));
    const postedReportBeforeClose = Boolean(latest && coordinatorDoneSeq > 0 && latest.seq <= coordinatorDoneSeq);

    let status = "waiting";
    if (isMemberWorking(m)) status = "working";
    else if (isMemberError(m)) status = "error";
    else if (isMemberNeedsInput(m)) status = "needs_input";
    else if (m?.killed || postedDone || postedReportBeforeClose) status = "done";

    const latestPreview = latest ? cleanBoardPreviewLine(latest.text) : "";
    const activity = m?.activity || "";
    const summary = latestPreview || (activity && activity.toLowerCase() !== entry.title.toLowerCase() ? activity : "");
    return {
      name: entry.name,
      title: entry.title,
      summary,
      status,
      member: m,
      latestSeq: latest ? latest.seq : 0,
    };
  });

  // Sort most recently active / latest-seq tasks near top like Antigravity Desktop
  const orderedTasks = [...tasks].sort((a, b) => {
    const rank = (s) => (s === "working" ? 0 : s === "needs_input" || s === "error" ? 1 : 2);
    if (rank(a.status) !== rank(b.status)) return rank(a.status) - rank(b.status);
    if (b.latestSeq !== a.latestSeq) return b.latestSeq - a.latestSeq;
    return a.name.localeCompare(b.name);
  });

  const taskByName = new Map(tasks.map((t) => [t.name, t]));
  const doneCount = tasks.filter((t) => t.status === "done").length;

  // Build threads with real progress counts (excluding observers from denominator when present)
  const threads = (plan?.threads || []).map((th) => {
    const rawNames = (th.tasks || []).map((e) => typeof e === "string" ? e.trim() : String(e?.name || e?.agent || "").trim()).filter(Boolean);
    const nonObs = rawNames.filter((n) => !isObserverName(n) && !isMemberObserver(byName.get(n)));
    const names = nonObs.length ? nonObs : rawNames;
    let done = 0;
    let working = 0;
    for (const n of names) {
      const t = taskByName.get(n);
      if (t?.status === "done") done++;
      else if (t?.status === "working") working++;
    }
    const total = names.length;
    const state = working > 0 ? "working" : (total > 0 && done === total ? "done" : "waiting");
    return {
      ...th,
      memberNames: names,
      done,
      total,
      working,
      state,
    };
  });

  // Build directed communication edges from board.jsonl for Graph tab
  const edgeMap = new Map();
  for (const post of board) {
    const from = post.agent || "coordinator";
    const targets = (post.mentions || []).filter((t) => t && t !== from && t !== "all");
    const effective = targets.length ? targets : (from !== "coordinator" ? ["coordinator"] : []);
    for (const to of effective) {
      const key = `${from}->${to}`;
      const existing = edgeMap.get(key) || { from, to, count: 0, lastSeq: 0, lastTimeMs: 0 };
      existing.count++;
      if (post.seq >= existing.lastSeq) {
        existing.lastSeq = post.seq;
        existing.lastTimeMs = post.timeMs;
      }
      edgeMap.set(key, existing);
    }
  }
  const edges = [...edgeMap.values()].sort((a, b) => b.lastSeq - a.lastSeq);

  return {
    colorMap: buildMemberColorMap(data),
    byName,
    latestPostByAgent,
    postCountByAgent,
    mentionCountByAgent,
    tasks: orderedTasks,
    taskByName,
    doneCount,
    totalTasks: tasks.length,
    threads,
    edges,
  };
}

// --------------------------------------------------- Inline @ & # Highlight --

function stripLeadingAddressing(rawText, mentions) {
  let s = String(rawText || "");
  if (!mentions || !mentions.length) return s;
  const known = new Set(mentions.map((m) => m.toLowerCase()));
  // Strip leading @handle tokens only when already displayed in the header route.
  const m = s.match(/^(\s*(?:@[a-zA-Z0-9._-]+\s+)+)/);
  if (!m) return s;
  const tokens = m[1].trim().split(/\s+/);
  if (tokens.every((t) => known.has(t.slice(1).toLowerCase()))) {
    s = s.slice(m[1].length);
  }
  return s;
}

function decorateSwarmPostHTML(rawHtml, colorMap, headSeq) {
  if (!rawHtml) return "";
  // Promote inline `<code>@knownMember</code>` chips into colored handles when exact match.
  const knownHandles = new Set(colorMap ? colorMap.keys() : []);
  let normalized = rawHtml.replace(
    /<code>@([a-zA-Z0-9][a-zA-Z0-9._-]{0,31})<\/code>/g,
    (full, handle) => {
      if (!knownHandles.has(handle.toLowerCase()) && handle.toLowerCase() !== "all") return full;
      const slot = memberColorSlot(handle, colorMap);
      return `<button type="button" class="swarm-at" data-sw-c="${slot}" data-swarm-at="${esc(handle)}">@${esc(handle)}</button>`;
    }
  );
  // Tokenize HTML tags vs text nodes; skip decorating inside <code>, <pre>, <a>, <button>.
  const parts = normalized.split(/(<[^>]+>)/g);
  let skipDepth = 0;
  let out = "";

  for (const part of parts) {
    if (!part) continue;
    if (part[0] === "<") {
      const lower = part.toLowerCase();
      if (/^<(code|pre|a|button)\b/.test(lower) && !/\/>$/.test(lower)) skipDepth++;
      else if (/^<\/(code|pre|a|button)\b/.test(lower) && skipDepth > 0) skipDepth--;
      out += part;
      continue;
    }
    if (skipDepth > 0) {
      out += part;
      continue;
    }
    let chunk = part.replace(
      /(^|[\s([{"'.,:;!?])@([a-zA-Z0-9][a-zA-Z0-9._-]{0,31})/g,
      (full, pre, handle) => {
        const slot = memberColorSlot(handle, colorMap);
        return `${pre}<button type="button" class="swarm-at" data-sw-c="${slot}" data-swarm-at="${esc(handle)}">@${esc(handle)}</button>`;
      }
    );
    chunk = chunk.replace(
      /(^|[\s([{"'])#(\d{1,5})\b/g,
      (full, pre, numStr) => {
        const num = Number(numStr);
        if (!num || (headSeq > 0 && num > headSeq)) return full;
        return `${pre}<button type="button" class="swarm-ref" data-swarm-jump="${num}">#${num}</button>`;
      }
    );
    out += chunk;
  }
  return out;
}

// ------------------------------------------------------------ URL Hash Sync --

function readSwarmTabFromHash() {
  const match = String(location.hash || "").match(/^#swarm=(overview|board|members|roster|graph)$/);
  return match ? normalizeSwarmTab(match[1]) : "";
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
  button.innerHTML = `${SWARM_ICON_SVG}${liveDot}`;
  button.classList.remove("hidden");
  button.setAttribute(
    "aria-label",
    workingCount > 0 ? `Swarm, ${workingCount} Working` : "Swarm"
  );
}

window.threadHasSwarm = () => {
  if (!S.id || !S.sid) return false;
  const info = typeof findThread === "function" ? findThread(S.sid, S.id, S.provider) : null;
  return Boolean(S.meta?.hasSwarm || info?.hasSwarm || swarmCache.get(swarmCacheKey(S.sid, S.id))?.data?.hasSwarm);
};
const swarmAsleep = () => document.visibilityState !== "visible" || !!S.covered;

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

function stopGraphAnimation() {
  if (swarmState.graphRaf) {
    cancelAnimationFrame(swarmState.graphRaf);
    swarmState.graphRaf = 0;
  }
  swarmState.graphRuntime = null;
}

function stopSwarmPoll() {
  if (swarmState.pollTimer) {
    clearTimeout(swarmState.pollTimer);
    swarmState.pollTimer = 0;
  }
  if (swarmState.followUpTimer) {
    clearTimeout(swarmState.followUpTimer);
    swarmState.followUpTimer = 0;
  }
  stopGraphAnimation();
}

function scheduleSwarmPoll() {
  if (swarmState.pollTimer) {
    clearTimeout(swarmState.pollTimer);
    swarmState.pollTimer = 0;
  }
  if (S.view !== "swarm") return;
  if (swarmAsleep()) return;
  if (!swarmState.server || !swarmState.threadId) return;
  const delay = workingMemberCount(swarmState.data) > 0 ? SWARM_POLL_ACTIVE_MS : SWARM_POLL_IDLE_MS;
  swarmState.pollTimer = setTimeout(async () => {
    swarmState.pollTimer = 0;
    if (S.view !== "swarm" || swarmAsleep()) return;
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
  if (!silent && !isEarlier && !swarmState.data) renderSwarmView();

  const payload = { op: "swarm", provider: "antigravity", id: threadId, limit: SWARM_BOARD_LIMIT };
  if (isEarlier) payload.beforeSeq = beforeSeq;

  let res;
  try {
    res = await c.call(payload, 15000);
  } catch {
    res = { ok: false, msg: "Could not load swarm" };
  }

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
    ? (bodyEl.scrollHeight - bodyEl.scrollTop - bodyEl.clientHeight <= 48)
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
  const normReq = normalizeSwarmTab(requestedTab);
  const initialTab = normReq
    || (sameSwarm && normalizeSwarmTab(swarmState.tab))
    || readSwarmTabFromHash()
    || "overview";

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
    swarmState.tasksExpanded = true;
    swarmState.expandedThreads.clear();
    swarmState.expandedPosts.clear();
    swarmState.boardSearch = "";
    swarmState.boardFilter = "";
    swarmState.boardFilterOpen = false;
    swarmState.boardAutoScrolled = false;
    swarmState.highlightSeq = 0;
    swarmState.graphSelected = "";
    swarmState.graphFlowPaused = false;
    swarmState.tabScroll = { overview: 0, board: 0, members: 0, graph: 0 };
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
  const boardN = $("swarm-tab-board-n");
  const membersN = $("swarm-tab-members-n");
  if (!titleEl || !subEl) return;

  const data = swarmState.data;
  const threadInfo = typeof findThread === "function" ? findThread(swarmState.server, swarmState.threadId, swarmState.provider) : null;
  const fallbackTitle = (typeof cleanThreadText === "function"
    ? (cleanThreadText(threadInfo?.displayTitle) || cleanThreadText(S.meta?.title) || cleanThreadText(threadInfo?.title))
    : (threadInfo?.title || S.meta?.title)) || "Swarm";
  const rawSwarmTitle = data?.title || fallbackTitle || "Swarm";
  titleEl.textContent = (typeof stripInlineMarkdown === "function" ? stripInlineMarkdown(rawSwarmTitle) : rawSwarmTitle) || "Swarm";

  if (!data) {
    subEl.innerHTML = "";
    if (boardN) boardN.textContent = "";
    if (membersN) membersN.textContent = "";
    return;
  }

  const members = data.members || [];
  const working = workingMemberCount(data);
  const aliveCount = members.filter((m) => !m.killed).length;
  const postTotal = data.headSeq || (data.board?.length || 0);
  const memberWord = members.length === 1 ? "Member" : "Members";
  subEl.innerHTML = working > 0
    ? `<span class="swarm-sub-live"><span class="dot live-run" aria-hidden="true"></span>Live</span><span>${working} Working, ${members.length} ${memberWord}</span>`
    : `<span>${members.length} ${memberWord}</span>`;
  if (boardN) boardN.textContent = postTotal > 0 ? String(postTotal) : "";
  window.refreshScreenButtons?.();
  if (membersN) membersN.textContent = aliveCount > 0 ? String(aliveCount) : (members.length ? String(members.length) : "");
}
window.renderSwarmHeader = renderSwarmHeader;

function syncSwarmTabsUI() {
  for (const btn of document.querySelectorAll("#swarm-tabs [data-swarm-tab]")) {
    const active = btn.dataset.swarmTab === swarmState.tab;
    btn.classList.toggle("on", active);
    btn.setAttribute("aria-selected", active ? "true" : "false");
  }
}

function setSwarmTab(tab, updateUrl = true, { jumpSeq = 0 } = {}) {
  const norm = normalizeSwarmTab(tab);
  if (!norm) return;
  const switching = norm !== swarmState.tab;
  const bodyEl = $("swarm-body");
  if (switching && bodyEl) swarmState.tabScroll[swarmState.tab] = bodyEl.scrollTop;
  if (switching && swarmState.tab === "graph") stopGraphAnimation();
  swarmState.tab = norm;
  S.swarmTab = norm;
  if (jumpSeq > 0) swarmState.highlightSeq = jumpSeq;
  syncSwarmTabsUI();
  if (updateUrl) writeSwarmTabHash(norm);
  renderSwarmView({
    forceRender: true,
    restoreTabScroll: switching && !jumpSeq && !(norm === "board" && !swarmState.boardAutoScrolled),
    scrollToSeq: jumpSeq,
  });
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
  if (tab === "graph") {
    return '<div class="swarm-skel-graph" role="status" aria-label="Loading Graph"><div class="swarm-graph-stage skel-box"></div><div class="group swarm-group"><div class="skel-row"><span class="skel-lines"><span class="skel-line title"></span><span class="skel-line sub"></span></span></div></div></div>';
  }
  const rows = [0, 1, 2].map(() =>
    '<div class="skel-row" aria-hidden="true"><span class="skel-lines"><span class="skel-line title"></span><span class="skel-line sub"></span></span><span class="skel-time"></span></div>'
  ).join("");
  if (tab === "overview") {
    return `<div class="swarm-skel-overview" role="status" aria-label="Loading Swarm">
      <div class="swarm-goal-card"><div class="skel-line title"></div><div class="skel-line sub"></div></div>
      <div class="group swarm-group">${rows}</div>
    </div>`;
  }
  return `<div class="group swarm-group" role="status" aria-label="Loading Members">${rows}</div>`;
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

function taskStatusMarkHTML(status) {
  if (status === "done") return `<span class="swarm-tmark done" aria-label="Done">${SWARM_CHECK_SVG}</span>`;
  if (status === "working") return '<span class="swarm-tmark work" aria-label="Working"><span class="dot live-run"></span></span>';
  if (status === "error" || status === "needs_input") return '<span class="swarm-tmark err" aria-label="Needs Attention">!</span>';
  return '<span class="swarm-tmark wait" aria-label="Waiting"></span>';
}

function overviewTaskRowHTML(task, colorMap) {
  const slot = memberColorSlot(task.name, colorMap);
  const canOpen = Boolean(task.member?.conversationId);
  const badge = `<span class="swarm-worker-pill" data-sw-c="${slot}">${swarmAvatarSVG(task.name, slot, 18)}<span class="swarm-worker-pill-name">${esc(task.name)}</span></span>`;
  const pInline = (v) => (typeof renderPreviewInline === "function" ? renderPreviewInline(v) : esc(v));
  const inner = `${taskStatusMarkHTML(task.status)}
    <div class="swarm-task-copy">
      <div class="swarm-task-title">${pInline(task.title)}</div>
      ${task.summary ? `<div class="swarm-task-sub">${pInline(task.summary)}</div>` : ""}
    </div>
    ${badge}`;
  if (canOpen) {
    return `<button type="button" class="swarm-task-row" data-swarm-open="${esc(task.member.conversationId)}" data-swarm-member="${esc(task.name)}">${inner}</button>`;
  }
  return `<div class="swarm-task-row static">${inner}</div>`;
}

function overviewThreadCardHTML(th, derived) {
  const expanded = swarmState.expandedThreads.has(th.id);
  const pct = th.total > 0 ? Math.round((th.done / th.total) * 100) : 0;
  const dotCls = th.state === "working" ? "live-run" : (th.state === "done" ? "done" : "wait");
  const stateLabel = th.state === "working" ? "Working" : (th.state === "done" ? "Done" : "Waiting");

  const workersHTML = expanded && th.memberNames.length
    ? `<div class="swarm-thread-workers">${th.memberNames.map((name) => {
        const slot = memberColorSlot(name, derived.colorMap);
        const m = derived.byName.get(name);
        const task = derived.taskByName.get(name);
        const canOpen = Boolean(m?.conversationId);
        const label = task?.title ? `${name}: ${task.title}` : name;
        if (canOpen) {
          return `<button type="button" class="swarm-thread-worker" data-sw-c="${slot}" data-swarm-open="${esc(m.conversationId)}" data-swarm-member="${esc(name)}">${swarmAvatarSVG(name, slot, 18)}<span class="swarm-tw-name">${esc(name)}</span>${task?.status === "done" ? `<span class="swarm-tw-check">${SWARM_CHECK_SVG}</span>` : ""}${I.chev}</button>`;
        }
        return `<div class="swarm-thread-worker static" data-sw-c="${slot}">${swarmAvatarSVG(name, slot, 18)}<span class="swarm-tw-name">${esc(label)}</span></div>`;
      }).join("")}</div>`
    : "";

  const pInline = (v) => (typeof renderPreviewInline === "function" ? renderPreviewInline(v) : esc(v));
  return `<div class="swarm-thread-card${expanded ? " open" : ""}">
    <button type="button" class="swarm-thread-head" data-swarm-toggle-thread="${esc(th.id)}" aria-expanded="${expanded ? "true" : "false"}">
      <div class="swarm-thread-copy">
        <div class="swarm-thread-top">
          <span class="swarm-thread-dot ${dotCls}" aria-hidden="true"></span>
          <span class="swarm-thread-title">${pInline(th.title || th.id)}</span>
          <span class="swarm-thread-state ${dotCls}">${stateLabel}</span>
        </div>
        ${th.goal ? `<div class="swarm-thread-goal">${pInline(th.goal)}</div>` : ""}
      </div>
      <div class="swarm-thread-prog">
        ${th.total > 0 ? `<span class="swarm-prog-bar" aria-hidden="true"><span class="swarm-prog-fill ${dotCls}" style="width:${pct}%"></span></span><span class="swarm-prog-n">${th.done}/${th.total}</span>` : ""}
        <span class="swarm-thread-chev" aria-hidden="true">${I.chev}</span>
      </div>
    </button>
    ${workersHTML}
  </div>`;
}

function renderOverviewHTML(data, derived) {
  const plan = data.plan;
  let html = "";

  // 1. Compact Goal Card (zero eyebrow label, single crisp surface)
  if (plan?.goal && (plan.goal.title || plan.goal.line)) {
    const pInline = (v) => (typeof renderPreviewInline === "function" ? renderPreviewInline(v) : esc(v));
    html += `<section class="swarm-goal-card">
      ${plan.goal.title ? `<h2 class="swarm-goal-title">${pInline(plan.goal.title)}</h2>` : ""}
      ${plan.goal.line ? `<p class="swarm-goal-line">${pInline(plan.goal.line)}</p>` : ""}
    </section>`;
  }

  // 2. Unified Collapsible Tasks Card (matches Antigravity Desktop "5 of 5 Tasks Done")
  if (derived.tasks.length) {
    const allDone = derived.doneCount === derived.totalTasks && derived.totalTasks > 0;
    const anyWorking = derived.tasks.some((t) => t.status === "working");
    const headIcon = allDone
      ? `<span class="swarm-tmark done">${SWARM_CHECK_SVG}</span>`
      : anyWorking
        ? '<span class="swarm-tmark work"><span class="dot live-run"></span></span>'
        : '<span class="swarm-tmark wait"></span>';
    const summaryText = `${derived.doneCount} of ${derived.totalTasks} ${derived.totalTasks === 1 ? "Task" : "Tasks"} Done`;

    html += `<section class="swarm-tasks-card${swarmState.tasksExpanded ? " open" : ""}">
      <button type="button" class="swarm-tasks-head" data-swarm-toggle-tasks aria-expanded="${swarmState.tasksExpanded ? "true" : "false"}">
        ${headIcon}
        <span class="swarm-tasks-count">${esc(summaryText)}</span>
        <span class="swarm-tasks-chev" aria-hidden="true">${I.chev}</span>
      </button>
      ${swarmState.tasksExpanded
        ? `<div class="swarm-tasks-list">${derived.tasks.map((t) => overviewTaskRowHTML(t, derived.colorMap)).join("")}</div>`
        : ""}
    </section>`;
  }

  // 3. Compact Collapsible Threads (progress bars, zero duplicated worker descriptions)
  if (derived.threads.length) {
    html += `<section class="swarm-section">
      <h3 class="swarm-section-title">Threads</h3>
      <div class="swarm-threads-list">${derived.threads.map((th) => overviewThreadCardHTML(th, derived)).join("")}</div>
    </section>`;
  }

  // 4. Screenshots (only when present)
  const shots = collectBoardScreenshots(data.board);
  if (shots.length) {
    html += `<section class="swarm-section">
      <h3 class="swarm-section-title">Screenshots</h3>
      <div class="swarm-gallery">${shots.map((shot) => swarmShotHTML(shot.path, shot.caption, swarmState.server, `${shot.agent} #${shot.seq}`)).join("")}</div>
    </section>`;
  }

  if (!html) {
    html = '<div class="empty"><b>No Swarm Activity Yet</b>Swarm goals, tasks, and progress appear here once work starts.</div>';
  }
  return html;
}

// --------------------------------------------------------- Tab 2: Board --

function truncateBoardText(text, limit = SWARM_POST_COLLAPSE_LEN) {
  const raw = String(text || "");
  if (raw.length <= limit) return raw;
  let cut = raw.slice(0, limit);
  const lastBreak = Math.max(cut.lastIndexOf("\n"), cut.lastIndexOf(" "));
  if (lastBreak > Math.floor(limit * 0.6)) cut = cut.slice(0, lastBreak);
  cut = cut.trimEnd();
  const fenceCount = (cut.match(/```/g) || []).length;
  if (fenceCount % 2 === 1) cut += "\n```";
  // Close dangling inline bold markers on the final line so raw "**" never leaks.
  const nl = cut.lastIndexOf("\n");
  const tail = nl >= 0 ? cut.slice(nl + 1) : cut;
  const boldCount = (tail.match(/\*\*/g) || []).length;
  if (boldCount % 2 === 1) cut += "**";
  return cut;
}

function renderBoardPostHTML(post, derived) {
  const authorSlot = memberColorSlot(post.agent, derived.colorMap);
  const timeText = formatSwarmStamp(post.timeMs);
  const recipients = (post.mentions || []).filter((m) => m && m.toLowerCase() !== post.agent.toLowerCase());
  const recipientsHTML = recipients.length
    ? `<span class="swarm-post-arrow" aria-hidden="true">→</span><span class="swarm-post-recips">${recipients.map((name) => swarmHandleHTML(name, derived.colorMap, { clickable: true })).join("")}</span>`
    : "";

  const cleanBody = stripLeadingAddressing(post.text, recipients);
  const isLong = cleanBody.length > SWARM_POST_COLLAPSE_LEN;
  const isExpanded = swarmState.expandedPosts.has(post.seq);
  const shownText = isLong && !isExpanded ? truncateBoardText(cleanBody) : cleanBody;
  const rawMd = shownText ? md(shownText, { server: swarmState.server }) : "";
  const decoratedMd = decorateSwarmPostHTML(rawMd, derived.colorMap, swarmState.data?.headSeq || 0);
  const bodyHTML = decoratedMd ? `<div class="md swarm-post-body">${decoratedMd}</div>` : "";
  const moreHTML = isLong
    ? `<button type="button" class="swarm-more-btn" data-swarm-toggle-post="${post.seq}">${isExpanded ? "Show Less" : "Show More"}</button>`
    : "";
  const shotsHTML = post.screenshots?.length
    ? `<div class="swarm-post-shots">${post.screenshots.map((s) => swarmShotHTML(s.path, s.caption, swarmState.server)).join("")}</div>`
    : "";

  const highlighted = swarmState.highlightSeq === post.seq ? " flash" : "";

  return `<article class="swarm-post${highlighted}" data-swarm-seq="${post.seq}">
    <div class="swarm-post-av">${swarmAvatarSVG(post.agent, authorSlot, 28)}</div>
    <div class="swarm-post-main">
      <header class="swarm-post-head">
        <div class="swarm-post-route">
          <button type="button" class="swarm-post-author" data-sw-c="${authorSlot}" data-swarm-at="${esc(post.agent)}">@${esc(post.agent)}</button>
          ${recipientsHTML}
        </div>
        <div class="swarm-post-meta">
          <span class="swarm-post-seq">#${post.seq}</span>
          ${timeText ? `<span class="swarm-post-time">${esc(timeText)}</span>` : ""}
        </div>
      </header>
      ${bodyHTML}
      ${moreHTML}
      ${shotsHTML}
    </div>
  </article>`;
}

function renderBoardHTML(data, derived) {
  const allPosts = data.board || [];
  const q = swarmState.boardSearch.trim().toLowerCase();
  const filterMember = swarmState.boardFilter.trim().toLowerCase();

  const filtered = allPosts.filter((post) => {
    if (filterMember) {
      const hitAuthor = post.agent.toLowerCase() === filterMember;
      const hitMention = (post.mentions || []).some((m) => m.toLowerCase() === filterMember);
      if (!hitAuthor && !hitMention) return false;
    }
    if (q) {
      const seqHit = `#${post.seq}` === q || String(post.seq) === q;
      const textHit = post.text.toLowerCase().includes(q) || post.agent.toLowerCase().includes(q);
      const mentionHit = (post.mentions || []).some((m) => m.toLowerCase().includes(q));
      if (!seqHit && !textHit && !mentionHit) return false;
    }
    return true;
  });

  // Member filter chips (inline, collapsible)
  const filterNames = [];
  const seenF = new Set();
  for (const m of data.members || []) {
    if (m.name && !seenF.has(m.name.toLowerCase())) {
      seenF.add(m.name.toLowerCase());
      filterNames.push(m.name);
    }
  }
  for (const p of allPosts) {
    if (p.agent && !seenF.has(p.agent.toLowerCase())) {
      seenF.add(p.agent.toLowerCase());
      filterNames.push(p.agent);
    }
  }

  const filterBarHTML = swarmState.boardFilterOpen || filterMember
    ? `<div class="swarm-filter-chips" role="group" aria-label="Filter By Member">
        <button type="button" class="swarm-fchip${!filterMember ? " on" : ""}" data-swarm-filter="">All</button>
        ${filterNames.map((name) => {
          const slot = memberColorSlot(name, derived.colorMap);
          const active = filterMember === name.toLowerCase();
          return `<button type="button" class="swarm-fchip${active ? " on" : ""}" data-sw-c="${slot}" data-swarm-filter="${esc(name)}">${swarmAvatarSVG(name, slot, 16)}<span>@${esc(name)}</span></button>`;
        }).join("")}
      </div>`
    : "";

  let html = `<div class="swarm-board-tools">
    <div class="swarm-search-wrap">
      ${SWARM_SEARCH_SVG}
      <input id="swarm-board-search" type="search" value="${esc(swarmState.boardSearch)}" placeholder="Search Board" aria-label="Search Board">
      ${swarmState.boardSearch ? '<button type="button" class="swarm-search-clear" data-swarm-clear-search aria-label="Clear Search">×</button>' : ""}
    </div>
    <button type="button" class="swarm-filter-btn${swarmState.boardFilterOpen || filterMember ? " on" : ""}" data-swarm-toggle-filter aria-label="Filter By Member" aria-expanded="${swarmState.boardFilterOpen ? "true" : "false"}">${SWARM_FILTER_SVG}</button>
  </div>${filterBarHTML}`;

  if (data.hasEarlier && !q && !filterMember) {
    html += `<button type="button" class="load-earlier swarm-load-earlier" data-swarm-earlier${swarmState.loadingEarlier ? " disabled" : ""}>${swarmState.loadingEarlier ? "Loading Earlier" : "Load Earlier"}</button>`;
  }

  if (!filtered.length) {
    html += q || filterMember
      ? '<div class="empty"><b>No Matching Posts</b>Try a different search term or clear the member filter.</div>'
      : '<div class="empty"><b>No Board Posts Yet</b>Briefs, updates, and coordination messages appear here.</div>';
    return html;
  }

  html += `<div class="swarm-board">${filtered.map((post) => renderBoardPostHTML(post, derived)).join("")}</div>`;
  return html;
}

// ------------------------------------------------------- Tab 3: Members --

function memberRowHTML(member, derived) {
  const slot = memberColorSlot(member.name, derived.colorMap);
  const canOpen = Boolean(member.conversationId);
  const liveDot = swarmLiveDotHTML(member);
  const roleTag = member.role === "coordinator" ? '<span class="swarm-role">Coordinator</span>' : "";
  const excTag = swarmExceptionTagHTML(member);
  const modelLabel = formatSwarmModel(member.model, swarmState.server);
  const unreadHTML = member.unread > 0 ? `<span class="swarm-unread">Unread ${member.unread}</span>` : "";
  const task = derived.taskByName.get(member.name);
  const summary = member.activity || task?.summary || task?.title || "";
  const metaHTML = (modelLabel || unreadHTML)
    ? `<div class="swarm-member-meta">${modelLabel ? `<span class="swarm-model">${esc(modelLabel)}</span>` : ""}${unreadHTML}</div>`
    : "";
  const activityHTML = summary ? `<div class="swarm-row-activity">${typeof renderPreviewInline === "function" ? renderPreviewInline(summary) : esc(summary)}</div>` : "";
  const steerHTML = !member.killed && member.name
    ? `<button type="button" class="swarm-steer-btn" data-swarm-steer="${esc(member.name)}" aria-label="Steer ${esc(member.name)}">Steer</button>`
    : "";

  return `<div class="swarm-member-item${canOpen ? " clickable" : ""}${member.killed ? " stopped" : ""}"${canOpen ? ` data-swarm-open="${esc(member.conversationId)}" data-swarm-member="${esc(member.name)}"` : ""}>
    ${canOpen
      ? `<button type="button" class="swarm-member-main" data-swarm-open="${esc(member.conversationId)}" data-swarm-member="${esc(member.name)}">`
      : '<div class="swarm-member-main">'}
      <div class="swarm-member-av">${swarmAvatarSVG(member.name, slot, 28)}</div>
      <div class="swarm-row-copy">
        <div class="swarm-row-head">
          ${liveDot}
          <span class="swarm-row-name" data-sw-c="${slot}">@${esc(member.name || "member")}</span>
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

function renderMembersHTML(data, derived) {
  const members = data.members || [];
  if (!members.length) {
    return '<div class="empty"><b>No Members Yet</b>Coordinator and spawned workers appear here once the swarm starts.</div>';
  }

  const working = [];
  const team = [];
  const observers = [];
  const stopped = [];

  for (const m of members) {
    if (m.killed) stopped.push(m);
    else if (isMemberWorking(m) || isMemberNeedsInput(m)) working.push(m);
    else if (isMemberObserver(m)) observers.push(m);
    else team.push(m);
  }

  const sortMembers = (list) => [...list].sort((a, b) => {
    const aCoord = a.role === "coordinator" ? 0 : 1;
    const bCoord = b.role === "coordinator" ? 0 : 1;
    if (aCoord !== bCoord) return aCoord - bCoord;
    return a.name.localeCompare(b.name);
  });

  const sections = [
    { title: "Working", items: sortMembers(working) },
    { title: "Team", items: sortMembers(team) },
    { title: "Observers", items: sortMembers(observers) },
    { title: "Stopped", items: sortMembers(stopped) },
  ].filter((sec) => sec.items.length > 0);

  return sections.map((sec) => `<section class="swarm-section">
    <h3 class="swarm-section-title">${sec.title}<span class="swarm-sec-n">${sec.items.length}</span></h3>
    <div class="group swarm-group">${sec.items.map((m) => memberRowHTML(m, derived)).join("")}</div>
  </section>`).join("");
}

// --------------------------------------------------------- Tab 4: Graph --

function computeGraphLayout(data, derived) {
  const members = data.members || [];
  const coord = members.find((m) => m.role === "coordinator" || m.name === "coordinator") || null;
  const others = members.filter((m) => m !== coord);
  const ordered = [
    ...others.filter((m) => !isMemberObserver(m)).sort((a, b) => a.name.localeCompare(b.name)),
    ...others.filter((m) => isMemberObserver(m)).sort((a, b) => a.name.localeCompare(b.name)),
  ];

  const W = 360;
  const n = ordered.length;
  const useStaggeredHive = n > 6;
  const rows = Math.ceil(n / 2);
  const H = useStaggeredHive ? Math.max(360, 118 + rows * 68 + 46) : 300;
  const cx = W / 2;
  const cy = useStaggeredHive ? 46 : H / 2;

  const nodes = [];
  if (coord) {
    nodes.push({
      member: coord,
      name: coord.name,
      slot: memberColorSlot(coord.name, derived.colorMap),
      x: cx,
      y: cy,
      r: 22,
      isCoord: true,
      working: isMemberWorking(coord),
      done: derived.totalTasks > 0 && derived.doneCount === derived.totalTasks && !isMemberWorking(coord),
      err: isMemberError(coord) || isMemberNeedsInput(coord),
    });
  }

  if (useStaggeredHive) {
    // 2 clean staggered columns below Coordinator: zero label collision even for 12-20 workers at 360dp.
    ordered.forEach((m, idx) => {
      const col = idx % 2;
      const row = Math.floor(idx / 2);
      const task = derived.taskByName.get(m.name);
      const x = col === 0 ? 88 : 272;
      const y = 120 + row * 68 + (col === 1 ? 22 : 0);
      nodes.push({
        member: m,
        name: m.name,
        slot: memberColorSlot(m.name, derived.colorMap),
        x,
        y,
        r: 18,
        isCoord: false,
        working: isMemberWorking(m),
        done: task?.status === "done" || m.killed,
        err: isMemberError(m) || isMemberNeedsInput(m),
      });
    });
  } else {
    const rx = n <= 4 ? 104 : 112;
    const ry = n <= 4 ? 88 : 96;
    ordered.forEach((m, idx) => {
      const angle = -Math.PI / 2 + (idx * 2 * Math.PI) / Math.max(1, n);
      const task = derived.taskByName.get(m.name);
      nodes.push({
        member: m,
        name: m.name,
        slot: memberColorSlot(m.name, derived.colorMap),
        x: Math.round((cx + rx * Math.cos(angle)) * 10) / 10,
        y: Math.round((cy + ry * Math.sin(angle)) * 10) / 10,
        r: 18,
        isCoord: false,
        working: isMemberWorking(m),
        done: task?.status === "done" || m.killed,
        err: isMemberError(m) || isMemberNeedsInput(m),
      });
    });
  }

  const byNode = new Map(nodes.map((nd) => [nd.name, nd]));
  const edges = [];
  for (const e of derived.edges) {
    const a = byNode.get(e.from);
    const b = byNode.get(e.to);
    if (!a || !b || a === b) continue;
    const dx = b.x - a.x;
    const dy = b.y - a.y;
    const dist = Math.hypot(dx, dy) || 1;
    // Slight curve offset so bidirectional A->B and B->A arcs separate cleanly
    const nx = -dy / dist;
    const ny = dx / dist;
    const bend = Math.min(26, dist * 0.16);
    const qx = (a.x + b.x) / 2 + nx * bend;
    const qy = (a.y + b.y) / 2 + ny * bend;
    edges.push({
      ...e,
      ax: a.x, ay: a.y,
      bx: b.x, by: b.y,
      qx, qy,
      slot: a.slot,
      active: a.working || b.working,
    });
  }

  return { W, H, nodes, edges, byNode };
}

function defaultSelectedMember(data, derived) {
  if (swarmState.graphSelected && derived.byName.has(swarmState.graphSelected)) {
    return swarmState.graphSelected;
  }
  const working = (data.members || []).find((m) => isMemberWorking(m));
  if (working) return working.name;
  const board = data.board || [];
  for (let i = board.length - 1; i >= 0; i--) {
    if (derived.byName.has(board[i].agent)) return board[i].agent;
  }
  return data.members?.[0]?.name || "";
}

function renderGraphHTML(data, derived) {
  const members = data.members || [];
  if (!members.length) {
    return '<div class="empty"><b>No Swarm Graph Yet</b>Agents and message routes appear here once the swarm starts.</div>';
  }

  const layout = computeGraphLayout(data, derived);
  const selectedName = defaultSelectedMember(data, derived);
  swarmState.graphSelected = selectedName;

  const edgesSVG = layout.edges.map((e, idx) => {
    const touchesSel = !selectedName || e.from === selectedName || e.to === selectedName;
    const opacity = touchesSel ? (e.active ? 0.8 : 0.48) : 0.12;
    const width = Math.min(2.8, 1.1 + Math.log2(e.count + 1) * 0.7);
    return `<path class="swarm-edge${touchesSel ? " hi" : ""}" data-sw-c="${e.slot}" data-edge-idx="${idx}" d="M ${e.ax} ${e.ay} Q ${e.qx} ${e.qy} ${e.bx} ${e.by}" stroke-width="${width.toFixed(1)}" style="opacity:${opacity}"/>`;
  }).join("");

  // Animated bee/message sparks (updated at 60fps in startGraphAnimation)
  const sparkEdges = layout.edges.slice(0, 12);
  const sparksSVG = sparkEdges.map((e, idx) =>
    `<circle class="swarm-spark" data-sw-c="${e.slot}" data-spark-idx="${idx}" cx="${e.ax}" cy="${e.ay}" r="3.2"/>`
  ).join("");

  const nodesHTML = layout.nodes.map((nd) => {
    const sel = nd.name === selectedName;
    const xPct = ((nd.x / layout.W) * 100).toFixed(2);
    const yPct = ((nd.y / layout.H) * 100).toFixed(2);
    const stateCls = nd.working ? " working" : (nd.err ? " err" : (nd.done ? " done" : ""));
    const badge = nd.working
      ? '<span class="swarm-gnode-badge work"><span class="dot live-run"></span></span>'
      : nd.err
        ? '<span class="swarm-gnode-badge err">!</span>'
        : nd.done
          ? `<span class="swarm-gnode-badge done">${SWARM_CHECK_SVG}</span>`
          : "";
    return `<button type="button" class="swarm-gnode${sel ? " on" : ""}${nd.isCoord ? " coord" : ""}${stateCls}" data-sw-c="${nd.slot}" data-swarm-node="${esc(nd.name)}" style="left:${xPct}%;top:${yPct}%" aria-pressed="${sel ? "true" : "false"}">
      <span class="swarm-gnode-orb">${swarmAvatarSVG(nd.name, nd.slot, nd.isCoord ? 26 : 22)}${badge}</span>
      <span class="swarm-gnode-lbl">@${esc(nd.name)}</span>
    </button>`;
  }).join("");

  const flowBtnHTML = sparkEdges.length
    ? `<button type="button" class="swarm-flow-btn" data-swarm-toggle-flow>${swarmState.graphFlowPaused ? "Play Flow" : "Pause Flow"}</button>`
    : "";

  // Selected agent inspector card directly below graph
  const selMember = derived.byName.get(selectedName) || members[0];
  const selSlot = memberColorSlot(selMember.name, derived.colorMap);
  const selTask = derived.taskByName.get(selMember.name);
  const selLatest = derived.latestPostByAgent.get(selMember.name);
  const selPreview = selLatest ? cleanBoardPreviewLine(selLatest.text) : (selMember.activity || "");
  const selModel = formatSwarmModel(selMember.model, swarmState.server);
  const sentN = derived.postCountByAgent.get(selMember.name) || 0;
  const recvN = derived.mentionCountByAgent.get(selMember.name) || 0;
  const selStateText = isMemberWorking(selMember)
    ? "Working"
    : isMemberNeedsInput(selMember)
      ? "Needs Input"
      : isMemberError(selMember)
        ? "Error"
        : (selTask?.status === "done" || selMember.killed)
          ? "Done"
          : "Waiting";

  const inspectorHTML = `<section class="swarm-inspector" data-sw-c="${selSlot}">
    <div class="swarm-insp-head">
      ${swarmAvatarSVG(selMember.name, selSlot, 32)}
      <div class="swarm-insp-copy">
        <div class="swarm-insp-top">
          <span class="swarm-insp-name" data-sw-c="${selSlot}">@${esc(selMember.name)}</span>
          <span class="swarm-insp-state">${esc(selStateText)}</span>
        </div>
        <div class="swarm-insp-meta">${selModel ? `<span>${esc(selModel)}</span>` : ""}<span>Sent ${sentN}</span><span>Tagged ${recvN}</span></div>
      </div>
    </div>
    ${selTask?.title ? `<div class="swarm-insp-task">${typeof renderPreviewInline === "function" ? renderPreviewInline(selTask.title) : esc(selTask.title)}</div>` : ""}
    ${selPreview ? `<div class="swarm-insp-sub">${typeof renderPreviewInline === "function" ? renderPreviewInline(selPreview) : esc(selPreview)}</div>` : ""}
    <div class="swarm-insp-actions">
      ${selMember.conversationId ? `<button type="button" class="swarm-insp-btn primary" data-swarm-open="${esc(selMember.conversationId)}" data-swarm-member="${esc(selMember.name)}">Open Chat</button>` : ""}
      ${!selMember.killed ? `<button type="button" class="swarm-insp-btn" data-swarm-steer="${esc(selMember.name)}">Steer</button>` : ""}
      <button type="button" class="swarm-insp-btn" data-swarm-at="${esc(selMember.name)}">Board Posts</button>
    </div>
  </section>`;

  // Last 4 board handoffs for instant situational awareness
  const recentPosts = (data.board || []).slice(-4).reverse();
  const handoffsHTML = recentPosts.length
    ? `<section class="swarm-section">
        <h3 class="swarm-section-title">Recent Handoffs</h3>
        <div class="group swarm-group">${recentPosts.map((p) => {
          const fromSlot = memberColorSlot(p.agent, derived.colorMap);
          const recips = (p.mentions || []).filter((m) => m.toLowerCase() !== p.agent.toLowerCase()).slice(0, 2);
          const line = cleanBoardPreviewLine(p.text);
          return `<button type="button" class="swarm-handoff-row" data-swarm-jump="${p.seq}">
            <div class="swarm-handoff-top">
              <span class="swarm-at static" data-sw-c="${fromSlot}">@${esc(p.agent)}</span>
              ${recips.length ? `<span class="swarm-post-arrow" aria-hidden="true">→</span>${recips.map((r) => `<span class="swarm-at static" data-sw-c="${memberColorSlot(r, derived.colorMap)}">@${esc(r)}</span>`).join("")}` : ""}
              <span class="swarm-handoff-seq">#${p.seq}</span>
            </div>
            ${line ? `<div class="swarm-handoff-line">${typeof renderPreviewInline === "function" ? renderPreviewInline(line) : esc(line)}</div>` : ""}
          </button>`;
        }).join("")}</div>
      </section>`
    : "";

  // Store edge geometry for smooth rAF bee animation
  swarmState.graphRuntime = {
    sparkEdges,
    nodes: layout.nodes,
    selectedName,
  };

  return `<div class="swarm-graph-wrap">
    <div class="swarm-graph-stage" id="swarm-graph-stage">
      <div class="swarm-graph-canvas" style="aspect-ratio:${layout.W} / ${layout.H}">
        <svg class="swarm-graph-svg" viewBox="0 0 ${layout.W} ${layout.H}" preserveAspectRatio="none" aria-hidden="true">
          <g class="swarm-edges">${edgesSVG}</g>
          <g class="swarm-sparks">${sparksSVG}</g>
        </svg>
        <div class="swarm-graph-nodes">${nodesHTML}</div>
      </div>
      ${flowBtnHTML}
    </div>
    ${inspectorHTML}
    ${handoffsHTML}
  </div>`;
}

function startGraphAnimation() {
  if (swarmState.graphRaf) {
    cancelAnimationFrame(swarmState.graphRaf);
    swarmState.graphRaf = 0;
  }
  if (S.view !== "swarm" || swarmState.tab !== "graph") return;
  if (swarmAsleep()) return;
  if (swarmState.graphFlowPaused) return;
  if (typeof matchMedia === "function" && matchMedia("(prefers-reduced-motion: reduce)").matches) return;

  const rt = swarmState.graphRuntime;
  if (!rt || (!rt.sparkEdges.length && !rt.nodes.some((n) => n.working))) return;

  const stage = $("swarm-graph-stage");
  if (!stage) return;
  const sparkEls = [...stage.querySelectorAll(".swarm-spark")];
  const workingNodeEls = [...stage.querySelectorAll(".swarm-gnode.working")];
  if (!sparkEls.length && !workingNodeEls.length) return;

  const startTs = performance.now();
  const tick = (now) => {
    if (S.view !== "swarm" || swarmState.tab !== "graph" || document.visibilityState !== "visible" || swarmState.graphFlowPaused) {
      swarmState.graphRaf = 0;
      return;
    }
    const elapsed = (now - startTs) * 0.001;
    for (let i = 0; i < sparkEls.length && i < rt.sparkEdges.length; i++) {
      const e = rt.sparkEdges[i];
      const speed = e.active ? 0.55 : 0.28;
      const t = (elapsed * speed + i * 0.23) % 1;
      const u = 1 - t;
      const x = u * u * e.ax + 2 * u * t * e.qx + t * t * e.bx;
      const y = u * u * e.ay + 2 * u * t * e.qy + t * t * e.by;
      const el = sparkEls[i];
      el.setAttribute("cx", x.toFixed(1));
      el.setAttribute("cy", y.toFixed(1));
      const touchesSel = !rt.selectedName || e.from === rt.selectedName || e.to === rt.selectedName;
      const edgeFade = Math.sin(t * Math.PI);
      el.style.opacity = (touchesSel ? 0.95 * edgeFade : 0.18 * edgeFade).toFixed(2);
    }
    // Gentle organic hovering motion strictly for live working bees
    for (let i = 0; i < workingNodeEls.length; i++) {
      const phase = elapsed * 2.4 + i * 1.7;
      const dx = Math.cos(phase) * 2.5;
      const dy = Math.sin(phase * 1.3) * 3.0;
      workingNodeEls[i].style.setProperty("--bee-dx", `${dx.toFixed(1)}px`);
      workingNodeEls[i].style.setProperty("--bee-dy", `${dy.toFixed(1)}px`);
    }
    swarmState.graphRaf = requestAnimationFrame(tick);
  };
  swarmState.graphRaf = requestAnimationFrame(tick);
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

  const colorMap = buildMemberColorMap(swarmState.data);
  const slot = memberColorSlot(swarmState.target, colorMap);
  labelEl.textContent = swarmTargetLabel(swarmState.target);
  btnEl.dataset.swC = String(slot);
  btnEl.setAttribute("aria-expanded", swarmState.pickerOpen ? "true" : "false");
  pickerEl.classList.toggle("hidden", !swarmState.pickerOpen);

  if (swarmState.pickerOpen) {
    const choices = swarmTargetChoices();
    pickerEl.innerHTML = choices.map((item) => {
      const selected = item.id === swarmState.target;
      const cSlot = memberColorSlot(item.id, colorMap);
      return `<button type="button" class="swarm-target-opt${selected ? " on" : ""}" data-sw-c="${cSlot}" role="option" aria-selected="${selected ? "true" : "false"}" data-swarm-pick-target="${esc(item.id)}">${esc(item.label)}</button>`;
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
    swarmState.tasksExpanded,
    [...swarmState.expandedThreads].sort(),
    [...swarmState.expandedPosts].sort((a, b) => a - b),
    swarmState.boardSearch,
    swarmState.boardFilter,
    swarmState.boardFilterOpen,
    swarmState.highlightSeq,
    swarmState.graphSelected,
    swarmState.graphFlowPaused,
    swarmState.data,
  ]);
}

function renderSwarmView({ forceRender = false, preservePrepend = null, stickBoardBottom = false, restoreTabScroll = false, scrollToSeq = 0 } = {}) {
  if (S.view !== "swarm") return;
  renderSwarmHeader();
  renderSwarmSteerBar();

  const bodyEl = $("swarm-body");
  if (!bodyEl) return;

  const renderKey = computeSwarmRenderKey();
  if (!forceRender && renderKey === swarmState.lastRenderKey) return;
  swarmState.lastRenderKey = renderKey;

  // Preserve search input focus + cursor when typing inside Board search
  const activeSearch = document.activeElement?.id === "swarm-board-search";
  const selStart = activeSearch ? document.activeElement.selectionStart : null;
  const selEnd = activeSearch ? document.activeElement.selectionEnd : null;

  stopGraphAnimation();
  const currentTop = bodyEl.scrollTop;
  let html = "";

  if (swarmState.loading && !swarmState.data) {
    html = swarmSkeletonHTML(swarmState.tab);
  } else if (swarmState.error && !swarmState.data) {
    html = `<div class="empty"><b>Could Not Load Swarm</b><p>${esc(swarmState.error)}</p><div class="empty-actions"><button type="button" class="btn" data-swarm-retry>Try Again</button></div></div>`;
  } else if (!swarmState.data || !swarmState.data.hasSwarm) {
    html = '<div class="empty"><b>No Swarm For This Chat</b>Start a swarm in this thread to inspect its tasks, board, members, and graph.</div>';
  } else {
    const derived = buildSwarmDerived(swarmState.data);
    const notice = swarmState.error
      ? `<div class="swarm-inline-notice" role="status"><span>${esc(swarmState.error)}</span><button type="button" class="swarm-retry-inline" data-swarm-retry>Retry</button></div>`
      : "";
    if (swarmState.tab === "overview") html = notice + renderOverviewHTML(swarmState.data, derived);
    else if (swarmState.tab === "board") html = notice + renderBoardHTML(swarmState.data, derived);
    else if (swarmState.tab === "members") html = notice + renderMembersHTML(swarmState.data, derived);
    else html = notice + renderGraphHTML(swarmState.data, derived);
  }

  bodyEl.innerHTML = html;

  if (activeSearch) {
    const inp = $("swarm-board-search");
    if (inp) {
      inp.focus();
      if (selStart != null && selEnd != null) {
        try { inp.setSelectionRange(selStart, selEnd); } catch {}
      }
    }
  }

  if (scrollToSeq > 0) {
    const postEl = bodyEl.querySelector(`[data-swarm-seq="${scrollToSeq}"]`);
    if (postEl) {
      postEl.scrollIntoView({ behavior: "auto", block: "center" });
      clearTimeout(swarmState.highlightTimer);
      swarmState.highlightTimer = setTimeout(() => {
        swarmState.highlightSeq = 0;
        postEl.classList.remove("flash");
      }, 1800);
    }
  } else if (preservePrepend) {
    const delta = bodyEl.scrollHeight - preservePrepend.prevScrollHeight;
    bodyEl.scrollTop = Math.max(0, preservePrepend.prevScrollTop + delta);
  } else if (stickBoardBottom || (swarmState.tab === "board" && !swarmState.boardAutoScrolled && swarmState.data?.board?.length && !swarmState.boardSearch && !swarmState.boardFilter)) {
    swarmState.boardAutoScrolled = true;
    bodyEl.scrollTo({ top: bodyEl.scrollHeight, behavior: "instant" });
  } else if (restoreTabScroll) {
    bodyEl.scrollTo({ top: swarmState.tabScroll[swarmState.tab] || 0, behavior: "instant" });
  } else {
    bodyEl.scrollTo({ top: currentTop, behavior: "instant" });
  }

  if (swarmState.tab === "graph") startGraphAnimation();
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

// Live Screen covers this view without hiding it, so it says when to sleep.
window.pauseSwarmView = () => stopSwarmPoll();
window.resumeSwarmView = () => {
  if (S.view !== "swarm" || swarmAsleep()) return;
  fetchSwarm({ silent: true, force: true });
  scheduleSwarmPoll();
  if (swarmState.tab === "graph") startGraphAnimation();
};

$("swarm-tabs")?.addEventListener("click", (event) => {
  const btn = event.target.closest("[data-swarm-tab]");
  if (!btn) return;
  setSwarmTab(btn.dataset.swarmTab, true);
});

$("swarm-body")?.addEventListener("input", (event) => {
  if (event.target?.id === "swarm-board-search") {
    swarmState.boardSearch = event.target.value;
    renderSwarmView({ forceRender: true });
  }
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

  if (target.closest("[data-swarm-toggle-tasks]")) {
    swarmState.tasksExpanded = !swarmState.tasksExpanded;
    renderSwarmView({ forceRender: true });
    return;
  }

  const toggleThread = target.closest("[data-swarm-toggle-thread]");
  if (toggleThread) {
    const tid = toggleThread.dataset.swarmToggleThread;
    if (swarmState.expandedThreads.has(tid)) swarmState.expandedThreads.delete(tid);
    else swarmState.expandedThreads.add(tid);
    renderSwarmView({ forceRender: true });
    return;
  }

  if (target.closest("[data-swarm-clear-search]")) {
    swarmState.boardSearch = "";
    renderSwarmView({ forceRender: true });
    return;
  }

  if (target.closest("[data-swarm-toggle-filter]")) {
    swarmState.boardFilterOpen = !swarmState.boardFilterOpen;
    renderSwarmView({ forceRender: true });
    return;
  }

  const fchip = target.closest("[data-swarm-filter]");
  if (fchip) {
    const val = fchip.dataset.swarmFilter || "";
    swarmState.boardFilter = swarmState.boardFilter.toLowerCase() === val.toLowerCase() ? "" : val;
    renderSwarmView({ forceRender: true });
    return;
  }

  const jumpBtn = target.closest("[data-swarm-jump]");
  if (jumpBtn) {
    const seq = Number(jumpBtn.dataset.swarmJump);
    if (seq > 0) {
      swarmState.boardSearch = "";
      swarmState.boardFilter = "";
      swarmState.expandedPosts.add(seq);
      setSwarmTab("board", true, { jumpSeq: seq });
    }
    return;
  }

  const atBtn = target.closest("[data-swarm-at]");
  if (atBtn) {
    event.stopPropagation();
    const who = atBtn.dataset.swarmAt || "";
    if (!who) return;
    if (swarmState.tab === "board") {
      swarmState.boardFilter = swarmState.boardFilter.toLowerCase() === who.toLowerCase() ? "" : who;
      swarmState.boardFilterOpen = Boolean(swarmState.boardFilter);
      renderSwarmView({ forceRender: true });
    } else {
      swarmState.boardFilter = who;
      swarmState.boardFilterOpen = true;
      setSwarmTab("board", true);
    }
    return;
  }

  const nodeBtn = target.closest("[data-swarm-node]");
  if (nodeBtn) {
    swarmState.graphSelected = nodeBtn.dataset.swarmNode || "";
    renderSwarmView({ forceRender: true });
    return;
  }

  if (target.closest("[data-swarm-toggle-flow]")) {
    swarmState.graphFlowPaused = !swarmState.graphFlowPaused;
    renderSwarmView({ forceRender: true });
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
    if (swarmState.tab === "graph") startGraphAnimation();
  }
});
window.addEventListener("pagehide", stopSwarmPoll);
document.addEventListener("freeze", stopSwarmPoll);
