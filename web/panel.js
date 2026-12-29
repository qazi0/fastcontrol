"use strict";

// Control Panel: one page per computer, plus the bridge to the native Live Screen.
// Every screen, voice and settings control stays hidden until the relay reports
// the matching capability, so older relays keep a clean page.

const PANEL_RUN_LIMIT = 4;
const MOUSE_MODES = [{ id: "trackpad", label: "Trackpad" }, { id: "direct", label: "Direct Touch" }];
const ENGINE_TIPS = { parakeet: "Runs on the Mac Neural Engine", whisper: "Runs on the Mac", android: "Runs on This Phone" };
const PANEL_ICONS = {
  phone: svg('<path d="M5 4h4l2 5-2.5 1.5a11 11 0 005 5L15 13l5 2v4a2 2 0 01-2 2A16 16 0 013 6a2 2 0 012-2z"/>'),
  phoneEnd: svg('<path d="M3 14c5-5 13-5 18 0l-2.5 3-4-1.5V13a13 13 0 00-5 0v2.5l-4 1.5z"/>'),
  mic: svg('<rect x="9" y="2" width="6" height="12" rx="3"/><path d="M5 10v2a7 7 0 0014 0v-2M12 19v3M8 22h8"/>'),
  retry: svg('<path d="M20 8a8 8 0 10.2 7M20 3v5h-5"/>'),
  screen: svg('<rect x="3" y="4" width="18" height="12" rx="2"/><path d="M8 20h8M12 16v4"/>'),
  sliders: svg('<path d="M4 6h16M4 12h16M4 18h16"/><circle cx="9" cy="6" r="2"/><circle cx="15" cy="12" r="2"/><circle cx="10" cy="18" r="2"/>'),
};
const panelState = { data: new Map(), errors: new Map(), pending: new Map(), saving: new Map(), showAll: false, dictating: "", html: {}, homeUsageLoaded: new Set(), removed: null, wasOk: null };
let voiceCallState = { active: false, server: "", listening: false, running: false, text: "" };
let screenPrefs = null, coveredPlace = null;

// ----------------------------------------------------------- capabilities --

const nativeScreen = () => { try { return !!Native?.openScreen && (Native.screenVersion?.() || 0) >= 1; } catch { return false; } };
const isDesktopClient = () => { try { const p = Native?.clientPlatform?.(); return p === "macos" || p === "windows"; } catch { return false; } };
const desktopClientNoun = () => { try { return Native?.clientPlatform?.() === "windows" ? "This PC" : "This Mac"; } catch { return "This Mac"; } };
const isLocalSelfServer = (id) => {
  if (!isDesktopClient() || !id) return false;
  try { if (Native?.localServerId?.() === id) return true; } catch {}
  if (id === "this-mac" || id === "this-pc") return true;
  const s = S.servers.find((x) => x.id === id);
  return !!(s && /^https?:\/\/(127\.0\.0\.1|localhost)(:\d+)?(\/|$)/i.test(String(s.url || "")));
};
const hostCan = (id, capability) => !!conns.get(id)?.ok && !!conns.get(id).hostCaps?.[capability];
const isMacHost = (id) => {
  const platform = panelState.data.get(id)?.platform || S.servers.find((s) => s.id === id)?.platform || "";
  return !platform || platform === "darwin";
};
const hostNoun = (id) => (isMacHost(id) ? "Mac" : "Computer");
const engineTip = (id, engineId) => {
  if (engineId === "android") return ENGINE_TIPS.android;
  if (!isMacHost(id)) return "Runs on This Computer";
  return ENGINE_TIPS[engineId] || "";
};
const canFreefall = (id) => {
  if (!hostCan(id, "freefall")) return false;
  const data = panelState.data.get(id);
  if (data?.freefall && data.freefall.available === false) return false;
  if (data?.capabilities && data.capabilities.freefall === false) return false;
  return true;
};
const canOpenScreen = (id) => nativeScreen() && !isLocalSelfServer(id) && hostCan(id, "screen");
function readScreenPrefs() {
  if (screenPrefs || !Native?.getScreenPrefs) return screenPrefs || {};
  try { screenPrefs = JSON.parse(Native.getScreenPrefs()) || {}; } catch { screenPrefs = {}; }
  return screenPrefs;
}

// ------------------------------------------------------------------ data --

async function loadPanel(id) {
  const c = conns.get(id);
  if (!c?.ok || !c.hostCaps) return null;
  if (panelState.pending.has(id)) return panelState.pending.get(id);
  const request = (async () => {
    try {
      const response = await fetch(c.base + "/api/control-panel", { headers: { Authorization: "Bearer " + c.s.token }, signal: AbortSignal.timeout(8000) });
      if (!response.ok) throw Error("status");
      acceptPanel(id, await response.json());
    } catch { panelState.errors.set(id, "Could not read this computer's settings."); }
    finally { panelState.pending.delete(id); }
    refreshPanel(id);
    return panelState.data.get(id) || null;
  })();
  panelState.pending.set(id, request);
  return request;
}
// Pushes and replies can arrive out of order, so an older revision never wins.
function acceptPanel(id, message) {
  const next = message?.settings || message?.screen ? message : message?.controlPanel || message?.panel;
  if (!next || typeof next !== "object") return false;
  const current = panelState.data.get(id);
  if (current && Number(next.rev) < Number(current.rev)) return false;
  panelState.data.set(id, next);
  panelState.errors.delete(id);
  return true;
}
window.onControlPanel = (connection, message) => { if (acceptPanel(connection.s.id, message)) refreshPanel(connection.s.id); };
window.onHostHello = (connection) => {
  // A restarted relay counts revisions from the start again.
  const known = panelState.data.get(connection.s.id);
  if (known) panelState.data.set(connection.s.id, { ...known, rev: 0 });
  panelState.homeUsageLoaded.delete(connection.s.id);
  window.refreshScreenButtons();
  if (S.view === "panel" && S.panelServer === connection.s.id) { requestPanelThreads(connection.s.id); loadPanel(connection.s.id); }
  else if (S.view === "home" && connection.s.id === homeTargetId()) { loadPanel(connection.s.id); scheduleRender(); }
};
function requestPanelThreads(id) {
  const c = conns.get(id);
  if (!c?.ok) return;
  for (const p of PROVIDERS) if (p === "codex" ? c.capabilities?.codex !== false : !!c.capabilities?.[p]) c.send({ op: "threads", provider: p });
}
// The switch moves at once and moves back if the computer refuses the change.
async function savePanelSetting(id, patch) {
  const c = conns.get(id), data = panelState.data.get(id);
  if (!c?.ok || !data) { toast("Connect To This Computer First"); return false; }
  const saving = { ...(panelState.saving.get(id) || {}), ...patch };
  panelState.saving.set(id, saving);
  refreshPanel(id);
  const result = await c.call({ op: "controlPanelSet", ...patch }, 10000);
  const left = { ...(panelState.saving.get(id) || {}) };
  for (const key of Object.keys(patch)) if (left[key] === patch[key]) delete left[key];
  panelState.saving.set(id, left);
  if (result?.ok) {
    if (!acceptPanel(id, result)) panelState.data.set(id, { ...panelState.data.get(id), settings: { ...panelState.data.get(id)?.settings, ...patch } });
  } else toast(nice(result?.msg || "Could Not Save This Setting"));
  refreshPanel(id);
  return !!result?.ok;
}
const panelSettings = (id) => ({ ...panelState.data.get(id)?.settings, ...panelState.saving.get(id) });

