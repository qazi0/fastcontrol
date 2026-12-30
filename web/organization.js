"use strict";

window.expandedTrees = window.expandedTrees || new Set();
window.treeChildLimits = window.treeChildLimits || new Map();

const liveSubsessionPrefetchAt = new Map();

window.nativeGroupsFor = (filter = S.agentFilter || S.provider) => {
  const groups = [];
  for (const [server, c] of conns) {
    if (S.machine !== "all" && S.machine !== server) continue;
    if (filter === "all") {
      for (const p of PROVIDERS) {
        const glist = c.byProvider?.[p]?.groups || store.get("groups:" + server + ":" + p, []);
        for (const group of glist) groups.push({ ...group, server, provider: p });
      }
    } else {
      const glist = c.byProvider?.[filter]?.groups || (S.provider === filter ? c.groups : []) || store.get("groups:" + server + ":" + filter, []);
      for (const group of glist) groups.push({ ...group, server, provider: filter });
    }
  }
  return groups.sort((a, b) => (a.order || 0) - (b.order || 0) || a.name.localeCompare(b.name));
};
window.nativeGroupRow = group => {
  const multi = S.servers.length > 1 && S.machine === "all";
  const allAgents = ((S.view === "home" || S.view === "project") ? S.agentFilter === "all" : S.provider === "all") && group.provider && group.provider !== "all";
  const bits = [];
  if (group.attention) bits.push('<span class="badge need"><span class="dot"></span>Needs You</span>');
  else if (group.running) bits.push(`<span class="badge run"><span class="dot"></span>${group.running} Running</span>`);
  if (allAgents) bits.push(`<span class="badge agent">${providerLogoSVG(group.provider, "agent-ico xs")}${esc(providerShortName(group.provider))}</span>`);
  if (typeof group.count === "number" && group.count > 0) bits.push(`<span>${group.count} ${group.count === 1 ? "Chat" : "Chats"}</span>`);
  if (multi || !bits.length) bits.push(`<span>${esc(serverName(group.server))}</span>`);
  const when = group.recency ? `<span class="when">${ago(group.recency)}</span>` : "";
  const nameHTML = typeof renderPreviewInline === "function" ? renderPreviewInline(group.name) : esc(group.name);
  return `<button class="row proj" data-native-group="${esc(group.id)}" data-server="${esc(group.server)}" data-group-provider="${esc(group.provider || S.provider)}">${I.folder}<span class="main"><span class="t">${nameHTML}</span><span class="s">${bits.join("")}</span></span>${when}<span class="row-chev">${I.chev}</span></button>`;
};

function renderSubsessionRow(parent, agent, provider) {
  const label = typeof window.subsessionLabel === "function" ? window.subsessionLabel(agent) : (agent.title || agent.agentName || "Subsession");
  const status = typeof window.subsessionStatus === "function" ? window.subsessionStatus(agent) : (agent.running ? "Working" : "Done");
  const detail = typeof window.subsessionDetail === "function"
    ? window.subsessionDetail(agent, label)
    : (() => {
        const clean = v => (typeof cleanThreadText === "function" ? cleanThreadText(v) : String(v || "").trim());
        const d = clean(agent.activity) || clean(agent.lastMsg) || clean(agent.preview) || "";
        return d && d !== label && d.toLowerCase() !== "new conversation" ? d : "";
      })();
  const statusHTML = typeof window.subsessionStatusBadgeHTML === "function"
    ? window.subsessionStatusBadgeHTML(agent, { showFinished: false })
    : (agent.running
      ? `<span class="badge run"><span class="dot" aria-hidden="true"></span>${esc(status)}</span>`
      : "");
  const labelHTML = typeof renderPreviewInline === "function" ? renderPreviewInline(label) : esc(label);
  const detailHTML = detail ? `<span class="msg">${typeof renderPreviewInline === "function" ? renderPreviewInline(detail) : esc(detail)}</span>` : "";
  const subHTML = (statusHTML || detailHTML) ? `<div class="s">${statusHTML}${detailHTML}</div>` : "";
  const whenHTML = agent.recency ? `<span class="when">${ago(agent.recency)}</span>` : "";
  return `<button type="button" class="row subsession-row" data-tree-agent="${esc(agent.id)}" data-tree-parent="${esc(parent.id)}" data-tree-server="${esc(parent.sid)}" data-tree-provider="${esc(provider)}">${agent.kind === "command" ? I.term : I.agent}<div class="main"><div class="t">${labelHTML}</div>${subHTML}</div><span class="subsession-meta">${whenHTML}${I.chev}</span></button>`;
}
window.renderSubsessionRow = renderSubsessionRow;

