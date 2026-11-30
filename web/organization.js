"use strict";

window.expandedTrees = window.expandedTrees || new Set();
window.treeChildLimits = window.treeChildLimits || new Map();

window.nativeGroupsFor = () => {
  const groups=[];
  for(const [server,c] of conns) {
    if(S.machine!=='all' && S.machine!==server)continue;
    if (S.provider === 'all') {
      for (const p of PROVIDERS) {
        const glist = c.byProvider?.[p]?.groups || store.get('groups:' + server + ':' + p, []);
        for (const group of glist) groups.push({ ...group, server, provider: p });
      }
    } else {
      for(const group of c.groups || [])groups.push({...group,server,provider:S.provider});
    }
  }
  return groups.sort((a,b)=>(a.order||0)-(b.order||0) || a.name.localeCompare(b.name));
};
window.nativeGroupRow = group => {
  const multi = S.servers.length > 1 && S.machine === 'all';
  const allAgents = S.provider === 'all' && group.provider && group.provider !== 'all';
  const bits = [];
  if (group.attention) bits.push('<span class="badge need"><span class="dot"></span>Needs You</span>');
  else if (group.running) bits.push(`<span class="badge run"><span class="dot"></span>${group.running} Running</span>`);
  if (allAgents) bits.push(`<span class="badge agent">${providerLogoSVG(group.provider, 'agent-ico xs')}${esc(providerShortName(group.provider))}</span>`);
  if (typeof group.count === 'number' && group.count > 0) bits.push(`<span>${group.count} ${group.count === 1 ? 'Chat' : 'Chats'}</span>`);
  if (multi || !bits.length) bits.push(`<span>${esc(serverName(group.server))}</span>`);
  const when = group.recency ? `<span class="when">${ago(group.recency)}</span>` : I.chev;
  return `<button class="row proj" data-native-group="${esc(group.id)}" data-server="${esc(group.server)}" data-group-provider="${esc(group.provider || S.provider)}">${I.folder}<span class="main"><span class="t">${esc(group.name)}</span><span class="s">${bits.join('')}</span></span>${when}</button>`;
};

function renderSubsessionTreeItem(parent, agent, provider) {
  const label = typeof window.subsessionLabel === 'function' ? window.subsessionLabel(agent) : (agent.title || agent.agentName || 'Subsession');
  const status = typeof window.subsessionStatus === 'function' ? window.subsessionStatus(agent) : (agent.running ? 'Working' : 'Done');
  const clean = v => (typeof cleanThreadText === 'function' ? cleanThreadText(v) : String(v || '').trim());
  const detail = clean(agent.activity) || clean(agent.lastMsg) || clean(agent.preview) || '';
  const statusCls = agent.running ? 'badge run' : (agent.agentState === 'failed' || agent.agentState === 'stopped' || agent.lastErr ? 'badge err' : '');
  const statusHTML = statusCls ? `<span class="${statusCls}">${agent.running ? '<span class="dot"></span>' : ''}${esc(status)}</span>` : `<span>${esc(status)}</span>`;
  const detailHTML = detail && detail !== label ? `<span class="msg">${esc(detail)}</span>` : '';
  const whenHTML = agent.recency ? `<span class="when">${ago(agent.recency)}</span>` : '';
  return `<button type="button" class="row subsession-row" data-tree-agent="${esc(agent.id)}" data-tree-parent="${esc(parent.id)}" data-tree-server="${esc(parent.sid)}" data-tree-provider="${esc(provider)}">${agent.kind === 'command' ? I.term : I.agent}<div class="main"><div class="t">${esc(label)}</div><div class="s">${statusHTML}${detailHTML}</div></div>${whenHTML}</button>`;
}