// --------------------------------------------------------------- sections --

function runningSessions(id) {
  const c = conns.get(id);
  if (!c?.ok) return [];
  const rows = [];
  for (const provider of PROVIDERS) {
    const list = c.byProvider[provider]?.threads || (S.provider === provider ? c.threads : []);
    for (const t of list || []) if (!t.subagent && (t.running || t.attention)) rows.push({ ...t, provider });
  }
  if (!rows.length) {
    for (const t of panelState.data.get(id)?.agents?.activeSessions || []) if (t.running || t.needsYou) rows.push({ ...t, attention: t.needsYou, turnAt: t.updatedAt });
  }
  return rows.sort((a, b) => Number(!!b.attention) - Number(!!a.attention) || (b.turnAt || b.recency || 0) - (a.turnAt || a.recency || 0));
}
function runningRowHTML(t) {
  const title = cleanThreadText(t.displayTitle) || cleanThreadText(t.title) || cleanThreadText(t.preview) || "Untitled";
  const working = Number(t.swarmWorking) || 0;
  const sub = t.hasSwarm ? (working ? `Swarm, ${working} Working` : "Swarm") : t.cwd ? base(t.cwd) : providerName(t.provider);
  return `<button type="button" class="panel-row" data-run="${esc(t.id)}" data-provider="${esc(t.provider)}"${t.hasSwarm ? ' data-swarm="1"' : ""}>${providerLogoSVG(t.provider)}<span class="panel-copy"><span class="panel-title">${esc(title)}</span><span class="panel-sub">${esc(sub)}</span></span>${t.attention ? '<span class="badge need">Needs You</span>' : ""}${I.chev}</button>`;
}
function runningHTML(id) {
  const rows = runningSessions(id);
  if (!rows.length) return "";
  const shown = panelState.showAll ? rows : rows.slice(0, PANEL_RUN_LIMIT);
  const more = rows.length > PANEL_RUN_LIMIT ? `<button type="button" class="show-more" data-run-more>${panelState.showAll ? "Show Fewer" : `Show All ${rows.length}`}</button>` : "";
  return `<h2>Running</h2><div class="group">${shown.map(runningRowHTML).join("")}${more}</div>`;
}
function actionsHTML(id) {
  const c = conns.get(id), data = panelState.data.get(id), server = S.servers.find((s) => s.id === id);
  if (!c?.ok) return offlineHTML(id, c, server);
  const screen = data?.screen, permissions = screen?.permissions || {};
  const missing = screen && permissions.screenRecording === false ? "Screen Recording" : screen && permissions.accessibility === false ? "Accessibility" : "";
  const mine = voiceCallState.active && voiceCallState.server === id, dictating = panelState.dictating === id;
  let html = "";
  if (canOpenScreen(id)) {
    if (missing) {
      const guidance = missing === "Screen Recording"
        ? `Allow Screen Recording for FastControl in System Settings on ${esc(serverName(id))}, then restart FastControl so macOS applies it.`
        : `Allow Accessibility for FastControl in System Settings on ${esc(serverName(id))}, then restart FastControl if it does not update.`;
      const busy = panelState.restarting === id;
      html += `<p class="panel-note" role="status"><span class="dot wait"></span><span>${guidance}</span></p>` +
        `<button type="button" class="btn primary" data-do="restart-relay"${busy ? " disabled" : ""}>${PANEL_ICONS.retry}${busy ? "Restarting FastControl" : "Restart FastControl"}</button>`;
    } else {
      html += `<button type="button" class="btn primary" data-do="screen">${I.mac}Open Live Screen</button>`;
    }
  }
  // The phone ends its own stream before showing this page, so this is always another device.
  if (screen?.streaming && screen.metrics) {
    html += `<p class="panel-stream"><span>Live Screen Is Open on Another Device</span><span class="mono">${Math.round(Number(screen.metrics.fps) || 0)} FPS ${Math.round(Number(screen.metrics.rttMs) || 0)} ms</span></p>`;
  }
  const pair = [];
  if (nativeScreen() && Native.startVoiceCall && canFreefall(id)) pair.push(`<button type="button" class="btn" data-do="call" aria-pressed="${mine}">${mine ? PANEL_ICONS.phoneEnd : PANEL_ICONS.phone}${mine ? "End Voice Call" : "Start Voice Call"}</button>`);
  if (nativeScreen() && Native.startMacDictation && hostCan(id, "voice")) pair.push(`<button type="button" class="btn" data-do="dictate" aria-pressed="${dictating}">${PANEL_ICONS.mic}${dictating ? "Finish Dictation" : `Dictate To ${hostNoun(id)}`}</button>`);
  if (pair.length) html += pair.length === 2 ? `<div class="panel-pair">${pair.join("")}</div>` : pair[0];
  return html;
}
function offlineHTML(id, c, server) {
  const waiting = c?.state === "wait", job = recoveryJobs.get(id);
  const helpers = server ? recoveryChoices(server) : [];
  const detail = c?.state === "rejected" ? "The pairing token was refused. Pair this computer again." : "Keep the computer awake. Away from home, connect Tailscale on both devices.";
  return `<p class="panel-note" role="status"><span class="dot ${computerDotClass(c)}"></span><span>${waiting ? "Connecting" : esc(detail)}</span></p>` +
    `<button type="button" class="btn primary" data-do="reconnect"${waiting ? " disabled" : ""}>${PANEL_ICONS.retry}Reconnect</button>` +
    (job ? `<p class="panel-note" role="status"><span>${job.busy ? loadingHTML(job.text) : esc(job.text)}</span></p>` : "") +
    helpers.map(({ helper, peer }) => `<button type="button" class="btn" data-do="recover" data-helper="${esc(helper.s.id)}" data-peer="${esc(peer.id)}"${job?.busy ? " disabled" : ""} title="Reconnects Tailscale and Restarts the Relay over SSH">Restart Via ${esc(serverName(helper.s.id))}</button>`).join("");
}
const switchHTML = (key, label, on, tip = "") => `<button type="button" role="switch" aria-checked="${!!on}" class="switch-row" data-switch="${key}"${tip ? ` title="${esc(tip)}"` : ""}><span>${label}</span><span class="switch" aria-hidden="true"></span></button>`;
const segmentHTML = (key, label, options, value) => `<div class="panel-field"><span class="lab" id="pf-${key}">${label}</span><div class="segc" role="radiogroup" aria-labelledby="pf-${key}">${options.map((o) => `<button type="button" role="radio" aria-checked="${o.id === value}" data-seg="${key}" data-value="${esc(o.id)}"${o.disabled ? " disabled" : ""}${o.tip ? ` title="${esc(o.tip)}"` : ""}>${esc(o.label)}</button>`).join("")}</div></div>`;
function controlsHTML(id) {
  const c = conns.get(id), data = panelState.data.get(id);
  if (!c?.ok || !c.hostCaps) return "";
  if (!data) {
    if (panelState.errors.has(id)) return `<h2>Controls</h2><p class="panel-note" role="status"><span>${esc(panelState.errors.get(id))}</span><button type="button" class="btn" data-do="reload">Try Again</button></p>`;
    return `<h2>Controls</h2><div class="group" role="status" aria-label="Loading Controls">${'<div class="skel-row" aria-hidden="true"><span class="skel-lines"><span class="skel-line title"></span></span><span class="skel-time"></span></div>'.repeat(4)}</div>`;
  }
  const settings = panelSettings(id), phone = nativeScreen(), desktop = isDesktopClient(), prefs = phone ? readScreenPrefs() : {};
  const engines = data.speech?.engines || [], speech = data.speech || {};
  let html = "";
  if (phone && !desktop && engines.length) {
    const options = engines.map((e) => ({ id: e.id, label: e.id === "parakeet" ? "Parakeet" : e.id === "whisper" ? "Whisper" : e.id === "android" ? "Android" : e.label, disabled: e.ready === false && e.id !== "android", tip: engineTip(id, e.id) }));
    if (!options.some((o) => o.id === "android")) options.push({ id: "android", label: "Android", tip: ENGINE_TIPS.android });
    html += segmentHTML("sttProvider", "Dictation Engine", options, settings.sttProvider || prefs.dictationEngine);
  }
  if (speech.available === false && speech.installable !== false) {
    html += `<button type="button" class="panel-row" data-do="speech"><span class="panel-copy"><span class="panel-title">${speech.installing ? "Installing Speech Model" : "Install Speech Model"}</span>${speech.error ? `<span class="panel-sub err">${esc(speech.error)}</span>` : ""}</span>${speech.installing ? `<span class="panel-value">${Math.round(Number(speech.progress) || 0)}%</span>` : ""}${I.chev}</button>`;
  }
  if (phone && !desktop) html += segmentHTML("mouseMode", "Mouse Mode", MOUSE_MODES, prefs.mouseMode || settings.mouseMode || "trackpad");
  if (desktop && canOpenScreen(id)) html += switchHTML("openFullScreen", "Open In Full Screen", prefs.openFullScreen !== false, "Opens Live Screen In A Native Full Screen Space");
  if (canOpenScreen(id)) html += switchHTML("streamAudio", "Stream Audio", !!prefs.streamAudio, `Plays System Audio From The ${hostNoun(id)} During Live Screen`);
  if (hostCan(id, "clipboard") && !isLocalSelfServer(id)) html += switchHTML("autoSyncClipboard", "Sync Clipboard", settings.autoSyncClipboard, `Copies Text Between ${desktop ? desktopClientNoun() : "the Phone"} and the ${hostNoun(id)}`);
  if (phone && !isLocalSelfServer(id)) html += switchHTML("cursorHighlightGlow", "Cursor Highlight", prefs.cursorHighlight ?? settings.cursorHighlightGlow, `Marks the ${hostNoun(id)} Pointer on Live Screen`);
  const providers = data.freefall?.providers || [];
  if (canFreefall(id) && data.freefall?.available && providers.length) {
    const value = settings.freefallProvider || data.freefall.provider, current = providers.find((p) => p.id === value);
    html += `<div class="panel-field"><label class="select-row"><span class="lab">Freefall Provider</span><span class="val">${esc(current?.label || "Choose")}</span>${I.down}<select data-select="freefallProvider" aria-label="Freefall Provider">${current ? "" : '<option value="" selected disabled>Choose</option>'}${providers.map((p) => `<option value="${esc(p.id)}"${p.id === value ? " selected" : ""}>${esc(p.label)}</option>`).join("")}</select></label></div>`;
  }
  return html ? `<h2>Controls</h2><div class="group">${html}</div>` : "";
}
function limitsHTML(id) {
  const c = conns.get(id);
  if (!c?.ok) return "";
  const rows = PROVIDERS.filter((p) => (p === "codex" ? c.capabilities?.codex !== false : !!c.capabilities?.[p])).map((provider) => {
    const quota = weeklyQuota(contextUsage(id, provider)?.report, provider);
    if (!quota.window) return "";
    const left = Math.round(quota.remaining), low = quota.remaining < 10;
    return `<button type="button" class="panel-row" data-do="usage">${providerLogoSVG(provider)}<span class="panel-copy"><span class="panel-title">${providerName(provider)}</span><span class="usage-track" role="meter" aria-label="${providerName(provider)} Weekly Limit Left" aria-valuemin="0" aria-valuemax="100" aria-valuenow="${left}"><span${low ? ' class="warn"' : ""} style="width:${left}%"></span></span></span><span class="panel-value${low ? " warn" : ""}">${left}% Left</span>${I.chev}</button>`;
  }).join("");
  return `<h2>Weekly Limits</h2><div class="group">${rows || `<button type="button" class="panel-row" data-do="usage"><span class="panel-copy"><span class="panel-title">Usage And Limits</span></span>${I.chev}</button>`}</div>`;
}
function connectionHTML(id) {
  const c = conns.get(id), server = S.servers.find((s) => s.id === id);
  if (!server) return "";
  const mac = !server.platform || server.platform === "darwin", browserPhone = !Native && /Android/.test(navigator.userAgent || "");
  const canPin = nativeScreen() && typeof Native.pinScreenShortcut === "function" && (!Native.canPinScreenShortcut || Native.canPinScreenShortcut()) && hostCan(id, "screen");
  const link = `fastcontrol://pair?url=${encodeURIComponent(server.url)}&t=${encodeURIComponent(server.token)}&name=${encodeURIComponent(server.name || "")}${server.pin ? "&pin=" + server.pin : ""}`;
  return `<h2>Connection</h2><div class="group">` +
    (c?.ok ? `<button type="button" class="panel-row" data-do="reconnect">${PANEL_ICONS.retry}<span class="panel-copy"><span class="panel-title">Reconnect</span><span class="panel-address">${esc(c.base)}</span></span></button>` : "") +
    (canPin ? `<button type="button" class="panel-row" data-do="pin-shortcut">${PANEL_ICONS.screen}<span class="panel-copy"><span class="panel-title">Add Home Screen Shortcut</span></span></button>` : "") +
    (mac ? `<button type="button" class="panel-row" data-do="copy" title="Run It in Terminal on This Mac">${I.copy}<span class="panel-copy"><span class="panel-title">Copy Recovery Command</span></span></button>` : "") +
    (browserPhone ? `<a class="panel-row" href="${esc(link)}">${I.share}<span class="panel-copy"><span class="panel-title">Open In App</span></span></a>` : "") +
    `<button type="button" class="panel-row danger" data-do="remove">${I.trash}<span class="panel-copy"><span class="panel-title">Remove Computer</span></span></button></div>`;
}
function navHTML(id) {
  return `<h2>Computers</h2><div class="group">${S.servers.map((s) => `<button type="button" class="panel-row${s.id === id ? " on" : ""}" data-computer="${esc(s.id)}"${s.id === id ? ' aria-current="page"' : ""}>${I.mac}<span class="panel-copy"><span class="panel-title">${esc(serverName(s.id))}</span></span><span class="dot ${computerDotClass(conns.get(s.id))}"></span></button>`).join("")}<button type="button" class="panel-row" data-do="add">${I.plus}<span class="panel-copy"><span class="panel-title">Add Computer</span></span></button></div>`;
}
function headHTML(id) {
  const many = S.servers.length > 1;
  return `<div class="h-title${many ? " panel-switch" : ""}"><span class="panel-name">${esc(serverName(id))}</span>${many ? `${I.down}<select data-select="computer" aria-label="Computer">${S.servers.map((s) => `<option value="${esc(s.id)}"${s.id === id ? " selected" : ""}>${esc(serverName(s.id))}</option>`).join("")}</select>` : ""}</div>`;
}