function subsessionSkeletonHTML(count = 2) {
  const n = Math.max(1, Math.min(3, count));
  let html = "";
  for (let i = 0; i < n; i++) {
    html += '<div class="skel-row" aria-hidden="true"><span class="skel-ico"></span><span class="skel-lines"><span class="skel-line title"></span><span class="skel-line sub"></span></span><span class="skel-time"></span></div>';
  }
  return `<div class="tree-skeleton" role="status" aria-label="Loading Subsessions">${html}</div>`;
}

function scheduleLiveSubsessionPrefetch(server, id, provider) {
  if (typeof window.readSubsessions !== "function") return;
  if (!conns.get(server)?.ok) return;
  const k = server + ":" + provider + ":" + id;
  const now = Date.now();
  if (now - (liveSubsessionPrefetchAt.get(k) || 0) < 10000) return;
  liveSubsessionPrefetchAt.set(k, now);
  if (liveSubsessionPrefetchAt.size > 64) {
    liveSubsessionPrefetchAt.delete(liveSubsessionPrefetchAt.keys().next().value);
  }
  const viewProv = S.provider;
  window.readSubsessions(server, id, false, provider).then(() => {
    if ((S.view === "home" || S.view === "project") && (S.provider === viewProv || S.provider === provider)) {
      scheduleRender();
    }
  });
}

// Connect indexed ancestors before filtering so a matching child keeps its
// parent context. Subsessions render in a collapsible inline tree and open in
// their dedicated read-only transcript viewer.
window.sessionTreeRows = (selected, universe, options = {}) => {
  const provOf = t => t.provider || (S.provider === "all" ? "codex" : S.provider);
  const key = t => t.sid + ":" + provOf(t) + ":" + t.id, byKey = new Map();
  for (const t of [...selected, ...universe]) if (!byKey.has(key(t))) byKey.set(key(t), t);
  const wanted = new Set(selected.map(key));
  for (const t of selected) {
    let parent = t.parentId; const seen = new Set([key(t)]); const tp = provOf(t);
    for (let i = 0; parent && i < 32; i++) {
      const id = t.sid + ":" + tp + ":" + parent, node = byKey.get(id);
      if (!node || seen.has(id)) break;
      seen.add(id); wanted.add(id); parent = node.parentId;
    }
  }
  const children = new Map();
  for (const id of wanted) {
    const t = byKey.get(id), parent = t.sid + ":" + provOf(t) + ":" + t.parentId;
    if (t.parentId && wanted.has(parent) && parent !== id) {
      if (!children.has(parent)) children.set(parent, []); children.get(parent).push(id);
    }
  }
  for (const list of children.values()) list.sort((a, b) => byKey.get(b).recency - byKey.get(a).recency);
  const escHTML = typeof esc === "function" ? esc : v => String(v ?? "");
  let prefetched = 0;
  const emitted = new Set(), draw = (id, depth = 0) => {
    if (emitted.has(id)) return ""; emitted.add(id);
    const node = byKey.get(id);
    if (!node) return "";
    const nodeProv = provOf(node);
    const forkedIds = depth < 32 ? (children.get(id) || []) : [];
    const nestedForks = forkedIds.map(child => draw(child, depth + 1)).join("");
    const subCount = Number(node.subagentCount) || 0;
    let subHTML = "";
    if (subCount > 0 && depth < 32) {
      const isExpanded = window.expandedTrees.has(id);
      const peek = window.peekSubsessions?.(node.sid, node.id, nodeProv);
      if (node.running && (!peek || (!peek.at && !peek.pending)) && prefetched < 4) {
        prefetched++;
        scheduleLiveSubsessionPrefetch(node.sid, node.id, nodeProv);
      }
      const sortedAgents = peek?.agents?.length
        ? (typeof window.sortSubsessions === "function" ? window.sortSubsessions(peek.agents) : peek.agents)
        : null;
      const runningCount = sortedAgents
        ? sortedAgents.filter(a => (typeof window.isSubsessionRunning === "function" ? window.isSubsessionRunning(a) : !!a.running)).length
        : (Number(node.workingSubagentCount ?? node.runningSubagentCount ?? node.activeSubagentCount) || 0);
      const waitingCount = sortedAgents
        ? sortedAgents.filter(a => (typeof window.isSubsessionWaiting === "function" ? window.isSubsessionWaiting(a) : false)).length
        : (Number(node.waitingSubagentCount) || 0);
      const totalCount = sortedAgents ? Math.max(subCount, sortedAgents.length) : subCount;
      const totalLabel = totalCount === 1 ? "1 Subsession" : `${totalCount} Subsessions`;
      const summaryHTML = runningCount > 0
        ? `<span class="tree-toggle-live run"><span class="dot" aria-hidden="true"></span>${runningCount} Working</span><span class="tree-toggle-count">, ${escHTML(totalLabel)}</span>`
        : waitingCount > 0
          ? `<span class="tree-toggle-live wait"><span class="dot" aria-hidden="true"></span>${waitingCount} Waiting</span><span class="tree-toggle-count">, ${escHTML(totalLabel)}</span>`
          : `<span class="tree-toggle-count">${escHTML(totalLabel)}</span>`;
      const chev = typeof I !== "undefined" && I.chev ? I.chev : "";
      subHTML += `<button type="button" class="tree-toggle${isExpanded ? " open" : ""}" data-tree-toggle="${escHTML(id)}" data-tree-server="${escHTML(node.sid)}" data-tree-id="${escHTML(node.id)}" data-tree-provider="${escHTML(nodeProv)}" data-tree-has-sub="1" aria-expanded="${isExpanded ? "true" : "false"}">${chev}<span class="tree-toggle-text">${summaryHTML}</span></button>`;
      if (isExpanded) {
        let inner = "";
        if (!peek || (peek.pending && !peek.agents?.length)) {
          inner = subsessionSkeletonHTML(Math.min(totalCount, 2));
        } else if (peek.error && !peek.agents?.length) {
          inner = `<div class="tree-status err"><span>${escHTML(peek.error)}</span><button type="button" class="tree-retry" data-tree-retry="${escHTML(id)}" data-tree-server="${escHTML(node.sid)}" data-tree-id="${escHTML(node.id)}" data-tree-provider="${escHTML(nodeProv)}">Try Again</button></div>`;
        } else if (sortedAgents?.length) {
          const limit = window.treeChildLimits.get(id) || 10;
          const shown = sortedAgents.slice(0, limit);
          inner = shown.map(a => `<div class="session-tree-node">${renderSubsessionRow(node, a, nodeProv)}</div>`).join("");
          if (sortedAgents.length > limit) {
            inner += `<button type="button" class="tree-more" data-tree-more="${escHTML(id)}">Show All ${sortedAgents.length} Subsessions</button>`;
          }
        } else {
          inner = '<div class="tree-status">No Subsessions Found</div>';
        }
        subHTML += `<div class="${depth < 6 ? "session-tree-children" : "session-tree-flat"}" role="group" aria-label="Subsessions">${inner}</div>`;
      }
    }
    const forkWrap = nestedForks ? `<div class="${depth < 6 ? "session-tree-children" : "session-tree-flat"}" role="group" aria-label="Child Chats">${nestedForks}</div>` : "";
    const hasSubClass = subHTML ? " has-subsessions" : "";
    return `<div class="session-tree-node${hasSubClass}">${threadRow(node, options)}${subHTML}${forkWrap}</div>`;
  };
  let html = "";
  for (const t of selected) {
    let id = key(t); const seen = new Set(); const tp = provOf(t);
    while (byKey.get(id)?.parentId && wanted.has(t.sid + ":" + tp + ":" + byKey.get(id).parentId)) {
      if (seen.has(id)) break; seen.add(id); id = t.sid + ":" + tp + ":" + byKey.get(id).parentId;
    }
    html += draw(id);
  }
  for (const id of wanted) html += draw(id);
  return html;
};