// Connect indexed ancestors before filtering so a matching child keeps its
// parent context. Subagents render in a collapsible inline tree and open in
// their dedicated read-only transcript viewer.
window.sessionTreeRows = (selected,universe,options={}) => {
  const provOf = t => t.provider || (S.provider === 'all' ? 'codex' : S.provider);
  const key=t=>t.sid+':'+provOf(t)+':'+t.id,byKey=new Map();
  for(const t of [...selected,...universe])if(!byKey.has(key(t)))byKey.set(key(t),t);
  const wanted=new Set(selected.map(key));
  for(const t of selected) {
    let parent=t.parentId;const seen=new Set([key(t)]);const tp = provOf(t);
    for(let i=0;parent && i<32;i++) {
      const id=t.sid+':'+tp+':'+parent,node=byKey.get(id);
      if(!node || seen.has(id))break;
      seen.add(id);wanted.add(id);parent=node.parentId;
    }
  }
  const children=new Map();
  for(const id of wanted) {
    const t=byKey.get(id),parent=t.sid+':'+provOf(t)+':'+t.parentId;
    if(t.parentId && wanted.has(parent) && parent!==id) {
      if(!children.has(parent))children.set(parent,[]);children.get(parent).push(id);
    }
  }
  for(const list of children.values())list.sort((a,b)=>byKey.get(b).recency-byKey.get(a).recency);
  const escHTML = typeof esc === 'function' ? esc : v => String(v ?? '');
  const emitted=new Set(),draw=(id,depth=0)=>{
    if(emitted.has(id))return '';emitted.add(id);
    const node = byKey.get(id);
    if (!node) return '';
    const nodeProv = provOf(node);
    const forkedIds = depth < 32 ? (children.get(id) || []) : [];
    const nestedForks = forkedIds.map(child => draw(child, depth + 1)).join('');
    const subCount = Number(node.subagentCount) || 0;
    let subHTML = '';
    if (subCount > 0 && depth < 32) {
      const isExpanded = window.expandedTrees.has(id);
      const toggleLabel = subCount === 1 ? '1 Subsession' : `${subCount} Subsessions`;
      const peek = window.peekSubsessions?.(node.sid, node.id, nodeProv);
      const workingCount = peek?.agents ? peek.agents.filter(a => a.running).length : 0;
      const workingBadge = workingCount > 0 ? `<span class="badge run"><span class="dot"></span>${workingCount} Working</span>` : '';
      const chev = typeof I !== 'undefined' && I.chev ? I.chev : '';
      subHTML += `<button type="button" class="tree-toggle${isExpanded ? ' open' : ''}" data-tree-toggle="${escHTML(id)}" data-tree-server="${escHTML(node.sid)}" data-tree-id="${escHTML(node.id)}" data-tree-provider="${escHTML(nodeProv)}" data-tree-has-sub="1" aria-expanded="${isExpanded ? 'true' : 'false'}">${chev}<span>${escHTML(toggleLabel)}</span>${workingBadge}</button>`;
      if (isExpanded) {
        let inner = '';
        if (!peek || (peek.pending && !peek.agents?.length)) {
          inner = `<div class="tree-status">Loading Subsessions...</div>`;
        } else if (peek.error && !peek.agents?.length) {
          inner = `<div class="tree-status err">${escHTML(peek.error)}</div>`;
        } else if (peek.agents?.length) {
          const limit = window.treeChildLimits.get(id) || 10;
          const shown = peek.agents.slice(0, limit);
          inner = shown.map(a => `<div class="session-tree-node">${renderSubsessionTreeItem(node, a, nodeProv)}</div>`).join('');
          if (peek.agents.length > limit) {
            inner += `<button type="button" class="tree-more" data-tree-more="${escHTML(id)}">Show All ${peek.agents.length} Subsessions</button>`;
          }
        } else {
          inner = `<div class="tree-status">No Subsessions Found</div>`;
        }
        subHTML += `<div class="${depth<6?'session-tree-children':'session-tree-flat'}" role="group" aria-label="Subsessions">${inner}</div>`;
      }
    }
    const forkWrap = nestedForks ? `<div class="${depth<6?'session-tree-children':'session-tree-flat'}" role="group" aria-label="Child Chats">${nestedForks}</div>` : '';
    return `<div class="session-tree-node">${threadRow(node,options)}${subHTML}${forkWrap}</div>`;
  };
  let html='';
  for(const t of selected) {
    let id=key(t);const seen=new Set();const tp = provOf(t);
    while(byKey.get(id)?.parentId && wanted.has(t.sid+':'+tp+':'+byKey.get(id).parentId)) {
      if(seen.has(id))break;seen.add(id);id=t.sid+':'+tp+':'+byKey.get(id).parentId;
    }
    html+=draw(id);
  }
  for(const id of wanted)html+=draw(id);
  return html;
};