// ---------------------------------------------------------------- render --

// Each section repaints only when its own markup changes, so an open menu,
// focus and scroll position survive live updates.
function renderPanel() {
  const id = S.panelServer;
  if (S.view !== "panel" || S.covered) return;
  if (!S.servers.some((s) => s.id === id)) { window.handleAndroidBack?.(); return; }
  const ok = !!conns.get(id)?.ok;
  if (panelState.wasOk !== ok) { panelState.wasOk = ok; syncActiveConns(false); }
  const body = $("panel-body");
  if (!panelState.html.ready) {
    body.innerHTML = '<section class="panel-sec panel-nav" data-part="nav"></section><div class="panel-col"><section class="panel-sec panel-run" data-part="run"></section><section class="panel-sec panel-lim" data-part="lim"></section></div><div class="panel-col"><section class="panel-sec panel-act" data-part="act"></section><section class="panel-sec panel-ctl" data-part="ctl"></section><section class="panel-sec panel-con" data-part="con"></section></div>';
    panelState.html = { ready: true };
  }
  const parts = { nav: navHTML(id), run: runningHTML(id), lim: limitsHTML(id), act: actionsHTML(id), ctl: controlsHTML(id), con: connectionHTML(id) };
  for (const [name, html] of Object.entries(parts)) {
    if (panelState.html[name] === html) continue;
    const el = body.querySelector(`[data-part="${name}"]`);
    if (!el) continue;
    const active = el.contains(document.activeElement) ? document.activeElement : null;
    const find = active && ["switch", "seg", "select", "do", "run", "computer"].map((k) => active.dataset[k] && `[data-${k}="${CSS.escape(active.dataset[k])}"]${active.dataset.value ? `[data-value="${CSS.escape(active.dataset.value)}"]` : ""}`).find(Boolean);
    panelState.html[name] = html;
    el.innerHTML = html;
    el.classList.toggle("hidden", !html);
    if (find) el.querySelector(find)?.focus({ preventScroll: true });
  }
  const head = headHTML(id);
  if (panelState.html.head !== head) { panelState.html.head = head; $("panel-head").innerHTML = head; }
}
window.renderPanel = renderPanel;
function refreshPanel(id) {
  if (S.view === "panel" && (!id || id === S.panelServer || !conns.get(S.panelServer)?.ok)) scheduleRender();
  if (S.view === "home") scheduleRender();
}
function homeTargetId() {
  if (typeof window.activeMacId === "function") return window.activeMacId();
  if (S.machine && S.machine !== "all" && S.servers.some((s) => s.id === S.machine)) return S.machine;
  if (S.lastMac && S.servers.some((s) => s.id === S.lastMac)) return S.lastMac;
  return S.servers.find((s) => conns.get(s.id)?.ok)?.id || S.servers[0]?.id || "";
}
function homeNavHTML() {
  if (!S.servers.length) return "";
  const allRow = S.servers.length > 1
    ? `<button type="button" class="panel-row${S.machine === "all" ? " on" : ""}" data-home-computer="all"${S.machine === "all" ? ' aria-current="page"' : ""}>${I.mac}<span class="panel-copy"><span class="panel-title">All Computers</span></span></button>`
    : "";
  const rows = S.servers.map((s) => `<button type="button" class="panel-row${S.machine === s.id ? " on" : ""}" data-home-computer="${esc(s.id)}"${S.machine === s.id ? ' aria-current="page"' : ""}>${I.mac}<span class="panel-copy"><span class="panel-title">${esc(serverName(s.id))}</span></span><span class="dot ${computerDotClass(conns.get(s.id))}"></span></button>`).join("");
  return `<section class="panel-sec"><h2>Computers</h2><div class="group">${allRow}${rows}<button type="button" class="panel-row" data-do="add">${I.plus}<span class="panel-copy"><span class="panel-title">Add Computer</span></span></button></div></section>`;
}
function homeSideHTML(id, screenPrimary) {
  if (!id) return "";
  const c = conns.get(id), server = S.servers.find((s) => s.id === id);
  const data = panelState.data.get(id), perms = data?.screen?.permissions || {};
  const missing = data?.screen && perms.screenRecording === false ? "Screen Recording" : data?.screen && perms.accessibility === false ? "Accessibility" : "";
  const showPermRestart = !!(c?.ok && canOpenScreen(id) && missing);
  const busy = panelState.restarting === id;
  const permBlock = showPermRestart
    ? `<p class="panel-note" role="status"><span class="dot wait"></span><span>Allow ${missing} in System Settings on ${esc(serverName(id))}, then restart FastControl so macOS applies it.</span></p>` +
      `<button type="button" class="btn primary" data-do="restart-relay"${busy ? " disabled" : ""}>${PANEL_ICONS.retry}${busy ? "Restarting FastControl" : "Restart FastControl"}</button>`
    : "";
  const screenBtn = screenPrimary ? `<button type="button" class="btn primary" data-do="screen">${I.mac}Open Live Screen</button>` : "";
  const hasPrimary = screenPrimary || showPermRestart;
  const newChatBtn = `<button type="button" class="btn${hasPrimary ? "" : " primary"}" data-do="new-chat">${I.plus}New Chat</button>`;
  const panelBtn = `<button type="button" class="btn" data-do="open-panel">${PANEL_ICONS.sliders}Control Panel</button>`;
  const offline = c && !c.ok ? offlineHTML(id, c, server) : "";
  const actionsBlock = `<section class="panel-sec home-side-actions">${offline || (permBlock + screenBtn + newChatBtn + panelBtn)}</section>`;
  const ctl = controlsHTML(id);
  const lim = limitsHTML(id);
  return actionsBlock + (ctl ? `<section class="panel-sec">${ctl}</section>` : "") + (lim ? `<section class="panel-sec">${lim}</section>` : "");
}
function ensureHomeData(id) {
  if (!id) return;
  const c = conns.get(id);
  if (!c?.ok) return;
  if (c.hostCaps && !panelState.data.has(id) && !panelState.pending.has(id) && !panelState.errors.has(id)) {
    loadPanel(id);
  }
  if (!panelState.homeUsageLoaded.has(id)) {
    panelState.homeUsageLoaded.add(id);
    for (const provider of PROVIDERS) {
      if (provider === "codex" ? c.capabilities?.codex !== false : !!c.capabilities?.[provider]) {
        readUsage(id, false, provider).then(() => refreshPanel(id));
      }
    }
  }
}
window.renderHomeChrome = () => {
  if (S.servers.length === 1 && S.machine === "all") {
    S.machine = S.servers[0].id;
    S.lastMac = S.servers[0].id;
  }
  const id = homeTargetId();
  const c = id && conns.get(id);
  if (id) ensureHomeData(id);

  // 1. Top-left computer switcher
  const switcher = $("computer-switch");
  if (switcher) {
    let swHtml = '<span class="computer-switch-name">FastControl</span>';
    let swLabel = "Add Computer";
    if (S.servers.length) {
      if (S.machine === "all") {
        swHtml = `<span class="computer-switch-name">All Computers</span>${I.down}`;
        swLabel = "Switch Computer, All Computers";
      } else {
        const mc = conns.get(S.machine);
        const dot = mc && !(mc.ok && mc.state !== "wait") ? `<span class="dot ${computerDotClass(mc)}"></span>` : "";
        swHtml = `${dot}<span class="computer-switch-name">${esc(serverName(S.machine))}</span>${I.down}`;
        swLabel = `Switch Computer, ${serverName(S.machine)}`;
      }
    }
    if (panelState.html.switcher !== swHtml) {
      panelState.html.switcher = swHtml;
      switcher.innerHTML = swHtml;
      switcher.setAttribute("aria-label", swLabel);
    }
  }

  // 2. Top-right Screen icon button (sleek 44x44 icon inline with Search and Settings)
  const screenBtn = $("home-screen-btn");
  let screenReady = false;
  if (screenBtn) {
    const data = id ? panelState.data.get(id) : null;
    const perms = data?.screen?.permissions || {};
    const permMissing = !!(data?.screen && (perms.screenRecording === false || perms.accessibility === false));
    let showBtn = false, btnHtml = "", btnAct = "", btnLabel = "Open Live Screen", btnDisabled = false;
    if (nativeScreen() && id && c && !isLocalSelfServer(id)) {
      if (!c.ok) {
        showBtn = true;
        const waiting = c.state === "wait";
        btnDisabled = waiting;
        btnAct = "reconnect";
        btnLabel = waiting ? `Connecting To ${serverName(id)}` : `Reconnect ${serverName(id)}`;
        btnHtml = `${PANEL_ICONS.screen}<span class="dot ${computerDotClass(c)}"></span>`;
      } else if (hostCan(id, "screen")) {
        showBtn = true;
        if (permMissing) {
          btnAct = "panel";
          btnLabel = `Allow Screen Permission On ${serverName(id)}`;
          btnHtml = `${PANEL_ICONS.screen}<span class="dot wait"></span>`;
        } else {
          screenReady = true;
          btnAct = "screen";
          btnLabel = `Open Live Screen On ${serverName(id)}`;
          btnHtml = PANEL_ICONS.screen;
        }
      }
    }
    screenBtn.classList.toggle("hidden", !showBtn);
    screenBtn.classList.toggle("ready", screenReady);
    screenBtn.disabled = btnDisabled;
    if (showBtn) {
      screenBtn.dataset.homeScreenAct = btnAct;
      screenBtn.dataset.homeScreenTarget = id;
      screenBtn.setAttribute("aria-label", btnLabel);
      screenBtn.setAttribute("title", btnLabel);
      if (panelState.html.homeScreen !== btnHtml) {
        panelState.html.homeScreen = btnHtml;
        screenBtn.innerHTML = btnHtml;
      }
    }
  }

  // 3. Compact 56px bottom dock (4 equal neutral keys on Android; New Chat primary on browser/legacy)
  const dock = $("home-dock");
  if (dock) {
    const hasServers = S.servers.length > 0;
    dock.classList.toggle("hidden", !hasServers);
    const callBtn = $("dock-call"), dictBtn = $("dock-dictate"), ctlBtn = $("dock-controls"), askBtn = $("ask");
    const showCall = !!(hasServers && nativeScreen() && Native.startVoiceCall && canFreefall(id));
    const showDict = !!(hasServers && nativeScreen() && Native.startMacDictation && hostCan(id, "voice"));
    const showCtl = !!(hasServers && id);
    if (callBtn) {
      const mine = voiceCallState.active && voiceCallState.server === id;
      callBtn.classList.toggle("hidden", !showCall);
      callBtn.setAttribute("aria-pressed", String(mine));
      callBtn.setAttribute("aria-label", mine ? "End Voice Call" : "Start Voice Call");
      const html = `${mine ? PANEL_ICONS.phoneEnd : PANEL_ICONS.phone}<span>${mine ? "End Call" : "Voice Call"}</span>`;
      if (panelState.html.dockCall !== html) { panelState.html.dockCall = html; callBtn.innerHTML = html; }
    }
    if (dictBtn) {
      const dictating = panelState.dictating === id;
      dictBtn.classList.toggle("hidden", !showDict);
      dictBtn.setAttribute("aria-pressed", String(dictating));
      dictBtn.setAttribute("aria-label", dictating ? "Finish Dictation" : `Dictate To ${hostNoun(id)}`);
      const html = `${PANEL_ICONS.mic}<span>${dictating ? "Finish" : "Dictate"}</span>`;
      if (panelState.html.dockDict !== html) { panelState.html.dockDict = html; dictBtn.innerHTML = html; }
    }
    if (ctlBtn) {
      ctlBtn.classList.toggle("hidden", !showCtl);
      ctlBtn.setAttribute("aria-label", id ? `Open ${serverName(id)} Control Panel` : "Control Panel");
      const html = `${PANEL_ICONS.sliders}<span>Controls</span>`;
      if (panelState.html.dockCtl !== html) { panelState.html.dockCtl = html; ctlBtn.innerHTML = html; }
    }
    const visibleCount = (showCall ? 1 : 0) + (showDict ? 1 : 0) + (showCtl ? 1 : 0) + (hasServers ? 1 : 0);
    if (askBtn) {
      askBtn.classList.toggle("primary", hasServers && visibleCount <= 2);
    }
    dock.classList.toggle("compact-pair", visibleCount <= 2);
  }

  // 4. Desktop rails (240px Computers rail + 360px Controls and Weekly Limits rail)
  const nav = $("home-nav");
  if (nav) {
    const html = homeNavHTML();
    if (panelState.html.homeNav !== html) { panelState.html.homeNav = html; nav.innerHTML = html; }
  }
  const side = $("home-side");
  if (side) {
    const html = homeSideHTML(id, screenReady);
    if (panelState.html.homeSide !== html) {
      const active = side.contains(document.activeElement) ? document.activeElement : null;
      const find = active && ["switch", "seg", "select", "do"].map((k) => active.dataset?.[k] && `[data-${k}="${CSS.escape(active.dataset[k])}"]${active.dataset.value ? `[data-value="${CSS.escape(active.dataset.value)}"]` : ""}`).find(Boolean);
      panelState.html.homeSide = html;
      side.innerHTML = html;
      if (find) side.querySelector(find)?.focus({ preventScroll: true });
    }
  }
};
window.renderHostBar = window.renderHomeChrome;