window.handleTreeInteraction = (event, rerender) => {
  const agentBtn = event.target.closest("[data-tree-agent]");
  if (agentBtn) {
    const prov = agentBtn.dataset.treeProvider || S.provider;
    window.openSubsessionFromTree?.(agentBtn.dataset.treeServer, agentBtn.dataset.treeParent, agentBtn.dataset.treeAgent, prov);
    return true;
  }
  const retryBtn = event.target.closest("[data-tree-retry]");
  if (retryBtn) {
    const prov = retryBtn.dataset.treeProvider || S.provider;
    const viewProv = S.provider;
    if (typeof window.readSubsessions === "function") {
      window.readSubsessions(retryBtn.dataset.treeServer, retryBtn.dataset.treeId, true, prov).then(() => {
        if (S.provider === viewProv || S.provider === prov) rerender();
      });
      rerender();
    }
    return true;
  }
  const moreBtn = event.target.closest("[data-tree-more]");
  if (moreBtn) {
    window.treeChildLimits.set(moreBtn.dataset.treeMore, 1000);
    rerender();
    return true;
  }
  const toggleBtn = event.target.closest("[data-tree-toggle]");
  if (toggleBtn) {
    const k = toggleBtn.dataset.treeToggle;
    if (window.expandedTrees.has(k)) {
      window.expandedTrees.delete(k);
      rerender();
    } else {
      window.expandedTrees.add(k);
      rerender();
      if (toggleBtn.dataset.treeHasSub === "1" && typeof window.readSubsessions === "function") {
        const prov = toggleBtn.dataset.treeProvider || S.provider;
        const viewProv = S.provider;
        window.readSubsessions(toggleBtn.dataset.treeServer, toggleBtn.dataset.treeId, false, prov).then(() => {
          if (S.provider === viewProv || S.provider === prov) rerender();
        });
      }
    }
    return true;
  }
  return false;
};