window.handleTreeInteraction = (event, rerender) => {
  const agentBtn = event.target.closest('[data-tree-agent]');
  if (agentBtn) {
    const prov = agentBtn.dataset.treeProvider || S.provider;
    window.openSubsessionFromTree?.(agentBtn.dataset.treeServer, agentBtn.dataset.treeParent, agentBtn.dataset.treeAgent, prov);
    return true;
  }
  const moreBtn = event.target.closest('[data-tree-more]');
  if (moreBtn) {
    window.treeChildLimits.set(moreBtn.dataset.treeMore, 1000);
    rerender();
    return true;
  }
  const toggleBtn = event.target.closest('[data-tree-toggle]');
  if (toggleBtn) {
    const k = toggleBtn.dataset.treeToggle;
    if (window.expandedTrees.has(k)) {
      window.expandedTrees.delete(k);
      rerender();
    } else {
      window.expandedTrees.add(k);
      rerender();
      if (toggleBtn.dataset.treeHasSub === '1' && typeof window.readSubsessions === 'function') {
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

let groupGeneration=0;
window.openNativeGroup = async(server,id,push,groupProvider) => {
  const prov = (groupProvider && groupProvider !== 'all') ? groupProvider : (S.provider === 'all' ? 'codex' : S.provider);
  const c=conns.get(server);
  const groupList = S.provider === 'all' ? (c?.byProvider?.[prov]?.groups || store.get('groups:' + server + ':' + prov, [])) : (c?.groups || []);
  const group=groupList.find(g=>g.id===id);
  if(!c || !group){toast('This group is no longer available');return;}
  const selection={server,id,name:group.name,provider:prov,rows:null,error:''};
  S.group=selection;S.cwd=group.roots?.[0] || '';S.projectCliOpen=false;
  if(push)history.pushState({view:'project',group:{server,id,provider:prov},provider:S.provider},'');
  $('p-search').value='';show('project');renderNativeProject();$('project-list').scrollTop=0;
  const generation=++groupGeneration;
  const result=await c.call({op:'group',id,provider:prov},15000);
  if(generation!==groupGeneration || S.group!==selection)return;
  if(result.ok) {
    selection.rows=(result.threads || []).filter(t=>!t.subagent).map(t=>({...t,sid:server,provider:t.provider||prov}));
    if(!S.cwd)S.cwd=selection.rows[0]?.cwd || '';
  } else selection.error=nice(result.msg);
  renderNativeProject();
};
window.renderNativeProject = () => {
  const group=S.group;if(!group || S.view!=='project')return;
  const source=allThreads(),latest=new Map(source.filter(t=>t.sid===group.server).map(t=>[t.id,t]));
  const indexed=group.rows ? group.rows.map(t=>latest.get(t.id) || t) : source.filter(t=>t.sid===group.server);
  const members=new Set(indexed.filter(t=>t.groupIds?.includes(group.id)).map(t=>t.id));
  for(let i=0;i<32;i++) {
    let changed=false;
    for(const t of indexed)if(!members.has(t.id) && members.has(t.parentId)){members.add(t.id);changed=true;}
    if(!changed)break;
  }
  const rows=indexed.filter(t=>members.has(t.id));
  const q=$('p-search').value.toLocaleLowerCase().trim();
  const matchRow = t => `${t.displayTitle||''} ${t.title||''} ${t.preview||''} ${t.lastMsg||''} ${cleanThreadText(t.displayTitle)} ${cleanThreadText(t.title)} ${cleanThreadText(t.preview)}`.toLocaleLowerCase().includes(q);
  const selected=q ? rows.filter(matchRow) : rows;
  $('p-title').textContent=group.name;$('p-sub').textContent=serverName(group.server);
  const list=$('project-list'),top=list.scrollTop;
  let bodyHTML = '';
  if (group.rows===null && !group.error) bodyHTML += `<div class="group-loading">${loadingHTML('Loading Chats')}</div>`;
  if (selected.length) {
    const userRows = selected.filter(t => t.origin !== 'cli');
    const cliRows = selected.filter(t => t.origin === 'cli');
    if (!q && userRows.length && cliRows.length) {
      bodyHTML += `<div class="sec">Chats<span class="n">${userRows.length}</span></div><div class="group">${sessionTreeRows(userRows,[...indexed,...source],{project:false})}</div>`;
      const cliRun = cliRows.filter(t => t.running).length;
      const runBadge = cliRun ? `<span class="badge run"><span class="dot"></span>${cliRun} Running</span>` : '';
      bodyHTML += `<button type="button" class="sec ${S.projectCliOpen ? '' : 'closed'}" data-x="proj-cli">CLI And Automated<span class="n">${cliRows.length}</span>${runBadge}${I.down}</button>`;
      if (S.projectCliOpen) bodyHTML += `<div class="group">${sessionTreeRows(cliRows,[...indexed,...source],{project:false})}</div>`;
    } else {
      bodyHTML += `<div class="sec">Chats<span class="n">${selected.length}</span></div><div class="group">${sessionTreeRows(selected,[...indexed,...source],{project:false})}</div>`;
    }
  } else if (group.rows!==null) {
    bodyHTML += '<div class="empty"><b>No Local Chats In This Group</b></div>';
  }
  if (group.error) bodyHTML += `<div class="empty"><p>${esc(group.error)}</p><button class="btn" data-group-retry>Try Again</button></div>`;
  list.innerHTML = bodyHTML;
  list.querySelector('[data-group-retry]')?.addEventListener('click',()=>openNativeGroup(group.server,group.id,false));
  list.scrollTop=top;
};
scheduleRender();