// ------------------------------------------------------------- navigation --

window.openPanel = (id, push = true) => {
  if (!S.servers.some((s) => s.id === id)) { toast("That Computer Is No Longer Paired"); return; }
  const fromSheet = !!S.sheet;
  if (push) pushNavSnapshot();
  if (fromSheet) closeSheet(true);
  if (S.view === "swarm") window.closeSwarmView?.();
  if (S.id && S.sid !== id) leaveThread();
  S.panelServer = id;
  panelState.showAll = false;
  panelState.wasOk = null;
  const entry = { view: "panel", server: id, provider: S.provider }, url = viewURL("#panel=" + encodeURIComponent(id));
  if (push && !fromSheet) history.pushState(entry, "", url); else history.replaceState(entry, "", url);
  const forward = push ? 1 : 0;
  show("panel", forward);
  renderPanel();
  if (push) $("panel-body").scrollTop = 0;
  requestPanelThreads(id);
  loadPanel(id);
  for (const provider of PROVIDERS) if (conns.get(id)?.ok && conns.get(id).capabilities?.[provider]) readUsage(id, false, provider).then(() => refreshPanel(id));
};
function removeComputer(id) {
  const index = S.servers.findIndex((s) => s.id === id);
  if (index < 0) return;
  const server = S.servers[index];
  window.handleAndroidBack?.();
  // Never return to a chat on the computer that is going away.
  if (S.view !== "home") { navStack = []; window.closeSwarmView?.(); if (S.id) leaveThread(); show("home"); history.replaceState(currentViewEntry(), "", viewURL()); }
  recoveryJobs.delete(id);
  S.servers = S.servers.filter((s) => s !== server);
  if (S.machine === id) { S.machine = S.servers[0]?.id || "all"; store.set("machine", S.machine); }
  saveServers(); syncConns(); renderHome();
  const undo = setTimeout(() => { if (!S.servers.some((s) => s.id === id)) window.forgetComputerTranscripts?.(id); }, 5000);
  toast(`Removed ${server.name || hostOf(server.url)}, Tap To Undo`, () => {
    clearTimeout(undo);
    if (S.servers.some((s) => s.id === id)) return;
    S.servers.splice(Math.min(index, S.servers.length), 0, server);
    saveServers(); syncConns();
    scheduleRender();
  });
}

