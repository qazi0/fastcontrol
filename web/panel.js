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
  devicePhone: svg('<rect x="6" y="2.5" width="12" height="19" rx="2.5"/><path d="M10.5 18h3"/>'),
  sliders: svg('<path d="M4 6h16M4 12h16M4 18h16"/><circle cx="9" cy="6" r="2"/><circle cx="15" cy="12" r="2"/><circle cx="10" cy="18" r="2"/>'),
};
const panelState = { data: new Map(), errors: new Map(), pending: new Map(), saving: new Map(), showAll: false, dictating: "", html: {}, homeUsageLoaded: new Set(), removed: null, wasOk: null };
let voiceCallState = { active: false, server: "", listening: false, running: false, text: "" };
let screenPrefs = null, coveredPlace = null;

// ----------------------------------------------------------- capabilities --

const nativeScreen = () => { try { return !!Native?.openScreen && (Native.screenVersion?.() || 0) >= 1; } catch { return false; } };
const isDesktopClient = () => { try { const p = Native?.clientPlatform?.(); return p === "macos" || p === "windows"; } catch { return false; } };
const desktopClientNoun = () => { try { return Native?.clientPlatform?.() === "windows" ? "This PC" : "This Mac"; } catch { return "This Mac"; } };
const hostPlatform = (id) => String(panelState.data.get(id)?.platform || S.servers.find((s) => s.id === id)?.platform || "").toLowerCase();
const isAndroidHost = (id) => hostPlatform(id) === "android";
const isLocalSelfServer = (id) => {
  if (!isDesktopClient() || !id || isAndroidHost(id)) return false;
  try { if (Native?.localServerId?.() === id) return true; } catch {}
  if (id === "this-mac" || id === "this-pc") return true;
  const s = S.servers.find((x) => x.id === id);
  return !!(s && /^https?:\/\/(127\.0\.0\.1|localhost)(:\d+)?(\/|$)/i.test(String(s.url || "")));
};
const hostCan = (id, capability) => !!conns.get(id)?.ok && !!conns.get(id).hostCaps?.[capability];
const hostHasAgents = (id) => {
  const c = conns.get(id);
  if (c?.hostCaps && typeof c.hostCaps.agents === "boolean") return c.hostCaps.agents;
  const dataCaps = panelState.data.get(id)?.capabilities;
  if (dataCaps && typeof dataCaps.agents === "boolean") return dataCaps.agents;
  if (isAndroidHost(id)) return false;
  return true;
};
const hostIcon = (id) => (isAndroidHost(id) ? (I.phone || PANEL_ICONS.devicePhone) : I.mac);
const isMacHost = (id) => {
  const platform = hostPlatform(id);
  return !platform || platform === "darwin";
};
const hostNoun = (id) => (isAndroidHost(id) ? "Phone" : isMacHost(id) ? "Mac" : "Computer");
window.panelState = panelState;
window.isAndroidHost = isAndroidHost;
window.hostHasAgents = hostHasAgents;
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
  if (Array.isArray(next.urls) && next.urls.length && typeof window.onRelayDiscovered === "function") {
    window.onRelayDiscovered({ serverId: id, urls: next.urls, platform: next.platform || "" });
  }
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
  if (!c?.ok || !hostHasAgents(id)) return;
  for (const p of PROVIDERS) if (p === "codex" ? c.capabilities?.codex !== false : !!c.capabilities?.[p]) c.send({ op: "threads", provider: p });
}
// The switch moves at once and moves back if the computer refuses the change.
async function savePanelSetting(id, patch) {
  const c = conns.get(id), data = panelState.data.get(id);
  if (!c?.ok || !data) { toast(`Connect To This ${hostNoun(id)} First`); return false; }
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
  const titleHTML = typeof renderPreviewInline === "function" ? renderPreviewInline(title) : esc(title);
  const working = Number(t.swarmWorking) || 0;
  const sub = t.hasSwarm ? (working ? `Swarm, ${working} Working` : "Swarm") : t.cwd ? base(t.cwd) : providerName(t.provider);
  return `<button type="button" class="panel-row" data-run="${esc(t.id)}" data-provider="${esc(t.provider)}"${t.hasSwarm ? ' data-swarm="1"' : ""}>${providerLogoSVG(t.provider)}<span class="panel-copy"><span class="panel-title">${titleHTML}</span><span class="panel-sub">${esc(sub)}</span></span>${t.attention ? '<span class="badge need">Needs You</span>' : ""}${I.chev}</button>`;
}
function runningHTML(id) {
  if (!hostHasAgents(id)) return "";
  const rows = runningSessions(id);
  if (!rows.length) return "";
  const shown = panelState.showAll ? rows : rows.slice(0, PANEL_RUN_LIMIT);
  const more = rows.length > PANEL_RUN_LIMIT ? `<button type="button" class="show-more" data-run-more>${panelState.showAll ? "Show Fewer" : `Show All ${rows.length}`}</button>` : "";
  return `<h2>Running</h2><div class="group">${shown.map(runningRowHTML).join("")}${more}</div>`;
}
function actionsHTML(id) {
  const c = conns.get(id), data = panelState.data.get(id), server = S.servers.find((s) => s.id === id);
  if (!c?.ok) return offlineHTML(id, c, server);
  const android = isAndroidHost(id);
  const screen = data?.screen, permissions = screen?.permissions || {};
  const missing = screen && permissions.screenRecording === false ? "Screen Recording" : screen && permissions.accessibility === false ? "Accessibility" : "";
  const mine = voiceCallState.active && voiceCallState.server === id, dictating = panelState.dictating === id;
  let html = "";
  if (canOpenScreen(id)) {
    if (missing) {
      if (android) {
        html += `<p class="panel-note" role="status"><span class="dot wait"></span><span>Allow ${missing} in FastControl on ${esc(serverName(id))}.</span></p>`;
      } else {
        const guidance = missing === "Screen Recording"
          ? `Allow Screen Recording for FastControl in System Settings on ${esc(serverName(id))}, then restart FastControl so macOS applies it.`
          : `Allow Accessibility for FastControl in System Settings on ${esc(serverName(id))}, then restart FastControl if it does not update.`;
        const busy = panelState.restarting === id;
        html += `<p class="panel-note" role="status"><span class="dot wait"></span><span>${guidance}</span></p>` +
          `<button type="button" class="btn primary" data-do="restart-relay"${busy ? " disabled" : ""}>${PANEL_ICONS.retry}${busy ? "Restarting FastControl" : "Restart FastControl"}</button>`;
      }
    } else {
      html += `<button type="button" class="btn primary" data-do="screen">${hostIcon(id)}Open Live Screen</button>`;
    }
  }
  if (android && screen?.captureMode === "tier2") {
    html += `<p class="panel-note" role="status" title="Connect over USB and run the host setup script for 120 FPS and screen-off control"><span class="badge need">Fallback Mode</span><span>Using standard screen capture.</span></p>`;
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
  const android = isAndroidHost(id);
  const helpers = !android && server ? recoveryChoices(server) : [];
  const detail = c?.state === "rejected"
    ? (android ? "The pairing token was refused. Pair this phone again." : "The pairing token was refused. Pair this computer again.")
    : (android ? "Keep FastControl open on your phone. Away from home, connect Tailscale on both devices." : "Keep the computer awake. Away from home, connect Tailscale on both devices.");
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
  const settings = panelSettings(id), phone = nativeScreen(), desktop = isDesktopClient(), android = isAndroidHost(id), prefs = phone ? readScreenPrefs() : {};
  const engines = data.speech?.engines || [], speech = data.speech || {};
  let html = "";
  if (!android && phone && !desktop && engines.length) {
    const options = engines.map((e) => ({ id: e.id, label: e.id === "parakeet" ? "Parakeet" : e.id === "whisper" ? "Whisper" : e.id === "android" ? "Android" : e.label, disabled: e.ready === false && e.id !== "android", tip: engineTip(id, e.id) }));
    if (!options.some((o) => o.id === "android")) options.push({ id: "android", label: "Android", tip: ENGINE_TIPS.android });
    html += segmentHTML("sttProvider", "Dictation Engine", options, settings.sttProvider || prefs.dictationEngine);
  }
  if (!android && speech.available === false && speech.installable !== false) {
    html += `<button type="button" class="panel-row" data-do="speech"><span class="panel-copy"><span class="panel-title">${speech.installing ? "Installing Speech Model" : "Install Speech Model"}</span>${speech.error ? `<span class="panel-sub err">${esc(speech.error)}</span>` : ""}</span>${speech.installing ? `<span class="panel-value">${Math.round(Number(speech.progress) || 0)}%</span>` : ""}${I.chev}</button>`;
  }
  if (!android && phone && !desktop) html += segmentHTML("mouseMode", "Mouse Mode", MOUSE_MODES, prefs.mouseMode || settings.mouseMode || "trackpad");
  if (!android && desktop && canOpenScreen(id)) html += switchHTML("openFullScreen", "Open In Full Screen", prefs.openFullScreen !== false, "Opens Live Screen In A Native Full Screen Space");
  if (canOpenScreen(id)) html += switchHTML("streamAudio", "Stream Audio", !!(android ? prefs.streamAudioAndroid : prefs.streamAudio), `Plays System Audio From The ${hostNoun(id)} During Live Screen`);
  if (hostCan(id, "clipboard") && !isLocalSelfServer(id)) html += switchHTML("autoSyncClipboard", "Sync Clipboard", settings.autoSyncClipboard, `Copies Text Between ${desktop ? desktopClientNoun() : "the Phone"} and the ${hostNoun(id)}`);
  if (!android && phone && !isLocalSelfServer(id)) html += switchHTML("cursorHighlightGlow", "Cursor Highlight", prefs.cursorHighlight ?? settings.cursorHighlightGlow, `Marks the ${hostNoun(id)} Pointer on Live Screen`);
  const providers = data.freefall?.providers || [];
  if (!android && canFreefall(id) && data.freefall?.available && providers.length) {
    const value = settings.freefallProvider || data.freefall.provider, current = providers.find((p) => p.id === value);
    html += `<div class="panel-field"><label class="select-row"><span class="lab">Freefall Provider</span><span class="val">${esc(current?.label || "Choose")}</span>${I.down}<select data-select="freefallProvider" aria-label="Freefall Provider">${current ? "" : '<option value="" selected disabled>Choose</option>'}${providers.map((p) => `<option value="${esc(p.id)}"${p.id === value ? " selected" : ""}>${esc(p.label)}</option>`).join("")}</select></label></div>`;
  }
  return html ? `<h2>Controls</h2><div class="group">${html}</div>` : "";
}
function limitsHTML(id) {
  const c = conns.get(id);
  if (!c?.ok || !hostHasAgents(id)) return "";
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
  const android = isAndroidHost(id);
  const mac = !android && (!server.platform || server.platform === "darwin"), browserPhone = !Native && /Android/.test(navigator.userAgent || "");
  const canPin = nativeScreen() && typeof Native.pinScreenShortcut === "function" && (!Native.canPinScreenShortcut || Native.canPinScreenShortcut()) && hostCan(id, "screen");
  const link = `fastcontrol://pair?url=${encodeURIComponent(server.url)}&t=${encodeURIComponent(server.token)}&name=${encodeURIComponent(server.name || "")}${server.pin ? "&pin=" + server.pin : ""}${server.platform ? "&platform=" + encodeURIComponent(server.platform) : ""}`;
  return `<h2>Connection</h2><div class="group">` +
    (c?.ok ? `<button type="button" class="panel-row" data-do="reconnect">${PANEL_ICONS.retry}<span class="panel-copy"><span class="panel-title">Reconnect</span><span class="panel-address">${esc(c.base)}</span></span></button>` : "") +
    (canPin ? `<button type="button" class="panel-row" data-do="pin-shortcut">${PANEL_ICONS.screen}<span class="panel-copy"><span class="panel-title">Add Home Screen Shortcut</span></span></button>` : "") +
    (mac ? `<button type="button" class="panel-row" data-do="copy" title="Run It in Terminal on This Mac">${I.copy}<span class="panel-copy"><span class="panel-title">Copy Recovery Command</span></span></button>` : "") +
    (browserPhone ? `<a class="panel-row" href="${esc(link)}">${I.share}<span class="panel-copy"><span class="panel-title">Open In App</span></span></a>` : "") +
    `<button type="button" class="panel-row danger" data-do="remove">${I.trash}<span class="panel-copy"><span class="panel-title">Remove ${android ? "Phone" : "Computer"}</span></span></button></div>`;
}
function navHTML(id) {
  return `<h2>Computers</h2><div class="group">${S.servers.map((s) => `<button type="button" class="panel-row${s.id === id ? " on" : ""}" data-computer="${esc(s.id)}"${s.id === id ? ' aria-current="page"' : ""}>${hostIcon(s.id)}<span class="panel-copy"><span class="panel-title">${esc(serverName(s.id))}</span></span><span class="dot ${computerDotClass(conns.get(s.id))}"></span></button>`).join("")}<button type="button" class="panel-row" data-do="add">${I.plus}<span class="panel-copy"><span class="panel-title">Add Computer</span></span></button></div>`;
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
    body.innerHTML = '<section class="panel-sec panel-nav" data-part="nav"></section><div class="panel-col panel-col-agents"><section class="panel-sec panel-run" data-part="run"></section><section class="panel-sec panel-lim" data-part="lim"></section></div><div class="panel-col"><section class="panel-sec panel-act" data-part="act"></section><section class="panel-sec panel-ctl" data-part="ctl"></section><section class="panel-sec panel-con" data-part="con"></section></div>';
    panelState.html = { ready: true };
  }
  body.classList.toggle("no-agents", !hostHasAgents(id));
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
  const rows = S.servers.map((s) => `<button type="button" class="panel-row${S.machine === s.id ? " on" : ""}" data-home-computer="${esc(s.id)}"${S.machine === s.id ? ' aria-current="page"' : ""}>${hostIcon(s.id)}<span class="panel-copy"><span class="panel-title">${esc(serverName(s.id))}</span></span><span class="dot ${computerDotClass(conns.get(s.id))}"></span></button>`).join("");
  return `<section class="panel-sec"><h2>Computers</h2><div class="group">${allRow}${rows}<button type="button" class="panel-row" data-do="add">${I.plus}<span class="panel-copy"><span class="panel-title">Add Computer</span></span></button></div></section>`;
}
function renderPhoneHomeHTML(id) {
  if (!id || hostHasAgents(id)) return "";
  const c = conns.get(id), data = panelState.data.get(id), android = isAndroidHost(id);
  const screen = data?.screen, perms = screen?.permissions || {};
  const missing = screen && perms.screenRecording === false ? "Screen Recording" : screen && perms.accessibility === false ? "Accessibility" : "";
  let statusHtml = "";
  let primaryHtml = "";
  if (!c?.ok) {
    const waiting = c?.state === "wait";
    const detail = c?.state === "rejected"
      ? (android ? "The pairing token was refused. Pair this phone again." : "The pairing token was refused. Pair this computer again.")
      : (android ? "Keep FastControl open on your phone. Away from home, connect Tailscale on both devices." : "Keep the computer awake. Away from home, connect Tailscale on both devices.");
    statusHtml = `<p class="panel-note" role="status"><span class="dot ${computerDotClass(c)}"></span><span>${waiting ? "Connecting" : esc(detail)}</span></p>`;
    primaryHtml = `<button type="button" class="btn primary" data-phone-do="reconnect" data-phone-id="${esc(id)}"${waiting ? " disabled" : ""}>${PANEL_ICONS.retry}Reconnect</button>`;
  } else {
    if (missing) {
      statusHtml += `<p class="panel-note" role="status"><span class="dot wait"></span><span>Allow ${missing} in FastControl on ${esc(serverName(id))}.</span></p>`;
    }
    if (android && screen?.captureMode === "tier2") {
      statusHtml += `<p class="panel-note" role="status" title="Connect over USB and run the host setup script for 120 FPS and screen-off control"><span class="badge need">Fallback Mode</span><span>Using standard screen capture.</span></p>`;
    }
    if (screen?.streaming && screen.metrics) {
      statusHtml += `<p class="panel-stream"><span>Live Screen Is Open on Another Device</span><span class="mono">${Math.round(Number(screen.metrics.fps) || 0)} FPS ${Math.round(Number(screen.metrics.rttMs) || 0)} ms</span></p>`;
    }
    if (canOpenScreen(id) && !missing) {
      primaryHtml = `<button type="button" class="btn primary" data-phone-do="screen" data-phone-id="${esc(id)}">${hostIcon(id)}Open Live Screen</button>`;
    } else if (!nativeScreen()) {
      statusHtml += `<p class="phone-home-sub">Open the FastControl app to view Live Screen.</p>`;
    }
  }
  const panelBtn = `<button type="button" class="btn phone-home-panel-btn" data-phone-do="panel" data-phone-id="${esc(id)}">${PANEL_ICONS.sliders}Control Panel</button>`;
  return `<div class="phone-home"><span class="phone-home-ico" aria-hidden="true">${hostIcon(id)}</span><h2 class="phone-home-title">${esc(serverName(id))}</h2>${statusHtml}<div class="phone-home-actions">${primaryHtml}${panelBtn}</div></div>`;
}
window.renderPhoneHomeHTML = renderPhoneHomeHTML;
function homeSideHTML(id, screenPrimary) {
  if (!id) return "";
  if (!hostHasAgents(id)) {
    const ctl = controlsHTML(id);
    const con = connectionHTML(id);
    return (ctl ? `<section class="panel-sec">${ctl}</section>` : "") + (con ? `<section class="panel-sec">${con}</section>` : "");
  }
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
  if (hostHasAgents(id) && !panelState.homeUsageLoaded.has(id)) {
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
  const phoneOnlyHome = !!(id && S.machine !== "all" && !hostHasAgents(id));
  if (id) ensureHomeData(id);
  $("search-btn")?.classList.toggle("hidden", phoneOnlyHome);
  if (phoneOnlyHome) $("search-row")?.classList.add("hidden");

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
    const screenIco = isAndroidHost(id) ? hostIcon(id) : PANEL_ICONS.screen;
    if (nativeScreen() && id && c && !isLocalSelfServer(id)) {
      if (!c.ok) {
        showBtn = true;
        const waiting = c.state === "wait";
        btnDisabled = waiting;
        btnAct = "reconnect";
        btnLabel = waiting ? `Connecting To ${serverName(id)}` : `Reconnect ${serverName(id)}`;
        btnHtml = `${screenIco}<span class="dot ${computerDotClass(c)}"></span>`;
      } else if (hostCan(id, "screen")) {
        showBtn = true;
        if (permMissing) {
          btnAct = "panel";
          btnLabel = `Allow Screen Permission On ${serverName(id)}`;
          btnHtml = `${screenIco}<span class="dot wait"></span>`;
        } else {
          screenReady = true;
          btnAct = "screen";
          btnLabel = `Open Live Screen On ${serverName(id)}`;
          btnHtml = screenIco;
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
    dock.classList.toggle("hidden", !hasServers || phoneOnlyHome);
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
  if (hostHasAgents(id)) {
    for (const provider of PROVIDERS) if (conns.get(id)?.ok && conns.get(id).capabilities?.[provider]) readUsage(id, false, provider).then(() => refreshPanel(id));
  }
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
  if (!canOpenScreen(id)) { toast(`Connect To This ${hostNoun(id)} First`); return; }
  if (voiceState.phase !== "idle" && voiceState.phase !== "retry") { toast("Finish Recording Before Opening Live Screen"); return; }
  document.activeElement?.blur?.();
  buzz();
  const label = { thread: "Back To Chat", swarm: "Back To Swarm", panel: "Back To Control Panel", project: "Back To Project" }[S.view] || "Back To Home";
  const payload = { server: id, base: c.base, origin: { view: S.view, label } };
  if (isAndroidHost(id)) payload.platform = "android";
  try { Native.openScreen(JSON.stringify(payload)); }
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
    setScreenPref(isAndroidHost(id) ? { streamAudioAndroid: !!value } : { streamAudio: !!value });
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

// -------------------------------------------------------- macOS onboarding --

// Offline ISO/IEC 18004 QR Code encoder (Byte mode, ECC Low, Versions 1..40).
const QR_ECC_PER_BLOCK_L = [-1, 7, 10, 15, 20, 26, 18, 20, 24, 30, 18, 20, 24, 26, 30, 22, 24, 28, 30, 28, 28, 28, 28, 30, 30, 26, 28, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30, 30];
const QR_NUM_BLOCKS_L = [-1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 4, 4, 4, 4, 4, 6, 6, 6, 6, 7, 8, 8, 9, 9, 10, 12, 12, 12, 13, 14, 15, 16, 17, 18, 19, 19, 20, 21, 22, 24, 25];

function qrRawDataModules(ver) {
  let res = (16 * ver + 128) * ver + 64;
  if (ver >= 2) {
    const n = Math.floor(ver / 7) + 2;
    res -= (25 * n - 10) * n - 55;
    if (ver >= 7) res -= 36;
  }
  return res;
}
function qrDataCodewordsL(ver) {
  return (qrRawDataModules(ver) >> 3) - QR_ECC_PER_BLOCK_L[ver] * QR_NUM_BLOCKS_L[ver];
}
function qrAlignPos(ver) {
  if (ver === 1) return [];
  const n = Math.floor(ver / 7) + 2;
  const step = Math.floor((ver * 8 + n * 3 + 5) / (n * 4 - 4)) * 2;
  const out = new Array(n);
  out[0] = 6;
  for (let i = n - 1, p = ver * 4 + 10; i >= 1; i--, p -= step) out[i] = p;
  return out;
}
function qrGfMul(x, y) {
  let z = 0;
  for (let i = 7; i >= 0; i--) {
    z = ((z << 1) ^ ((z >> 7) * 0x11D)) & 0xFF;
    z ^= ((y >> i) & 1) * x;
  }
  return z;
}
function qrRsDivisor(deg) {
  const res = new Uint8Array(deg);
  res[deg - 1] = 1;
  let root = 1;
  for (let i = 0; i < deg; i++) {
    for (let j = 0; j < deg; j++) {
      res[j] = qrGfMul(res[j], root);
      if (j + 1 < deg) res[j] ^= res[j + 1];
    }
    root = qrGfMul(root, 0x02);
  }
  return res;
}
function qrRsRemainder(data, off, len, gen) {
  const deg = gen.length, res = new Uint8Array(deg);
  for (let i = 0; i < len; i++) {
    const f = data[off + i] ^ res[0];
    for (let j = 0; j < deg - 1; j++) res[j] = res[j + 1];
    res[deg - 1] = 0;
    for (let j = 0; j < deg; j++) res[j] ^= qrGfMul(gen[j], f);
  }
  return res;
}
function qrEncodeMatrix(text) {
  const raw = String(text || "");
  if (!raw) return null;
  let bytes;
  if (typeof TextEncoder !== "undefined") {
    bytes = new TextEncoder().encode(raw);
  } else {
    const utf8 = encodeURIComponent(raw).replace(/%([0-9A-F]{2})/gi, (_, h) => String.fromCharCode(parseInt(h, 16)));
    bytes = new Uint8Array(utf8.length);
    for (let i = 0; i < utf8.length; i++) bytes[i] = utf8.charCodeAt(i);
  }
  let ver = 0;
  for (let v = 1; v <= 40; v++) {
    const ccBits = v <= 9 ? 8 : 16;
    if (4 + ccBits + bytes.length * 8 <= qrDataCodewordsL(v) * 8) { ver = v; break; }
  }
  if (!ver) return null;

  const dataLen = qrDataCodewordsL(ver);
  const data = new Uint8Array(dataLen);
  let bitPos = 0;
  const pushBits = (val, len) => {
    for (let i = len - 1; i >= 0; i--) {
      if ((val >> i) & 1) data[bitPos >> 3] |= 1 << (7 - (bitPos & 7));
      bitPos++;
    }
  };
  pushBits(0x4, 4);
  pushBits(bytes.length, ver <= 9 ? 8 : 16);
  for (let i = 0; i < bytes.length; i++) pushBits(bytes[i], 8);
  const capBits = dataLen * 8;
  pushBits(0, Math.min(4, capBits - bitPos));
  pushBits(0, (8 - (bitPos & 7)) & 7);
  for (let pad = 0xEC; bitPos < capBits; pad ^= 0xEC ^ 0x11) pushBits(pad, 8);

  const numBlocks = QR_NUM_BLOCKS_L[ver];
  const blockEccLen = QR_ECC_PER_BLOCK_L[ver];
  const rawCodewords = qrRawDataModules(ver) >> 3;
  const numShort = numBlocks - (rawCodewords % numBlocks);
  const shortLen = Math.floor(rawCodewords / numBlocks) - blockEccLen;
  const gen = qrRsDivisor(blockEccLen);
  const allCodewords = new Uint8Array(rawCodewords);
  let dOff = 0;
  for (let i = 0; i < numBlocks; i++) {
    const dl = shortLen + (i < numShort ? 0 : 1);
    const ecc = qrRsRemainder(data, dOff, dl, gen);
    for (let j = 0, k = i; j < dl; j++, k += numBlocks) {
      if (j === shortLen) k -= numShort;
      allCodewords[k] = data[dOff + j];
    }
    for (let j = 0, k = dataLen + i; j < blockEccLen; j++, k += numBlocks) allCodewords[k] = ecc[j];
    dOff += dl;
  }

  const size = ver * 4 + 17;
  const fn = new Uint8Array(size * size);
  const mod = new Uint8Array(size * size);
  const setFn = (x, y, dark) => { if (x >= 0 && x < size && y >= 0 && y < size) { fn[y * size + x] = 1; mod[y * size + x] = dark ? 1 : 0; } };
  const fillFnRect = (l, t, w, h) => { for (let y = t; y < t + h; y++) for (let x = l; x < l + w; x++) setFn(x, y, true); };

  for (let i = 0; i < size; i++) { setFn(6, i, (i & 1) === 0); setFn(i, 6, (i & 1) === 0); }
  const drawFinder = (cx, cy) => {
    for (let dy = -4; dy <= 4; dy++) for (let dx = -4; dx <= 4; dx++) {
      const d = Math.max(Math.abs(dx), Math.abs(dy));
      setFn(cx + dx, cy + dy, d !== 2 && d !== 4);
    }
  };
  drawFinder(3, 3);
  drawFinder(size - 4, 3);
  drawFinder(3, size - 4);
  const align = qrAlignPos(ver);
  for (let i = 0; i < align.length; i++) {
    for (let j = 0; j < align.length; j++) {
      if ((i === 0 && j === 0) || (i === 0 && j === align.length - 1) || (i === align.length - 1 && j === 0)) continue;
      for (let dy = -2; dy <= 2; dy++) for (let dx = -2; dx <= 2; dx++) {
        setFn(align[i] + dx, align[j] + dy, Math.max(Math.abs(dx), Math.abs(dy)) !== 1);
      }
    }
  }
  const drawFormat = (mask) => {
    const fd = (1 << 3) | mask;
    let rem = fd;
    for (let i = 0; i < 10; i++) rem = (rem << 1) ^ ((rem >> 9) * 0x537);
    const bits = ((fd << 10) | rem) ^ 0x5412;
    for (let i = 0; i <= 5; i++) setFn(8, i, ((bits >> i) & 1) !== 0);
    setFn(8, 7, ((bits >> 6) & 1) !== 0);
    setFn(8, 8, ((bits >> 7) & 1) !== 0);
    setFn(7, 8, ((bits >> 8) & 1) !== 0);
    for (let i = 9; i < 15; i++) setFn(14 - i, 8, ((bits >> i) & 1) !== 0);
    for (let i = 0; i < 8; i++) setFn(size - 1 - i, 8, ((bits >> i) & 1) !== 0);
    for (let i = 8; i < 15; i++) setFn(8, size - 15 + i, ((bits >> i) & 1) !== 0);
    setFn(8, size - 8, true);
  };
  drawFormat(0);
  if (ver >= 7) {
    let rem = ver;
    for (let i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >> 11) * 0x1F25);
    let bits = (ver << 12) | rem;
    for (let i = 0; i < 6; i++) for (let j = 0; j < 3; j++) {
      const k = size - 11 + j, dark = (bits & 1) !== 0;
      setFn(k, i, dark); setFn(i, k, dark);
      bits >>= 1;
    }
  }
  // Reserve format/version cells explicitly (already set by setFn above).
  void fillFnRect;

  let bi = 0;
  for (let right = size - 1; right >= 1; right -= 2) {
    if (right === 6) right = 5;
    for (let vert = 0; vert < size; vert++) {
      for (let j = 0; j < 2; j++) {
        const x = right - j;
        const y = (((right + 1) & 2) === 0) ? (size - 1 - vert) : vert;
        const idx = y * size + x;
        if (!fn[idx] && bi < allCodewords.length * 8) {
          mod[idx] = (allCodewords[bi >> 3] >> (7 - (bi & 7))) & 1;
          bi++;
        }
      }
    }
  }

  const applyMask = (m) => {
    for (let y = 0; y < size; y++) for (let x = 0; x < size; x++) {
      const idx = y * size + x;
      if (fn[idx]) continue;
      let inv = false;
      if (m === 0) inv = ((x + y) & 1) === 0;
      else if (m === 1) inv = (y & 1) === 0;
      else if (m === 2) inv = (x % 3) === 0;
      else if (m === 3) inv = ((x + y) % 3) === 0;
      else if (m === 4) inv = ((Math.floor(x / 3) + (y >> 1)) & 1) === 0;
      else if (m === 5) inv = ((x * y) % 2 + (x * y) % 3) === 0;
      else if (m === 6) inv = ((((x * y) % 2 + (x * y) % 3) & 1) === 0);
      else inv = ((((x + y) % 2 + (x * y) % 3) & 1) === 0);
      if (inv) mod[idx] ^= 1;
    }
  };
  const penalty = () => {
    let score = 0, dark = 0;
    const countFinder = (hist) => {
      const n = hist[1];
      const core = n > 0 && hist[2] === n && hist[3] === n * 3 && hist[4] === n && hist[5] === n;
      return (core && hist[0] >= n * 4 && hist[6] >= n ? 1 : 0) + (core && hist[6] >= n * 4 && hist[0] >= n ? 1 : 0);
    };
    const pushHist = (len, hist) => {
      if (hist[0] === 0) len += size;
      for (let i = 6; i >= 1; i--) hist[i] = hist[i - 1];
      hist[0] = len;
    };
    for (let y = 0; y < size; y++) {
      let col = 0, run = 0; const hist = [0, 0, 0, 0, 0, 0, 0];
      for (let x = 0; x < size; x++) {
        const v = mod[y * size + x];
        if (v) dark++;
        if (v === col) { run++; if (run === 5) score += 3; else if (run > 5) score++; }
        else { pushHist(run, hist); if (!col) score += countFinder(hist) * 40; col = v; run = 1; }
      }
      if (col) { pushHist(run, hist); run = 0; }
      pushHist(run + size, hist); score += countFinder(hist) * 40;
    }
    for (let x = 0; x < size; x++) {
      let col = 0, run = 0; const hist = [0, 0, 0, 0, 0, 0, 0];
      for (let y = 0; y < size; y++) {
        const v = mod[y * size + x];
        if (v === col) { run++; if (run === 5) score += 3; else if (run > 5) score++; }
        else { pushHist(run, hist); if (!col) score += countFinder(hist) * 40; col = v; run = 1; }
      }
      if (col) { pushHist(run, hist); run = 0; }
      pushHist(run + size, hist); score += countFinder(hist) * 40;
    }
    for (let y = 0; y < size - 1; y++) for (let x = 0; x < size - 1; x++) {
      const c0 = mod[y * size + x];
      if (c0 === mod[y * size + x + 1] && c0 === mod[(y + 1) * size + x] && c0 === mod[(y + 1) * size + x + 1]) score += 3;
    }
    const tot = size * size;
    score += (Math.floor((Math.abs(dark * 20 - tot * 10) + tot - 1) / tot) - 1) * 10;
    return score;
  };

  let bestMask = 0, bestPen = Infinity;
  for (let m = 0; m < 8; m++) {
    applyMask(m);
    drawFormat(m);
    const p = penalty();
    if (p < bestPen) { bestPen = p; bestMask = m; }
    applyMask(m);
  }
  applyMask(bestMask);
  drawFormat(bestMask);
  return { size, mod };
}
function fcQrCodeSvg(text) {
  const qr = qrEncodeMatrix(text);
  if (!qr) return "";
  const q = 4, total = qr.size + q * 2;
  let d = "";
  for (let y = 0; y < qr.size; y++) {
    let x = 0;
    while (x < qr.size) {
      if (!qr.mod[y * qr.size + x]) { x++; continue; }
      const start = x;
      while (x < qr.size && qr.mod[y * qr.size + x]) x++;
      d += `M${start + q},${y + q}h${x - start}v1h${start - x}z`;
    }
  }
  return `<svg class="onboard-qr-svg" viewBox="0 0 ${total} ${total}" role="img" aria-label="Pairing QR Code"><rect width="${total}" height="${total}" fill="#ffffff"/><path d="${d}" fill="#0f0f0f"/></svg>`;
}
window.fcQrCodeSvg = fcQrCodeSvg;

const macOnboarding = { open: false, timer: 0, state: null, lastKey: "", sh: null, starting: false, restarting: false, initialScreenRecording: null };

function parseMacOnboardingPayload(raw) {
  if (!raw) return null;
  if (typeof raw === "object") return raw;
  const str = String(raw).trim();
  if (!str) return null;
  if (str.startsWith("{")) {
    try { return JSON.parse(str); } catch { return null; }
  }
  try {
    const bin = typeof atob === "function" ? atob(str) : "";
    if (!bin) return null;
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i++) bytes[i] = bin.charCodeAt(i);
    const json = typeof TextDecoder !== "undefined" ? new TextDecoder("utf-8").decode(bytes) : decodeURIComponent(escape(bin));
    return JSON.parse(json);
  } catch { return null; }
}
function readLiveMacOnboardingState() {
  if (typeof Native?.getMacOnboardingState !== "function") return null;
  try { return parseMacOnboardingPayload(Native.getMacOnboardingState()); } catch { return null; }
}
function paintMacOnboarding(sh) {
  if (!sh || !macOnboarding.open) return;
  const st = macOnboarding.state || readLiveMacOnboardingState() || {};
  macOnboarding.state = st;
  if (macOnboarding.initialScreenRecording === null && typeof st.screenRecording === "boolean") {
    macOnboarding.initialScreenRecording = st.screenRecording;
  }
  if (st.daemonRunning) macOnboarding.starting = false;
  if (!st.needsRestartForScreen) macOnboarding.restarting = false;

  const needsRestart = typeof st.needsRestartForScreen === "boolean"
    ? st.needsRestartForScreen
    : (macOnboarding.initialScreenRecording === false && !!st.screenRecording && !!st.daemonRunning && !macOnboarding.restartedOnce);
  const daemonDone = !!st.daemonRunning;
  const screenDone = !!st.screenRecording && !needsRestart;
  const axDone = !!st.accessibility;
  const activeStep = st.inReadOnlyVolume ? "none" : !daemonDone ? "daemon" : !screenDone ? "screen" : !axDone ? "ax" : "done";

  const key = JSON.stringify([st.inReadOnlyVolume, st.daemonRunning, st.screenRecording, st.accessibility, needsRestart, st.pairLink || "", st.pairCodeFormatted || "", macOnboarding.starting, macOnboarding.restarting]);
  if (key === macOnboarding.lastKey) return;
  macOnboarding.lastKey = key;

  const checkIco = I.check || svg('<path d="M5 12l5 5 9-10"/>', "sm");
  const closeIco = I.close || svg('<path d="M6 6l12 12M18 6L6 18"/>');
  const warnHtml = st.inReadOnlyVolume
    ? `<div class="panel-note onboard-warn" role="status"><span class="dot wait"></span><div><strong>Move FastControl To Applications</strong><p class="onboard-note-text">Drag FastControl.app into your Applications folder and open it from there.</p></div></div>`
    : "";

  const step1Ctrl = daemonDone
    ? `<span class="onboard-done">${checkIco}<span>Running</span></span>`
    : `<button type="button" class="btn${activeStep === "daemon" ? " primary" : ""}" data-ob="start-daemon"${st.inReadOnlyVolume || macOnboarding.starting ? " disabled" : ""}${st.inReadOnlyVolume ? ' title="Move FastControl to Applications first"' : ""}>${macOnboarding.starting ? "Starting" : "Start Service"}</button>`;

  const step2Ctrl = screenDone
    ? `<span class="onboard-done">${checkIco}<span>Granted</span></span>`
    : needsRestart
      ? `<button type="button" class="btn${activeStep === "screen" ? " primary" : ""}" data-ob="restart-daemon"${macOnboarding.restarting ? " disabled" : ""} title="Applies Screen Recording permission to the running service">${macOnboarding.restarting ? "Restarting" : "Restart Service"}</button>`
      : `<button type="button" class="btn${activeStep === "screen" ? " primary" : ""}" data-ob="req-screen" title="Allows Live Screen streaming from this Mac">Grant Screen Recording</button>`;

  const step3Ctrl = axDone
    ? `<span class="onboard-done">${checkIco}<span>Granted</span></span>`
    : `<button type="button" class="btn${activeStep === "ax" ? " primary" : ""}" data-ob="req-ax" title="Allows remote mouse and keyboard control on this Mac">Grant Accessibility</button>`;

  const qrSvg = st.pairLink ? fcQrCodeSvg(st.pairLink) : "";
  const qrBox = qrSvg
    ? `<div class="onboard-qr-box">${qrSvg}</div>`
    : `<div class="onboard-qr-box empty-qr"><span>${daemonDone ? "Generating QR Code" : "Start Service To Pair"}</span></div>`;
  const codeText = st.pairCodeFormatted ? esc(st.pairCodeFormatted) : (daemonDone ? "Waiting For Code" : "Unavailable");

  sh.innerHTML = `<div class="onboard-head"><img src="icon.svg" alt="" class="brand-mark" width="28" height="28"><h2>Set Up FastControl</h2><button type="button" class="icon-btn" data-ob="close" aria-label="Close Setup Guide">${closeIco}</button></div>` +
    warnHtml +
    `<div class="group onboard-steps">` +
      `<div class="onboard-step"><div class="onboard-step-copy"><span class="onboard-step-title">Background Service</span></div>${step1Ctrl}</div>` +
      `<div class="onboard-step"><div class="onboard-step-copy"><span class="onboard-step-title">Screen Recording</span>${needsRestart ? '<span class="onboard-step-sub">Restart the service so macOS applies access.</span>' : ""}</div>${step2Ctrl}</div>` +
      `<div class="onboard-step"><div class="onboard-step-copy"><span class="onboard-step-title">Accessibility</span></div>${step3Ctrl}</div>` +
      `<div class="onboard-step onboard-pair-step"><div class="onboard-step-copy"><span class="onboard-step-title">Pair Your Phone</span></div><div class="onboard-pair-body">${qrBox}<div class="onboard-pair-info"><span class="onboard-code-label">6-Digit Pairing Code</span><span class="onboard-code-val mono">${codeText}</span><div class="onboard-pair-btns"><button type="button" class="btn" data-ob="copy-link"${st.pairLink ? "" : " disabled"}>Copy Link</button><button type="button" class="btn" data-ob="refresh-code"${daemonDone ? "" : " disabled"}>New Code</button></div></div></div></div>` +
    `</div>` +
    `<div class="onboard-foot">${activeStep !== "done" ? '<button type="button" class="btn onboard-skip" data-ob="dismiss">Skip For Now</button>' : ""}<button type="button" class="btn${activeStep === "done" ? " primary" : ""}" data-ob="done">Done</button></div>`;
}
function disposeMacOnboarding() {
  macOnboarding.open = false;
  macOnboarding.sh = null;
  macOnboarding.lastKey = "";
  if (macOnboarding.timer) { clearInterval(macOnboarding.timer); macOnboarding.timer = 0; }
}
function renderMacOnboardingSheet(sh) {
  if (!sh || typeof Native?.getMacOnboardingState !== "function") { closeSheet(); return; }
  disposeMacOnboarding();
  macOnboarding.open = true;
  macOnboarding.sh = sh;
  macOnboarding.state = readLiveMacOnboardingState();
  macOnboarding.initialScreenRecording = typeof macOnboarding.state?.screenRecording === "boolean" ? macOnboarding.state.screenRecording : null;
  macOnboarding.restartedOnce = false;
  paintMacOnboarding(sh);
  try { Native.refreshMacOnboardingState?.(); } catch {}
  macOnboarding.timer = setInterval(() => {
    if (!macOnboarding.open || S.sheet !== "onboarding") { disposeMacOnboarding(); return; }
    try { Native.refreshMacOnboardingState?.(); } catch {}
    const live = readLiveMacOnboardingState();
    if (live) { macOnboarding.state = live; paintMacOnboarding(macOnboarding.sh); }
  }, 1200);
  sh.onclick = (event) => {
    const btn = event.target.closest("[data-ob]");
    if (!btn) return;
    const act = btn.dataset.ob;
    if (act === "close") { closeSheet(); return; }
    if (act === "dismiss" || act === "done") {
      try { Native.dismissMacOnboarding?.(); } catch {}
      closeSheet();
      return;
    }
    if (act === "start-daemon") {
      macOnboarding.starting = true;
      paintMacOnboarding(sh);
      try { Native.ensureMacDaemon?.(); } catch { macOnboarding.starting = false; }
      return;
    }
    if (act === "restart-daemon") {
      macOnboarding.restarting = true;
      macOnboarding.restartedOnce = true;
      paintMacOnboarding(sh);
      try { Native.restartMacDaemon?.(); } catch { macOnboarding.restarting = false; }
      return;
    }
    if (act === "req-screen") {
      try { Native.requestScreenRecording?.(); } catch {}
      return;
    }
    if (act === "req-ax") {
      try { Native.requestAccessibility?.(); } catch {}
      return;
    }
    if (act === "copy-link") {
      if (macOnboarding.state?.pairLink) copyText(macOnboarding.state.pairLink);
      return;
    }
    if (act === "refresh-code") {
      try { Native.refreshMacOnboardingState?.(true); } catch {}
    }
  };
}
window.renderMacOnboardingSheet = renderMacOnboardingSheet;
window.disposeMacOnboarding = disposeMacOnboarding;
window.__fcMacOnboardingState = (payload) => {
  const parsed = parseMacOnboardingPayload(payload);
  if (!parsed) return;
  macOnboarding.state = parsed;
  if (macOnboarding.open && S.sheet === "onboarding" && macOnboarding.sh) paintMacOnboarding(macOnboarding.sh);
};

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
if (typeof SHEETS === "object" && typeof openSheet === "function" &&
    Native?.clientPlatform?.() === "macos" &&
    typeof Native.getMacOnboardingState === "function" &&
    !Native.isMacOnboardingDismissed?.()) {
  const ob = readLiveMacOnboardingState();
  if (ob && (ob.inReadOnlyVolume || !ob.daemonRunning || !ob.screenRecording || !ob.accessibility)) {
    openSheet("onboarding");
  }
}
scheduleRender();