let groupGeneration = 0;
window.openNativeGroup = async (server, id, push, groupProvider) => {
  const prov = (groupProvider && groupProvider !== "all") ? groupProvider : (S.provider === "all" ? "codex" : S.provider);
  const c = conns.get(server);
  const groupList = S.provider === "all" ? (c?.byProvider?.[prov]?.groups || store.get("groups:" + server + ":" + prov, [])) : (c?.groups || []);
  const group = groupList.find(g => g.id === id);
  if (!c || !group) { toast("This Group Is No Longer Available"); return; }
  const selection = { server, id, name: group.name, provider: prov, rows: null, error: "" };
  S.group = selection; S.cwd = group.roots?.[0] || ""; S.projectCliOpen = false;
  if (push) history.pushState({ view: "project", group: { server, id, provider: prov }, provider: S.provider }, "");
  $("p-search").value = ""; show("project"); renderNativeProject(); $("project-list").scrollTop = 0;
  const generation = ++groupGeneration;
  const result = await c.call({ op: "group", id, provider: prov }, 15000);
  if (generation !== groupGeneration || S.group !== selection) return;
  if (result.ok) {
    selection.rows = (result.threads || []).filter(t => !t.subagent).map(t => ({ ...t, sid: server, provider: t.provider || prov }));
    if (!S.cwd) S.cwd = selection.rows[0]?.cwd || "";
  } else selection.error = nice(result.msg);
  renderNativeProject();
};
window.renderNativeProject = () => {
  const group = S.group; if (!group || S.view !== "project") return;
  const source = allThreads(), latest = new Map(source.filter(t => t.sid === group.server).map(t => [t.id, t]));
  const indexed = group.rows ? group.rows.map(t => latest.get(t.id) || t) : source.filter(t => t.sid === group.server);
  const members = new Set(indexed.filter(t => t.groupIds?.includes(group.id)).map(t => t.id));
  for (let i = 0; i < 32; i++) {
    let changed = false;
    for (const t of indexed) if (!members.has(t.id) && members.has(t.parentId)) { members.add(t.id); changed = true; }
    if (!changed) break;
  }
  const rows = indexed.filter(t => members.has(t.id));
  const q = $("p-search").value.toLocaleLowerCase().trim();
  const matchRow = t => `${t.displayTitle || ""} ${t.title || ""} ${t.preview || ""} ${t.lastMsg || ""} ${cleanThreadText(t.displayTitle)} ${cleanThreadText(t.title)} ${cleanThreadText(t.preview)}`.toLocaleLowerCase().includes(q);
  const selected = q ? rows.filter(matchRow) : rows;
  $("p-title").textContent = group.name; $("p-sub").textContent = serverName(group.server);
  const list = $("project-list"), top = list.scrollTop;
  let bodyHTML = "";
  if (group.rows === null && !group.error) bodyHTML += `<div class="group-loading">${loadingHTML("Loading Chats")}</div>`;
  if (selected.length) {
    const userRows = selected.filter(t => t.origin !== "cli");
    const cliRows = selected.filter(t => t.origin === "cli");
    if (!q && userRows.length && cliRows.length) {
      bodyHTML += `<div class="sec">Chats<span class="n">${userRows.length}</span></div><div class="group">${sessionTreeRows(userRows, [...indexed, ...source], { project: false })}</div>`;
      const cliRun = cliRows.filter(t => t.running).length;
      const runBadge = cliRun ? `<span class="badge run"><span class="dot"></span>${cliRun} Running</span>` : "";
      bodyHTML += `<button type="button" class="sec ${S.projectCliOpen ? "" : "closed"}" data-x="proj-cli">CLI And Automated<span class="n">${cliRows.length}</span>${runBadge}${I.down}</button>`;
      if (S.projectCliOpen) bodyHTML += `<div class="group">${sessionTreeRows(cliRows, [...indexed, ...source], { project: false })}</div>`;
    } else {
      bodyHTML += `<div class="sec">Chats<span class="n">${selected.length}</span></div><div class="group">${sessionTreeRows(selected, [...indexed, ...source], { project: false })}</div>`;
    }
  } else if (group.rows !== null) {
    bodyHTML += '<div class="empty"><b>No Local Chats In This Group</b></div>';
  }
  if (group.error) bodyHTML += `<div class="empty"><p>${esc(group.error)}</p><button class="btn" data-group-retry>Try Again</button></div>`;
  list.innerHTML = bodyHTML;
  list.querySelector("[data-group-retry]")?.addEventListener("click", () => openNativeGroup(group.server, group.id, false));
  list.scrollTop = top;
};
scheduleRender();