// ------------------------------------------------------- native live screen --

function openLiveScreen(id) {
  const c = conns.get(id);
  if (!canOpenScreen(id)) { toast("Connect To This Computer First"); return; }
  if (voiceState.phase !== "idle" && voiceState.phase !== "retry") { toast("Finish Recording Before Opening Live Screen"); return; }
  document.activeElement?.blur?.();
  buzz();
  const label = { thread: "Back To Chat", swarm: "Back To Swarm", panel: "Back To Control Panel", project: "Back To Project" }[S.view] || "Back To Home";
  try { Native.openScreen(JSON.stringify({ server: id, base: c.base, origin: { view: S.view, label } })); }
  catch { toast("Could Not Open Live Screen"); }
}
window.openLiveScreen = openLiveScreen;
window.refreshScreenButtons = () => {
  $("screen-btn")?.classList.toggle("hidden", !(S.view === "thread" && canOpenScreen(S.sid)));
  $("swarm-screen")?.classList.toggle("hidden", !(S.view === "swarm" && canOpenScreen(S.sid)));
};
// The page keeps its sockets and DOM while covered. Only loops and polling stop.
function setCovered(covered) {
  if (!!S.covered === covered) return;
  if (covered) coveredPlace = S.view === "thread" && !S.stick ? captureReadingPlace(feed) : null;
  S.covered = covered;
  document.documentElement.classList.toggle("page-hidden", covered || document.hidden);
  if (covered) { window.pauseSwarmView?.(); pauseChatAudio(); return; }
  if (S.view === "thread") {
    if (coveredPlace && !S.stick) restoreReadingPlace(feed, coveredPlace);
    else if (S.stick) feed.scrollTop = feed.scrollHeight;
  }
  coveredPlace = null;
  window.resumeSwarmView?.();
  if (S.view === "panel") loadPanel(S.panelServer);
  window.restoreVoiceSession?.();
  scheduleRender();
}
window.onScreenState = (state) => {
  if (!state || typeof state !== "object") return;
  setCovered(!!state.covered);
  if (state.phase === "failed" && !state.covered) toast(nice(state.error?.message || "Live Screen Could Not Connect"));
};
window.onVoiceCallState = (state) => {
  if (!state || typeof state !== "object") return;
  voiceCallState = { ...voiceCallState, ...state, active: !!state.active };
  if (!voiceCallState.active && state.error) toast(nice(state.error));
  renderCallBar();
  refreshPanel(voiceCallState.server);
};
window.onScreenPrefs = (prefs) => { if (prefs && typeof prefs === "object") { screenPrefs = prefs; refreshPanel(); } };
function renderCallBar() {
  const bar = $("callbar"), on = voiceCallState.active;
  $("app").classList.toggle("calling", on);
  bar.classList.toggle("hidden", !on);
  if (!on) { bar.innerHTML = ""; return; }
  const text = String(voiceCallState.text || "").trim() || (voiceCallState.running ? `Working on Your ${hostNoun(voiceCallState.server)}` : voiceCallState.listening ? "Listening" : "Voice Call Paused");
  bar.innerHTML = `<span class="dot live-run" aria-hidden="true"></span><span class="callbar-text">${esc(text)}</span><button type="button" class="btn danger" data-end-call>End Voice Call</button>`;
}
function setScreenPref(patch) {
  screenPrefs = { ...readScreenPrefs(), ...patch };
  try { Native?.setScreenPrefs?.(JSON.stringify(screenPrefs)); } catch {}
}
async function restartRelay(id) {
  const c = conns.get(id);
  if (!c?.ok || panelState.restarting === id) return;
  panelState.restarting = id;
  refreshPanel(id);
  try {
    const r = await fetch(c.base + "/api/relay/restart", {
      method: "POST",
      headers: { Authorization: "Bearer " + c.s.token },
      signal: AbortSignal.timeout(5000),
    });
    if (!r.ok) {
      throw Error(r.status === 404 ? `Restart FastControl On ${serverName(id)} To Apply Permission` : "Could Not Restart FastControl");
    }
    toast(`Restarting FastControl On ${serverName(id)}`);
    setTimeout(() => {
      if (panelState.restarting === id) panelState.restarting = "";
      panelState.data.delete(id);
      c.paused = false;
      c.backoff = 300;
      c.connect(true);
      loadPanel(id);
      refreshPanel(id);
    }, 2200);
  } catch (err) {
    if (panelState.restarting === id) panelState.restarting = "";
    toast(nice(err?.message || `Restart FastControl On ${serverName(id)} To Apply Permission`));
    refreshPanel(id);
  }
}

// ----------------------------------------------------------------- events --

function changeSetting(id, key, value) {
  if (key === "openFullScreen") {
    setScreenPref({ openFullScreen: !!value });
    refreshPanel(id);
    return;
  }
  if (key === "streamAudio") {
    setScreenPref({ streamAudio: !!value });
    refreshPanel(id);
    return;
  }
  // The phone applies pointer and engine choices itself. The computer keeps a
  // copy so its own menu shows the same values.
  if (key === "mouseMode") setScreenPref({ mouseMode: value });
  if (key === "cursorHighlightGlow") setScreenPref({ cursorHighlight: value });
  if (key === "sttProvider") setScreenPref({ dictationEngine: value });
  if (key === "autoSyncClipboard") setScreenPref({ autoSyncClipboard: !!value });
  buzz(6);
  savePanelSetting(id, { [key]: value });
}
function panelAction(button, id) {
  const c = conns.get(id);
  switch (button.dataset.do) {
    case "screen": openLiveScreen(id); break;
    case "call":
      if (voiceCallState.active && voiceCallState.server === id) {
        try { Native.endVoiceCall(); } catch { toast("Could Not End Voice Call"); }
      } else if (!canFreefall(id)) {
        toast("Freefall Is Unavailable On This Computer");
      } else {
        try { Native.startVoiceCall(id); } catch { toast("Could Not Start Voice Call"); }
      }
      break;
    case "dictate":
      try {
        if (panelState.dictating === id) { panelState.dictating = ""; Native.finishMacDictation(); } else { Native.startMacDictation(id); panelState.dictating = id; }
      } catch { panelState.dictating = ""; toast("Could Not Start Dictation"); }
      refreshPanel(id);
      break;
    case "reconnect": if (c) { c.paused = false; c.backoff = 300; c.connect(true); } break;
    case "restart-relay":
      restartRelay(id);
      break;
    case "recover": recoverComputer(id, button.dataset.helper, button.dataset.peer); break;
    case "reload": panelState.errors.delete(id); refreshPanel(id); loadPanel(id); break;
    case "speech": openSheet("speech", { server: id, panel: true }); break;
    case "usage": openUsage(id); break;
    case "copy": copyText('bash "$HOME/.fastcontrol/repair.command"'); break;
    case "pin-shortcut":
      try {
        if (Native?.pinScreenShortcut?.(id)) toast("Shortcut Ready To Pin");
        else toast("Could Not Pin Shortcut");
      } catch { toast("Could Not Pin Shortcut"); }
      break;
    case "new-chat": $("ask")?.click?.(); break;
    case "open-panel": window.openPanel?.(id, true); break;
    case "add": openSheet("macs"); break;
    case "remove": removeComputer(id); break;
  }
}
function bindPanelEvents(container, getId, isHomeSide = false) {
  if (!container) return;
  container.addEventListener("click", (event) => {
    const id = getId(), hit = (selector) => event.target.closest(selector);
    const action = hit("[data-do]");
    if (action) { panelAction(action, id); return; }
    const toggle = hit("[data-switch]");
    if (toggle) { changeSetting(id, toggle.dataset.switch, toggle.getAttribute("aria-checked") !== "true"); return; }
    const segment = hit("[data-seg]");
    if (segment) { if (segment.getAttribute("aria-checked") !== "true") changeSetting(id, segment.dataset.seg, segment.dataset.value); return; }
    if (!isHomeSide && hit("[data-run-more]")) { panelState.showAll = !panelState.showAll; renderPanel(); return; }
    const computer = hit("[data-computer]");
    if (computer) { if (computer.dataset.computer !== id) window.openPanel(computer.dataset.computer, false); return; }
    const run = hit("[data-run]");
    if (!run) return;
    const provider = run.dataset.provider, thread = run.dataset.run;
    openThread(id, thread, true, provider);
    if (run.dataset.swarm) window.openSwarm?.(id, thread, true, provider, "graph");
  });
  container.addEventListener("change", (event) => {
    const key = event.target.dataset?.select;
    if (key && event.target.value) changeSetting(getId(), key, event.target.value);
  });
  // Arrow keys move between segments, as a radio group should.
  container.addEventListener("keydown", (event) => {
    const segment = event.target.closest?.("[data-seg]"), step = { ArrowRight: 1, ArrowDown: 1, ArrowLeft: -1, ArrowUp: -1 }[event.key];
    if (!segment || !step) return;
    event.preventDefault();
    const options = [...segment.parentElement.querySelectorAll("[data-seg]:not(:disabled)")];
    const next = options[(options.indexOf(segment) + step + options.length) % options.length];
    next.focus(); next.click();
  });
}
bindPanelEvents($("panel-body"), () => S.panelServer, false);
bindPanelEvents($("home-side"), () => homeTargetId(), true);
$("home-nav")?.addEventListener("click", (event) => {
  const add = event.target.closest("[data-do='add']");
  if (add) { openSheet("macs"); return; }
  const comp = event.target.closest("[data-home-computer]");
  if (comp) window.setHomeMachine?.(comp.dataset.homeComputer);
});
$("home-screen-btn")?.addEventListener("click", () => {
  const btn = $("home-screen-btn");
  const id = btn.dataset.homeScreenTarget || homeTargetId();
  const act = btn.dataset.homeScreenAct;
  if (act === "screen") openLiveScreen(id);
  else if (act === "panel") window.openPanel(id, true);
  else if (act === "reconnect") {
    const c = conns.get(id);
    if (c) { c.paused = false; c.backoff = 300; c.connect(true); }
  }
});
$("home-dock")?.addEventListener("click", (event) => {
  const btn = event.target.closest("[data-home-do]");
  if (!btn) return;
  const id = homeTargetId();
  if (!id) return;
  const act = btn.dataset.homeDo;
  if (act === "controls") window.openPanel(id, true);
  else if (act === "call" || act === "dictate") panelAction({ dataset: { do: act } }, id);
});
$("panel-head").addEventListener("change", (event) => { if (event.target.dataset?.select === "computer") window.openPanel(event.target.value, false); });
$("callbar").addEventListener("click", (event) => { if (event.target.closest("[data-end-call]")) try { Native.endVoiceCall(); } catch {} });
$("screen-btn").onclick = () => openLiveScreen(S.sid);
$("swarm-screen").onclick = () => openLiveScreen(S.sid);

// ------------------------------------------------------------------- boot --

if (nativeScreen()) {
  readScreenPrefs();
  try { window.onScreenState(JSON.parse(Native.getScreenState?.() || "null")); } catch {}
}
{
  // A refresh or shared link reopens the same computer.
  const match = String(location.hash || "").match(/^#panel=([^&]+)$/), id = match && decodeURIComponent(match[1]);
  if (id && S.view === "home") {
    history.replaceState(currentViewEntry(), "", viewURL());
    if (S.servers.some((s) => s.id === id)) window.openPanel(id, true);
  }
}
scheduleRender();
