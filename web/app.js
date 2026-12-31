"use strict";
// fastcontrol web client. Runs in a phone browser (served by a relay) and in
// the Android app (bundled assets; window.CodexAndroid is the native bridge).
// Keeps one WebSocket per paired Mac so the home screen can show all of them.

const $ = (id) => document.getElementById(id);
const Native = window.CodexAndroid || null;
const store = {
  get(k, d) { try { const v = localStorage.getItem(k); return v == null ? d : JSON.parse(v); } catch { return d; } },
  set(k, v) { try { localStorage.setItem(k, JSON.stringify(v)); } catch {} },
};
const esc = (s) => String(s ?? "").replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
const loadingHTML = (label = "Loading") => `<span class="loading-state" role="status"><span class="voice-spinner loading-spinner" aria-hidden="true"></span><span>${esc(label)}</span></span>`;
const base = (p) => (p || "").split(/[\\/]/).filter(Boolean).pop() || p || "";
const svg = (d, cls = "") => `<svg class="ico ${cls}" viewBox="0 0 24 24">${d}</svg>`;
const I = {
  chev: svg('<path d="M9 6l6 6-6 6"/>', "sm chev"),
  down: svg('<path d="M6 9l6 6 6-6"/>', "sm chev"),
  folder: svg('<path d="M3 7a2 2 0 012-2h4l2 2h8a2 2 0 012 2v8a2 2 0 01-2 2H5a2 2 0 01-2-2z"/>', "folder"),
  term: svg('<rect x="3" y="4" width="18" height="16" rx="2.5"/><path d="M7 9l3 3-3 3M12 15h5"/>', "sm"),
  qr: svg('<rect x="3" y="3" width="7" height="7" rx="1"/><rect x="14" y="3" width="7" height="7" rx="1"/><rect x="3" y="14" width="7" height="7" rx="1"/><path d="M14 14h3v3h-3zM19 14h2v2h-2zM14 19h2v2h-2zM18 18h3v3h-3z"/>', "sm"),
  think: svg('<path d="M12 3a6 6 0 00-3.5 10.9V17h7v-3.1A6 6 0 0012 3zM9.5 21h5"/>', "sm"),
  edit: svg('<path d="M4 20h4L19 9l-4-4L4 16zM13.5 6.5l4 4"/>', "sm"),
  globe: svg('<circle cx="12" cy="12" r="9"/><path d="M3 12h18M12 3a14 14 0 010 18M12 3a14 14 0 000 18"/>', "sm"),
  plug: svg('<path d="M9 2v6M15 2v6M6 8h12v3a6 6 0 01-12 0zM12 17v5"/>', "sm"),
  agent: svg('<circle cx="12" cy="8" r="4"/><path d="M4 21a8 8 0 0116 0"/>', "sm"),
  warn: svg('<path d="M12 3l10 18H2zM12 10v5M12 18v.5"/>', "sm"),
  shield: svg('<path d="M12 3l8 3v6c0 5-3.5 8-8 9-4.5-1-8-4-8-9V6z"/>', "sm"),
  shieldok: svg('<path d="M12 3l8 3v6c0 5-3.5 8-8 9-4.5-1-8-4-8-9V6z"/><path d="M8.5 12l2.5 2.5 4.5-5"/>', "sm"),
  lock: svg('<rect x="5" y="10" width="14" height="10" rx="2"/><path d="M8 10V7a4 4 0 018 0v3"/>', "sm"),
  hand: svg('<path d="M8 13V5a1.5 1.5 0 013 0v6M11 11V4a1.5 1.5 0 013 0v7M14 11V6a1.5 1.5 0 013 0v8a7 7 0 01-7 7 6 6 0 01-5-3l-2.5-4a1.5 1.5 0 012.5-1.6L8 15"/>', "sm"),
  gear: svg('<circle cx="12" cy="12" r="3"/><path d="M12 2v3M12 19v3M4.2 4.2l2.1 2.1M17.7 17.7l2.1 2.1M2 12h3M19 12h3M4.2 19.8l2.1-2.1M17.7 6.3l2.1-2.1"/>'),
  squash: svg('<path d="M4 14h6v6M20 10h-6V4M14 10l7-7M3 21l7-7"/>'),
  box: svg('<path d="M3 7h18v13H3zM2 3h20v4H2zM10 12h4"/>'),
  mac: svg('<rect x="3" y="4" width="18" height="12" rx="2"/><path d="M8 20h8M12 16v4"/>'),
  phone: svg('<rect x="6" y="2.5" width="12" height="19" rx="2.5"/><path d="M10.5 18h3"/>'),
  diff: svg('<path d="M12 3v8M8 7h8M8 17h8M5 21h14"/>'),
  copy: svg('<rect x="9" y="9" width="12" height="12" rx="2"/><path d="M5 15V5a2 2 0 012-2h10"/>'),
  fork: svg('<circle cx="6" cy="6" r="2.5"/><circle cx="18" cy="6" r="2.5"/><circle cx="6" cy="18" r="2.5"/><path d="M6 8.5v7M18 8.5a6 6 0 01-6 6H6"/>', "sm"),
  share: svg('<path d="M4 12v7a2 2 0 002 2h12a2 2 0 002-2v-7M16 6l-4-4-4 4M12 2v13"/>'),
  download: svg('<path d="M12 3v12M7 10l5 5 5-5M4 16v4h16v-4"/>'),
  plus: svg('<path d="M12 5v14M5 12h14"/>'),
  photo: svg('<rect x="3" y="3" width="18" height="18" rx="3"/><circle cx="8" cy="8" r="1.5"/><path d="M3 16l5-5 4 4 3-3 6 6"/>'),
  minus: svg('<path d="M5 12h14"/>'),
  trash: svg('<path d="M3 6h18M8 6V4h8v2M6 6l1 14h10l1-14"/>'),
  close: svg('<path d="M6 6l12 12M18 6L6 18"/>'),
  check: svg('<path d="M5 12l5 5 9-10"/>', "sm check"),
  rocket: svg('<path d="M12 15l-3-3c1.5-4.5 4.5-8 10-9 -.5 5.5-4 8.5-9 10z"/><path d="M9 12H5l2.5-3.5H11M12 15v4l3.5-2.5V13"/><path d="M6.5 16.5C5 17 4.5 19.5 4.5 19.5S7 19 7.5 17.5"/>', "sm"),
  spark: svg('<path d="M12 3v4M12 17v4M3 12h4M17 12h4M6 6l2.5 2.5M15.5 15.5L18 18M6 18l2.5-2.5M15.5 8.5L18 6"/>', "sm"),
};

// Agent logo paths from Simple Icons (CC0); trademarks remain with their owners.
const AGENT_LOGOS = {"openai": "M22.2819 9.8211a5.9847 5.9847 0 0 0-.5157-4.9108 6.0462 6.0462 0 0 0-6.5098-2.9A6.0651 6.0651 0 0 0 4.9807 4.1818a5.9847 5.9847 0 0 0-3.9977 2.9 6.0462 6.0462 0 0 0 .7427 7.0966 5.98 5.98 0 0 0 .511 4.9107 6.051 6.051 0 0 0 6.5146 2.9001A5.9847 5.9847 0 0 0 13.2599 24a6.0557 6.0557 0 0 0 5.7718-4.2058 5.9894 5.9894 0 0 0 3.9977-2.9001 6.0557 6.0557 0 0 0-.7475-7.0729zm-9.022 12.6081a4.4755 4.4755 0 0 1-2.8764-1.0408l.1419-.0804 4.7783-2.7582a.7948.7948 0 0 0 .3927-.6813v-6.7369l2.02 1.1686a.071.071 0 0 1 .038.052v5.5826a4.504 4.504 0 0 1-4.4945 4.4944zm-9.6607-4.1254a4.4708 4.4708 0 0 1-.5346-3.0137l.142.0852 4.783 2.7582a.7712.7712 0 0 0 .7806 0l5.8428-3.3685v2.3324a.0804.0804 0 0 1-.0332.0615L9.74 19.9502a4.4992 4.4992 0 0 1-6.1408-1.6464zM2.3408 7.8956a4.485 4.485 0 0 1 2.3655-1.9728V11.6a.7664.7664 0 0 0 .3879.6765l5.8144 3.3543-2.0201 1.1685a.0757.0757 0 0 1-.071 0l-4.8303-2.7865A4.504 4.504 0 0 1 2.3408 7.872zm16.5963 3.8558L13.1038 8.364 15.1192 7.2a.0757.0757 0 0 1 .071 0l4.8303 2.7913a4.4944 4.4944 0 0 1-.6765 8.1042v-5.6772a.79.79 0 0 0-.407-.667zm2.0107-3.0231l-.142-.0852-4.7735-2.7818a.7759.7759 0 0 0-.7854 0L9.409 9.2297V6.8974a.0662.0662 0 0 1 .0284-.0615l4.8303-2.7866a4.4992 4.4992 0 0 1 6.6802 4.66zM8.3065 12.863l-2.02-1.1638a.0804.0804 0 0 1-.038-.0567V6.0742a4.4992 4.4992 0 0 1 7.3757-3.4537l-.142.0805L8.704 5.459a.7948.7948 0 0 0-.3927.6813zm1.0976-2.3654l2.602-1.4998 2.6069 1.4998v2.9994l-2.5974 1.4997-2.6067-1.4997Z", "claude": "m4.7144 15.9555 4.7174-2.6471.079-.2307-.079-.1275h-.2307l-.7893-.0486-2.6956-.0729-2.3375-.0971-2.2646-.1214-.5707-.1215-.5343-.7042.0546-.3522.4797-.3218.686.0608 1.5179.1032 2.2767.1578 1.6514.0972 2.4468.255h.3886l.0546-.1579-.1336-.0971-.1032-.0972L6.973 9.8356l-2.55-1.6879-1.3356-.9714-.7225-.4918-.3643-.4614-.1578-1.0078.6557-.7225.8803.0607.2246.0607.8925.686 1.9064 1.4754 2.4893 1.8336.3643.3035.1457-.1032.0182-.0728-.164-.2733-1.3539-2.4467-1.445-2.4893-.6435-1.032-.17-.6194c-.0607-.255-.1032-.4674-.1032-.7285L6.287.1335 6.6997 0l.9957.1336.419.3642.6192 1.4147 1.0018 2.2282 1.5543 3.0296.4553.8985.2429.8318.091.255h.1579v-.1457l.1275-1.706.2368-2.0947.2307-2.6957.0789-.7589.3764-.9107.7468-.4918.5828.2793.4797.686-.0668.4433-.2853 1.8517-.5586 2.9021-.3643 1.9429h.2125l.2429-.2429.9835-1.3053 1.6514-2.0643.7286-.8196.85-.9046.5464-.4311h1.0321l.759 1.1293-.34 1.1657-1.0625 1.3478-.8804 1.1414-1.2628 1.7-.7893 1.36.0729.1093.1882-.0183 2.8535-.607 1.5421-.2794 1.8396-.3157.8318.3886.091.3946-.3278.8075-1.967.4857-2.3072.4614-3.4364.8136-.0425.0304.0486.0607 1.5482.1457.6618.0364h1.621l3.0175.2247.7892.522.4736.6376-.079.4857-1.2142.6193-1.6393-.3886-3.825-.9107-1.3113-.3279h-.1822v.1093l1.0929 1.0686 2.0035 1.8092 2.5075 2.3314.1275.5768-.3218.4554-.34-.0486-2.2039-1.6575-.85-.7468-1.9246-1.621h-.1275v.17l.4432.6496 2.3436 3.5214.1214 1.0807-.17.3521-.6071.2125-.6679-.1214-1.3721-1.9246L14.38 17.959l-1.1414-1.9428-.1397.079-.674 7.2552-.3156.3703-.7286.2793-.6071-.4614-.3218-.7468.3218-1.4753.3886-1.9246.3157-1.53.2853-1.9004.17-.6314-.0121-.0425-.1397.0182-1.4328 1.9672-2.1796 2.9446-1.7243 1.8456-.4128.164-.7164-.3704.0667-.6618.4008-.5889 2.386-3.0357 1.4389-1.882.929-1.0868-.0062-.1579h-.0546l-6.3385 4.1164-1.1293.1457-.4857-.4554.0608-.7467.2307-.2429 1.9064-1.3114Z", "antigravity": "M12 2.5C9.4 7.4 6.2 13.8 3.6 20.2c-.3.8.5 1.5 1.3 1.1 2.7-1.4 4.8-2.2 7.1-2.2s4.4.8 7.1 2.2c.8.4 1.6-.3 1.3-1.1C17.8 13.8 14.6 7.4 12 2.5zm0 5.1l2.7 7.2Q12 13.7 9.3 14.8L12 7.6z", "grok": "M19.2 10.2A8.4 8.4 0 1 1 13.8 4.8L13 7.4A5.7 5.7 0 1 0 16.6 11L19.2 10.2ZM2.5 19.6L19.6 2.5 21.5 4.4 4.4 21.5Z"};
const PROVIDERS = ["codex", "claude", "antigravity", "grok"];
function providerName(provider = S.provider) {
  if (provider === "all") return "All Agents";
  return provider === "claude" ? "Claude Code" : provider === "antigravity" ? "Antigravity" : provider === "grok" ? "Grok" : "Codex";
}
function providerShortName(provider = S.provider) {
  if (provider === "all") return "Agent";
  return provider === "claude" ? "Claude" : provider === "antigravity" ? "Antigravity" : provider === "grok" ? "Grok" : "Codex";
}
function providerLogoKey(provider = S.provider) {
  return provider === "claude" ? "claude" : provider === "antigravity" ? "antigravity" : provider === "grok" ? "grok" : "openai";
}
function providerLogoSVG(provider = S.provider, cls = "agent-ico") {
  if (provider === "all") return `<svg class="${cls}" viewBox="0 0 24 24" aria-hidden="true"><path d="M4 4h7v7H4zm9 0h7v7h-7zM4 13h7v7H4zm9 0h7v7h-7z"/></svg>`;
  return `<svg class="${cls}" viewBox="0 0 24 24" aria-hidden="true"><path d="${AGENT_LOGOS[providerLogoKey(provider)]}"/></svg>`;
}
function providerSupported(provider) {
  if (provider === "all") return true;
  const connected = [...conns.values()].filter((c) => c.ok && c.helloReceived);
  if (!connected.length) return true;
  return connected.some((c) => (provider === "codex" ? c.capabilities?.codex !== false : !!c.capabilities?.[provider]));
}
function availableProviders() {
  return PROVIDERS.filter((provider) => provider === S.provider || providerSupported(provider));
}
function syncProviderButtons() {
  for (const button of document.querySelectorAll("#providers [data-provider]")) {
    const provider = button.dataset.provider;
    button.classList.toggle("hidden", provider !== S.provider && !providerSupported(provider));
  }
}

// ------------------------------------------------------------------ state --

const savedProvider = store.get("provider", "codex");
const savedAgentFilter = (() => {
  try {
    const q = new URLSearchParams(location.search || "").get("agent");
    if (q === "all" || PROVIDERS.includes(q)) return q;
  } catch {}
  const stored = store.get("agentFilter", "all");
  return (stored === "all" || PROVIDERS.includes(stored)) ? stored : "all";
})();
const savedMachine = store.get("machine", null);
const savedLastMac = store.get("lastMac", "");
const S = {
  provider: (savedProvider === "all" || PROVIDERS.includes(savedProvider)) ? savedProvider : "codex",
  agentFilter: savedAgentFilter,
  servers: store.get("servers", []),
  machine: savedMachine, // "all" or a server id
  lastMac: savedLastMac, // last concrete server id selected on Home
  query: "",
  searchRemote: [],
  searchPending: false,
  searchGen: 0,
  view: "home", // home | project | thread
  cwd: "", // project view
  sid: "", id: "", // thread view
  meta: null, turns: [], stick: true, readingOutput: false,
  open: new Set(), // expanded rows, keyed by turn and item
  minCards: new Set(), // collapsed approval and question cards
  attach: [], newAttach: [],
  sheet: null,
  showAllProjects: false,
  showAllCliProjects: false,
  cliOpen: false,
  cliRecentLimit: 20,
  projectCliOpen: false,
  pinnedClosed: store.get("pinnedClosed", false),
  recentLimit: 6,
};
if (Native?.getServers) {
  try {
    const nativeList = JSON.parse(Native.getServers());
    if (Array.isArray(nativeList) && nativeList.length) {
      if (isDesktopPlatform() || !S.servers.length) {
        S.servers = nativeList;
        store.set("servers", S.servers);
      }
    }
  } catch {}
}
if (!S.machine || (S.machine !== "all" && !S.servers.some((s) => s.id === S.machine))) {
  S.machine = S.servers[0]?.id || "all";
}
if (S.machine && S.machine !== "all") {
  S.lastMac = S.machine;
} else if (!S.lastMac || !S.servers.some((s) => s.id === S.lastMac)) {
  S.lastMac = S.servers[0]?.id || "";
}
const conns = new Map(); // server id -> Conn
function activeMacId() {
  if (S.machine && S.machine !== "all" && S.servers.some((s) => s.id === S.machine)) return S.machine;
  if (S.lastMac && S.servers.some((s) => s.id === S.lastMac)) return S.lastMac;
  const ready = S.servers.find((s) => conns.get(s.id)?.ok);
  return ready?.id || S.servers[0]?.id || "";
}
window.activeMacId = activeMacId;

function sid() { return Math.random().toString(36).slice(2, 10); }
function hostOf(url) { try { return new URL(url).hostname; } catch { return url; } }
function saveServers() {
  store.set("servers", S.servers);
  if (Native) try { Native.setServers(JSON.stringify(S.servers)); } catch {}
}
function sameRelayPairing(existing,url,token,pin,alts=[]) {
  const cleanUrl = String(url || "").replace(/\/+$/, "");
  const cleanExisting = String(existing.url || "").replace(/\/+$/, "");
  if(cleanExisting===cleanUrl)return true;
  if(typeof existing.pin==='string' && existing.pin)return !!pin && existing.pin.toLowerCase()===pin.toLowerCase();
  if(existing.token!==token)return false;
  const address=value=>{try{const u=new URL(value);return u.hostname.toLowerCase()+':'+(u.port || (u.protocol==='https:'?'443':'80'));}catch{return '';}};
  const known = new Set([existing.url,...(existing.alts||[])].map(address).filter(Boolean));
  if(!known.size)return false;
  const incoming = [cleanUrl,...(Array.isArray(alts) ? alts : [])].map(address).filter(Boolean);
  return incoming.some(addr => known.has(addr));
}
function pairingAlternates(primary, values) {
  const secure=primary.startsWith('https://');
  return [...new Set((Array.isArray(values) ? values : []).filter(value=>{
    try{const u=new URL(value);return (u.protocol==='http:' || u.protocol==='https:') && (!secure || u.protocol==='https:') && !u.username && !u.password && !u.search && !u.hash && (u.pathname==='/' || !u.pathname);}catch{return false;}
  }).map(value=>new URL(value).origin))].filter(value=>value!==primary).slice(0,8);
}
function findMatchingServer(url, token, pin = "", alts = []) {
  const cleanUrl = String(url || "").replace(/\/+$/, "");
  const cleanPin = String(pin || "").toLowerCase();
  return S.servers.findIndex(x => sameRelayPairing(x, cleanUrl, token, cleanPin, alts));
}
function addServer({ url, token, name, custom, pin = "", alts = [], platform = "" }) {
  url = url.replace(/\/+$/, "");
  pin=pin.toLowerCase();
  if (pin && (!/^https:\/\//.test(url) || !/^[a-f0-9]{64}$/.test(pin))) throw Error('Invalid secure pairing link');
  const cleanPlatform = String(platform || "").trim().toLowerCase();
  const index = findMatchingServer(url, token, pin, alts);
  const previous = S.servers[index];
  const keepCustomName=!!previous?.custom && !custom;
  const prevAlts = Array.isArray(previous?.alts) ? previous.alts : [];
  const s = {...previous,id:previous?.id || sid(),url,token,pin:pin || (previous?.url===url ? previous.pin || '' : ''),
    platform:cleanPlatform || previous?.platform || '',
    name:keepCustomName ? previous.name : name || previous?.name || hostOf(url),custom:keepCustomName || (name ? !!custom : !!previous?.custom)};
  s.alts=pairingAlternates(url,[...(Array.isArray(alts) ? alts : []),...(previous?.url && previous.url !== url ? [previous.url] : []),...prevAlts]);
  const altsChanged = previous && JSON.stringify(prevAlts) !== JSON.stringify(s.alts);
  if(index>=0)S.servers[index]=s;else S.servers.push(s);
  saveServers();syncConns();
  if (index >= 0 && typeof conns !== "undefined") {
    const c = conns.get(s.id);
    if (c && (!c.ok || c.state !== "on" || altsChanged)) {
      c.paused = false;
      c.backoff = 300;
      c.connect(true);
    }
  }
  return s;
}

const serverName = (id) => { const s = S.servers.find((x) => x.id === id); return s ? s.name || hostOf(s.url) : "Computer"; };

function adoptPairingLink() {
  // Pairing link printed by a relay: http://mac:8787/#t=TOKEN
  const m = location.hash.match(/[#&]t=([0-9a-f]{32,})/);
  const fromRelay = /^https?:$/.test(location.protocol) && location.hostname !== "appassets.androidplatform.net";
  let legacy = null;
  try { legacy = localStorage.getItem("token"); legacy = legacy && legacy.replace(/"/g, ""); } catch {}
  if (fromRelay && (m || (legacy && !S.servers.length))) {
    const hp = new URLSearchParams(location.hash.slice(1));
    const added = addServer({ url: location.origin, token: m ? m[1] : legacy, name: "", pin: Native ? hp.get("pin") || "" : "", platform: hp.get("platform") || "" });
    if (added && S.servers.length === 1) {
      S.machine = added.id;
      S.lastMac = added.id;
      store.set("machine", S.machine);
      store.set("lastMac", S.lastMac);
    }
    if (m) history.replaceState(null, "", location.pathname);
  }
}

// ------------------------------------------------------------- connection --

// Pinned certificates use OkHttp for both HTTPS resources and WebSockets.
// The WebView keeps its normal certificate verification enabled.
const relaySockets = new Map();
let relaySocketID = 0;
class PinnedRelaySocket {
  constructor(server, base) {
    this.id='relay-'+(++relaySocketID);this.readyState=0;this.isNative=true;relaySockets.set(this.id,this);
    Native.openRelaySocket(this.id,server.id,base);
  }
  send(text) {if(this.readyState===1)Native.sendRelaySocket(this.id,text);}
  close() {this.readyState=3;relaySockets.delete(this.id);Native.closeRelaySocket(this.id);}
}
window.onRelaySocket = event => {
  const socket=relaySockets.get(event.id);if(!socket)return;
  if(event.event==='open'){socket.readyState=1;socket.onopen?.();}
  else if(event.event==='message')socket.onmessage?.({data:event.text});
  else if(event.event==='chunk'){(socket.chunks ||= []).push(event.text);if(event.last){const data=socket.chunks.join('');socket.chunks=null;socket.onmessage?.({data});}}
  else if(event.event==='close'){socket.readyState=3;relaySockets.delete(event.id);socket.onclose?.();}
};
const recoveryJobs=new Map();
function recoveryAddress(value) {
  try {const u=new URL(value);return u.hostname.toLowerCase()+':'+(u.port || (u.protocol==='https:' ? '443' : '80'));}catch{return '';}
}
function recoveryChoices(server) {
  const addresses=new Set([server.url,...(server.alts || [])].map(recoveryAddress).filter(Boolean));
  const choices=[];
  for(const helper of conns.values()) {
    if(!helper.ok || helper.state==='wait' || helper.s.id===server.id)continue;
    for(const peer of helper.recoveryPeers || []) {
      if((peer.urls || []).some(url=>addresses.has(recoveryAddress(url))))choices.push({helper,peer});
    }
  }
  return choices;
}
async function recoverComputer(serverID,helperID,peerID) {
  const server=S.servers.find(s=>s.id===serverID);
  if(!server || recoveryJobs.get(serverID)?.busy)return;
  const choice=recoveryChoices(server).find(value=>value.helper.s.id===helperID && value.peer.id===peerID);
  if(!choice){toast('The helper is no longer connected');return;}
  const job={busy:true,text:'Recovering via '+serverName(helperID)};recoveryJobs.set(serverID,job);
  const repaint=()=>{if(typeof refreshPanel==='function')refreshPanel(serverID);};
  repaint();
  const result=await choice.helper.call({op:'recover',id:peerID},55000);
  if(recoveryJobs.get(serverID)!==job)return;
  if(!S.servers.includes(server)){recoveryJobs.delete(serverID);repaint();return;}
  job.busy=false;job.text=result.ok ? 'Recovery ran. Reconnecting to the computer.' : result.msg || 'Recovery could not complete. Try again.';
  if(result.ok){const target=conns.get(serverID);if(target){target.paused=false;target.backoff=300;target.connect(true);}}
  repaint();
}
function isDesktopPlatform() {
  try {
    const p = Native?.clientPlatform?.();
    return p === "macos" || p === "windows";
  } catch { return false; }
}
function computerStatus(connection) {
  if(connection?.ok && connection.state!=="wait")return "Connected";
  if(connection?.state==="rejected")return "Pairing Token Rejected";
  if(connection?.state==="wait")return "Connecting";
  if(connection?.paused)return "Standby";
  return "Not Reachable";
}
function computerDotClass(connection) {
  return connection?.ok && connection.state!=="wait" ? "on" : connection?.state==="wait" ? "wait" : connection?.paused ? "standby" : "off";
}
function refreshComputerStatus(connection) {
  for(const element of document.querySelectorAll('[data-computer-status]')) {
    if(element.dataset.computerStatus===connection.s.id){
      element.textContent=computerStatus(connection);
      const dot=element.closest('.mi')?.querySelector('.dot');
      if(dot)dot.className='dot '+computerDotClass(connection);
    }
  }
  if(typeof refreshPanel==="function")refreshPanel(connection.s.id);
}
const CONNECT_TIMEOUT_MS = 3500;
const CANDIDATE_STAGGER_MS = 300;
const MAX_RECONNECT_BACKOFF_MS = 30000;
const BROWSER_HEARTBEAT_INTERVAL_MS = 30000;
const BROWSER_HEARTBEAT_STALE_MS = 65000;
const AUTH_PROBE_TIMEOUT_MS = 1500;
const NETWORK_PROBE_TIMEOUT_MS = 3000;
const MAX_RELAY_ALTS = 8;
function normalizeRelayOrigin(value, requireHttps = false) {
  if (typeof value !== "string" || !value.trim()) return "";
  try {
    const u = new URL(value.trim());
    if ((u.protocol !== "http:" && u.protocol !== "https:") || (requireHttps && u.protocol !== "https:")) return "";
    if (u.username || u.password || u.search || u.hash || (u.pathname && u.pathname !== "/")) return "";
    return u.origin;
  } catch { return ""; }
}
function isTailscaleHost(host) {
  const clean = host.replace(/^\[|\]$/g, "").toLowerCase();
  if (clean.endsWith(".ts.net") || clean.startsWith("fd7a:115c:a1e0:")) return true;
  const m = /^100\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})$/.exec(clean);
  return !!m && +m[1] >= 64 && +m[1] <= 127 && +m[2] <= 255 && +m[3] <= 255;
}
function isLiteralHostIP(host) {
  const clean = host.replace(/^\[|\]$/g, "");
  return /^(\d{1,3}\.){3}\d{1,3}$/.test(clean) || clean.includes(":");
}
function mergeRelayAddresses(server, incoming, limit = MAX_RELAY_ALTS) {
  const requireHttps = !!(server?.pin || (typeof server?.url === "string" && server.url.startsWith("https://")));
  const primary = normalizeRelayOrigin(server?.url || "", false);
  const seen = new Set(primary ? [primary] : []);
  const fresh = [];
  for (const raw of Array.isArray(incoming) ? incoming : []) {
    const origin = normalizeRelayOrigin(raw, requireHttps);
    if (origin && !seen.has(origin)) { seen.add(origin); fresh.push(origin); }
  }
  const stable = [], tailscale = [], other = [];
  for (const raw of Array.isArray(server?.alts) ? server.alts : []) {
    const origin = normalizeRelayOrigin(raw, requireHttps);
    if (!origin || seen.has(origin)) continue;
    seen.add(origin);
    const host = new URL(origin).hostname.toLowerCase();
    if (!isLiteralHostIP(host)) stable.push(origin);
    else if (isTailscaleHost(host)) tailscale.push(origin);
    else other.push(origin);
  }
  return [...fresh, ...stable, ...tailscale, ...other].slice(0, limit);
}
function mergeNativeServers(localServers, nativeServers) {
  if (!Array.isArray(localServers) || !Array.isArray(nativeServers)) return false;
  let changed = false;
  for (const server of localServers) {
    if (!server?.id) continue;
    const nativeServer = nativeServers.find((x) => x && x.id === server.id);
    if (!nativeServer) continue;
    const incoming = [...(Array.isArray(nativeServer.alts) ? nativeServer.alts : []), nativeServer.url];
    const merged = mergeRelayAddresses(server, incoming);
    if (JSON.stringify(merged) !== JSON.stringify(server.alts || [])) {
      server.alts = merged;
      changed = true;
    }
  }
  return changed;
}
class Conn {
  constructor(server, autoConnect = true) {
    this.s = server;
    this.ws = null; this.ok = false; this.desktop = false; this.state = "wait";
    this.helloReceived = false; this.probeTimer = 0; this.staggerTimer = 0;
    this.authProbed = false; this.runningCount = null;
    this.threads = store.get("threads:" + server.id, []);
    this.backoff = 300; this.timer = 0; this.nonce = 0; this.pending = {};
    this.models = null; this.projects = null; this.home = ""; this.projAt = 0;
    this.base = server.url; // the address that last worked; alternates come from hello
    this.groups=store.get("groups:"+server.id+":"+S.provider,[]);
    this.byCwd = {}; // full thread lists of opened projects
    this.dead = false; this.paused = !autoConnect;
    this.candidates = []; this.lastSeen = server.lastSeen || 0; this.heartbeatSupported = false;this.recoveryPeers=[];
    this.byProvider = {};
    this.capabilities = { codex: true, claude: false, antigravity: false, grok: false };
    this.threads = store.get("threads:" + server.id + ":" + S.provider, []);
    if (autoConnect) this.connect(true);
  }
  // connect staggers candidate addresses by 300 ms (trying lastWorkingUrl/base first)
  // and keeps whichever socket opens first.
  dropSockets() {
    clearTimeout(this.timer);this.timer=0;clearTimeout(this.deadline);clearTimeout(this.staggerTimer);this.staggerTimer=0;clearTimeout(this.probeTimer);clearTimeout(this.homeSyncTimer);this.homeSyncTimer=0;this.pendingHomeSync?.clear?.();clearInterval(this.heartbeatTimer);this.heartbeatTimer=0;
    for (const socket of new Set([this.ws,...this.candidates])) if(socket) {socket.onclose=null;socket.onopen=null;socket.onmessage=null;try{socket.close();}catch{}}
    this.candidates=[];this.ws=null;this.ok=false;this.helloReceived=false;
  }
  connect(showWait = false) {
    if(this.dead || this.paused)return;
    const wait = showWait === true || !!(showWait && (showWait.wait || showWait.showWait));
    if(wait)this.authProbed=false;
    const my=this.attempt=(this.attempt || 0)+1;
    this.dropSockets();
    if(wait)this.setState("wait");
    else if(this.state==="on" || this.state==="nodesk")this.setState("off");
    const requireHttps = !!(this.s.pin || this.s.url.startsWith("https://"));
    const urls=[this.base,this.s.url,...(this.s.alts || [])]
      .map(u=>normalizeRelayOrigin(u,requireHttps))
      .filter((u,i,a)=>u && a.indexOf(u)===i);
    if(!urls.length){this.unreachable(my);return;}
    let winner=null,failed=0,nextIdx=0;
    this.deadline=setTimeout(()=>{if(my===this.attempt && !winner){this.dropSockets();this.unreachable(my);}},CONNECT_TIMEOUT_MS);
    const launchNext=()=>{
      if(winner || my!==this.attempt || this.dead || this.paused || nextIdx>=urls.length)return;
      const u=urls[nextIdx++];
      if(nextIdx<urls.length){
        clearTimeout(this.staggerTimer);
        this.staggerTimer=setTimeout(launchNext,CANDIDATE_STAGGER_MS);
      }
      let w;
      try{w=Native?.openRelaySocket && (this.s.pin || (typeof isDesktopPlatform === "function" && isDesktopPlatform())) ? new PinnedRelaySocket(this.s,u) : new WebSocket(u.replace(/^http/,"ws")+"/ws?t="+encodeURIComponent(this.s.token));}
      catch{
        if(!winner && my===this.attempt && ++failed===urls.length){clearTimeout(this.deadline);clearTimeout(this.staggerTimer);this.unreachable(my);}
        else{clearTimeout(this.staggerTimer);launchNext();}
        return;
      }
      this.candidates.push(w);
      w.onopen=()=>{
        if(winner || my!==this.attempt || this.dead || this.paused){w.onclose=null;w.close();return;}
        winner=w;clearTimeout(this.deadline);clearTimeout(this.staggerTimer);
        for(const other of this.candidates)if(other!==w){other.onclose=null;other.onopen=null;try{other.close();}catch{}}
        this.candidates=[];this.base=u;this.attach(w);
      };
      w.onclose=()=>{
        if(winner || my!==this.attempt)return;
        if(++failed===urls.length){clearTimeout(this.deadline);clearTimeout(this.staggerTimer);this.unreachable(my);}
        else if(nextIdx<urls.length){clearTimeout(this.staggerTimer);launchNext();}
      };
    };
    launchNext();
  }
  attach(ws) {
    mark("open:" + this.s.id);
    this.ws = ws; this.ok = false; this.helloReceived = false; this.backoff = 300; this.authProbed = false;
    this.lastMessage=Date.now();this.heartbeatSupported=false;
    this.deadline=setTimeout(()=>{if(this.ws===ws && !this.helloReceived){this.dropSockets();if(this.state!=="rejected")this.setState("off");this.connect(false);}},10000);
    ws.onmessage = (e) => {if(this.ws!==ws)return;clearTimeout(this.probeTimer);this.lastMessage=Date.now();this.onMessage(JSON.parse(e.data),e.data);};
    if(!ws.isNative){
      this.heartbeatTimer=setInterval(()=>{
        if(this.ws!==ws)return;
        if(this.heartbeatSupported && Date.now()-this.lastMessage>BROWSER_HEARTBEAT_STALE_MS){this.connect(false);return;}
        if(this.heartbeatSupported)this.send({op:"ping"});
      },BROWSER_HEARTBEAT_INTERVAL_MS);
    }
    ws.onclose = () => {
      if(this.ws!==ws)return;
      this.dropSockets();this.rememberSeen();
      const pending=this.pending;this.pending={};
      for(const resolve of Object.values(pending))resolve({ok:false,msg:"Connection lost. Check the chat before sending again."});
      if (this.dead || this.paused) return;
      if (this.state !== "rejected") this.setState("off");
      this.timer = setTimeout(() => this.connect(false), this.backoff);
      this.backoff = Math.min(this.backoff * 2, MAX_RECONNECT_BACKOFF_MS);
    };
    this.send({ op: "events", on: true });
    if (this.hasAgents()) {
      this.send({ op: "threads" });
      this.send({ op: "models" });
      if (Native?.startVoice) { this.speech = null; this.speechAt = 0; }
      this.refreshProjects(true);
      if (S.view === "project") this.send({ op: "project", cwd: S.cwd });
      if ((S.view === "thread" || S.view === "swarm" || S.view === "panel") && S.sid === this.s.id && S.id) this.send({ op: "open", id: S.id });
    }
  }
  hasAgents() {
    if (this.hostCaps && typeof this.hostCaps.agents === "boolean") return this.hostCaps.agents;
    return String(this.s?.platform || "").trim().toLowerCase() !== "android";
  }
  probeConnection() {
    if (this.dead || this.paused || !this.ws || this.ws.readyState !== 1 || !this.heartbeatSupported) return;
    const ws = this.ws, sentAt = Date.now();
    this.send({ op: "ping" });
    clearTimeout(this.probeTimer);
    this.probeTimer = setTimeout(() => {
      if (this.ws === ws && !this.dead && !this.paused && this.lastMessage < sentAt) {
        this.backoff = 300;
        this.connect(false);
      }
    }, NETWORK_PROBE_TIMEOUT_MS);
  }
  rememberSeen() {if(this.lastMessage){this.lastSeen=this.lastMessage;this.s.lastSeen=this.lastSeen;saveServers();}}
  unreachable(attempt=this.attempt) {
    this.ok=false;
    if(this.dead || this.paused || attempt!==this.attempt)return;
    if(this.state!=="rejected")this.setState("off");
    this.timer=setTimeout(()=>this.connect(false),this.backoff);
    this.backoff=Math.min(this.backoff*2,MAX_RECONNECT_BACKOFF_MS);
    if(!this.authProbed){this.authProbed=true;this.probeAuth(attempt);}
  }
  probeAuth(attempt=this.attempt) {
    if(typeof fetch!=="function")return;
    const requireHttps = !!(this.s.pin || this.s.url.startsWith("https://"));
    const target = normalizeRelayOrigin(this.base, requireHttps) || normalizeRelayOrigin(this.s.url, requireHttps);
    if(!target)return;
    fetch(target+"/auth?t="+encodeURIComponent(this.s.token),{signal:AbortSignal.timeout(AUTH_PROBE_TIMEOUT_MS)})
      .then(r=>{
        if(this.dead || this.paused || attempt!==this.attempt || this.ok || this.ws)return;
        if(r?.status===401)this.setState("rejected");
        else if(this.state==="rejected")this.setState("off");
      })
      .catch(()=>{});
  }
  // Project counts come from the whole database, refreshed at most every 30 s.
  refreshProjects(force) {
    if (!this.hasAgents()) return;
    if (force || Date.now() - this.projAt > 30000) {
      this.projAt = Date.now();
      if (S.provider === "all") {
        for (const p of PROVIDERS) {
          if (p === "codex" ? this.capabilities?.codex !== false : !!this.capabilities?.[p]) this.send({ op: "projects", provider: p });
        }
      } else {
        this.send({ op: "projects" });
      }
    }
  }
  refreshAllProviders(skipInitial = null) {
    if (!this.hasAgents()) return;
    if (typeof PROVIDERS === "undefined") return;
    const enabled = PROVIDERS.filter((p) => (p === "codex" ? this.capabilities?.codex !== false : !!this.capabilities?.[p]));
    if (typeof S !== "undefined" && S.view === "home" && enabled.length > 1) {
      this.pendingHomeSync = new Set(enabled);
      clearTimeout(this.homeSyncTimer);
      this.homeSyncTimer = setTimeout(() => {
        this.homeSyncTimer = 0;
        if (this.pendingHomeSync?.size) {
          this.pendingHomeSync.clear();
          scheduleRender();
        }
      }, 260);
    }
    for (const p of enabled) {
      if (skipInitial && p === skipInitial && !this.byProvider?.[p]?.threads) {
        // attach() already requested this provider's initial threads + projects.
        continue;
      }
      this.send({ op: "threads", provider: p });
      this.send({ op: "projects", provider: p });
    }
  }
  pause() {this.paused=true;this.attempt=(this.attempt || 0)+1;if(typeof cancelPendingEventToastsForServer==="function")cancelPendingEventToastsForServer(this.s?.id);this.rememberSeen();this.dropSockets();}
  close() {this.dead=true;this.attempt=(this.attempt || 0)+1;if(typeof cancelPendingEventToastsForServer==="function")cancelPendingEventToastsForServer(this.s?.id);this.dropSockets();}
  setState(st) {this.state=st; scheduleRender();refreshComputerStatus(this);}
  send(m) { if (this.ws && this.ws.readyState === 1) { this.ws.send(JSON.stringify({ provider: S.provider === "all" ? "codex" : S.provider, ...m })); return true; } return false; }
  call(m, timeout = 30000) {
    return new Promise((res) => {
      const nonce = "n" + ++this.nonce;
      if (!this.send({ ...m, nonce })) { res({ ok: false, msg: "Not Connected To " + serverName(this.s.id) }); return; }
      this.pending[nonce] = res;
      setTimeout(() => { if (this.pending[nonce]) { delete this.pending[nonce]; res({ ok: false, msg: "No Response From The Computer" }); } }, timeout);
    });
  }
  onMessage(m,raw) {
    const provider = m.provider || "codex";
    if (["threads", "projects", "models"].includes(m.t)) {
      const cached = this.byProvider[provider] || (this.byProvider[provider] = {});
      if (m.t === "threads") {
        cached.groups = m.groups || [];
        store.set("groups:" + this.s.id + ":" + provider, cached.groups);
        cached.threads = m.threads || [];
        if (pendingEventToasts.size > 0) {
          for (const th of cached.threads) {
            if (th && th.id && (th.running || th.attention || th.swarmActive)) {
              cancelPendingEventToast(provider, th.id);
            }
          }
        }
        const persist = [...cached.threads.filter((t) => !t.subagent && t.origin !== "cli"), ...cached.threads.filter((t) => !t.subagent && t.origin === "cli")].slice(0, 200);
        store.set("threads:" + this.s.id + ":" + provider, persist);
        if (this.pendingHomeSync?.size) {
          this.pendingHomeSync.delete(provider);
          if (!this.pendingHomeSync.size) { clearTimeout(this.homeSyncTimer); this.homeSyncTimer = 0; }
        }
      }
      if (m.t === "projects") { cached.projects = m.projects || []; cached.home = m.home; }
      if (m.t === "models") {
        const hasModels = Array.isArray(m.models) && m.models.length > 0;
        if (hasModels) cached.models = m;
        else if (!cached.models?.models?.length) delete cached.models;
      }
      const coalescingHome = S.view === "home" && this.pendingHomeSync?.size > 0;
      if (S.provider === "all") {
        if ((m.t === "threads" || m.t === "projects") && !coalescingHome) scheduleRender();
        return;
      }
      if (provider !== S.provider) {
        // Home and Control Panel list every agent, not only the active chat provider.
        if ((S.view === "panel" || (S.view === "home" && !coalescingHome)) && (m.t === "threads" || m.t === "projects")) scheduleRender();
        return;
      }
      if (coalescingHome && (m.t === "threads" || m.t === "projects")) {
        if (m.t === "threads") { this.threads = cached.threads; this.groups = cached.groups; }
        if (m.t === "projects") { this.projects = cached.projects; this.home = cached.home; }
        return;
      }
    }
    const here = provider === S.provider && (S.view === "thread" || S.view === "swarm" || S.view === "panel") && !!S.id && S.sid === this.s.id && m.id === S.id;
    if(here)window.cacheTranscriptMessage?.(this.s.id,provider,m,raw);
    if (window.onAgentMessage?.(this, m, provider)) return;
    switch (m.t) {
      case "hello": {
        clearTimeout(this.deadline);this.ok=true;this.helloReceived=true;this.authProbed=false;
        this.recoveryPeers=Array.isArray(m.recoveryPeers) ? m.recoveryPeers : [];this.heartbeatSupported=!!m.heartbeat;
        if (typeof m.running === "number") { this.runningCount = m.running; syncNativeWatchServers(); }
        let dirty=false;
        const nextPlatform = String(m.platform || "").trim().toLowerCase();
        if(nextPlatform && this.s.platform!==nextPlatform){this.s.platform=nextPlatform;dirty=true;}
        this.desktop = m.desktop;
        // Older relays send no capabilities, which hides every screen control.
        this.hostCaps = m.capabilities && typeof m.capabilities === "object" ? m.capabilities : null;
        if (!this.hasAgents()) {
          this.capabilities = { codex: false, claude: false, antigravity: false, grok: false };
        } else {
          const caps = m.providers && typeof m.providers === "object" ? m.providers : { codex: true, claude: false, antigravity: false, grok: false };
          this.capabilities = { codex: caps.codex !== false, claude: !!caps.claude, antigravity: !!caps.antigravity, grok: !!caps.grok };
          this.refreshAllProviders(S.provider !== "all" ? S.provider : null);
        }
        if (typeof syncProviderButtons === "function") syncProviderButtons();
        if (S.sheet === "providers") S.redraw?.();
        if (S.view === "thread" && S.sid === this.s.id && S.meta && typeof renderMeta === "function") renderMeta();
        if (Array.isArray(m.addrs)) {
          const merged = mergeRelayAddresses(this.s, m.addrs);
          if (JSON.stringify(merged) !== JSON.stringify(this.s.alts || [])) { this.s.alts = merged; dirty=true; }
        }
        // Show the name the host reports, unless the user named it.
        if (m.host && !this.s.custom && this.s.name !== m.host) { this.s.name = m.host; dirty=true; scheduleRender(); }
        if (this.lastMessage) this.rememberSeen();
        else if (dirty) saveServers();
        this.setState(m.desktop ? "on" : "nodesk");
        window.reconnectAgentViewer?.(this);
        window.onSwarmReconnect?.(this);
        window.onHostHello?.(this);
        break;
      }
      case "controlPanel": window.onControlPanel?.(this, m); break;
      case "network":
        if (Array.isArray(m.addrs)) {
          const merged = mergeRelayAddresses(this.s, m.addrs);
          if (JSON.stringify(merged) !== JSON.stringify(this.s.alts || [])) { this.s.alts = merged; saveServers(); }
          refreshComputerStatus(this);
        }
        break;
      case "activity":
        if (typeof m.running === "number") { this.runningCount = m.running; syncNativeWatchServers(); }
        break;
      case "pong": break;
      case "threads": {
        mark("threads:" + this.s.id);
        this.threads = m.threads || [];this.groups=m.groups || [];
        store.set("threads:" + this.s.id, this.threads.filter((t) => !t.subagent).slice(0, 200));
        if (Array.isArray(this.projects)) {
          const knownCwds = new Set(this.projects.map((p) => p.cwd));
          if (this.threads.some((t) => t.cwd && !knownCwds.has(t.cwd))) this.refreshProjects(true);
        }
        syncNativeWatchServers();
        scheduleRender();
        break;
      }
      case "open": if (here) {
        mark("thread:" + m.meta.mode);
        if(S.firstSnapshot && !m.more)S.stick=!S.sheet;
        S.firstSnapshot=false;S.meta = m.meta; S.turns = m.turns; renderThread(m.more);
        if (m.meta && (m.meta.running || (Array.isArray(m.meta.requests) && m.meta.requests.length > 0))) {
          cancelPendingEventToast(provider, m.id);
        }
        syncNativeWatchServers();
      } break;
      case "meta": if (here) {
        S.meta = m.meta; renderMeta();
        if (m.meta && (m.meta.running || (Array.isArray(m.meta.requests) && m.meta.requests.length > 0))) {
          cancelPendingEventToast(provider, m.id);
        }
        syncNativeWatchServers();
      } break;
      case "turn":
        if (!here) break;
        { const i = S.turns.findIndex((t) => t.key === m.turn.key); if (i >= 0) S.turns[i] = m.turn; else S.turns.push(m.turn); }
        dirtyTurn(m.turn.key);
        break;
      case "head":
        if (!here) break;
        {
          const t = S.turns.find((t) => t.key === m.key);
          if (t) {
            if (m.status !== undefined) t.status = m.status;
            if (m.durationMs !== undefined) t.durationMs = m.durationMs;
            if (m.error !== undefined || m.status !== undefined) t.error = m.error;
            if (m.hasDiff != null) t.hasDiff = m.hasDiff;
            dirtyTurn(t.key);
            if (typeof renderChangesChip === "function") renderChangesChip();
          }
        }
        break;
      case "item":
        if (!here) break;
        { const t = S.turns.find((t) => t.key === m.key); if (t) { t.items[m.idx] = m.item; dirtyTurn(t.key); } }
        break;
      case "ack": {
        const p = this.pending[m.nonce];
        if (p) { delete this.pending[m.nonce]; p(m); } else if (!m.ok && here) toast(nice(m.msg));
        break;
      }
      case "event": onEvent(this, m); break;
      case "models": {
        const hasModels = Array.isArray(m.models) && m.models.length > 0;
        if (hasModels || !this.models?.models?.length) this.models = m;
        if (S.redraw) S.redraw();
        if (S.view === "thread" && S.sid === this.s.id && typeof renderComposer === "function") renderComposer();
        break;
      }
      case "projects": this.projects = m.projects; this.home = m.home; if (S.redraw) S.redraw(); scheduleRender(); break;
      case "project":
        if (S.provider === "all" || S.agentFilter === "all") {
          this.byCwd[m.cwd] = (this.byCwd[m.cwd] || []).filter((t) => (t.provider || "codex") !== provider).concat((m.threads || []).map((t) => ({ ...t, provider: t.provider || provider })));
          if (S.view === "project" && S.cwd === m.cwd) renderProject();
        } else if (provider === S.provider || provider === S.agentFilter) {
          this.byCwd[m.cwd] = m.threads || [];
          if (S.view === "project" && S.cwd === m.cwd) renderProject();
        }
        break;
      case "diff": if (here || (S.diffSource?.server === this.s.id && S.diffSource?.id === m.id)) showDiff(m); break;
    }
  }
}
let appBackgrounded = false;
function isServerActive(id) {
  // Desktop apps keep all paired computers live on Home and in Settings for instant switching.
  if (typeof isDesktopPlatform === "function" && isDesktopPlatform() && (S.view === "home" || S.sheet === "macs")) return true;
  // An offline computer needs the others connected, because one of them may recover it.
  if (S.view === "panel" && S.panelServer) return id === S.panelServer || !conns.get(S.panelServer)?.ok;
  if ((S.view === "thread" || S.view === "swarm") && S.sid) return id === S.sid;
  if (S.machine && S.machine !== "all" && conns.has(S.machine)) return id === S.machine;
  return true;
}
function runningServerIds() {
  const ids = [];
  for (const [id, c] of conns) {
    if (c.dead) continue;
    const active = (S.view === "thread" && S.sid === id && !!S.meta?.running) ||
      (c.ok && (c.runningCount > 0 || (c.runningCount == null && Array.isArray(c.threads) && c.threads.some((t) => t.running))));
    if (active) ids.push(id);
  }
  return ids;
}
function syncNativeWatchServers() {
  if (!Native?.setRunningServers) return;
  try { Native.setRunningServers(JSON.stringify(runningServerIds())); } catch {}
}
function syncActiveConns(showWait = false) {
  if (appBackgrounded || document.visibilityState !== "visible") return;
  for (const [id, c] of conns) {
    if (c.dead) continue;
    if (isServerActive(id)) {
      if (c.paused || (!c.ws && !c.candidates.length && !c.timer)) {
        c.paused = false;
        c.backoff = 300;
        c.connect(showWait);
      }
    } else if (!c.paused || c.ws || c.candidates.length || c.timer) {
      c.pause();
    }
  }
}
function syncConns() {
  for (const [id, c] of conns) if (!S.servers.some((s) => s.id === id)) { c.close(); conns.delete(id); }
  for (const s of S.servers) {
    const c = conns.get(s.id);
    if (!c) conns.set(s.id, new Conn(s, false));
    else if (c.s.url !== s.url || c.s.token !== s.token || c.s.pin !== s.pin) { if(c.s.token!==s.token || c.s.pin!==s.pin)window.forgetComputerTranscripts?.(s.id);c.close(); conns.set(s.id, new Conn(s, false)); }
    else c.s = s;
  }
  if (!S.machine || (S.machine !== "all" && !conns.has(S.machine))) S.machine = S.servers[0]?.id || "all";
  syncActiveConns(true);
}
const conn = () => conns.get(S.sid);
// Drop sockets quickly when backgrounded so idle tabs/apps cost nothing
// (turn-scoped Android watch service handles active turns). Reconnect active host on return.
let hiddenTimer = 0;
function pauseAllConns() {
  clearTimeout(hiddenTimer);
  hiddenTimer = 0;
  appBackgrounded = true;
  syncNativeWatchServers();
  for (const c of conns.values()) c.pause();
}
function resumeActiveConns() {
  clearTimeout(hiddenTimer);
  hiddenTimer = 0;
  appBackgrounded = false;
  if (Native) syncNativeDiscoveries();
  syncActiveConns(false);
}
window.onAndroidBackground = pauseAllConns;
window.onAndroidForeground = resumeActiveConns;
document.addEventListener("visibilitychange", () => {
  clearTimeout(hiddenTimer);
  if (document.visibilityState !== "visible") {
    hiddenTimer = setTimeout(pauseAllConns, 3000);
    return;
  }
  resumeActiveConns();
});
window.addEventListener("pagehide", pauseAllConns);
document.addEventListener("freeze", pauseAllConns);
function handleNetworkChange(detail = {}) {
  if (detail && detail.online === false) return;
  for (const c of conns.values()) {
    if (c.dead || c.paused) continue;
    c.authProbed = false;
    if (!c.ok || !c.ws || c.ws.readyState > 1) {
      c.backoff = 300;
      c.connect(false);
    } else {
      c.probeConnection();
    }
  }
}
function handleRelayDiscovered(info) {
  if (!info || typeof info !== "object") return false;
  const targetId = info.serverId || info.id || "";
  const server = S.servers.find((s) => s.id === targetId);
  if (!server) return false;
  const requireHttps = !!(server.pin || (typeof server.url === "string" && server.url.startsWith("https://")));
  const incoming = [
    info.url,
    ...(Array.isArray(info.alts) ? info.alts : []),
    ...(Array.isArray(info.urls) ? info.urls : []),
  ];
  const validIncoming = incoming.map((u) => normalizeRelayOrigin(u, requireHttps)).filter(Boolean);
  if (!validIncoming.length) return false;
  const merged = mergeRelayAddresses(server, validIncoming);
  let changed = JSON.stringify(merged) !== JSON.stringify(server.alts || []);
  const infoPlatform = String(info.platform || "").trim().toLowerCase();
  if (infoPlatform && server.platform !== infoPlatform) {
    server.platform = infoPlatform;
    changed = true;
  }
  if (changed) {
    server.alts = merged;
    saveServers();
  }
  const c = conns.get(server.id);
  if (c && !c.dead && !c.paused && !c.ok) {
    const preferred = normalizeRelayOrigin(info.url || "", requireHttps) || validIncoming[0];
    const idle = !c.candidates.length && !c.ws;
    if (changed || idle || (preferred && c.base !== preferred)) {
      if (preferred) c.base = preferred;
      c.backoff = 300;
      c.connect(false);
    }
  }
  return true;
}
function syncNativeDiscoveries() {
  if (!Native?.getDiscoveredRelays) return;
  try {
    const list = JSON.parse(Native.getDiscoveredRelays());
    if (Array.isArray(list)) for (const item of list) handleRelayDiscovered(item);
  } catch {}
}
window.onNetworkChange = handleNetworkChange;
window.onAndroidNetworkChange = handleNetworkChange;
window.onRelayDiscovered = handleRelayDiscovered;
window.onNearbyComputersChanged = () => {
  if (S.sheet === "macs" && typeof S.redraw === "function") {
    const active = document.activeElement;
    if (!active || !["sv-url", "sv-token", "sv-name"].includes(active.id)) S.redraw();
  }
};
window.addEventListener("online", () => handleNetworkChange({ reason: "available", online: true }));

function onEvent(c, e) {
  if (!e || !c || c.dead || c.paused) return;
  const provider = e.provider || "codex";
  const id = e.id || "";
  if (e.kind === "started") {
    cancelPendingEventToast(provider, id);
    return;
  }
  if (e.kind === "attention") {
    cancelPendingEventToast(provider, id);
  }
  if (!shouldNotifyEvent(e.kind)) return;
  if (isViewingEventSession(provider, id)) return;
  const registeredConn = !!(c.s?.id && conns.get(c.s.id) === c);
  if (e.kind === "completed") {
    if (isEventSessionStillActive(c?.s?.id, provider, id)) return;
    const key = eventSessionKey(provider, id);
    cancelPendingEventToast(provider, id);
    if (typeof setTimeout !== "function") {
      deliverEventToast(c, e, provider, id, registeredConn);
      return;
    }
    const timer = setTimeout(() => {
      pendingEventToasts.delete(key);
      deliverEventToast(c, e, provider, id, registeredConn);
    }, EVENT_COMPLETE_HOLD_MS);
    pendingEventToasts.set(key, { timer, kind: e.kind, serverId: c?.s?.id || "" });
    return;
  }
  deliverEventToast(c, e, provider, id, registeredConn);
}

const EVENT_COMPLETE_HOLD_MS = 2000;
const EVENT_TOAST_COOLDOWN_MS = 20000;
const pendingEventToasts = new Map();
const recentEventToasts = new Map();

function eventSessionKey(provider, id) {
  return `${String(provider || "codex")}:${String(id || "")}`;
}

function cancelPendingEventToast(provider, id) {
  const key = eventSessionKey(provider, id);
  const pending = pendingEventToasts.get(key);
  if (!pending) return;
  if (typeof clearTimeout === "function") clearTimeout(pending.timer);
  pendingEventToasts.delete(key);
}

function cancelPendingEventToastsForServer(serverId) {
  if (!serverId) return;
  for (const [key, pending] of [...pendingEventToasts.entries()]) {
    if (pending.serverId === serverId) {
      if (typeof clearTimeout === "function") clearTimeout(pending.timer);
      pendingEventToasts.delete(key);
    }
  }
}

function isViewingEventSession(provider, id) {
  if (!id || document.visibilityState !== "visible") return false;
  if (S.view !== "thread" && S.view !== "swarm") return false;
  if (S.id !== id) return false;
  return S.provider === "all" || S.provider === provider;
}

function isEventSessionStillActive(serverId, provider, id) {
  if (!id) return false;
  if (S.sid === serverId && S.id === id && S.meta && (S.provider === provider || S.provider === "all")) {
    if (S.meta.running || (Array.isArray(S.meta.requests) && S.meta.requests.length > 0)) return true;
  }
  const c = conns.get(serverId);
  if (!c) return false;
  const provList = c.byProvider?.[provider]?.threads;
  if (Array.isArray(provList)) {
    const match = provList.find((t) => t && t.id === id);
    if (match) return !!(match.running || match.attention || match.swarmActive);
  }
  if (Array.isArray(c.threads)) {
    const match = c.threads.find((t) => t && t.id === id && (t.provider || S.provider || "codex") === provider);
    if (match) return !!(match.running || match.attention || match.swarmActive);
  }
  return false;
}

function deliverEventToast(c, e, provider, id, requireRegisteredConn = false) {
  if (!c || c.dead || c.paused) return;
  if (c.s?.id && (requireRegisteredConn || conns.size > 0) && conns.get(c.s.id) !== c) return;
  if (!shouldNotifyEvent(e.kind)) return;
  if (isViewingEventSession(provider, id)) return;
  if (e.kind === "completed" && isEventSessionStillActive(c?.s?.id, provider, id)) return;
  const dedupKey = `${provider}:${id}:${e.kind}`;
  const now = Date.now();
  if (recentEventToasts.size > 200) {
    for (const [k, ts] of recentEventToasts) {
      if (now - ts >= EVENT_TOAST_COOLDOWN_MS) recentEventToasts.delete(k);
    }
  }
  const prevAt = recentEventToasts.get(dedupKey) || 0;
  if (now - prevAt < EVENT_TOAST_COOLDOWN_MS) return;
  recentEventToasts.set(dedupKey, now);

  const label = { completed: "Finished", failed: "Failed", attention: "Needs You" }[e.kind] || "";
  const rawTitle = typeof cleanThreadText === "function" ? (cleanThreadText(e.title) || e.title || "") : (e.title || "");
  const titleText = typeof stripInlineMarkdown === "function" ? stripInlineMarkdown(rawTitle) : rawTitle;
  toast(`${label}: ${titleText}`, () => { selectProvider(provider, false); openThread(c.s.id, id, true); });
  if (!Native && typeof Notification === "function" && Notification.permission === "granted" && document.visibilityState !== "visible") {
    try { new Notification(label || "fastcontrol", { body: titleText }); } catch {}
  }
  if (e.kind === "attention") buzz(40);
}

const NOTIFY_PREFS_KEY = "fc_notify_prefs";
const NOTIFY_PREFS_DEFAULT = { completed: true, attention: true, failed: true };
function normalizeNotificationPrefs(raw) {
  let obj = raw;
  if (typeof obj === "string") {
    try { obj = JSON.parse(obj); } catch { obj = null; }
  }
  if (!obj || typeof obj !== "object" || Array.isArray(obj)) obj = {};
  return {
    completed: typeof obj.completed === "boolean" ? obj.completed : true,
    attention: typeof obj.attention === "boolean" ? obj.attention : true,
    failed: typeof obj.failed === "boolean" ? obj.failed : true,
  };
}
function loadNotificationPrefs() {
  const localRaw = store.get(NOTIFY_PREFS_KEY, null);
  let nativeRaw = null;
  if (Native?.getNotificationPrefs) {
    try {
      const text = Native.getNotificationPrefs();
      if (text && typeof text === "string") {
        const parsed = JSON.parse(text);
        if (parsed && typeof parsed === "object" && !Array.isArray(parsed)) nativeRaw = parsed;
      }
    } catch {}
  }
  if (nativeRaw) {
    const prefs = normalizeNotificationPrefs(nativeRaw);
    store.set(NOTIFY_PREFS_KEY, prefs);
    if (typeof S !== "undefined" && S) S.notifyPrefs = prefs;
    return prefs;
  }
  const prefs = normalizeNotificationPrefs(localRaw);
  if (localRaw && Native?.setNotificationPrefs) {
    try { Native.setNotificationPrefs(JSON.stringify(prefs)); } catch {}
  }
  if (typeof S !== "undefined" && S) S.notifyPrefs = prefs;
  return prefs;
}
function saveNotificationPrefs(next) {
  const prefs = normalizeNotificationPrefs(next);
  if (typeof S !== "undefined" && S) S.notifyPrefs = prefs;
  store.set(NOTIFY_PREFS_KEY, prefs);
  if (Native?.setNotificationPrefs) {
    try { Native.setNotificationPrefs(JSON.stringify(prefs)); } catch {}
  }
  return prefs;
}
function shouldNotifyEvent(kind) {
  const key = String(kind || "").trim().toLowerCase();
  const prefs = (typeof S !== "undefined" && S && S.notifyPrefs) || loadNotificationPrefs();
  if (key === "completed") return prefs.completed !== false;
  if (key === "attention") return prefs.attention !== false;
  if (key === "failed") return prefs.failed !== false;
  return true;
}

// -------------------------------------------------------------- utilities --

// mark records the first time something happens, in ms since navigation, for
// benchmarks (read with window.perfMarks()).
const marks = {};
function mark(name) { if (!(name in marks)) marks[name] = Math.round(performance.now()); }
window.perfMarks = () => ({ ...marks, domInteractive: Math.round(performance.getEntriesByType("navigation")[0].domInteractive) });

const nice = (msg) => (msg || "Failed").replace(/^./, (c) => c.toUpperCase());
function buzz(ms = 12) {
  if (Native) { try { Native.vibrate(ms); } catch {} return; }
  if (navigator.vibrate) navigator.vibrate(ms);
}
function ago(ms) {
  if (!ms || ms < 946684800000) return "";
  const s = Math.max(0, (Date.now() - ms) / 1000);
  if (s < 60) return "Now";
  if (s < 3600) return Math.floor(s / 60) + "m";
  if (s < 86400) return Math.floor(s / 3600) + "h";
  if (s < 86400 * 7) return Math.floor(s / 86400) + "d";
  if (s < 86400 * 30) return Math.floor(s / (86400 * 7)) + "w";
  return Math.floor(s / (86400 * 30)) + "mo";
}
function dur(ms) {
  const s = Math.max(0, Math.round(ms / 1000));
  if (s < 60) return s + "s";
  const m = Math.floor(s / 60);
  if (m < 60) return m + "m " + String(s % 60).padStart(2, "0") + "s";
  return Math.floor(m / 60) + "h " + String(m % 60).padStart(2, "0") + "m";
}
let toastTimer;
function toast(msg, onTap) {
  const t = $("toast");
  t.textContent = msg;
  t.classList.toggle("tap", !!onTap);
  t.onclick = onTap ? () => { t.classList.add("hidden"); onTap(); } : null;
  t.classList.remove("hidden");
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => t.classList.add("hidden"), onTap ? 4500 : 2200);
}
function copyText(text) {
  if (Native) { try { Native.copy(text); toast("Copied"); return; } catch {} }
  (navigator.clipboard ? navigator.clipboard.writeText(text) : Promise.reject()).then(() => toast("Copied"), () => toast("Copy Failed"));
}
// Elapsed timers tick in place, only while one is on screen.
setInterval(() => {
  if (document.visibilityState !== "visible" || S.covered) return;
  for (const el of document.querySelectorAll("[data-since]")) el.textContent = dur(Date.now() - +el.dataset.since);
}, 1000);

// ------------------------------------------------------------- navigation --
// History entries: {view, sid, id, cwd} plus {sheet}. Back pops the top one.

const reducedMotion = matchMedia("(prefers-reduced-motion: reduce)");
const VIEWS = ["providers", "home", "project", "panel", "thread", "swarm"];
const viewURL = (hash = "") => location.pathname + (location.search || "") + hash;
let pageAnimations = [];
// Pages move on one shared axis: the old page fades out first, then the new one fades in.
function show(view, direction = 0) {
  const previous = S.view;
  const from = $(previous), to = $(view);
  const animate = previous !== view && from && !from.classList.contains("hidden") && !reducedMotion.matches && !S.covered;
  for (const a of pageAnimations) a.cancel();
  pageAnimations = [];
  S.view = view;
  if (typeof syncActiveConns === "function" && previous !== view) syncActiveConns(false);
  for (const v of VIEWS) {
    $(v).classList.toggle("hidden", v !== view);
    $(v).inert = v !== view;
  }
  if (!animate) return;
  const way = direction || (VIEWS.indexOf(view) > VIEWS.indexOf(previous) ? 1 : -1);
  from.classList.remove("hidden");
  const outgoing = from.animate([{ transform: "translateX(0)", opacity: 1 }, { transform: `translateX(${-way * 24}px)`, opacity: 0 }], { duration: 80, easing: "cubic-bezier(0.3, 0, 0.8, 0.15)", fill: "forwards" });
  const incoming = to.animate([{ transform: `translateX(${way * 24}px)`, opacity: 0 }, { transform: "translateX(0)", opacity: 1 }], { duration: 160, delay: 80, easing: "cubic-bezier(0.05, 0.7, 0.1, 1)", fill: "backwards" });
  pageAnimations = [outgoing, incoming];
  outgoing.finished.then(() => { if (S.view !== previous) from.classList.add("hidden"); outgoing.cancel(); }, () => {});
}
window.addEventListener("popstate", (e) => {
  const st = e.state || {};
  if (st.provider && st.provider !== S.provider) selectProvider(st.provider,false);
  if (S.sheet && !st.sheet) closeSheet(true);
  if (st.view === "swarm" && typeof window.openSwarm === "function") {
    window.openSwarm(st.sid, st.id, false, st.provider, st.tab);
  } else if (st.view === "panel" && typeof window.openPanel === "function") {
    window.openPanel(st.server, false);
  } else if (st.view === "thread") {
    const fromSwarm = (S.view === "swarm" || S.view === "panel") && S.sid === st.sid && S.id === st.id;
    window.closeSwarmView?.();
    if (fromSwarm) { show("thread"); renderThreadHeader(); window.refreshThreadSwarm?.(); }
    else if (S.id !== st.id || S.view !== "thread") openThread(st.sid, st.id, false);
  } else if (st.view === "project") {
    window.closeSwarmView?.();
    leaveThread();
    if(st.group && window.openNativeGroup)openNativeGroup(st.group.server,st.group.id,false);else openProject(st.cwd, false);
  } else if (!st.sheet) { navStack = []; window.closeSwarmView?.(); leaveThread(); show("home"); renderHome(); }
});
function selectProvider(provider, push = true) {
  if (provider !== "all" && !PROVIDERS.includes(provider)) return;
  if (typeof navStack !== "undefined") navStack = [];
  leaveThread();
  S.newDraft = null; S.newAttach = [];
  S.searchRemote = []; S.searchPending = false; S.searchGen++;
  store.set("provider", provider);
  applyProvider(provider);
  if (push) history.pushState({ view: "home", provider }, "");
  show("home"); renderHome();
  if (S.query) triggerSearch(S.query, true);
}
// Switches agent state without navigating, so Back can also restore the filter.
function applyProvider(provider) {
  S.provider = provider;
  const providerSwitch = $("provider-switch");
  if (providerSwitch) providerSwitch.innerHTML = `<span>${esc(providerName(provider))}</span>${I.down}`;
  const askEl = $("ask");
  const askSpan = askEl?.querySelector?.("span");
  if (askSpan && !askEl.classList?.contains?.("dock-key")) {
    askSpan.textContent = provider === "all" ? "Ask An Agent" : "Ask " + providerShortName(provider);
  }
  syncProviderButtons();
  for (const c of conns.values()) {
    if (typeof c.hasAgents === "function" && !c.hasAgents()) continue;
    if (provider === "all") {
      c.threads = []; c.groups = []; c.projects = null; c.models = null; c.byCwd = {};
      for (const p of PROVIDERS) {
        const cache = c.byProvider[p] || (c.byProvider[p] = {});
        if (!cache.threads) cache.threads = store.get("threads:" + c.s.id + ":" + p, []);
        if (!cache.groups) cache.groups = store.get("groups:" + c.s.id + ":" + p, []);
      }
      c.refreshAllProviders();
    } else {
      const cache = c.byProvider[provider] || {};
      c.threads = cache.threads || store.get("threads:" + c.s.id + ":" + provider, []); c.groups = cache.groups || store.get("groups:" + c.s.id + ":" + provider, []); c.projects = cache.projects || null; c.models = cache.models || null; c.home = cache.home || ""; c.byCwd = {};
      c.send({ op: "threads" }); c.refreshProjects(true); c.send({ op: "models" });
    }
  }
}
const providerSwitchEl = $("provider-switch");
if (providerSwitchEl) providerSwitchEl.onclick = () => openSheet("providers");
$('provider-macs').onclick=()=>openSheet('macs');
for(const button of document.querySelectorAll('[data-provider]'))button.onclick=()=>selectProvider(button.dataset.provider);
for (const b of document.querySelectorAll(".back")) b.onclick = () => { if (!window.handleAndroidBack?.()) history.back(); };

// Every list render goes through one animation frame.
let renderQueued = 0;
function scheduleRender() {
  if (renderQueued) return;
  renderQueued = requestAnimationFrame(() => {
    renderQueued = 0;
    if (S.view === "home") renderHome();
    else if (S.view === "project") renderProject();
    else if (S.view === "thread") renderThreadHeader();
    else if (S.view === "swarm") window.renderSwarmHeader?.();
    else if (S.view === "panel") window.renderPanel?.();
  });
}

// All threads visible under the current machine and agent filter, tagged with server and provider.
function allThreads(filter = null) {
  const out = [];
  const activeFilter = filter || (S.view === "home" || S.view === "project" ? (S.agentFilter || S.provider) : S.provider);
  const provs = activeFilter === "all" ? PROVIDERS : [activeFilter];
  for (const [id, c] of conns) {
    if (S.machine !== "all" && S.machine !== id) continue;
    if (c?.hostCaps?.agents === false || String(c?.s?.platform || "").toLowerCase() === "android") continue;
    const live = c.ok && c.state !== "wait";
    for (const p of provs) {
      const cached = c.byProvider?.[p]?.threads;
      const list = cached && cached.length
        ? cached
        : (S.provider === p && Array.isArray(c.threads) && c.threads.length ? c.threads : (typeof store !== "undefined" ? store.get("threads:" + id + ":" + p, []) : []));
      for (const t of list) if (!t.subagent) {
        out.push({ ...t, provider: t.provider || p, sid: id, running: !!t.running && live, attention: !!t.attention && live });
      }
    }
  }
  return out;
}
function findThread(sidv, id, provider = S.provider) {
  const c = conns.get(sidv);
  if (!c) return null;
  if (provider && provider !== "all") {
    const fromCache = c.byProvider[provider]?.threads?.find((t) => t.id === id);
    if (fromCache) return fromCache;
  }
  return c.threads.find((t) => t.id === id) || S.searchRemote.find((t) => t.sid === sidv && t.id === id) || null;
}

// ------------------------------------------------------------------- home --

let searchTimer = 0;
function threadMatchesQuery(t, q) {
  if (!q) return true;
  const hay = `${t.displayTitle || ""} ${t.title || ""} ${t.preview || ""} ${cleanThreadText(t.displayTitle)} ${cleanThreadText(t.title)} ${cleanThreadText(t.preview)} ${t.cwd || ""} ${t.lastMsg || ""}`.toLowerCase();
  return hay.includes(q);
}
function triggerSearch(raw, force = false) {
  const q = String(raw || "").toLowerCase().trim();
  if (!force && q === S.query && S.searchGen > 0) return;
  S.query = q;
  clearTimeout(searchTimer);
  const gen = ++S.searchGen;
  S.searchRemote = [];
  if (!q || q.length < 2) {
    S.searchPending = false;
    renderHome();
    return;
  }
  S.searchPending = true;
  renderHome();
  searchTimer = setTimeout(async () => {
    const reqs = [];
    const filter = S.agentFilter || "all";
    const provs = filter === "all" ? PROVIDERS : [filter];
    for (const [id, c] of conns) {
      if (S.machine !== "all" && S.machine !== id) continue;
      if (!c.ok || (typeof c.hasAgents === "function" && !c.hasAgents())) continue;
      for (const p of provs) {
        if (p !== "codex" && !c.capabilities?.[p]) continue;
        reqs.push(
          c.call({ op: "search", query: q, provider: p }, 8000)
            .then((res) => (res && res.ok && Array.isArray(res.threads)) ? res.threads.map((t) => ({ ...t, provider: t.provider || p, sid: id, running: !!t.running && c.ok && c.state !== "wait", attention: !!t.attention && c.ok && c.state !== "wait" })) : [])
            .catch(() => [])
        );
      }
    }
    const batches = await Promise.all(reqs);
    if (gen !== S.searchGen) return;
    S.searchRemote = batches.flat().filter((t) => !t.subagent);
    S.searchPending = false;
    renderHome();
  }, 180);
}

function setHomeMachine(id) {
  if (id !== "all" && !S.servers.some((s) => s.id === id)) return;
  S.machine = id;
  store.set("machine", S.machine);
  if (id !== "all") {
    S.lastMac = id;
    store.set("lastMac", id);
  }
  syncActiveConns(false);
  if (S.query) triggerSearch(S.query);
  else renderHome();
}
window.setHomeMachine = setHomeMachine;

function setAgentFilter(filter) {
  if (filter !== "all" && !PROVIDERS.includes(filter)) return;
  S.agentFilter = filter;
  store.set("agentFilter", filter);
  try {
    const u = new URL(location.href);
    if (filter === "all") u.searchParams.delete("agent");
    else u.searchParams.set("agent", filter);
    history.replaceState(history.state || { view: S.view, provider: S.provider }, "", u.pathname + u.search + u.hash);
  } catch {}
  if (S.query) triggerSearch(S.query, true);
  else renderHome();
}
window.setAgentFilter = setAgentFilter;

$("search-btn").onclick = () => {
  const r = $("search-row");
  r.classList.toggle("hidden");
  if (!r.classList.contains("hidden")) $("search").focus();
  else { $("search").value = ""; triggerSearch(""); }
};
$("search").addEventListener("input", (e) => triggerSearch(e.target.value));
$("search").addEventListener("search", (e) => triggerSearch(e.target.value));
$("search").addEventListener("change", (e) => triggerSearch(e.target.value));
$("macs-btn").onclick = () => openSheet("macs");
if ($("computer-switch")) $("computer-switch").onclick = () => {
  if (!S.servers.length) openSheet("macs");
  else openSheet("computers");
};
$("ask").onclick = () => {
  if (S.agentFilter && S.agentFilter !== "all") {
    activateConcreteProvider(S.agentFilter);
    openSheet("new", {});
  } else {
    openSheet("providers", { forNew: true });
  }
};

function renderMachines() {
  if ($("usage-launch")) $("usage-launch").classList.toggle("hidden", true);
  if (typeof window.renderHomeChrome === "function") {
    window.renderHomeChrome();
  } else if ($("computer-switch")) {
    const label = !S.servers.length ? "FastControl" : S.machine === "all" ? "All Computers" : serverName(S.machine);
    $("computer-switch").innerHTML = `<span class="computer-switch-name">${esc(label)}</span>${S.servers.length ? I.down : ""}`;
  }
}

function cleanThreadText(value) {
  const raw = String(value || "");
  if (!raw) return "";
  const cleaned = typeof MessageContent !== "undefined" && MessageContent.cleanUserMessage ? MessageContent.cleanUserMessage(raw) : raw;
  return cleaned.replace(/\s+/g, " ").trim();
}
function extractInlineCodeSpans(str, codes) {
  let res = "", i = 0;
  while (i < str.length) {
    if (str[i] === "`") {
      let n = 0;
      while (i + n < str.length && str[i + n] === "`") n++;
      let j = i + n, found = -1;
      while (j < str.length) {
        if (str[j] === "`") {
          let m = 0;
          while (j + m < str.length && str[j + m] === "`") m++;
          if (m === n) { found = j; break; }
          j += m;
        } else {
          j++;
        }
      }
      if (found > i + n) {
        let body = str.slice(i + n, found);
        if (body.length >= 2 && body.startsWith(" ") && body.endsWith(" ") && /[^ ]/.test(body)) {
          body = body.slice(1, -1);
        }
        codes.push(body);
        res += `\u0002${codes.length - 1}\u0002`;
        i = found + n;
        continue;
      }
      res += str.slice(i, i + n);
      i += n;
      continue;
    }
    res += str[i++];
  }
  return res;
}
function isMathExponentBold(prev, inner, next) {
  const isWord = (ch) => /[A-Za-z0-9]/.test(ch);
  const isDigit = (ch) => /[0-9]/.test(ch);
  return isWord(prev) && (isDigit(inner[0]) || (isWord(next) && /\s/.test(inner)));
}
function stripInlineMarkdown(value) {
  const raw = String(value ?? "");
  if (!raw) return "";
  const codes = [];
  let s = extractInlineCodeSpans(raw, codes);
  s = s.replace(/(?<!\*)\*\*\*(?!\s)((?:[^*\n]|\*(?!\*\*))+?)(?<!\s)\*\*\*(?!\*)/g, (m, inner) => (/^\*+$/.test(inner) ? m : inner));
  s = s.replace(/\*\*(?!\s)((?:[^*\n]|\*(?!\*)|\*(?=\*\*(?!\*)))+?)(?<!\s)\*\*(?!\*)/g, (m, inner, offset, str) => {
    if (/^\*+$/.test(inner)) return m;
    const prev = offset > 0 ? str[offset - 1] : "";
    const next = str[offset + m.length] || "";
    if (isMathExponentBold(prev, inner, next)) return m;
    return inner;
  });
  s = s.replace(/(^|[\s(>\[])\*\*(?!\s|\*)((?:[^*\n]|\*(?!\*))+?)(\s+)\*\*(?!\*)/g, "$1$2$3");
  s = s.replace(/(^|[\s(>\[])\*\*\s+([^\s*\n](?:[^*\n]|\*(?!\*))*?)(?<!\s)\*\*(?!\*)/g, "$1$2");
  s = s.replace(/(^|[^\w._])__(?!\s|_)((?:[^_\n]|_(?!_))+?)(?<!\s|_)__(?!\w|_|\.\w)/g, "$1$2");
  s = s.replace(/(^|[\s(>\[])\*{2,3}(?=\S)/g, "$1");
  s = s.replace(/(\S)\*{2,3}(?=$|[\s.,:;!?)\]\u2026"'<>])/g, "$1");
  s = s.replace(/^\*{2,3}(?=\s|$)/g, "").replace(/(^|\s)\*{2,3}$/g, "$1");
  return s.replace(/\u0002(\d+)\u0002/g, (_, n) => "`" + (codes[+n] ?? "") + "`");
}
function renderPreviewInline(value) {
  const raw = String(value ?? "");
  if (!raw) return "";
  const codes = [];
  let s = esc(extractInlineCodeSpans(raw, codes));
  s = s.replace(/(?<!\*)\*\*\*(?!\s)((?:[^*\n]|\*(?!\*\*))+?)(?<!\s)\*\*\*(?!\*)/g, (m, inner) => (/^\*+$/.test(inner) ? m : `<strong><em>${inner}</em></strong>`));
  s = s.replace(/\*\*(?!\s)((?:[^*\n]|\*(?!\*)|\*(?=\*\*(?!\*)))+?)(?<!\s)\*\*(?!\*)/g, (m, inner, offset, str) => {
    if (/^\*+$/.test(inner)) return m;
    const prev = offset > 0 ? str[offset - 1] : "";
    const next = str[offset + m.length] || "";
    if (isMathExponentBold(prev, inner, next)) return m;
    return `<strong>${inner}</strong>`;
  });
  s = s.replace(/(^|[\s(>\[;])\*\*(?!\s|\*)((?:[^*\n]|\*(?!\*))+?)(\s+)\*\*(?!\*)/g, "$1<strong>$2</strong>$3");
  s = s.replace(/(^|[\s(>\[;])\*\*\s+([^\s*\n](?:[^*\n]|\*(?!\*))*?)(?<!\s)\*\*(?!\*)/g, "$1<strong>$2</strong>");
  s = s.replace(/(^|[^\w._])__(?!\s|_)((?:[^_\n]|_(?!_))+?)(?<!\s|_)__(?!\w|_|\.\w)/g, "$1<strong>$2</strong>");
  s = s.replace(/(^|[\s(>\[;])\*(?!\s|\*)([^*\n]+?)(?<!\s|\*)\*(?!\*)/g, "$1<em>$2</em>");
  s = s.replace(/(^|[\s(>\[;])\*{2,3}(?=\S)/g, "$1");
  s = s.replace(/(\S)\*{2,3}(?=$|[\s.,:;!?)\]\u2026<]|&quot;|&#39;)/g, "$1");
  s = s.replace(/^\*{2,3}(?=\s|$)/g, "").replace(/(^|\s)\*{2,3}$/g, "$1");
  return s.replace(/\u0002(\d+)\u0002/g, (_, n) => `<code>${esc(codes[+n] ?? "")}</code>`);
}
if (typeof window !== "undefined") {
  window.stripInlineMarkdown = stripInlineMarkdown;
  window.renderPreviewInline = renderPreviewInline;
}
function statusBadge(t) {
  if (t.attention) return '<span class="badge need"><span class="dot"></span>Needs You</span>';
  if (t.running) return `<span class="badge run"><span class="dot"></span>${t.turnAt ? `<span data-since="${t.turnAt}">${dur(Date.now() - t.turnAt)}</span>` : "Running"}</span>`;
  return "";
}
function modelCompanyKey(model, provider) {
  const s = String(model || "").toLowerCase();
  if (s.includes("gemini") || s.includes("gemma") || s.includes("antigravity") || /(?:^|[^a-z0-9])(helium|hydrogen|neon|carbon|orchestrator)(?:[^a-z0-9]|$)/.test(s)) return "antigravity";
  if (s.includes("claude") || s.includes("opus") || s.includes("sonnet") || s.includes("haiku") || /(?:^|[^a-z0-9])(fable|mythos)(?:[^a-z0-9]|$)/.test(s)) return "claude";
  if (s.includes("grok")) return "grok";
  if (s.includes("gpt") || s.includes("codex") || /(?:^|[^a-z0-9])(o[134]|astra|sol|luna|terra)(?:[^a-z0-9]|$)/.test(s)) return "codex";
  return provider && provider !== "all" ? provider : "codex";
}
function threadModelBadge(t, prov) {
  if (!t.model) return "";
  const c = conns.get(t.sid);
  const models = c?.byProvider?.[prov]?.models?.models || (S.provider === prov ? c?.models?.models : null) || [];
  const label = typeof modelDisplayName === "function" ? modelDisplayName(t.model, models) : shortModel(t.model);
  if (!label) return "";
  const co = modelCompanyKey(t.model, prov);
  return `<span class="row-model" title="${esc(label)}">${providerLogoSVG(co, "agent-ico xs")}<span>${esc(label)}</span></span>`;
}
function threadRow(t, { project = true, showOrigin = false, bodyMatch = false, chevron = false } = {}) {
  const multi = S.servers.length > 1 && S.machine === "all";
  const allAgents = (S.view === "home" || S.view === "project") ? S.agentFilter === "all" : S.provider === "all";
  const prov = t.provider || (S.provider === "all" ? "codex" : S.provider);
  const bits = [statusBadge(t)];
  if (allAgents) bits.push(`<span class="badge agent">${providerLogoSVG(prov, "agent-ico xs")}${esc(providerShortName(prov))}</span>`);
  if (t.hasSwarm) bits.push('<span class="thread-swarm-cue">Swarm</span>');
  if (project && t.cwd) bits.push(`<span>${esc(base(t.cwd))}</span>`);
  if (multi) bits.push(`<span class="badge mac">${esc(serverName(t.sid))}</span>`);
  if (showOrigin && t.origin === "cli") bits.push('<span class="badge cli">CLI</span>');
  if (bodyMatch) bits.push('<span class="badge match">In Messages</span>');
  const msg = t.lastErr ? `<span class="msg err">${renderPreviewInline(t.lastErr)}</span>` : t.lastMsg ? `<span class="msg">${renderPreviewInline(t.lastMsg)}</span>` : "";
  const label = cleanThreadText(t.displayTitle) || cleanThreadText(t.title) || cleanThreadText(t.preview) || "Untitled";
  const modelHTML = threadModelBadge(t, prov);
  return `<button class="row" data-sid="${t.sid}" data-id="${esc(t.id)}" data-provider="${esc(prov)}"><div class="main"><div class="t">${renderPreviewInline(label)}</div>` +
    `<div class="s">${bits.join("")}${msg}</div></div><div class="row-meta"><span class="when">${ago(t.recency)}</span>${modelHTML}</div>${chevron ? `<span class="row-chev">${I.chev}</span>` : ""}</button>`;
}
function homeRunningKey(t) {
  return `${t.sid || ""}:${t.provider || "codex"}:${t.id || ""}`;
}
function homeRunningRowHTML(t, opts = {}) {
  const multi = S.servers.length > 1 && S.machine === "all";
  const prov = t.provider || "codex";
  const title = cleanThreadText(t.displayTitle) || cleanThreadText(t.title) || cleanThreadText(t.preview) || "Untitled";
  const working = Number(t.swarmWorking) || 0;
  const place = t.cwd ? base(t.cwd) : "";
  const held = !!opts.held;
  const fading = !!opts.fading;
  const livePart = held
    ? ""
    : t.hasSwarm
      ? `<span class="panel-sub-live"><span class="dot"></span>${working ? `Swarm, ${working} Working` : "Swarm"}</span>`
      : t.attention
        ? ""
        : `<span class="panel-sub-live"><span class="dot"></span>${t.turnAt ? `<span data-since="${t.turnAt}">${dur(Date.now() - t.turnAt)}</span>` : "Running"}</span>`;
  const metaBits = [place, multi ? serverName(t.sid) : ""].filter(Boolean);
  if (!metaBits.length && !livePart) metaBits.push(providerName(prov));
  const sub = `${livePart}${metaBits.length ? `<span class="panel-sub-sep">${esc(metaBits.join(", "))}</span>` : ""}`;
  const cls = `panel-row${held ? " is-held" : ""}${fading ? " is-settling" : ""}`;
  const titleHTML = typeof renderPreviewInline === "function" ? renderPreviewInline(title) : esc(title);
  return `<button type="button" class="${cls}" data-run-key="${esc(homeRunningKey(t))}" data-sid="${esc(t.sid)}" data-id="${esc(t.id)}" data-provider="${esc(prov)}"${t.hasSwarm ? ' data-swarm="1"' : ""}>${providerLogoSVG(prov)}<span class="panel-copy"><span class="panel-title">${titleHTML}</span><span class="panel-sub panel-sub-row">${sub}</span></span>${!held && t.attention ? '<span class="badge need">Needs You</span>' : ""}${I.chev}</button>`;
}
function projectsOf(threads, withDB, excluded = new Set(), filter = null) {
  const by = new Map();
  const activeFilter = filter || S.provider;
  if (withDB) {
    for (const [id, c] of conns) {
      if (S.machine !== "all" && S.machine !== id) continue;
      if (c?.hostCaps?.agents === false || String(c?.s?.platform || "").toLowerCase() === "android") continue;
      const provs = activeFilter === "all" ? PROVIDERS : [activeFilter];
      for (const prov of provs) {
        if (excluded.has(id + ":" + prov) || excluded.has(id)) continue;
        const plist = c.byProvider?.[prov]?.projects || (S.provider === prov ? c.projects : []) || [];
        for (const p of plist) {
          const q = by.get(p.cwd) || { cwd: p.cwd, n: 0, recency: 0, running: 0, attention: 0, db: true, hasApp: false };
          q.n += p.threads; q.recency = Math.max(q.recency, p.recency);
          if (p.origin !== "cli") q.hasApp = true;
          by.set(p.cwd, q);
        }
      }
    }
  }
  for (const t of threads) {
    const prov = t.provider || (activeFilter === "all" ? "codex" : activeFilter);
    if (excluded.has(t.sid + ":" + prov) || excluded.has(t.sid)) continue;
    const k = t.cwd || "";
    if (!k) continue;
    let p = by.get(k);
    if (!p) { p = { cwd: k, n: 0, recency: 0, running: 0, attention: 0, hasApp: false }; by.set(k, p); }
    if (!p.db) p.n++;
    p.recency = Math.max(p.recency, t.recency || 0);
    if (t.origin !== "cli") p.hasApp = true;
    if (t.running) p.running++;
    if (t.attention) p.attention++;
  }
  return [...by.values()].map((p) => ({ ...p, origin: p.hasApp ? "app" : "cli" })).sort((a, b) => (b.recency || 0) - (a.recency || 0));
}

function projectCardHTML(p) {
  if (p.native) return nativeGroupRow(p.native);
  return `<button class="row proj" data-cwd="${esc(p.cwd)}">${I.folder}<div class="main"><div class="t">${esc(base(p.cwd) || "Home")}</div><div class="s">${p.attention ? '<span class="badge need"><span class="dot"></span>Needs You</span>' : p.running ? `<span class="badge run"><span class="dot"></span>${p.running} Running</span>` : ""}<span>${p.n} ${p.n === 1 ? "Chat" : "Chats"}</span></div></div><div class="when">${ago(p.recency)}</div><span class="row-chev">${I.chev}</span></button>`;
}

function recentFilterHTML() {
  const filter = S.agentFilter || "all";
  const label = filter === "all" ? "All Agents" : providerName(filter);
  return `<button type="button" class="sec-filter" data-open-agent-filter aria-haspopup="dialog" aria-label="Filter Recent By Agent">${providerLogoSVG(filter, "agent-ico xs")}<span>${esc(label)}</span>${I.down}</button>`;
}

const HOME_RUNNING_HOLD_MS = 1500;
const HOME_RUNNING_FADE_MS = 300;
const homeRunningHold = new Map();
const homeJustSettled = new Set();
let homeRunningMachine = "";
let lastHomeListEl = null, lastHomeListHtml = "", lastHomeMachine = "";
let prevHomeRunningKeys = new Set(), hadHomeRunningWrap = false;
function clearHomeRunningHold() {
  for (const entry of homeRunningHold.values()) {
    if (entry.fadeTimer) clearTimeout(entry.fadeTimer);
    if (entry.dropTimer) clearTimeout(entry.dropTimer);
  }
  homeRunningHold.clear();
  homeJustSettled.clear();
}
function prefersReducedMotion() {
  try { return !!window.matchMedia?.("(prefers-reduced-motion: reduce)")?.matches; } catch { return false; }
}
function hasPendingHomeSync() {
  for (const [id, c] of conns) {
    if (S.machine !== "all" && S.machine !== id) continue;
    if (c.pendingHomeSync?.size > 0) return true;
  }
  return false;
}
function paintHomeList(list, html) {
  if (lastHomeListEl === list && lastHomeListHtml === html) return;
  const sameSurface = lastHomeListEl === list && !!lastHomeListHtml && lastHomeMachine === (S.machine || "") && !S.query;
  const canAnimate = sameSurface && typeof requestAnimationFrame === "function" && typeof list.querySelector === "function" && !prefersReducedMotion();
  let prevBelowTop = null;
  if (canAnimate) {
    const prevBelow = list.querySelector(".home-below-running");
    if (prevBelow && typeof prevBelow.getBoundingClientRect === "function") {
      prevBelowTop = prevBelow.getBoundingClientRect().top;
    }
  }
  const prevKeys = sameSurface ? new Set(prevHomeRunningKeys) : new Set();
  const prevHadWrap = sameSurface && hadHomeRunningWrap;

  lastHomeListEl = list;
  lastHomeListHtml = html;
  lastHomeMachine = S.machine || "";
  list.innerHTML = html;

  const nextKeys = new Set();
  const runWrap = typeof list.querySelector === "function" ? list.querySelector(".home-running-wrap") : null;
  if (runWrap && typeof runWrap.querySelectorAll === "function") {
    for (const row of runWrap.querySelectorAll("[data-run-key]")) {
      const k = row.dataset?.runKey;
      if (k) {
        nextKeys.add(k);
        if (canAnimate && !prevKeys.has(k)) row.classList.add("home-run-enter");
      }
    }
    if (canAnimate && !prevHadWrap) runWrap.classList.add("home-sec-enter");
  }
  prevHomeRunningKeys = nextKeys;
  hadHomeRunningWrap = !!runWrap;

  if (canAnimate && homeJustSettled.size && typeof list.querySelectorAll === "function") {
    const below = list.querySelector(".home-below-running");
    if (below) {
      for (const row of below.querySelectorAll(".row[data-id]")) {
        const rk = `${row.dataset.sid || ""}:${row.dataset.provider || "codex"}:${row.dataset.id || ""}`;
        if (homeJustSettled.has(rk)) row.classList.add("home-recent-arrive");
      }
    }
  }
  homeJustSettled.clear();

  if (canAnimate && prevBelowTop != null) {
    const nextBelow = list.querySelector(".home-below-running");
    if (nextBelow && typeof nextBelow.getBoundingClientRect === "function") {
      const nextBelowTop = nextBelow.getBoundingClientRect().top;
      const deltaY = prevBelowTop - nextBelowTop;
      if (Math.abs(deltaY) >= 4 && Math.abs(deltaY) <= 420) {
        nextBelow.style.transition = "none";
        nextBelow.style.transform = `translateY(${deltaY}px)`;
        void nextBelow.offsetHeight;
        requestAnimationFrame(() => {
          nextBelow.style.transition = "transform 280ms cubic-bezier(0.05, 0.7, 0.1, 1)";
          nextBelow.style.transform = "translateY(0)";
          const cleanup = () => {
            nextBelow.style.transition = "";
            nextBelow.style.transform = "";
          };
          nextBelow.addEventListener("transitionend", cleanup, { once: true });
          setTimeout(cleanup, 340);
        });
      }
    }
  }
}

function renderHome() {
  renderMachines();
  const list = $("home-list");
  if (!S.servers.length) {
    paintHomeList(list, `<div class="empty"><b>Pair A Computer</b>Run fastcontrol on your computer, then ${Native?.scanPairingQr ? "scan its pairing QR code" : "add it in Settings"}.${Native?.scanPairingQr ? `<div class="empty-actions"><button type="button" class="btn primary scan-qr-btn" data-scan-qr>${I.qr}<span>Scan QR Code</span></button></div>` : ""}</div>`);
    return;
  }
  if (typeof window.renderPhoneHomeHTML === "function") {
    const phoneTarget = S.machine && S.machine !== "all"
      ? S.machine
      : (S.servers.every((s) => String(s.platform || "").toLowerCase() === "android" || conns.get(s.id)?.hostCaps?.agents === false) ? activeMacId() : "");
    if (phoneTarget) {
      const phoneHtml = window.renderPhoneHomeHTML(phoneTarget);
      if (phoneHtml) {
        paintHomeList(list, phoneHtml);
        return;
      }
    }
  }
  // Hold steady while the initial multi-provider threads burst arrives (max 160ms) so Recent never bounces.
  if (lastHomeListEl === list && lastHomeListHtml && !S.query && hasPendingHomeSync()) {
    return;
  }
  const filter = S.agentFilter || "all";
  const allProvThreads = allThreads("all");
  const filteredThreads = filter === "all" ? allProvThreads : allThreads(filter);
  const q = S.query;
  if (q) {
    const byKey = new Map();
    for (const t of filteredThreads) {
      if (threadMatchesQuery(t, q)) {
        const k = t.sid + ":" + (t.provider || S.provider) + ":" + t.id;
        byKey.set(k, { t, titleHit: true });
      }
    }
    for (const t of S.searchRemote) {
      const k = t.sid + ":" + (t.provider || S.provider) + ":" + t.id;
      const titleHit = threadMatchesQuery(t, q);
      if (!byKey.has(k)) byKey.set(k, { t, titleHit });
    }
    const hits = [...byKey.values()].sort((a, b) => (Number(b.titleHit) - Number(a.titleHit)) || ((b.t.recency || 0) - (a.t.recency || 0))).slice(0, 80);
    if (hits.length) {
      paintHomeList(list, `<div class="sec">Results${S.searchPending ? '<span class="n">Searching</span>' : ""}</div><div class="group">${hits.map(({ t, titleHit }) => threadRow(t, { showOrigin: true, bodyMatch: !titleHit, chevron: true })).join("")}</div>`);
    } else if (S.searchPending) {
      paintHomeList(list, `<div class="group-loading">${loadingHTML("Searching Sessions")}</div>`);
    } else {
      paintHomeList(list, `<div class="empty"><b>No Matches</b>Nothing in titles, projects or messages matches.</div>`);
    }
    return;
  }

  // Running merges Needs You + active sessions across ALL providers and ignores the Recent filter.
  // Hold recently-finished sessions briefly in Running before gliding them into Recent so rapid step
  // transitions never bounce or flicker the top of Home.
  if (homeRunningMachine !== (S.machine || "")) {
    clearHomeRunningHold();
    homeRunningMachine = S.machine || "";
  }
  const liveActive = allProvThreads
    .filter((t) => (t.attention || t.running) && (t.origin !== "cli" || t.attention));
  const liveByKey = new Map(liveActive.map((t) => [homeRunningKey(t), t]));
  const allByKey = new Map(allProvThreads.map((t) => [homeRunningKey(t), t]));
  const useCalmHold = typeof requestAnimationFrame === "function" && !prefersReducedMotion();

  for (const [k, t] of liveByKey) {
    const prev = homeRunningHold.get(k);
    if (prev) {
      if (prev.fadeTimer) { clearTimeout(prev.fadeTimer); prev.fadeTimer = 0; }
      if (prev.dropTimer) { clearTimeout(prev.dropTimer); prev.dropTimer = 0; }
    }
    homeRunningHold.set(k, { thread: t, active: true, fading: false, fadeTimer: 0, dropTimer: 0 });
  }
  for (const [k, entry] of [...homeRunningHold.entries()]) {
    if (liveByKey.has(k)) continue;
    const settled = allByKey.get(k);
    if (!useCalmHold || !settled || !conns.get(settled.sid)?.ok) {
      if (entry.fadeTimer) clearTimeout(entry.fadeTimer);
      if (entry.dropTimer) clearTimeout(entry.dropTimer);
      homeRunningHold.delete(k);
      continue;
    }
    entry.thread = { ...settled, running: false, attention: false };
    entry.active = false;
    if (!entry.dropTimer) {
      entry.fadeTimer = setTimeout(() => {
        const cur = homeRunningHold.get(k);
        if (!cur || cur.active) return;
        cur.fadeTimer = 0;
        cur.fading = true;
        if (S.view === "home") scheduleRender();
      }, HOME_RUNNING_HOLD_MS);
      entry.dropTimer = setTimeout(() => {
        const cur = homeRunningHold.get(k);
        if (!cur || cur.active) return;
        if (cur.fadeTimer) clearTimeout(cur.fadeTimer);
        homeRunningHold.delete(k);
        homeJustSettled.add(k);
        if (S.view === "home") scheduleRender();
      }, HOME_RUNNING_HOLD_MS + HOME_RUNNING_FADE_MS);
    }
  }

  const heldKeys = new Set(homeRunningHold.keys());
  const activeEntries = [...homeRunningHold.values()]
    .sort((a, b) =>
      Number(!!(b.active && b.thread.attention)) - Number(!!(a.active && a.thread.attention)) ||
      Number(!!b.active) - Number(!!a.active) ||
      ((b.thread.turnAt || b.thread.recency || 0) - (a.thread.turnAt || a.thread.recency || 0))
    );
  const cliRunning = filteredThreads.filter((t) => t.running && !t.attention && t.origin === "cli").sort((a, b) => (b.turnAt || 0) - (a.turnAt || 0));
  const pinned = filteredThreads.filter((t) => t.pinned);
  const recent = filteredThreads.filter((t) => !t.running && !t.attention && !heldKeys.has(homeRunningKey(t)) && t.origin !== "cli").sort((a, b) => (b.recency || 0) - (a.recency || 0));
  const cliThreads = filteredThreads.filter((t) => !t.attention && t.origin === "cli").sort((a, b) => (Number(!!b.running) - Number(!!a.running)) || ((b.recency || 0) - (a.recency || 0)));

  const nativeGroups = window.nativeGroupsFor?.(filter) || [];
  const groupStats = new Map();
  for (const t of filteredThreads) {
    const prov = t.provider || (filter === "all" ? "codex" : filter);
    for (const gid of t.groupIds || []) {
      const k = t.sid + ":" + prov + ":" + gid;
      let st = groupStats.get(k);
      if (!st) { st = { count: 0, recency: 0, running: 0, attention: 0, hasApp: false }; groupStats.set(k, st); }
      st.count++;
      st.recency = Math.max(st.recency, t.recency || 0);
      if (t.running) st.running++;
      if (t.attention) st.attention++;
      if (t.origin !== "cli") st.hasApp = true;
    }
  }
  const enrichedNative = nativeGroups.map((g) => {
    const prov = g.provider || (filter === "all" ? "codex" : filter);
    const st = groupStats.get(g.server + ":" + prov + ":" + g.id);
    const origin = g.origin || (st ? (st.hasApp ? "app" : "cli") : "app");
    return {
      ...g,
      provider: prov,
      origin,
      count: st ? st.count : 0,
      recency: st ? st.recency : 0,
      running: st ? st.running : 0,
      attention: st ? st.attention : 0,
    };
  });
  const nativeProjects = enrichedNative.filter((group) => group.kind === "project");
  const nativeManual = enrichedNative.filter((group) => group.kind !== "project");
  const excludedForProjects = new Set(nativeProjects.map((group) => group.server + ":" + group.provider));
  const projects = projectsOf(filteredThreads, true, excludedForProjects, filter);
  const allProjectCards = [
    ...nativeProjects.map((native) => ({ native, recency: native.recency || 0, origin: native.origin || "app", order: native.order || 0, name: native.name || "" })),
    ...projects.map((p) => ({ ...p, recency: p.recency || 0, origin: p.origin || "app", order: 1e9, name: base(p.cwd) || "" })),
  ].sort((a, b) => (b.recency - a.recency) || (a.order - b.order) || a.name.localeCompare(b.name));

  const HOME_PROJECTS_LIMIT = 3;
  const userProjectCards = allProjectCards.filter((p) => p.origin !== "cli");
  const cliProjectCards = allProjectCards.filter((p) => p.origin === "cli");
  const shownProjects = S.showAllProjects ? userProjectCards : userProjectCards.slice(0, HOME_PROJECTS_LIMIT);
  const shownCliProjects = S.showAllCliProjects ? cliProjectCards : cliProjectCards.slice(0, HOME_PROJECTS_LIMIT);

  let runHtml = "";
  if (activeEntries.length) {
    runHtml = `<div class="home-running-wrap"><div class="sec">Running</div><div class="group">${activeEntries.map((e) => homeRunningRowHTML(e.thread, { held: !e.active, fading: e.fading })).join("")}</div></div>`;
  }
  let belowHtml = "";
  if (recent.length || filter !== "all") {
    belowHtml += `<div class="sec with-filter"><span>Recent</span>${recentFilterHTML()}</div>`;
    if (recent.length) {
      const shownRecent = recent.slice(0, S.recentLimit);
      belowHtml += `<div class="group">${window.sessionTreeRows ? sessionTreeRows(shownRecent, filteredThreads, { chevron: true }) : shownRecent.map((t) => threadRow(t, { chevron: true })).join("")}` +
        (recent.length > S.recentLimit ? `<button class="show-more" data-x="recent">Show More</button>` : "") + "</div>";
    } else {
      belowHtml += `<div class="empty"><b>No ${esc(providerName(filter))} Chats</b>Switch the filter to All Agents or start a new chat.</div>`;
    }
  }
  if (userProjectCards.length) {
    belowHtml += `<div class="sec">Projects</div><div class="group">` +
      shownProjects.map(projectCardHTML).join("") +
      (userProjectCards.length > HOME_PROJECTS_LIMIT ? `<button class="show-more" data-x="projects">${S.showAllProjects ? "Show Fewer" : `Show All ${userProjectCards.length} Projects`}</button>` : "") + "</div>";
  }
  if (nativeManual.length) {
    belowHtml += `<div class="sec">Groups</div><div class="group">${nativeManual.map((group) => nativeGroupRow(group)).join("")}</div>`;
  }
  if (pinned.length) {
    belowHtml += `<button class="sec ${S.pinnedClosed ? "closed" : ""}" data-x="pinned">Pinned${I.down}</button>`;
    if (!S.pinnedClosed) belowHtml += `<div class="group">${pinned.map((t) => threadRow(t, { chevron: true })).join("")}</div>`;
  }
  if (cliThreads.length || cliProjectCards.length) {
    const cliSummaryParts = [];
    if (cliThreads.length) cliSummaryParts.push(`${cliThreads.length} ${cliThreads.length === 1 ? "Chat" : "Chats"}`);
    if (cliProjectCards.length) cliSummaryParts.push(`${cliProjectCards.length} ${cliProjectCards.length === 1 ? "Project" : "Projects"}`);
    const cliRunBadge = cliRunning.length ? `<span class="badge run"><span class="dot"></span>${cliRunning.length} Running</span>` : "";
    belowHtml += `<button type="button" class="sec ${S.cliOpen ? "" : "closed"}" data-x="cli">CLI And Automated<span class="n">${cliSummaryParts.join(", ")}</span>${cliRunBadge}${I.down}</button>`;
    if (S.cliOpen) {
      if (cliProjectCards.length) {
        belowHtml += `<div class="sub-sec">CLI Projects</div><div class="group">` +
          shownCliProjects.map(projectCardHTML).join("") +
          (cliProjectCards.length > HOME_PROJECTS_LIMIT ? `<button class="show-more" data-x="cli-projects">${S.showAllCliProjects ? "Show Fewer" : `Show All ${cliProjectCards.length} Projects`}</button>` : "") + "</div>";
      }
      if (cliThreads.length) {
        belowHtml += `<div class="sub-sec">CLI Chats</div><div class="group">${window.sessionTreeRows ? sessionTreeRows(cliThreads.slice(0, S.cliRecentLimit), filteredThreads, { chevron: true }) : cliThreads.slice(0, S.cliRecentLimit).map((t) => threadRow(t, { chevron: true })).join("")}` +
          (cliThreads.length > S.cliRecentLimit ? `<button class="show-more" data-x="cli-recent">Show More</button>` : "") + "</div>";
      }
    }
  }
  let h = runHtml + (belowHtml ? `<div class="home-below-running">${belowHtml}</div>` : "");
  if (!allProvThreads.length && !userProjectCards.length) {
    const c = [...conns.values()].find((c) => S.machine === "all" || c.s.id === S.machine);
    h = `<div class="empty"><b>${c && c.state === "rejected" ? "Pairing Rejected" : "Waiting For Your Computer"}</b>${c && c.state === "rejected" ? "The token was refused. Pair again with the link the relay prints." : `Make sure fastcontrol is running and ${Native?.clientPlatform?.() === "macos" ? "this Mac" : Native?.clientPlatform?.() === "windows" ? "this PC" : "this phone"} can reach it.`}</div>`;
  }
  paintHomeList(list, h);
}
$("home-list").addEventListener("click", (e) => {
  if (e.target.closest("[data-open-agent-filter]")) {
    openSheet("providers", { forFilter: true });
    return;
  }
  if (e.target.closest("[data-scan-qr]")) {
    try { Native?.scanPairingQr?.(); } catch {}
    return;
  }
  const phoneAct = e.target.closest("[data-phone-do]");
  if (phoneAct) {
    const pid = phoneAct.dataset.phoneId || activeMacId();
    const act = phoneAct.dataset.phoneDo;
    if (act === "screen") window.openLiveScreen?.(pid);
    else if (act === "panel") window.openPanel?.(pid, true);
    else if (act === "reconnect") {
      const c = conns.get(pid);
      if (c) { c.paused = false; c.backoff = 300; c.connect(true); }
    }
    return;
  }
  if (window.handleTreeInteraction?.(e, renderHome)) return;
  const native = e.target.closest("[data-native-group]");
  if (native) { if (typeof pushNavSnapshot === "function") pushNavSnapshot(); openNativeGroup(native.dataset.server, native.dataset.nativeGroup, true, native.dataset.groupProvider); return; }
  const r = e.target.closest("[data-id]");
  if (r) {
    openThread(r.dataset.sid, r.dataset.id, true, r.dataset.provider);
    if (r.dataset.swarm) window.openSwarm?.(r.dataset.sid, r.dataset.id, true, r.dataset.provider, "graph");
    return;
  }
  const p = e.target.closest("[data-cwd]");
  if (p) { openProject(p.dataset.cwd, true); return; }
  const x = e.target.closest("[data-x]");
  if (!x) return;
  if (x.dataset.x === "projects") S.showAllProjects = !S.showAllProjects;
  if (x.dataset.x === "cli-projects") S.showAllCliProjects = !S.showAllCliProjects;
  if (x.dataset.x === "cli") S.cliOpen = !S.cliOpen;
  if (x.dataset.x === "cli-recent") S.cliRecentLimit += 40;
  if (x.dataset.x === "pinned") { S.pinnedClosed = !S.pinnedClosed; store.set("pinnedClosed", S.pinnedClosed); }
  if (x.dataset.x === "recent") S.recentLimit += 20;
  renderHome();
});
setInterval(() => { if (S.view !== "thread" && document.visibilityState === "visible") scheduleRender(); }, 30000);

// ---------------------------------------------------------------- project --

function openProject(cwd, push) {
  if (push && typeof pushNavSnapshot === "function") pushNavSnapshot();
  S.group=null;
  S.projectCliOpen = false;
  if (push) history.pushState({ view: "project", cwd, provider:S.provider }, "", viewURL());
  S.cwd = cwd;
  $("p-search").value = "";
  for (const [id, c] of conns) {
    if (S.machine !== "all" && S.machine !== id) continue;
    const filter = S.agentFilter || "all";
    if (filter === "all") {
      for (const p of PROVIDERS) {
        if (p === "codex" ? c.capabilities?.codex !== false : !!c.capabilities?.[p]) c.send({ op: "project", cwd, provider: p });
      }
    } else {
      c.send({ op: "project", cwd, provider: filter });
    }
  }
  show("project");
  renderProject();
  $("project-list").scrollTop = 0;
}
function renderProject() {
  if(S.group && window.renderNativeProject){renderNativeProject();return;}
  // Full list from the database when it has arrived, with live state from the recent list.
  const byId = new Map(allThreads().filter((t) => t.cwd === S.cwd).map((t) => [t.sid + ":" + (t.provider || S.provider) + ":" + t.id, t]));
  for (const [id, c] of conns) {
    if (S.machine !== "all" && S.machine !== id) continue;
    for (const t of c.byCwd[S.cwd] || []) {
      const prov = t.provider || (S.provider === "all" ? "codex" : S.provider);
      const k = id + ":" + prov + ":" + t.id;
      if (!t.subagent && !byId.has(k)) byId.set(k, { ...t, sid: id, provider: prov });
    }
  }
  const threads = [...byId.values()].sort((a, b) => (b.recency || 0) - (a.recency || 0));
  const sids = [...new Set(threads.map((t) => t.sid))];
  $("p-title").textContent = base(S.cwd) || "Home";
  $("p-sub").innerHTML = sids.map((s) => { const c = conns.get(s); return `<span><span class="dot ${computerDotClass(c)}"></span> ${esc(serverName(s))}</span>`; }).join("") + `<span class="mono">${esc(S.cwd)}</span>`;
  const q = $("p-search").value.toLowerCase().trim();
  const rows = q ? threads.filter((t) => threadMatchesQuery(t, q)) : threads;
  if (!rows.length) {
    $("project-list").innerHTML = `<div class="empty"><b>No Chats Here</b>Start one with New Chat.</div>`;
    return;
  }
  const userRows = rows.filter((t) => t.origin !== "cli");
  const cliRows = rows.filter((t) => t.origin === "cli");
  let html = "";
  if (!q && userRows.length && cliRows.length) {
    html += `<div class="sec">Chats<span class="n">${userRows.length}</span></div><div class="group">${window.sessionTreeRows ? sessionTreeRows(userRows, threads, { project: false }) : userRows.map((t) => threadRow(t, { project: false })).join("")}</div>`;
    const cliRun = cliRows.filter((t) => t.running).length;
    const runBadge = cliRun ? `<span class="badge run"><span class="dot"></span>${cliRun} Running</span>` : "";
    html += `<button type="button" class="sec ${S.projectCliOpen ? "" : "closed"}" data-x="proj-cli">CLI And Automated<span class="n">${cliRows.length}</span>${runBadge}${I.down}</button>`;
    if (S.projectCliOpen) html += `<div class="group">${window.sessionTreeRows ? sessionTreeRows(cliRows, threads, { project: false }) : cliRows.map((t) => threadRow(t, { project: false })).join("")}</div>`;
  } else {
    html += `<div class="sec">Chats<span class="n">${rows.length}</span></div><div class="group">${window.sessionTreeRows ? sessionTreeRows(rows, threads, { project: false }) : rows.map((t) => threadRow(t, { project: false })).join("")}</div>`;
  }
  $("project-list").innerHTML = html;
}
$("p-search").addEventListener("input", renderProject);
$("project-list").addEventListener("click", (e) => {
  if (window.handleTreeInteraction?.(e, renderProject)) return;
  const x = e.target.closest("[data-x]");
  if (x && x.dataset.x === "proj-cli") { S.projectCliOpen = !S.projectCliOpen; renderProject(); return; }
  const r = e.target.closest("[data-id]");
  if (r) openThread(r.dataset.sid, r.dataset.id, true, r.dataset.provider);
});
$("p-new").onclick = () => {
  if (S.provider === "all") {
    const sidHint = S.group ? S.group.server : allThreads().find((x) => x.cwd === S.cwd)?.sid;
    openSheet("providers", { forNew: true, cwd: S.cwd, sid: sidHint });
    return;
  }
  if(S.group){openSheet('new',{cwd:S.cwd,sid:S.group.server});return;}
  const t = allThreads().find((x) => x.cwd === S.cwd);
  openSheet("new", { cwd: S.cwd, sid: t ? t.sid : undefined });
};

// ----------------------------------------------------------------- thread --

function activateConcreteProvider(provider) {
  if (!PROVIDERS.includes(provider)) return;
  S.provider = provider;
  const providerSwitch = $("provider-switch");
  if (providerSwitch) providerSwitch.innerHTML = `<span>${esc(providerName(provider))}</span>${I.down}`;
  const askSpan = $("ask")?.querySelector("span");
  if (askSpan) askSpan.textContent = "Ask " + providerShortName(provider);
  for (const c of conns.values()) {
    const cache = c.byProvider[provider] || {};
    c.threads = cache.threads || store.get("threads:" + c.s.id + ":" + provider, []);
    c.groups = cache.groups || store.get("groups:" + c.s.id + ":" + provider, []);
    c.projects = cache.projects || null;
    c.models = cache.models || null;
    c.home = cache.home || "";
    if (!c.models) c.send({ op: "models", provider });
  }
}

function openThread(sidv, id, push, threadProvider) {
  if (!conns.has(sidv)) { toast("That Computer Is No Longer Paired"); return; }
  if (push && typeof pushNavSnapshot === "function") pushNavSnapshot();
  if (S.provider === "all") {
    const resolved = PROVIDERS.includes(threadProvider) ? threadProvider : (findThread(sidv, id)?.provider || "codex");
    activateConcreteProvider(resolved);
  } else if (threadProvider && PROVIDERS.includes(threadProvider) && threadProvider !== S.provider) {
    activateConcreteProvider(threadProvider);
  }
  if (push) history.pushState({ view: "thread", sid: sidv, id, provider:S.provider }, "", viewURL());
  if ((S.view === "thread" || S.view === "panel") && S.id && (S.sid !== sidv || S.id !== id)) leaveThread();
  if (S.id !== id) { S.open = new Set(); S.minCards = new Set(); S.attach = []; renderAttachments(); }
  resetResponses();
  clearAudio();
  transcriptScroll.clear();
  clearImageCache();
  const previousVoiceDraft = S.sid === sidv && S.id === id;
  S.sid = sidv; S.id = id; S.meta = null; S.turns = []; S.stick = true; S.readingOutput = false;
  S.firstSnapshot = true;
  const epoch=S.openEpoch=(S.openEpoch||0)+1,provider=S.provider;
  $("t-title").setAttribute('aria-expanded','false');
  $("t-title").closest('.thread-bar').classList.remove('title-expanded');
  restoreThreadAttachments();
  show("thread");
  syncActiveConns(false);
  renderThreadHeader();
  $("t-status").className = "status hidden";
  $("t-ring").innerHTML = "";
  $("feed").innerHTML = `<div class="empty">${loadingHTML("Loading Chat")}</div>`;
  window.cachedChatTranscript?.(sidv,provider,id).then(record=>{
    if(!record || !S.firstSnapshot || S.openEpoch!==epoch || S.sid!==sidv || S.id!==id || S.provider!==provider || !S.servers.some(s=>s.id===sidv))return;
    S.meta={...record.meta,requests:[],cached:true,connecting:true,running:false};S.turns=record.turns;S.firstSnapshot=false;S.stick=true;renderThread();
  });
  rememberAnswers();
  $('composer').prepend($('voice-panel'));
  lastCards = '';
  $("dockcards").innerHTML = "";
  $("banner").classList.add("hidden");
  renderComposer();
  const voiceDraft = store.get(voiceDraftKey(), null);
  if (!previousVoiceDraft) {input.value=voiceDraft?.text || "";autosize();}
  conn().send({ op: "open", id });
  if (Native) try { Native.setActiveThread(sidv, id, S.provider); } catch {}
  if (!restoringVoiceSession && voicePageReady && Native?.getVoiceSession) {
    try {
      const vs = JSON.parse(Native.getVoiceSession());
      if (vs?.id && vs.thread === id && vs.server === sidv && vs.provider === S.provider) window.restoreVoiceSession();
    } catch {}
  }
}
function leaveThread() {
  window.closeSwarmView?.();
  if (typeof closeSlashMenu === "function") closeSlashMenu();
  window.rememberChatTranscript?.();
  if(S.id){const key=voiceDraftKey(),previous=store.get(key,null);store.set(key,{id:previous?.id || '',text:input.value});}
  if(voiceState.phase==='retry') {
    if (voiceState.id) {
      dismissedVoiceReturnId.add(voiceState.id);
      while (dismissedVoiceReturnId.size > 32) dismissedVoiceReturnId.delete(dismissedVoiceReturnId.values().next().value);
    }
    voiceState.phase='idle';voiceState.id='';voiceState.target='';renderVoice();
  }
  else cancelVoice();
  store.set('attachment-return',null);
  clearAudio();
  transcriptScroll.clear();
  clearImageCache();
  resetResponses();
  if (S.id && conn()) conn().send({ op: "close", id: S.id });
  S.id = ""; S.meta = null; S.turns = [];
  if (Native) try { Native.setActiveThread("", "", ""); } catch {}
}
function renderThreadHeader() {
  const t = findThread(S.sid, S.id) || {};
  const m = S.meta || {};
  const rawHeaderTitle = cleanThreadText(t.displayTitle) || cleanThreadText(m.title) || cleanThreadText(t.title) || cleanThreadText(t.preview) || "Thread";
  $("t-title").textContent = (typeof stripInlineMarkdown === "function" ? stripInlineMarkdown(rawHeaderTitle) : rawHeaderTitle) || "Thread";
  const c = conn();
  const cwd = m.cwd || t.cwd;
  const branch = m.branch || t.branch;
  const parts = [];
  if (cwd) parts.push(`<span class="h-sub-cwd">${esc(base(cwd))}</span>`);
  if (branch) parts.push(`<span class="h-sub-branch mono">${esc(branch)}</span>`);
  if (S.servers.length > 1) {
    parts.push(`<span class="h-sub-host"><span class="dot ${computerDotClass(c)}"></span><span class="h-sub-host-name">${esc(serverName(S.sid))}</span></span>`);
  } else if (c && !c.ok) {
    parts.push(`<span class="h-sub-host"><span class="dot ${computerDotClass(c)}"></span><span class="h-sub-host-name">${c.state === "wait" ? "Connecting" : "Offline"}</span></span>`);
  }
  $("t-sub").innerHTML = parts.join("");
  if (typeof window !== "undefined") { window.refreshThreadSwarm?.(); window.refreshScreenButtons?.(); }
}
$("t-title").onclick = () => {
  const title=$("t-title"),expanded=title.getAttribute('aria-expanded')!=='true';
  title.setAttribute('aria-expanded',String(expanded));
  title.closest('.thread-bar').classList.toggle('title-expanded',expanded);
};
$("menu-btn").onclick = () => openSheet("menu");

const feed = $("feed");
const transcriptScroll = new Map();
function transcriptScrollers(root, visit) {
  const counts = new Map();
  for (const node of root.querySelectorAll("pre,.md-table")) {
    const owner = node.closest("[data-entry],[data-response]");
    if (!owner || !node.getClientRects().length) continue;
    const ownerKey = owner.dataset.entry || owner.dataset.response;
    const index = counts.get(ownerKey) || 0; counts.set(ownerKey, index + 1);
    visit(node, ownerKey + ":scroll:" + index);
  }
}
function rememberTranscriptScroll(root) { transcriptScrollers(root, (node, key) => transcriptScroll.set(key, { left:node.scrollLeft, top:node.scrollTop })); }
function restoreTranscriptScroll(root) { transcriptScrollers(root, (node, key) => {
  const position = transcriptScroll.get(key);
  if (position) {
    const pixels = devicePixelRatio || 1;
    if (node.scrollLeft !== position.left) node.scrollLeft = Math.round(position.left * pixels) / pixels;
    if (node.scrollTop !== position.top) node.scrollTop = Math.round(position.top * pixels) / pixels;
  }
}); }
// Follow only deliberate scrolling. DOM rebuilds and composer resizing also emit
// scroll events, so proximity to the end alone cannot decide the reader's intent.
function bindTranscriptScroll(root, state, changed = () => {}) {
  let gesture = null, intentUntil = 0, direction = "";
  const nearEnd = () => root.scrollHeight - root.scrollTop - root.clientHeight <= 4;
  const set = follow => { state.stick = follow; changed(); };
  root.addEventListener("pointerdown", event => {
    gesture = { y:event.clientY, moved:false, follow:state.stick, nested:!!event.target.closest("pre,.md-table") };
    state.readingOutput = gesture.nested;
    set(false);
  }, {passive:true});
  root.addEventListener("pointermove", event => {
    if (!gesture || Math.abs(event.clientY - gesture.y) < 3) return;
    gesture.moved = true; intentUntil = Date.now() + 1200;
    direction=event.clientY>gesture.y ? "up" : "down";
    if (direction === "up") set(false);
  }, {passive:true});
  const finish = () => {
    if (!gesture) return;
    if (!gesture.moved && !gesture.nested) set(gesture.follow);
    gesture = null;
  };
  root.addEventListener("pointerup", finish, {passive:true});
  root.addEventListener("pointercancel", finish, {passive:true});
  root.addEventListener("wheel", event => {
    state.readingOutput = !!event.target.closest("pre,.md-table");
    intentUntil = Date.now() + 200;direction=event.deltaY<0 ? "up" : "down";
    if (event.deltaY < 0 || state.readingOutput) set(false);
  }, {passive:true});
  root.addEventListener("keydown", event => {
    state.readingOutput=!!event.target.closest('pre,.md-table');
    if (["ArrowUp","PageUp","Home"].includes(event.key) || event.key===' ' && event.shiftKey) {direction='up';set(false);}
    if (["ArrowDown","PageDown","End"," "].includes(event.key) && !event.shiftKey) {direction='down';intentUntil = Date.now() + 300;}
    if(state.readingOutput)set(false);
  });
  root.addEventListener("scroll", () => {
    if (Date.now() <= intentUntil && !state.readingOutput) {
      if(direction==='up')set(false);else if(direction==='down')set(nearEnd());
    }
    changed();
  }, {passive:true});
}
function captureReadingPlace(root) {
  const viewport=root.getBoundingClientRect(),top=viewport.top;
  const bottom=Math.max(0,root.scrollHeight-root.clientHeight-root.scrollTop);
  const visible=node=>{const rect=node.getBoundingClientRect();return rect.bottom>top+2 && rect.top<viewport.bottom-2 && node.getClientRects().length;};
  const node=[...root.querySelectorAll('.prose-line,.output-line,pre,li,.image-preview')].find(visible) ||
    [...root.querySelectorAll('[data-entry],[data-response],.turn[data-key]')].find(visible);
  const owner=node?.closest('[data-entry],[data-response],.turn[data-key]');
  if(!owner)return {top:root.scrollTop,bottom};
  const selector=node.matches('.prose-line') ? '.prose-line' : node.matches('.output-line') ? '.output-line' : node.matches('.image-preview') ? '.image-preview' : node.tagName.toLowerCase();
  return {top:root.scrollTop,bottom,key:owner.dataset.entry || owner.dataset.response || owner.dataset.key,turn:!!owner.dataset.key,selector,
    identity:readingIdentity(node),index:[...owner.querySelectorAll(selector)].indexOf(node),offset:node.getBoundingClientRect().top-top};
}
function readingIdentity(node) {
  const image=node.matches('.image-preview') && node.querySelector('img');
  return image ? 'image:'+(image.dataset.relayImage || image.getAttribute('src') || '') : node.textContent.trim().slice(0,180).replace(/\s+/g,' ');
}
function restoreReadingPlace(root,place) {
  if(!place)return;
  const owner=[...root.querySelectorAll(place.turn ? '.turn[data-key]' : '[data-entry],[data-response]')].find(node=>(place.turn ? node.dataset.key : node.dataset.entry || node.dataset.response)===place.key);
  let node=place.index<0 ? owner : owner?.querySelectorAll(place.selector)[place.index];
  const matches=node=>node && (!place.identity || readingIdentity(node).startsWith(place.identity));
  if(!matches(node)) {
    node=null;
    // Tail and desktop snapshots can number the same messages differently.
    // Match visible content before falling back to distance from the end.
    if(place.identity && place.selector) {
      let nearest=Infinity;
      for(const candidate of root.querySelectorAll(place.selector)) {
        if(!matches(candidate))continue;
        const distance=Math.abs((root.scrollHeight-root.scrollTop-candidate.getBoundingClientRect().top+root.getBoundingClientRect().top)-(place.bottom+root.clientHeight-place.offset));
        if(distance<nearest){node=candidate;nearest=distance;}
      }
    }
  }
  root.scrollTop=node ? root.scrollTop+node.getBoundingClientRect().top-root.getBoundingClientRect().top-place.offset : place.bottom!=null ? Math.max(0,root.scrollHeight-root.clientHeight-place.bottom) : place.top;
}

bindTranscriptScroll(feed, S, () => $("jump").classList.toggle("hidden", S.stick));
$("jump-btn").onclick = () => { S.readingOutput = false; S.stick = true; feed.scrollTop = feed.scrollHeight; $("jump").classList.add("hidden"); };

function renderThread(keepPlace) {
  rememberTranscriptScroll(feed);
  const place = (!S.stick || keepPlace) ? captureReadingPlace(feed) : null;
  const existing = new Map([...feed.querySelectorAll(':scope>.turn')].map(node => [node.dataset.key,node]));
  const nodes = [];
  if (S.meta?.hasOlder) {
    const earlier = document.createElement('button');earlier.className='load-earlier';earlier.id='earlier';earlier.textContent='Load Earlier';nodes.push(earlier);
  }
  const unfinished = new Set([...responses.values()].filter(response=>response.shown!==response.target).map(response=>response.el?.closest('.turn')?.dataset.key));
  cancelAnimationFrame(responseFrame);responseFrame=0;dirty.clear();
  for (const t of S.turns) {
    const el = existing.get(t.key) || document.createElement("div");
    el.className = "turn"; el.dataset.key = t.key;
    const snapshot=JSON.stringify(t);
    if(el.transcriptSnapshot!==snapshot || unfinished.has(t.key))renderTurn(el,t,false);
    el.transcriptSnapshot=snapshot;nodes.push(el);
  }
  // Desktop resyncs must retain unsent optimistic bubbles and their motion.
  for (const node of feed.querySelectorAll(':scope>.u.pending')) nodes.push(node);
  if (!nodes.length) {const empty=document.createElement('div');empty.className='empty';empty.textContent='No Messages Yet';nodes.push(empty);}
  reconcileChildren(feed,nodes);
  queueImages(feed);
  for(const [key,response] of responses)if(!key.startsWith('agent:') && !feed.contains(response.el))responses.delete(key);
  if([...responses.values()].some(response=>response.shown!==response.target))responseFrame=requestAnimationFrame(revealResponses);
  renderMeta();
  if (place) restoreReadingPlace(feed, place);
  else if (S.stick) feed.scrollTop = feed.scrollHeight;
  restoreTranscriptScroll(feed);
}

// Turn updates arrive every 60 ms while streaming; render each turn once per frame.
const dirty = new Set();
let frame = 0;
function dirtyTurn(key) { dirty.add(key); if (!frame) frame = requestAnimationFrame(flushTurns); }
function flushTurns() {
  const place = !S.stick ? captureReadingPlace(feed) : null;
  frame = 0;
  let cardsChanged = false;
  for (const key of dirty) {
    const t = S.turns.find((x) => x.key === key);
    if (!t) continue;
    let el = feed.querySelector(`.turn[data-key="${CSS.escape(key)}"]`);
    if (!el) {
      const empty = feed.querySelector(":scope > .empty");
      if (empty) empty.remove();
      el = document.createElement("div");
      el.className = "turn";
      el.dataset.key = key;
      feed.appendChild(el);
    }
    renderTurn(el, t, true);
    if (t === S.turns[S.turns.length - 1]) cardsChanged = true;
  }
  dirty.clear();
  // Drop optimistic bubbles once the real message is in the transcript.
  for (const p of feed.querySelectorAll(":scope > .u.pending")) {
    const last = S.turns[S.turns.length - 1];
    if (last && (last.items || []).some((i) => i && i.k === "user" && (i.text || "").startsWith(p.dataset.text))) {
      p.remove();
      feed.querySelector(":scope > .reply-wait-wrap")?.remove();
    }
  }
  if (cardsChanged) { renderCards(); renderStatus(); }
  if (typeof renderChangesChip === "function") renderChangesChip();
  if (place) restoreReadingPlace(feed, place);
  else if (S.stick) feed.scrollTop = feed.scrollHeight;
}

// Only incoming responses animate. History opens immediately, and no frame
// loop remains after the visible text catches up with the relay.
const responses = new Map();
let responseFrame = 0, responsePaintAt = 0;
function resetResponses() {
  cancelAnimationFrame(responseFrame); responseFrame = 0;
  responses.clear();
  dirty.clear();
}
function responseState(t, it, i, animate) {
  const key = t.key + ":" + (it.id || i);
  const target = it.text || "", now = performance.now();
  let r = responses.get(key);
  if (!r) {
    r = { key, shown: animate ? "" : target, target: "", plain: "", fades: [], el: null };
    responses.set(key, r);
  }
  if (r.target !== target) {
    r.target = target; r.from = r.shown.length; r.at = now;
    // Never type through a correction, stopped turn, or reduced-motion path.
    if (!animate || !target.startsWith(r.shown) || reducedMotion.matches || document.hidden || t.status === "interrupted") r.shown = target;
  }
  r.animate = animate;
  if (t.status === "interrupted" || reducedMotion.matches || document.hidden) r.shown = target;
  r.live = t.status === "inProgress" && i === (t.items || []).filter(Boolean).length - 1;
  if (r.shown !== r.target && !responseFrame) responseFrame = requestAnimationFrame(revealResponses);
  return r;
}
function paintResponse(r) {
  const el = r.el;
  if (!el) return;
  el.classList.toggle("live", r.live || r.shown !== r.target);
  if (el.dataset.shown === r.shown) return;
  el.dataset.shown = r.shown;
  const root=el.closest('.feed');
  const place=root && (root===feed ? !S.stick : window.agentIsFollowing?.()===false) ? captureReadingPlace(root) : null;
  rememberTranscriptScroll(el);
  const content = document.createElement("template");
  content.innerHTML = messageHTML(r.shown, true, r.live || r.shown !== r.target);
  preserveImages(el, content.content);
  const fresh = !el.childNodes.length && r.animate;
  const oldChildren=[...el.childNodes];
  reconcileChildren(el,[...content.content.childNodes].map((node,i)=>patchTranscriptNode(oldChildren[i],node,r.animate)));
  if (fresh && el.childNodes.length) enterTranscript(el,8);
  queueImages(el);
  restoreTranscriptScroll(el);
  const walker = document.createTreeWalker(el, NodeFilter.SHOW_TEXT);
  const nodes = [];
  while (walker.nextNode()) if (!walker.currentNode.parentElement.closest("button")) nodes.push(walker.currentNode);
  const plain = nodes.map((n) => n.data).join(""), now = performance.now();
  r.fades = plain.startsWith(r.plain) ? r.fades.filter((f) => now - f.at < 180) : [];
  if (r.animate && plain.startsWith(r.plain) && plain.length > r.plain.length && !reducedMotion.matches) r.fades.push({ start: r.plain.length, end: plain.length, at: now });
  r.plain = plain;
  let offset = 0;
  for (const node of nodes) {
    const text = node.data, end = offset + text.length;
    const fades = r.fades.filter((f) => f.end > offset && f.start < end);
    if (fades.length) {
      const frag = document.createDocumentFragment(); let pos = 0;
      for (const f of fades) {
        const start = Math.max(0, f.start - offset), stop = Math.min(text.length, f.end - offset);
        if (start > pos) frag.append(text.slice(pos, start));
        const span = document.createElement("span"); span.className = "stream-in";
        span.style.animationDelay = `-${Math.max(0, now - f.at)}ms`;
        span.textContent = text.slice(start, stop); frag.append(span); pos = stop;
      }
      if (pos < text.length) frag.append(text.slice(pos));
      node.replaceWith(frag);
    }
    offset = end;
  }
  if(place)restoreReadingPlace(root,place);
}
function revealResponses(now) {
  responseFrame = 0;
  let pending = false, changed = false;
  for (const r of responses.values()) {
    if (r.shown === r.target) continue;
    if (now - responsePaintAt >= 32 || document.hidden || reducedMotion.matches) {
      const progress = document.hidden || reducedMotion.matches ? 1 : Math.min(1, (now - r.at) / 220);
      let length = Math.min(r.target.length, Math.max(r.shown.length + 1, r.from + Math.ceil((r.target.length - r.from) * progress)));
      // Keep UTF-16 surrogate pairs intact, including emoji.
      if (length < r.target.length && /[\uDC00-\uDFFF]/.test(r.target[length])) length++;
      r.shown = r.target.slice(0, length); paintResponse(r); changed = true;
    }
    if (r.shown !== r.target) pending = true;
  }
  if (changed) { responsePaintAt = now; if (S.stick) feed.scrollTop = feed.scrollHeight; window.followAgentResponses?.(); }
  if (pending) responseFrame = requestAnimationFrame(revealResponses);
}
// Reuse decoded images so unrelated live updates cannot collapse their height.
function preserveImages(previous, next) {
 const key = button => {const image=button.querySelector('img');return image?.dataset.relayImage ? image.dataset.server+':'+image.dataset.relayImage : image?.getAttribute('src');};
 const images=new Map();
 for(const button of previous.querySelectorAll('.image-preview')) {const id=key(button);if(!id)continue;if(!images.has(id))images.set(id,[]);images.get(id).push(button);}
 for(const button of next.querySelectorAll('.image-preview')) {const existing=images.get(key(button))?.shift();if(existing && existing!==button)button.liveImage=existing;}
 const players=new Map();
 for(const player of previous.querySelectorAll('.chat-audio')) {const id=player.dataset.audioKey;if(!players.has(id))players.set(id,[]);players.get(id).push(player);}
 for(const player of next.querySelectorAll('.chat-audio')) player.liveAudio=players.get(player.dataset.audioKey)?.shift();
}
function enterTranscript(node, distance = 8) {
 if (reducedMotion.matches || document.hidden) return;
 node.animate([{opacity:0.2,transform:`translateY(${distance}px)`},{offset:0.78,opacity:1,transform:'translateY(-1px)'},{opacity:1,transform:'translateY(0)'}],{duration:180,easing:'cubic-bezier(0.22,1,0.36,1)'});
}
function patchTranscriptNode(old, next, animate = false) {
 if (next.liveImage || next.liveAudio) return next.liveImage || next.liveAudio;
 if (old === next || old?.isEqualNode(next)) return old;
 if (!old || old.nodeType !== next.nodeType || (old.nodeType === 1 && old.tagName !== next.tagName)) {
  if (animate && next.nodeType === 1 && next.matches('.prose-line,li,.dl,.output-line')) next.dataset.enter="5";
  return next;
 }
 if (old.nodeType === 3) {if(old.data!==next.data)old.data=next.data;return old;}
 if (old.nodeType !== 1) return old;
 for (const attr of [...old.attributes]) if (!next.hasAttribute(attr.name)) old.removeAttribute(attr.name);
 for (const attr of next.attributes) if (old.getAttribute(attr.name)!==attr.value)old.setAttribute(attr.name,attr.value);
 const children=[...old.childNodes],result=[...next.childNodes].map((node,i)=>patchTranscriptNode(children[i],node,animate));
 reconcileChildren(old,result);
 return old;
}
function entryHTML(html,key) {return html ? html.replace(/^<(\w+)/,`<$1 data-entry="${esc(key)}"`) : '';}
function reconcileChildren(parent,nodes) {
 for(let i=0;i<nodes.length;i++) if(parent.childNodes[i]!==nodes[i]) parent.insertBefore(nodes[i],parent.childNodes[i]||null);
 while(parent.childNodes.length>nodes.length)parent.lastChild.remove();
 // Resolve media only after the replacement structure is in place. Never
 // detach a loaded image merely to build a detached template.
 for(const node of parent.querySelectorAll('.image-preview,.chat-audio')) {
  const live=node.liveImage || node.liveAudio;if(live && live!==node)node.replaceWith(live);
 }
 for(const node of parent.querySelectorAll('[data-enter]')) {const distance=Number(node.dataset.enter);delete node.dataset.enter;enterTranscript(node,distance);}
}
function renderTurn(el, t, animate) {
 delete el.transcriptSnapshot;
 rememberTranscriptScroll(el);
 const old = new Map([...el.querySelectorAll('[data-response],[data-entry]')].map(node=>[node.dataset.response||node.dataset.entry,node]));
 const template=document.createElement('template');template.innerHTML=turnHTML(t,animate);
 preserveImages(el,template.content);
 const resolve = next => {
  if(next.nodeType!==1)return next;
  if(next.liveImage || next.liveAudio)return next.liveImage || next.liveAudio;
  const key=next.dataset.response||next.dataset.entry;
  let existing=key&&old.get(key);
  if(!existing&&next.classList.contains('u')&&feed.contains(el)) {
   existing=[...feed.querySelectorAll(':scope > .u.pending')].find(node=>node.dataset.text && next.textContent.startsWith(node.dataset.preview || node.dataset.text));
   if(existing)delete existing.dataset.text;
  }
  if(next.dataset.response) {
   const node=existing||next,response=responses.get(key);response.el=node;paintResponse(response);return node;
  }
  if(existing)return patchTranscriptNode(existing,next,animate);
  if(animate&&key)next.dataset.enter=next.classList.contains('u')?'12':'8';
  reconcileChildren(next,[...next.childNodes].map(resolve));
  return next;
 };
 reconcileChildren(el,[...template.content.childNodes].map(resolve));queueImages(el);
 restoreTranscriptScroll(el);
}

document.addEventListener("visibilitychange", () => {
  document.documentElement.classList.toggle("page-hidden", document.hidden || !!S.covered);
  if (document.hidden) revealResponses(performance.now());
  if (document.hidden) pauseChatAudio();
});
reducedMotion.addEventListener("change", () => { if (reducedMotion.matches) { show(S.view); revealResponses(performance.now()); } });
const waitingHTML = () => '<div class="reply-wait" role="status"><span class="thinking">Thinking</span></div>';

function turnLastAssistantText(t) {
  const items = t?.items || [];
  for (let i = items.length - 1; i >= 0; i--) {
    const it = items[i];
    if (it && it.k === "assistant" && typeof it.text === "string" && it.text.trim()) {
      return it.text.trim();
    }
  }
  return "";
}

async function forkConversation(source, opts = {}) {
  if (voiceState.phase !== "idle") {
    toast("Finish Recording Before Opening A Fork");
    return false;
  }
  const c = conns.get(source.server) || conn();
  if (!c) return false;
  const payload = { op: "fork", id: source.id, provider: source.provider };
  if (opts.turnKey) payload.turnKey = opts.turnKey;
  if (opts.turnId) payload.turnId = opts.turnId;
  const result = await c.call(payload, 90000);
  if (!result.ok) {
    toast(nice(result.msg));
    return false;
  }
  c.send({ op: "threads", provider: source.provider });
  const open = () => {
    if (voiceState.phase !== "idle") {
      toast("Finish Recording Before Opening This Chat");
      return;
    }
    const reuse = !!S.sheet;
    if (reuse) closeSheet(true);
    if (S.provider !== source.provider) selectProvider(source.provider, false);
    if (reuse) history.replaceState({ view: "thread", sid: source.server, id: result.thread, provider: source.provider }, "");
    openThread(source.server, result.thread, !reuse);
  };
  const stillHere = S.id === source.id && S.sid === source.server && S.provider === source.provider;
  if (stillHere && (!opts.fromMenu || S.sheet === "menu")) open();
  else toast("Fork Created", open);
  return true;
}

function transcriptClick(e) {
  const t = e.target;
  const retry=t.closest('.image-preview.image-error');
  if(retry) {retry.classList.remove('image-error');retry.querySelector('.image-state')?.remove();const image=retry.querySelector('img');image.hidden=false;retry.disabled=true;loadRelayImage(image);return;}
  const swarmBtn = t.closest("[data-open-swarm]");
  if (swarmBtn) {
    const root = swarmBtn.closest(".agent-feed");
    const sid = root?.dataset.server || S.sid;
    const tid = root?.dataset.thread || S.id;
    window.openSwarm?.(sid, tid, true, S.provider || "antigravity");
    return;
  }
  const image = t.closest("[data-image]");
  if (image) { const img = image.querySelector("img"); openSheet("image", { src: image.dataset.image, path: img?.dataset.relayImage, server: img?.dataset.server }); return; }
  if (t.id === "earlier") { t.innerHTML = loadingHTML("Loading Earlier Messages"); t.disabled = true; conn().send({ op: "more", id: S.id }); return; }
  if (t.classList.contains("copy")) { copyText(t.parentElement.querySelector("code").textContent); return; }
  const copyBtn = t.closest("[data-copy-turn]");
  if (copyBtn) {
    const turnEl = copyBtn.closest(".turn");
    const key = copyBtn.dataset.copyTurn || turnEl?.dataset.key || "";
    const turnData = S.turns.find((v) => v.key === key || v.originalKey === key);
    let text = turnLastAssistantText(turnData);
    if (!text && turnEl) {
      const proses = turnEl.querySelectorAll(".prose");
      for (let i = proses.length - 1; i >= 0; i--) {
        const s = (proses[i].innerText || proses[i].textContent || "").trim();
        if (s) { text = s; break; }
      }
    }
    if (text) {
      copyText(text);
      copyBtn.classList.add("copied");
      copyBtn.innerHTML = I.check;
      clearTimeout(copyBtn._copyTimer);
      copyBtn._copyTimer = setTimeout(() => {
        if (copyBtn.isConnected) {
          copyBtn.classList.remove("copied");
          copyBtn.innerHTML = I.copy;
        }
      }, 1500);
    }
    return;
  }
  const forkBtn = t.closest("[data-fork-turn]");
  if (forkBtn) {
    if (forkBtn.disabled) return;
    const source = { server: S.sid, id: S.id, provider: S.provider };
    const turnKey = forkBtn.dataset.forkTurn || "";
    const turnId = forkBtn.dataset.forkTurnId || "";
    const prevHTML = forkBtn.innerHTML;
    forkBtn.disabled = true;
    forkBtn.innerHTML = loadingHTML("Forking");
    forkConversation(source, { turnKey, turnId }).then((ok) => {
      if (!ok && forkBtn.isConnected) {
        forkBtn.disabled = false;
        forkBtn.innerHTML = prevHTML;
      }
    });
    return;
  }
  const tog = t.closest("[data-tog]");
  if (tog) {
    const box = tog.parentElement, k = tog.dataset.tog;
    rememberTranscriptScroll(box);
    box.classList.toggle("open");
    if (box.classList.contains("open")) S.open.add(k); else S.open.delete(k);
    if (box.classList.contains("steps")) {
      if (box.classList.contains("open")) S.open.delete(k + ":collapsed"); else S.open.add(k + ":collapsed");
    }
    restoreTranscriptScroll(box);
    const turn=box.closest('.turn');
    if (turn && box.classList.contains('open') && !box.querySelector('.step-b,.steps-body')?.childNodes.length) {
      const root=turn.closest('.feed'),place=root && captureReadingPlace(root);
      if(turn.closest('.agent-feed'))window.refreshAgentTranscript?.();
      else {const data=S.turns.find(value=>value.key===turn.dataset.key);if(data)renderTurn(turn,data,false);}
      if(root)restoreReadingPlace(root,place);
    }
    return;
  }
  const d = t.closest("[data-diff]");
  if (d) { const root = d.closest(".agent-feed"); requestDiff(d.dataset.diff, root ? {server:root.dataset.server,id:root.dataset.thread,cwd:root.dataset.cwd} : null); }
}
feed.addEventListener("click", transcriptClick);
if ($("changes-chip")) $("changes-chip").onclick = () => { if (S.id) requestDiff($("changes-chip").dataset.diff || "", null); };

const firstLine = (s) => String(s || "").split("\n")[0];
const stepFilePath = (f) => (/^[A-Z?]\s+/.test(String(f || "")) ? String(f).slice(2) : String(f || ""));

// Step rows: one per command, edit, search, tool call or thought. Tap to expand.
function stepHTML(s, t, key, active = false) {
  if (hiddenTool(s)) return imagesHTML(s.images) + audioHTMLs(s.audio);
  const done = t.status && t.status !== "inProgress";
  const running = s.status === "inProgress" && !done;
  const open = S.open.has(key) ? " open" : "";
  let icon, label, body = "", x = "";
  switch (s.k) {
    case "cmd":
      icon = I.term; label = `<code>${esc(firstLine(s.title))}</code>`;
      body = `<pre>${outputLines(s.body || (running ? "Running" : "No Output"))}</pre>`;
      if (s.exit != null) x = `<span class="x ${s.exit === 0 ? "ok" : "bad"}">${s.exit === 0 ? "OK" : "Exit " + s.exit}</span>`;
      else if (running) x = '<span class="x run">Running</span>';
      else if (s.status === "inProgress" || s.status === "failed" || s.status === "declined") x = `<span class="x bad">${s.status === "declined" ? "Declined" : "Stopped"}</span>`;
      break;
    case "file": {
      const files = (s.title || "").split("\n").filter(Boolean);
      const lines = (s.body || "").split("\n");
      const add = lines.filter((l) => l.startsWith("+") && !l.startsWith("+++")).length, del = lines.filter((l) => l.startsWith("-") && !l.startsWith("---")).length;
      icon = I.edit; label = `Edited <code>${esc(files.map((f) => base(stepFilePath(f))).join(", "))}</code>`;
      x = `<span class="x ok">+${add}</span><span class="x bad">-${del}</span>`;
      body = `<pre>${diffLines(s.body || "")}</pre><button class="link-btn" data-diff="${esc(s.diffKey || t.originalKey || t.key)}">Open Full Diff</button>`;
      break;
    }
    case "reasoning": {
      const text = (s.text || "").trim();
      if (!text) return "";
      const head = text.match(/^\*\*(.+?)\*\*/);
      const rest = head ? text.slice(head[0].length).trim() : text;
      const headText = head ? head[1] : firstLine(text);
      icon = I.think; label = typeof renderPreviewInline === "function" ? renderPreviewInline(headText) : esc(headText);
      body = rest ? `<div class="think md">${md(rest)}</div>` : "";
      break;
    }
    case "tool": icon = I.plug; label = `<code>${esc(s.title)}</code>`; body = s.body ? `<pre>${outputLines(s.body)}</pre>` : ""; if (running) x = '<span class="x run">Running</span>'; else if (s.status === "failed" || s.status === "declined") x = `<span class="x bad">${s.status === "declined" ? "Declined" : "Failed"}</span>`; break;
    case "image": return `<div class="image-item"><div class="step-h"><span class="lbl">${typeof renderPreviewInline === "function" ? renderPreviewInline(s.title || "Image") : esc(s.title || "Image")}</span></div>${imagesHTML(s.images)}</div>`;
    case "search": icon = I.globe; label = "Searched " + (typeof renderPreviewInline === "function" ? renderPreviewInline(s.title) : esc(s.title)); break;
    case "agent": if (window.agentStepHTML) return window.agentStepHTML(s,t,key); icon = I.agent; label = "Subagent " + (typeof renderPreviewInline === "function" ? renderPreviewInline(s.title) : esc(s.title)); break;
    case "error": return `<div class="step err"><div class="step-h">${I.warn}<span class="lbl">${typeof renderPreviewInline === "function" ? renderPreviewInline(s.text) : esc(s.text)}</span></div></div>`;
    case "info": return (s.text && !hiddenTool(s) ? `<div class="step info"><div class="step-h"><span class="lbl">${typeof renderPreviewInline === "function" ? renderPreviewInline(s.text) : esc(s.text)}</span></div></div>` : "") + imagesHTML(s.images) + audioHTMLs(s.audio);
    default: return imagesHTML(s.images) + audioHTMLs(s.audio);
  }
  const tog = body ? ` data-tog="${esc(key)}"` : "";
  return `<div class="step${open}"><button class="step-h"${tog}>${icon}<span class="lbl${running || active ? " step-progress" : ""}">${label}</span>${x}</button>${body ? `<div class="step-b">${open ? body : ""}</div>` : ""}${imagesHTML(s.images)}${audioHTMLs(s.audio)}</div>`;
}

function hiddenTool(it) {
  if (!it) return false;
  if (it.k === "tool" && (it.title || "").replace(/__/g, ".").endsWith("cua_repl.js")) return true;
  if (it.k === "info" && !it.images?.length && !it.audio?.length) {
    const text = String(it.text || "").trim();
    if (/^(?:\[Message\]\s+(?:timestamp=|[^\n]*(?:sender=|priority=MESSAGE_PRIORITY_))|<SYSTEM_MESSAGE>|The following is a <SYSTEM_MESSAGE>)/i.test(text)) return true;
  }
  return false;
}
function messageHTML(text, markdown = false, streaming = false) {
  const prose = value => markdown ? md(value, { streaming }) : esc(value);
  const render = parts => parts.map(part => {
    if (part.kind === "reply") return `<div class="question-reply"><div class="answered-question">${typeof renderPreviewInline === "function" ? renderPreviewInline(part.question) : esc(part.question)}</div><div class="answered-value">${esc(part.answer)}</div></div>`;
    if (part.kind === "context") return part.text || part.parts?.length ? `<details class="message-context"><summary>${esc(part.title)}</summary><div>${part.parts ? render(part.parts) : prose(part.text)}</div></details>` : `<div class="message-context">${esc(part.title)}</div>`;
    return markdown ? md(part.text, { streaming }) : `<div>${esc(part.text)}</div>`;
  }).join("");
  return render(MessageContent.parse(text,0,streaming));
}
function turnHTML(t, animate = false) {
  const items = (t.items || []).filter((it) => it && (!hiddenTool(it) || it.images?.length || it.audio?.length));
  const running = t.status === "inProgress";
  const activeIndex = running ? items.findLastIndex((it) => it.k !== "user" && it.k !== "assistant" && !hiddenTool(it)) : -1;
  let out = t.startedAt ? `<div class="stamp">${new Date(t.startedAt).toLocaleString([], { weekday: "short", month: "short", day: "numeric", hour: "numeric", minute: "2-digit" })}</div>` : "";
  // Finished turns fold runs of more than three steps into one summary row.
  let run = [], ri = 0, userSeen = false;
  const flush = () => {
    if (!run.length) return;
    const rows = () => run.map(([s, i]) => entryHTML(stepHTML(s, t, t.key + ":" + (s.id || i), running && i === activeIndex && items.at(-1)?.k !== "assistant"),t.key+":"+(s.id||i))).join("");
    const n = run.filter(([s]) => s.k !== "reasoning" || s.text).length;
    if (!running && n > 3) {
      const k = t.key + ":group:" + (run[0][0].id || ri);
      const cmds = run.filter(([s]) => s.k === "cmd").length, edits = run.filter(([s]) => s.k === "file").length;
      const parts = [cmds && `${cmds} ${cmds === 1 ? "Command" : "Commands"}`, edits && `${edits} ${edits === 1 ? "Edit" : "Edits"}`].filter(Boolean);
      const expanded = S.open.has(k) || (!S.open.has(k + ":collapsed") && run.some(([s,i]) => S.open.has(t.key + ":" + (s.id || i))));
      out += `<div class="steps${expanded ? " open" : ""}"><button class="steps-sum" data-tog="${esc(k)}">${I.chev}${n} Steps${parts.length ? ", " + parts.join(", ") : ""}</button><div class="steps-body">${expanded ? rows() : ""}</div></div>`;
    } else out += rows();
    run = []; ri++;
  };
  items.forEach((it, i) => {
    if (it.k === "user") {
      const rawUser = (it.images?.length ? (it.text || "").replace(/\[Image(?:\s*#\d+)?\]/g, "") : (it.text || "")).trim();
      const cleanedUser = typeof MessageContent !== "undefined" && MessageContent.cleanUserMessage ? MessageContent.cleanUserMessage(rawUser) : rawUser;
      if (!cleanedUser && !it.images?.length && !it.audio?.length) return;
      flush();
      out += `<div class="u${userSeen ? " steer" : ""}" data-entry="${esc(t.key+":"+(it.id||i))}">${messageHTML(cleanedUser)}${imagesHTML(it.images)}${audioHTMLs(it.audio)}</div>`;
      userSeen = true;
    } else if (it.k === "assistant") {
      flush();
      const r = responseState(t, it, i, animate);
      out += `<div class="prose md" data-response="${esc(r.key)}"></div>`;
      out += imagesHTML(it.images);
      out += audioHTMLs(it.audio);
    } else if (it.k === "image" || it.images?.length || it.audio?.length) { flush(); out += entryHTML(stepHTML(it, t, t.key + ":" + (it.id || i)),t.key+":"+(it.id||i)); }
    else run.push([it, i]);
  });
  flush();
  const foot = [];
  if (!running) {
    const turnRef = t.originalKey || t.key || "";
    const turnId = t.turnId || "";
    const copyable = typeof turnLastAssistantText === "function" ? turnLastAssistantText(t) : "";
    const canForkChat = !S.meta?.readOnly && !t.agentParent;
    const turnsList = Array.isArray(S.turns) ? S.turns : [];
    const supportsPointFork = S.provider === "claude" || (S.provider === "codex" && !!turnId);
    const isLastTurn = turnsList.length > 0 && turnsList[turnsList.length - 1]?.key === t.key;
    const actions = [];
    if (copyable && I?.copy) {
      actions.push(`<button type="button" class="turn-act icon-only" data-copy-turn="${esc(turnRef)}" aria-label="Copy Message" title="Copy Message">${I.copy}</button>`);
    }
    if (canForkChat && I?.fork && (supportsPointFork || isLastTurn)) {
      const forkTitle = supportsPointFork && !isLastTurn ? "Fork Chat From This Turn" : "Fork Chat";
      actions.push(`<button type="button" class="turn-act" data-fork-turn="${esc(turnRef)}"${turnId ? ` data-fork-turn-id="${esc(turnId)}"` : ""} aria-label="${esc(forkTitle)}" title="${esc(forkTitle)}">${I.fork}<span>Fork</span></button>`);
    }
    if (actions.length) foot.push(`<span class="foot-acts">${actions.join("")}</span>`);
  }
  if (!running && t.durationMs >= 500) foot.push(`<span>Worked For ${dur(t.durationMs)}</span>`);
  if (t.status === "interrupted") foot.push('<span class="err">Stopped</span>');
  if (t.status === "failed" || t.error) foot.push(`<span class="err">${esc(t.error || "Failed")}</span>`);
  if (t.hasDiff) foot.push(diffPillHTML(t.originalKey || t.key, turnDiffStats(t)));
  if (foot.length) out += `<div class="foot">${foot.join("")}</div>`;
  return out;
}

function outputLines(text) { return text.split("\n").map(line => `<span class="output-line">${esc(line) || " "}</span>`).join(""); }

function turnDiffStats(t) {
  const files = new Set();
  let add = 0, del = 0;
  for (const it of t?.items || []) {
    if (it.k !== "file") continue;
    for (const f of String(it.title || "").split("\n")) {
      const p = stepFilePath(f);
      if (p) files.add(p);
    }
    for (const l of String(it.body || "").split("\n")) {
      if (l.startsWith("+") && !l.startsWith("+++")) add++;
      else if (l.startsWith("-") && !l.startsWith("---")) del++;
    }
  }
  return { files: files.size, add, del, hasAny: !!t?.hasDiff || files.size > 0 };
}
function sessionDiffStats(turns) {
  const files = new Set();
  let add = 0, del = 0, latestKey = "", hasAny = false;
  for (const t of turns || []) {
    let turnHadFile = false;
    for (const it of t.items || []) {
      if (it.k !== "file") continue;
      turnHadFile = true;
      for (const f of String(it.title || "").split("\n")) {
        const p = stepFilePath(f);
        if (p) files.add(p);
      }
      for (const l of String(it.body || "").split("\n")) {
        if (l.startsWith("+") && !l.startsWith("+++")) add++;
        else if (l.startsWith("-") && !l.startsWith("---")) del++;
      }
    }
    if (t.hasDiff || turnHadFile) {
      hasAny = true;
      latestKey = t.originalKey || t.key;
    }
  }
  return { files: files.size, add, del, latestKey, hasAny };
}
function renderChangesChip() {
  const chip = $("changes-chip");
  if (!chip) return;
  const st = sessionDiffStats(S.turns);
  if (!st.hasAny) {
    chip.classList.add("hidden");
    chip.dataset.diff = "";
    return;
  }
  chip.dataset.diff = st.latestKey || "";
  if (st.files > 0) {
    const counts = (st.add || st.del) ? `<span class="diff-add">+${st.add}</span><span class="diff-del">-${st.del}</span>` : "";
    chip.innerHTML = `${I.diff}<span>${st.files} ${st.files === 1 ? "File" : "Files"}</span>${counts}`;
  } else {
    chip.innerHTML = `${I.diff}<span>Changes</span>`;
  }
  chip.classList.remove("hidden");
}

function diffPillHTML(key, st) {
  if (st.files > 0) {
    const counts = (st.add || st.del) ? `<span class="diff-add">+${st.add}</span><span class="diff-del">-${st.del}</span>` : "";
    return `<button type="button" class="diff-pill" data-diff="${esc(key)}">${I.diff}<span>${st.files} ${st.files === 1 ? "File" : "Files"}</span>${counts}</button>`;
  }
  return `<button type="button" class="diff-pill" data-diff="${esc(key)}">${I.diff}<span>Changes</span></button>`;
}

function diffLines(text) {
  return text.split("\n").map((l) => {
    const c = l.startsWith("+") && !l.startsWith("+++") ? "add" : l.startsWith("-") && !l.startsWith("---") ? "del" : l.startsWith("@@") ? "hunk" : "";
    return `<span class="dl ${c}">${esc(l) || " "}</span>`;
  }).join("");
}

function imageSrc(path, server = S.sid) {
  if (/^https?:\/\//i.test(path)) return path;
  const c = conns.get(server);
  if (!c || !/^(\/|[a-z]:[\\/])/i.test(path)) return "";
  return c.base + "/image?path=" + encodeURIComponent(path);
}
function imageHTML(path, alt = "Image", server = S.sid) {
  path = audioPath(path);
  const src = imageSrc(path, server);
  if (!src) return esc(alt);
  if (/^(\/|[a-z]:[\\/])/i.test(path)) return `<button type="button" class="image-preview" disabled aria-label="Open Image"><img data-relay-image="${esc(path)}" data-server="${esc(server)}" alt="${esc(alt)}" decoding="async"></button>`;
  return `<button type="button" class="image-preview" data-image="${esc(src)}" aria-label="Open Image"><img src="${esc(src)}" alt="${esc(alt)}" loading="lazy" decoding="async" referrerpolicy="no-referrer"></button>`;
}
function imagesHTML(paths) { return paths?.length ? `<div class="chat-images">${paths.map((p) => imageHTML(p)).join("")}</div>` : ""; }

function audioPath(path) {
  path = path.trim().replace(/^<|>$/g, "");
  if (/^file:\/\//i.test(path)) {
    try { path = decodeURIComponent(new URL(path).pathname).replace(/^\/([a-z]:[\\/])/i, "$1"); } catch {}
  }
  return path;
}
function isAudioPath(path) { return /\.(mp3|wav|m4a|aac|ogg|opus|flac|aiff?)(?:[?#].*)?$/i.test(audioPath(path)); }
function fileHTML(path, label, iconOnly = false, server = S.sid) {
  path = audioPath(path);
  const name = base(path.split(/[?#]/)[0]) || "File";
  return `<button type="button" class="file-download${iconOnly ? " icon-btn" : ""}" data-file-path="${esc(path)}" data-file-server="${esc(server)}" title="${esc(path)}" aria-label="${!iconOnly && /\.(md|markdown)$/i.test(path) ? "Open" : "Download"} ${esc(label || name)}">${I.download}${iconOnly ? "" : `<span>${esc(label || name)}</span>`}</button>`;
}
document.addEventListener("click", async event => {
  const button = event.target.closest("[data-file-path]");
  if (!button) return;
  const path = button.dataset.filePath, local = /^(\/|[a-z]:[\\/])/i.test(path);
  if (/\.(md|markdown)$/i.test(path) && !button.hasAttribute('data-file-download') && !button.classList.contains('icon-btn') && window.openMarkdownDocument) {
    openMarkdownDocument(button.dataset.fileServer,path);return;
  }
  const c = conns.get(button.dataset.fileServer);
  if (local && !c) { toast("Reconnect To This Computer And Try Again"); return; }
  if (local && Native?.downloadFile) { toast("Downloading File"); Native.downloadFile(c.s.id, c.base, path); return; }
  if (!local && Native?.downloadRemoteFile) { toast("Downloading File"); Native.downloadRemoteFile(path, base(path.split(/[?#]/)[0])); return; }
  button.disabled = true;
  try {
    const response = await fetch(local ? c.base + "/file?path=" + encodeURIComponent(path) : path, { headers:local ? { Authorization:"Bearer " + c.s.token } : {}, signal:AbortSignal.timeout(60000) });
    if (!response.ok) throw Error("File Unavailable");
    const url = URL.createObjectURL(await response.blob());
    const link = document.createElement("a"); link.href = url; link.download = base(path.split(/[?#]/)[0]) || "Download";
    link.click(); setTimeout(() => URL.revokeObjectURL(url), 30000);
  } catch { toast("Could Not Download File. Check The Computer Connection And Try Again"); }
  finally { button.disabled = false; }
});
function audioHTML(path, label = "", server = S.sid) {
  path = audioPath(path);
  const local = /^(\/|[a-z]:[\\/])/i.test(path), c = conns.get(server);
  if ((!local && !/^https?:\/\//i.test(path)) || (local && !c)) return esc(label || "Audio");
  const name = label && label.toLowerCase() !== "audio" ? label : isAudioPath(path) ? base(path.split(/[?#]/)[0]) : "Audio";
  const key = (local ? server : "remote") + ":" + path;
  const native = local && Native && typeof Native.audioStreamVersion === "function";
  const source = native ? "https://appassets.androidplatform.net/relay-audio?" + new URLSearchParams({ server, base:c.base, path }) : local ? "" : path;
  return `<span class="chat-audio" data-audio-key="${esc(key)}"${local ? ` data-server="${esc(server)}" data-path="${esc(path)}"` : ""} role="group" aria-label="${esc(name)}"><span class="audio-heading"><span class="audio-name">${esc(name)}</span>${fileHTML(path,name,true,server)}</span><audio controls preload="none" aria-label="${esc(name)}"${source ? ` src="${esc(source)}"` : ' class="hidden"'}></audio><button type="button" class="audio-load"${source ? ' hidden' : ''}>Play Audio</button><span class="audio-error" role="status" hidden>Could Not Play Audio. Check The Computer Connection And Try Again. <button type="button" data-audio-retry>Retry</button></span></span>`;
}
function audioHTMLs(paths) { return (paths || []).map(path => audioHTML(path)).join(""); }
const audioLoads = new Map();
function pauseChatAudio(except) { for (const audio of document.querySelectorAll(".feed audio")) if (audio !== except) audio.pause(); }
window.pauseChatAudio = pauseChatAudio;
function clearAudio(root = feed) {
  for (const audio of root.querySelectorAll("audio")) { audio.pause(); audio.removeAttribute("src"); audio.load(); }
  for (const [player,entry] of audioLoads) if (root.contains(player)) { entry.controller.abort(); if (entry.url) URL.revokeObjectURL(entry.url); audioLoads.delete(player); }
}
document.addEventListener("play", event => { if (event.target.tagName === "AUDIO" && event.target.closest(".feed")) pauseChatAudio(event.target); }, true);
document.addEventListener("error", event => {
  if (event.target.tagName === "AUDIO") event.target.closest(".chat-audio").querySelector(".audio-error").hidden = false;
}, true);
document.addEventListener("click", async event => {
  const button = event.target.closest(".audio-load,[data-audio-retry]");
  if (!button) return;
  const player = button.closest(".chat-audio"), audio = player.querySelector("audio");
  player.querySelector(".audio-error").hidden = true;
  if (audio.getAttribute("src")) { audio.load(); try { await audio.play(); } catch {} return; }
  const c = conns.get(player.dataset.server);
  if (!c) { player.querySelector(".audio-error").hidden = false; return; }
  if (audioLoads.get(player)?.loading) return;
  button.disabled = true; button.textContent = "Loading Audio";
  const entry = { controller:new AbortController(), url:"", loading:true };
  audioLoads.set(player,entry);
  try {
    const response = await fetch(c.base + "/audio?path=" + encodeURIComponent(player.dataset.path), { headers:{ Authorization:"Bearer " + c.s.token }, signal:AbortSignal.any([entry.controller.signal, AbortSignal.timeout(60000)]) });
    if (!response.ok || !response.headers.get("Content-Type")?.startsWith("audio/")) throw Error("Audio Unavailable");
    const blob = await response.blob();
    if (entry.controller.signal.aborted || !player.isConnected) return;
    entry.url = URL.createObjectURL(blob); audio.src = entry.url; audio.classList.remove("hidden");
    player.querySelector(".audio-load").hidden = true;
    try { await audio.play(); } catch {}
  } catch {
    if (!entry.controller.signal.aborted && player.isConnected) player.querySelector(".audio-error").hidden = false;
    audioLoads.delete(player);
  } finally { entry.loading = false; button.disabled = false; button.textContent = "Play Audio"; }
});
// Chromium blocks plain-HTTP image elements in the HTTPS Android shell.
// Fetch authenticated bytes first, then display a local blob URL.
const imageCache = new Map(), observedImages = new Set();
let imageGeneration = 0;
const imageObserver = new IntersectionObserver((entries) => {
  for (const entry of entries) if (entry.isIntersecting) {
    imageObserver.unobserve(entry.target); observedImages.delete(entry.target);
    loadRelayImage(entry.target);
  }
}, { root: null, rootMargin: "400px" });
function clearImageCache() {
  imageGeneration++;
  imageObserver.disconnect(); observedImages.clear();
  for (const entry of imageCache.values()) { entry.controller.abort(); if (entry.url) URL.revokeObjectURL(entry.url); }
  imageCache.clear();
}
function eagerLoadCarouselSlides(carousel, index) {
  const slides = carousel.querySelectorAll(":scope > .md-carousel-track > .md-carousel-slide");
  for (let i = Math.max(0, index - 1); i <= Math.min(slides.length - 1, index + 1); i++) {
    for (const img of slides[i].querySelectorAll("img[data-relay-image]")) {
      if (!img.getAttribute("src") && !img.imageLoading) {
        imageObserver.unobserve(img);
        observedImages.delete(img);
        loadRelayImage(img);
      }
    }
  }
}
function updateCarouselState(carousel, index) {
  const count = Number(carousel.dataset.carouselCount || 0);
  if (count <= 0) return;
  const clamped = Math.max(0, Math.min(count - 1, index));
  carousel.dataset.carouselIndex = String(clamped);
  const counter = carousel.querySelector(".md-carousel-count");
  if (counter) counter.textContent = `${clamped + 1} / ${count}`;
  const prevBtn = carousel.querySelector('[data-carousel-dir="-1"]');
  const nextBtn = carousel.querySelector('[data-carousel-dir="1"]');
  if (prevBtn) prevBtn.disabled = clamped <= 0;
  if (nextBtn) nextBtn.disabled = clamped >= count - 1;
  eagerLoadCarouselSlides(carousel, clamped);
}
function initCarousels(root) {
  for (const carousel of root.querySelectorAll(".md-carousel:not([data-carousel-init])")) {
    carousel.dataset.carouselInit = "1";
    const track = carousel.querySelector(".md-carousel-track");
    if (!track) continue;
    let rafId = 0;
    track.addEventListener("scroll", () => {
      if (rafId) return;
      rafId = requestAnimationFrame(() => {
        rafId = 0;
        const w = track.clientWidth;
        if (w <= 0) return;
        const idx = Math.round(track.scrollLeft / w);
        if (idx !== Number(carousel.dataset.carouselIndex || 0)) {
          updateCarouselState(carousel, idx);
        }
      });
    }, { passive: true });
    track.addEventListener("keydown", (event) => {
      if (event.key !== "ArrowLeft" && event.key !== "ArrowRight") return;
      const count = Number(carousel.dataset.carouselCount || 0);
      if (count <= 1) return;
      event.preventDefault();
      const cur = Number(carousel.dataset.carouselIndex || 0);
      const next = Math.max(0, Math.min(count - 1, cur + (event.key === "ArrowRight" ? 1 : -1)));
      const slide = track.children[next];
      if (slide) {
        track.scrollTo({ left: slide.offsetLeft, behavior: reducedMotion.matches ? "auto" : "smooth" });
        updateCarouselState(carousel, next);
      }
    });
  }
}
document.addEventListener("click", (event) => {
  const btn = event.target.closest("[data-carousel-dir]");
  if (!btn) return;
  const carousel = btn.closest(".md-carousel");
  const track = carousel?.querySelector(".md-carousel-track");
  const count = Number(carousel?.dataset.carouselCount || 0);
  if (!track || count <= 1) return;
  const cur = Number(carousel.dataset.carouselIndex || 0);
  const dir = Number(btn.dataset.carouselDir || 0);
  const next = Math.max(0, Math.min(count - 1, cur + dir));
  const slide = track.children[next];
  if (slide) {
    track.scrollTo({ left: slide.offsetLeft, behavior: reducedMotion.matches ? "auto" : "smooth" });
    updateCarouselState(carousel, next);
  }
});
function queueImages(root) {
  if (typeof initCarousels === "function") initCarousels(root);
  for (const img of observedImages) if (!img.isConnected) { imageObserver.unobserve(img); observedImages.delete(img); delete img.dataset.queued; }
  for (const img of root.querySelectorAll("img[data-relay-image]:not([data-queued])")) {
    if(!img.isConnected)continue;
    img.dataset.queued = "1";
    observedImages.add(img); imageObserver.observe(img);
  }
}
async function loadRelayImage(img) {
  if(img.imageLoading)return;
  img.imageLoading=true;
  const generation = imageGeneration, server = img.dataset.server, path = img.dataset.relayImage;
  const key = server + ":" + path, c = conns.get(server);
  if (!c) {img.imageLoading=false;imageFailed(img);return;}
  let entry = imageCache.get(key);
  if (!entry) {
    entry = { controller: new AbortController(), url: "" };
    imageCache.set(key, entry);
    entry.promise = (async () => {
      for(let attempt=0;attempt<2;attempt++) {
        const request=new AbortController(),cancel=()=>request.abort();
        entry.controller.signal.addEventListener('abort',cancel,{once:true});
        const timer=setTimeout(cancel,15000);
        try {
          const current=conns.get(server);
          if(!current || entry.controller.signal.aborted)throw Error('Left chat');
          const response = await fetch(current.base + "/image?path=" + encodeURIComponent(path), { headers: { Authorization: "Bearer " + current.s.token }, signal: request.signal });
          if (!response.ok) throw Error("Image Unavailable");
          const blob = await response.blob();
          if (generation !== imageGeneration || entry.controller.signal.aborted) throw Error("Left Thread");
          entry.url = URL.createObjectURL(blob); return entry.url;
        } catch(error) {
          if(attempt || entry.controller.signal.aborted || generation!==imageGeneration)throw error;
          await new Promise(resolve=>setTimeout(resolve,300));
        } finally {clearTimeout(timer);entry.controller.signal.removeEventListener('abort',cancel);}
      }
    })();
  }
  try {
    const url = await entry.promise;
    if (generation !== imageGeneration || !img.isConnected) return;
    await new Promise((resolve, reject) => {
      const onLoad = () => { cleanup(); resolve(); };
      const onErr = () => { cleanup(); reject(new Error("Image Decode Failed")); };
      const cleanup = () => { img.removeEventListener("load", onLoad); img.removeEventListener("error", onErr); };
      img.addEventListener("load", onLoad, { once: true });
      img.addEventListener("error", onErr, { once: true });
      img.src = url;
      if (img.complete && img.naturalWidth > 0) { cleanup(); resolve(); }
    });
    if (typeof img.decode === "function") {
      await img.decode().catch(() => {});
    }
    if (generation !== imageGeneration || !img.isConnected) return;
    const button = img.closest(".image-preview");button.classList.remove('image-error');button.querySelector('.image-state')?.remove();
    img.hidden=false;button.dataset.image = url; button.disabled = false;button.setAttribute('aria-label','Open Image');
    const carousel = img.closest(".md-carousel");
    if (carousel) {
      const slideIdx = Number(img.closest(".md-carousel-slide")?.dataset.slideIndex || 0);
      const curIdx = Number(carousel.dataset.carouselIndex || 0);
      if (slideIdx === curIdx) eagerLoadCarouselSlides(carousel, curIdx);
    }
  } catch {
    if (generation !== imageGeneration || !img.isConnected) return;
    imageFailed(img);
    if(imageCache.get(key)===entry){imageCache.delete(key);entry?.controller.abort();if(entry?.url)URL.revokeObjectURL(entry.url);}
  } finally {img.imageLoading=false;}
}
function imageFailed(img) {
  const button=img.closest('.image-preview');if(!button)return;
  img.hidden=true;button.classList.add('image-error');button.disabled=false;delete button.dataset.image;
  button.setAttribute('aria-label','Could not load image. Tap to retry');
  if(!button.querySelector('.image-state')) {const state=document.createElement('span');state.className='image-state';state.textContent='Could not load image. Tap to retry';button.append(state);}
}
feed.addEventListener("load", (e) => { if (e.target.tagName === "IMG" && S.stick) feed.scrollTop = feed.scrollHeight; }, true);
feed.addEventListener("error", (e) => {
  if (e.target.tagName === "IMG") { const button = e.target.closest(".image-preview"); if (button) { button.textContent = "Image Unavailable"; button.removeAttribute("data-image"); button.disabled = true; } }
}, true);

// Markdown: CommonMark variable-length fences, carousels, alerts, inline code, bold, italics, links, headings, lists, quotes, tables.
function md(src, context = {}) {
  const server=context.server || S.sid;
  const resolve=path=>context.directory && window.resolveDocumentPath ? resolveDocumentPath(context.directory,path) : path;
  const rawLines = String(src || "").replace(/\r\n?/g, "\n").split("\n");
  const blocks = [];
  const lines = [];
  for (let i = 0; i < rawLines.length; i++) {
    const fence = rawLines[i].match(/^ {0,3}(`{3,}|~{3,})([^\n]*)$/);
    if (fence) {
      const fChar = fence[1][0], fLen = fence[1].length, info = fence[2].trim();
      if (!(fChar === "`" && info.includes("`"))) {
        const inner = [];
        const closeRe = new RegExp(`^ {0,3}${fChar}{${fLen},}\\s*$`);
        i++;
        while (i < rawLines.length && !closeRe.test(rawLines[i])) {
          inner.push(rawLines[i]);
          i++;
        }
        const lang = (info.split(/\s+/)[0] || "").toLowerCase();
        blocks.push({ type: lang === "carousel" ? "carousel" : "code", lang, content: inner.join("\n") });
        lines.push(`\u0000${blocks.length - 1}\u0000`);
        continue;
      }
    }
    lines.push(rawLines[i]);
  }
  const renderCarousel = (content) => {
    const slides = content.split(/<!--\s*slide\s*-->/i).map((s) => s.trim()).filter(Boolean);
    if (!slides.length) return "";
    const slideHTML = slides.map((slideText, idx) => {
      const singleImg = slideText.match(/^!\[([^\]]*)\]\(([^)\n]+)\)$/);
      if (singleImg) {
        const alt = singleImg[1].trim();
        const imgPath = resolve(singleImg[2].trim());
        const media = isAudioPath(imgPath) ? audioHTML(imgPath, alt, server) : imageHTML(imgPath, alt || `Slide ${idx + 1}`, server);
        return `<div class="md-carousel-slide" data-slide-index="${idx}"><figure class="md-carousel-figure">${media}${alt ? `<figcaption class="md-carousel-cap">${esc(alt)}</figcaption>` : ""}</figure></div>`;
      }
      return `<div class="md-carousel-slide md-carousel-rich" data-slide-index="${idx}">${md(slideText, context)}</div>`;
    }).join("");
    const bar = slides.length > 1
      ? `<div class="md-carousel-bar"><span class="md-carousel-count">1 / ${slides.length}</span><div class="md-carousel-nav"><button type="button" class="md-carousel-btn" data-carousel-dir="-1" aria-label="Previous Slide" disabled>${svg('<path d="M15 5l-7 7 7 7"/>')}</button><button type="button" class="md-carousel-btn" data-carousel-dir="1" aria-label="Next Slide">${svg('<path d="M9 5l7 7-7 7"/>')}</button></div></div>`
      : "";
    return `<div class="md-carousel" role="region" aria-roledescription="carousel" aria-label="Media Carousel" data-carousel-count="${slides.length}" data-carousel-index="0">${bar}<div class="md-carousel-track" tabindex="0">${slideHTML}</div></div>`;
  };
  const streaming = !!context.streaming;
  const extractCodes = (str, codes, allowStreamClose = false) => {
    let res = "", i = 0;
    while (i < str.length) {
      if (str[i] === "`") {
        let n = 0;
        while (i + n < str.length && str[i + n] === "`") n++;
        let j = i + n, found = -1;
        while (j < str.length) {
          if (str[j] === "`") {
            let m = 0;
            while (j + m < str.length && str[j + m] === "`") m++;
            if (m === n) { found = j; break; }
            j += m;
          } else {
            j++;
          }
        }
        if (found > i + n) {
          let body = str.slice(i + n, found);
          if (body.length >= 2 && body.startsWith(" ") && body.endsWith(" ") && /[^ ]/.test(body)) {
            body = body.slice(1, -1);
          }
          codes.push(body);
          res += `\u0002${codes.length - 1}\u0002`;
          i = found + n;
          continue;
        }
        if (allowStreamClose && n === 1 && i + 1 < str.length) {
          codes.push(str.slice(i + 1));
          res += `\u0002${codes.length - 1}\u0002`;
          break;
        }
        res += str.slice(i, i + n);
        i += n;
        continue;
      }
      res += str[i++];
    }
    return res;
  };
  const isMathExp = (prev, inner, next) => {
    const isWord = (ch) => /[A-Za-z0-9]/.test(ch);
    const isDigit = (ch) => /[0-9]/.test(ch);
    return isWord(prev) && (isDigit(inner[0]) || (isWord(next) && /\s/.test(inner)));
  };
  const formatEmphasis = (str, allowStreamClose = false) => {
    let t = str;
    t = t.replace(/(?<!\*)\*\*\*(?!\s)((?:[^*\n]|\*(?!\*\*))+?)(?<!\s)\*\*\*(?!\*)/g, (m, inner) => (/^\*+$/.test(inner) ? m : `<b><i>${inner}</i></b>`));
    t = t.replace(/\*\*(?!\s)((?:[^*\n]|\*(?!\*)|\*(?=\*\*(?!\*)))+?)(?<!\s)\*\*(?!\*)/g, (m, inner, offset, full) => {
      if (/^\*+$/.test(inner)) return m;
      const prev = offset > 0 ? full[offset - 1] : "";
      const next = full[offset + m.length] || "";
      if (isMathExp(prev, inner, next)) return m;
      return `<b>${inner}</b>`;
    });
    t = t.replace(/(^|[\s(>\[;])\*\*(?!\s|\*)((?:[^*\n]|\*(?!\*))+?)(\s+)\*\*(?!\*)/g, "$1<b>$2</b>$3");
    t = t.replace(/(^|[\s(>\[;])\*\*\s+([^\s*\n](?:[^*\n]|\*(?!\*))*?)(?<!\s)\*\*(?!\*)/g, "$1<b>$2</b>");
    t = t.replace(/(^|[^\w._])__(?!\s|_)((?:[^_\n]|_(?!_))+?)(?<!\s|_)__(?!\w|_|\.\w)/g, "$1<b>$2</b>");
    t = t.replace(/(^|[\s(>\[;])\*(?!\s|\*)([^*\n]+?)(?<!\s|\*)\*(?!\*)/g, "$1<i>$2</i>");
    if (allowStreamClose) {
      t = t.replace(/(^|[\s(>\[;])\*\*\*(?!\s|\*)([^\n]+?)\*{0,2}$/g, "$1<b><i>$2</i></b>");
      t = t.replace(/(^|[\s(>\[;])\*\*(?!\s|\*)([^\n]+?)\*?$/g, "$1<b>$2</b>");
    }
    t = t.replace(/(^|[\s(>\[;])\*{2,3}(?=\S)/g, "$1");
    t = t.replace(/(\S)\*{2,3}(?=$|[\s.,:;!?)\]\u2026<]|&quot;|&#39;)/g, "$1");
    t = t.replace(/^\*{2,3}(?=\s|$)/g, "").replace(/(^|\s)\*{2,3}$/g, "$1");
    return t;
  };
  const balanceBlockLines = (rawBlockLines) => {
    if (rawBlockLines.length <= 1) return rawBlockLines;
    const text = rawBlockLines.join("\n");
    if (!text.includes("**")) return rawBlockLines;
    const hasClosingAhead = (marker, fromIdx) => {
      let i = fromIdx;
      while (i < text.length) {
        if (text[i] === "`") {
          let n = 0;
          while (i + n < text.length && text[i + n] === "`") n++;
          let j = i + n, found = -1;
          while (j < text.length) {
            if (text[j] === "`") {
              let m = 0;
              while (j + m < text.length && text[j + m] === "`") m++;
              if (m === n) { found = j; break; }
              j += m;
            } else j++;
          }
          i = found > i + n ? found + n : i + n;
          continue;
        }
        if (text.startsWith(marker, i)) {
          const prev = i > 0 ? text[i - 1] : "";
          const after = text[i + marker.length] || "";
          if (prev && !/\s/.test(prev) && after !== "*") return true;
        }
        i++;
      }
      return false;
    };
    let res = "", openMarker = "", i = 0;
    while (i < text.length) {
      if (text[i] === "`") {
        let n = 0;
        while (i + n < text.length && text[i + n] === "`") n++;
        let j = i + n, found = -1;
        while (j < text.length) {
          if (text[j] === "`") {
            let m = 0;
            while (j + m < text.length && text[j + m] === "`") m++;
            if (m === n) { found = j; break; }
            j += m;
          } else j++;
        }
        const end = found > i + n ? found + n : i + n;
        res += text.slice(i, end);
        i = end;
        continue;
      }
      if (text[i] === "\n") {
        if (openMarker) {
          const trimmed = res.replace(/[ \t]+$/, "");
          const trail = res.slice(trimmed.length);
          let leadEnd = i + 1;
          while (leadEnd < text.length && (text[leadEnd] === " " || text[leadEnd] === "\t")) leadEnd++;
          const lead = text.slice(i + 1, leadEnd);
          res = trimmed + openMarker + trail + "\n" + lead + openMarker;
          i = leadEnd;
        } else {
          res += "\n";
          i++;
        }
        continue;
      }
      if (text[i] === "*") {
        let run = 0;
        while (i + run < text.length && text[i + run] === "*") run++;
        if (run === 2 || run === 3) {
          const marker = text.slice(i, i + run);
          const prev = i > 0 ? text[i - 1] : "";
          const next = text[i + run] || "";
          if (!openMarker) {
            const mathLike = /[A-Za-z0-9]/.test(prev) && /[0-9]/.test(next);
            if (!mathLike && next && !/\s/.test(next) && (hasClosingAhead(marker, i + run) || streaming)) {
              openMarker = marker;
            }
          } else if (marker === openMarker && prev && !/\s/.test(prev)) {
            openMarker = "";
          }
        }
        res += text.slice(i, i + run);
        i += run;
        continue;
      }
      res += text[i++];
    }
    return res.split("\n");
  };
  const inline = (s, isLastLine = false) => {
    const codes = [];
    const images = [];
    const links = [];
    s = extractCodes(String(s ?? ""), codes, streaming && isLastLine);
    s = MessageContent.renderFileCitations(s, ({path, label}) => {
      images.push(fileHTML(resolve(path), label, false, server));
      return `\u0001${images.length - 1}\u0001`;
    });
    s = s.replace(/(!?)\[([^\]]*)\]\(([^)\n]+)\)/g, (match, image, alt, path) => {
      const resolvedPath = resolve(path.replace(/\u0002(\d+)\u0002/g, (_, n) => "`" + (codes[+n] ?? "") + "`"));
      const rawAlt = alt.replace(/\u0002(\d+)\u0002/g, (_, n) => codes[+n] ?? "");
      const boldWrap = !image && /^\*\*(.+)\*\*$/.test(rawAlt.trim());
      const cleanAlt = rawAlt.replace(/\*{2,3}([^*\n]+?)\*{2,3}/g, "$1").replace(/(^|\s)\*{2,3}|\*{2,3}($|\s)/g, "$1$2").trim();
      let widget = "";
      if (isAudioPath(resolvedPath)) widget = audioHTML(resolvedPath, cleanAlt, server);
      else if (image) widget = imageHTML(resolvedPath.trim(), cleanAlt || "Image", server);
      else if (/^(\/|[a-z]:[\\/])/i.test(audioPath(resolvedPath))) widget = fileHTML(resolvedPath, cleanAlt, false, server);
      else return match;
      images.push(boldWrap ? `<b>${widget}</b>` : widget);
      return `\u0001${images.length - 1}\u0001`;
    });
    s = esc(s);
    s = s.replace(/\[([^\]]+)\]\((sidecar:\/\/swarm[^)\s]*)\)/gi, (_, label, href) => {
      links.push(`<button type="button" class="link-btn swarm-inline-open" data-open-swarm="${href}">${formatEmphasis(label, false)}</button>`);
      return `\u0003${links.length - 1}\u0003`;
    });
    s = s.replace(/\[([^\]]+)\]\((https?:\/\/[^)\s]+)\)/g, (_, label, href) => {
      links.push(`<a href="${href}" target="_blank" rel="noopener">${formatEmphasis(label, false)}</a>`);
      return `\u0003${links.length - 1}\u0003`;
    });
    s = s.replace(/\[([^\]]+)\]\(([^)\s]+)\)/g, (_, label, href) => {
      links.push(`<code title="${href}">${formatEmphasis(label, false)}</code>`);
      return `\u0003${links.length - 1}\u0003`;
    });
    s = formatEmphasis(s, streaming && isLastLine);
    return s
      .replace(/\u0003(\d+)\u0003/g, (_, n) => links[+n] || "")
      .replace(/\u0002(\d+)\u0002/g, (_, n) => `<code>${esc(codes[+n] ?? "")}</code>`)
      .replace(/\u0001(\d+)\u0001/g, (_, n) => images[+n] || "");
  };
  let out = "", list = null, listItem = [], para = [];
  const endPara = (atEnd = false) => {
    if (!para.length) return;
    const balanced = balanceBlockLines(para);
    out += `<p>${balanced.map((l, idx) => `<span class="prose-line">${inline(l, atEnd && idx === balanced.length - 1)}</span>`).join("")}</p>`;
    para = [];
  };
  const flushListItem = (atEnd = false) => {
    if (!listItem.length) return;
    const balanced = balanceBlockLines(listItem);
    out += `<li>${balanced.map((l, idx) => inline(l, atEnd && idx === balanced.length - 1)).join("<br>")}</li>`;
    listItem = [];
  };
  const endList = (atEnd = false) => {
    flushListItem(atEnd);
    if (list) { out += `</${list}>`; list = null; }
  };
  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];
    const isFinalLine = i === lines.length - 1;
    const blockMatch = line.match(/^\u0000(\d+)\u0000$/);
    if (blockMatch) {
      endPara(); endList();
      const blk = blocks[+blockMatch[1]];
      if (blk.type === "carousel") out += renderCarousel(blk.content);
      else out += `<pre><button class="copy">Copy</button><code>${esc(blk.content)}</code></pre>`;
      continue;
    }
    if (/^\s*\|.*\|\s*$/.test(line) && /^\s*\|[\s:|-]+\|\s*$/.test(lines[i + 1] || "")) {
      endPara(); endList();
      const cells = (l, lastRow) => l.trim().replace(/^\||\|$/g, "").split("|").map((c, ci, arr) => inline(c.trim(), lastRow && ci === arr.length - 1));
      out += '<div class="md-table" role="region" aria-label="Scrollable Table" tabindex="0"><table><thead><tr>' + cells(line, false).map((c) => `<th scope="col">${c}</th>`).join("") + "</tr></thead><tbody>";
      i += 2;
      while (i < lines.length && /^\s*\|.*\|\s*$/.test(lines[i])) {
        const lastRow = i === lines.length - 1;
        out += "<tr>" + cells(lines[i], lastRow).map((c) => `<td>${c}</td>`).join("") + "</tr>";
        i++;
      }
      i--; out += "</tbody></table></div>";
      continue;
    }
    const li = line.match(/^\s*(?:[-*+]|(\d+)[.)])\s+(.*)$/);
    if (li) {
      endPara();
      const tag = li[1] ? "ol" : "ul";
      if (list !== tag) { endList(); out += `<${tag}>`; list = tag; }
      else flushListItem();
      listItem = [li[2]];
      continue;
    }
    if (list && /^\s{2,}\S/.test(line)) { listItem.push(line.trim()); continue; }
    endList();
    const hd = line.match(/^ {0,3}(#{1,6})\s+(.*?)(?:\s+#+)?$/);
    if (hd) { endPara(); const lvl = Math.min(4, hd[1].length); out += `<h${lvl}>${inline(hd[2], isFinalLine)}</h${lvl}>`; continue; }
    const bq = line.match(/^>\s?(.*)$/);
    if (bq) {
      endPara();
      const bqLines = [bq[1]];
      while (i + 1 < lines.length && /^>\s?/.test(lines[i + 1])) {
        i++;
        bqLines.push(lines[i].replace(/^>\s?/, ""));
      }
      const bqAtEnd = i === lines.length - 1;
      const alertMatch = bqLines[0].trim().match(/^\[!(NOTE|TIP|IMPORTANT|WARNING|CAUTION)\]$/i);
      if (alertMatch) {
        const kind = alertMatch[1].toLowerCase();
        const title = kind.charAt(0).toUpperCase() + kind.slice(1);
        const bodyLines = balanceBlockLines(bqLines.slice(1).filter((l) => l.trim() !== ""));
        out += `<blockquote class="md-alert md-alert-${kind}"><div class="md-alert-title">${title}</div><div class="md-alert-body">${bodyLines.map((l, idx) => `<span class="prose-line">${inline(l, bqAtEnd && idx === bodyLines.length - 1)}</span>`).join("")}</div></blockquote>`;
      } else {
        const balancedBq = balanceBlockLines(bqLines);
        out += `<blockquote>${balancedBq.map((l, idx) => `<span class="prose-line">${inline(l, bqAtEnd && idx === balancedBq.length - 1)}</span>`).join("")}</blockquote>`;
      }
      continue;
    }
    if (line.trim() === "") { endPara(); continue; }
    para.push(line);
  }
  endPara(true); endList(true);
  return out;
}

// ------------------------------------------------------------- thread meta --

function renderStatus() {
  const m = S.meta;
  renderActivity();
  if (!m) return;
  const st = $("t-status");
  const need = (m.requests || []).length > 0 || !!pendingAsk();
  st.className = "status hidden";
  $("t-ring").classList.toggle("need", need);
}
function renderActivity() {
  if(S.meta?.cached){$("activity").classList.add("hidden");return;}
  const pending = !!feed.querySelector(":scope > .u.pending");
  const running = pending || (typeof S.meta?.running === "boolean" ? S.meta.running : S.turns.at(-1)?.status === "inProgress");
  $("activity").classList.toggle("hidden", !running || !!S.meta?.requests?.length);
}
function contextMetrics(m) {
  const used = m?.ctxUsed ?? m?.contextUsed;
  const max = m?.ctxMax ?? m?.contextWindow;
  return { used, max, known: max > 0 && used != null };
}
function wakeActionLabel(m, provider = S.provider) {
  if (provider === "claude") return m?.mode === "external" ? "Take Over" : "Resume";
  if (provider === "antigravity") return "Reconnect";
  if (provider === "grok") return m?.mode === "external" ? "Take Over" : "Reconnect";
  return "Open On Computer";
}
function canWake(m, provider = S.provider) {
  if (!m || m.readOnly) return false;
  const c = conn();
  if (provider === "antigravity") return !!c?.capabilities?.antigravity;
  if (provider === "grok") return !!c?.capabilities?.grok;
  return true;
}
let renderedMeta = "";
function renderMeta() {
  const m = S.meta;
  if (!m) return;
  if (typeof window !== "undefined") {
    window.refreshThreadAgents?.();
    window.refreshThreadSwarm?.();
  }
  renderStatus();renderCards();
  if (typeof renderSlashMenu === "function" && slashState?.open) renderSlashMenu();
  const key=JSON.stringify([S.sid,S.id,S.provider,m,conn()?.state,conn()?.capabilities?.[S.provider],serverName(S.sid)]);
  if(key===renderedMeta && $('t-ring').childNodes.length)return;
  renderedMeta=key;
  renderThreadHeader();
  const ring = $("t-ring");
  const { used, max, known } = contextMetrics(m);
  const f = known ? Math.max(0, Math.min(1, used / max)) : 0, c = 2 * Math.PI * 17;
  ring.classList.toggle("hot", f > 0.8);
  ring.title = known ? `Context ${Math.round(f * 100)}% Used` : "Context Usage Unavailable";
  const ringProvider = S.provider === "claude" ? "Claude Code" : S.provider === "antigravity" ? "Antigravity" : S.provider === "grok" ? "Grok (xAI)" : "Codex (OpenAI)";
  ring.setAttribute("aria-label", ringProvider + ", " + ring.title + ", Show Details");
  ring.innerHTML = `<svg viewBox="0 0 40 40"><g transform="rotate(-90 20 20)"><circle class="bg" cx="20" cy="20" r="17"/>${known ? `<circle class="fg" cx="20" cy="20" r="17" stroke-dasharray="${(f * c).toFixed(1)} ${c.toFixed(1)}"/>` : ""}</g><g class="agent-logo" transform="translate(10 10) scale(.833333)"><path d="${AGENT_LOGOS[providerLogoKey(S.provider)]}"/></g></svg>`;
  const b = $("banner");
  if (m.exec) {
    b.innerHTML = "<span>Starting Headless, Replies Queue</span>";
    b.classList.remove("hidden");
  } else if(m.connecting && !m.readOnly) {
    b.innerHTML=loadingHTML('Connecting To Chat');b.classList.remove('hidden');
  } else if(m.readOnly) {
    b.innerHTML='<span>Read Only Subagent</span>';b.classList.remove('hidden');
  } else if (m.mode !== "live" && m.mode !== "external" && !(S.provider === "codex" && m.running && !m.readOnly)) {
    const label = "Saved Chat";
    if (canWake(m, S.provider)) {
      const wakeText = wakeActionLabel(m, S.provider);
      b.innerHTML = `<span>${label}</span><button class="btn" id="wake">${esc(wakeText)}</button>`;
      b.classList.remove("hidden");
      $("wake").onclick = async (e) => {
        e.target.disabled = true;
        e.target.textContent = S.provider === "antigravity" || (S.provider === "grok" && m.mode !== "external") ? "Reconnecting" : S.provider === "claude" || S.provider === "grok" ? "Resuming" : "Opening";
        const a = await conn().call({ op: "wake", id: S.id }, 20000);
        if (!a.ok) toast(nice(a.msg));
        e.target.disabled = false; e.target.textContent = wakeText;
      };
    } else {
      b.innerHTML = `<span>${label}</span>`;
      b.classList.remove("hidden");
    }
  } else b.classList.add("hidden");
  const earlier = $("earlier");
  if (earlier && !m.hasOlder) earlier.remove();
  renderComposer();
}

// ------------------------------------------------- approvals and questions --
// Cards dock above the composer and can be minimized to read the thread.

// pendingAsk returns the question the assistant asked in the newest turn, if
// the user has not answered it yet (these questions do not block the turn).
function pendingAsk() {
  if(S.meta?.cached)return null;
  const t = S.turns[S.turns.length - 1];
  if (!t) return null;
  const items = (t.items || []).filter(Boolean);
  for (let i = items.length - 1; i >= 0; i--) {
    const it = items[i];
    if (it.k === "user" && i > 0) return null;
    if (it.k === "assistant" && it.asks && it.asks.length) return { item: it, key: t.key + ":" + it.id };
  }
  return null;
}

function asyncQuestionReply(itemID, answers) {
  return '<send_user_message_question_reply>\n'+JSON.stringify(answers.map(({index,question,answer})=>({
    questionItemId:JSON.stringify(['request_user_input_async',itemID,index]),question,answer
  })))+'\n</send_user_message_question_reply>';
}

function cardHTML(key, title, sub, body) {
  const min = S.minCards.has(key);
  const ttlText = min && sub ? sub : title;
  const ttlHTML = typeof renderPreviewInline === "function" ? renderPreviewInline(ttlText) : esc(ttlText);
  return `<div class="card${min ? " min" : ""}" data-card="${esc(key)}"><button class="card-h" data-min="${esc(key)}" aria-expanded="${!min}"><span class="dot"></span><span class="ttl">${ttlHTML}</span>${I.down}</button><div class="card-b">${body}</div></div>`;
}
function titleCaseLabel(value) {
  return String(value || "").replace(/[_-]+/g, " ").trim().replace(/\b[a-z]/g, (c) => c.toUpperCase());
}
function optionDecision(opt) {
  const kind = String(opt?.kind || "").toLowerCase();
  const id = String(opt?.id || "").toLowerCase();
  if (kind.includes("reject") || kind.includes("deny") || kind === "decline" || kind === "cancel") return "decline";
  if (kind.includes("always") || kind.includes("session")) return "acceptForSession";
  if (kind) return "accept";
  if (id.includes("reject") || id.includes("deny") || id.includes("decline") || id.includes("cancel") || id === "no") return "decline";
  if (id.includes("always") || id.includes("session") || id.includes("bypass") || id.includes("yolo")) return "acceptForSession";
  return "accept";
}
function permissionButtonsHTML(q, isPlan = false) {
  if (Array.isArray(q.options) && q.options.length) {
    const allow = [], deny = [];
    for (const opt of q.options) {
      if (!opt || opt.id == null) continue;
      const decision = optionDecision(opt);
      const label = titleCaseLabel(opt.label || opt.name || opt.kind || opt.id);
      const item = { id: String(opt.id), label, decision };
      if (decision === "decline") deny.push(item);
      else allow.push(item);
    }
    const parts = allow.map((item, i) => `<button class="btn${i === 0 ? " primary" : ""}" data-req="${esc(q.id)}" data-d="${esc(item.decision)}" data-opt="${esc(item.id)}">${esc(item.label)}</button>`);
    if (allow.length && deny.length) parts.push('<span class="grow"></span>');
    parts.push(...deny.map((item) => `<button class="btn danger" data-req="${esc(q.id)}" data-d="${esc(item.decision)}" data-opt="${esc(item.id)}">${esc(item.label)}</button>`));
    if (parts.length) return `<div class="btns">${parts.join("")}</div>`;
  }
  if (isPlan) {
    return `<div class="btns"><button class="btn primary" data-req="${esc(q.id)}" data-d="accept">Approve Plan</button><span class="grow"></span><button class="btn danger" data-req="${esc(q.id)}" data-d="decline">Decline</button></div>`;
  }
  return `<div class="btns"><button class="btn primary" data-req="${esc(q.id)}" data-d="accept">Approve</button><button class="btn" data-req="${esc(q.id)}" data-d="acceptForSession">Always</button><span class="grow"></span><button class="btn danger" data-req="${esc(q.id)}" data-d="decline">Decline</button></div>`;
}
function optionHTML(label, description, action, multi = false) {
  const recommended = /\s*\(Recommended\)\s*$/i.test(label);
  const title = label.replace(/\s*\(Recommended\)\s*$/i, "");
  const roleAttr = action === "data-pick" ? (multi ? ' role="checkbox" aria-checked="false" aria-pressed="false"' : ' aria-pressed="false"') : "";
  const mark = multi ? `<span class="choice-mark" aria-hidden="true">${I.check}</span>` : '<span class="choice-mark" aria-hidden="true"></span>';
  const titleHTML = typeof renderPreviewInline === "function" ? renderPreviewInline(title) : esc(title);
  const descHTML = description ? (typeof renderPreviewInline === "function" ? renderPreviewInline(description) : esc(description)) : "";
  return `<button type="button" class="opt${multi ? " multi" : ""}" ${action}="${esc(label)}"${roleAttr}>${mark}<span class="choice-text"><span class="choice-title">${titleHTML}</span>${descHTML ? `<span class="choice-desc">${descHTML}</span>` : ""}</span>${recommended ? '<span class="recommended">Recommended</span>' : ""}</button>`;
}
function answerFieldHTML(key, secret = false) {
  return `<div class="answer-field"><label for="answer-${esc(key)}">Your Answer</label><div class="answer-entry"><input id="answer-${esc(key)}" data-other data-answer-key="${esc(key)}" placeholder="Write Your Answer" type="${secret ? 'password' : 'text'}" enterkeyhint="done">${Native?.startVoice && !secret ? `<button type="button" class="icon-btn answer-mic" data-answer-voice="${esc(key)}" aria-label="Record Answer">${$('voice').innerHTML}</button>` : ''}</div></div>`;
}
function answerKey(card, question) { return JSON.stringify([S.provider,S.sid,S.id,card,question]); }
function answerInput(key) { return [...$('dockcards').querySelectorAll('[data-answer-key]')].find(el => el.dataset.answerKey === key); }
const answerDrafts = new Map();
function rememberAnswers() {
  for (const qq of $("dockcards").querySelectorAll(".qq[data-question-key]")) {
    const key = qq.dataset.questionKey;
    const inputEl = qq.querySelector("[data-other]");
    let values;
    if (qq.dataset.multi === "1") {
      try { values = JSON.parse(qq.dataset.values || "[]"); } catch { values = []; }
    }
    answerDrafts.set(key, { text: inputEl ? inputEl.value : "", value: qq.dataset.value || "", values });
  }
  while (answerDrafts.size > 100) answerDrafts.delete(answerDrafts.keys().next().value);
}
let lastCards = "";
function renderCards() {
  const m = S.meta || {};
  let h = "";
  for (const q of m.requests || []) {
    const key = "r:" + q.id;
    const hasOptions = Array.isArray(q.options) && q.options.length > 0;
    const isPlan = q.kind === "plan" || q.method === "x.ai/exit_plan_mode" || q.method === "_x.ai/exit_plan_mode";
    if (q.kind === "command" || q.kind === "file" || isPlan || (q.kind !== "question" && hasOptions)) {
      const [cmd, ...why] = (q.body || "").split("\n\n");
      // A file request refers to the newest edit in the turn; show its diff.
      const edit = q.kind === "file" ? [...((S.turns[S.turns.length - 1] || {}).items || [])].reverse().find((i) => i && i.k === "file") : null;
      const files = edit ? (edit.title || "").split("\n").filter(Boolean).map((f) => base(stepFilePath(f))).join(", ") : "";
      const pInline = (v) => (typeof renderPreviewInline === "function" ? renderPreviewInline(v) : esc(v));
      const detail = q.kind === "command"
        ? `${cmd ? `<pre>${esc(cmd)}</pre>` : ""}${why.length ? `<div class="why">${pInline(why.join("\n\n"))}</div>` : ""}`
        : q.kind === "file"
          ? `${q.body ? `<div class="why">${pInline(q.body)}</div>` : ""}${edit ? `<pre>${diffLines(edit.body || "")}</pre>` : ""}`
          : isPlan
            ? (q.body ? `<div class="plan-preview md">${md(q.body)}</div>` : "")
            : (q.body ? `<pre>${esc(q.body)}</pre>` : "");
      const body = detail + permissionButtonsHTML(q, isPlan);
      const defaultTitle = q.kind === "command" ? "Run Command" : q.kind === "file" ? "Apply Changes" + (files ? " To " + files : "") : isPlan ? "Review Plan" : "Permission Required";
      const title = q.kind === "command" || q.kind === "file" ? (hasOptions && q.title ? q.title : defaultTitle) : (q.title || defaultTitle);
      const sub = q.kind === "command" ? firstLine(cmd) : q.kind === "file" ? files : isPlan ? (q.title || "Review Plan") : firstLine(q.body || title);
      h += cardHTML(key, title, sub, body);
    } else if (q.kind === "question") {
      const body = (q.questions || []).map((x, index) => {
        const qKey = answerKey(key, x.id);
        const options = Array.isArray(x.options) ? x.options : [];
        const multi = !!x.multiSelect && options.length > 0;
        const showInput = !!(x.freeText || x.other || !options.length);
        return `<section class="qq" data-q="${esc(x.id)}" data-question-key="${esc(qKey)}"${multi ? ' data-multi="1"' : ""} aria-label="${esc(x.header || "Question " + (index + 1))}">${x.header ? `<div class="q-h">${esc(x.header)}</div>` : ""}<div class="q md">${md(x.question || "")}</div>` +
          (options.length ? `<div class="opts">${options.map((o, i) => { const optLabel = typeof o === "string" ? o : (o?.label || o?.name || String(o ?? "")); const optDesc = (typeof o === "object" && o?.description) || x.descriptions?.[i]; return optionHTML(optLabel, optDesc, "data-pick", multi); }).join("")}</div>` : "") +
          (showInput ? answerFieldHTML(qKey, x.secret) : "") + "</section>";
      }).join("") +
        `<div class="btns"><button class="btn primary" data-answer="${esc(q.id)}">Send Answer</button></div>`;
      h += cardHTML(key, q.title || "Your Input", (q.questions || [])[0]?.question || q.title || "Your Input", body);
    } else {
      h += cardHTML(key, q.title || "Request", "", `<div class="why">Answer This One On The Computer</div><pre>${esc(q.body || "")}</pre>`);
    }
  }
  const ask = pendingAsk();
  if (ask) {
    const body = ask.item.asks.map((a, index) => {
      const qKey = answerKey("a:" + ask.key, index);
      return `<section class="qq" data-async="${index}" data-question-key="${esc(qKey)}" data-title="${esc(a.title)}"><div class="q md">${md(a.title)}</div><div class="opts">${(a.options || []).map((o, i) => optionHTML(o, a.descriptions?.[i], "data-pick")).join("")}</div>${answerFieldHTML(qKey)}</section>`;
    }).join("") + '<div class="btns"><button class="btn primary" data-async-answer="1">Send Answer</button></div>';
    h += cardHTML("a:" + ask.key, "Your Input", ask.item.asks[0].title, body);
  }
  // Re-rendering would wipe a half-typed answer, so skip identical markup.
  if (h === lastCards) return;
  const place = !S.stick && feed?.getBoundingClientRect ? captureReadingPlace(feed) : null;
  rememberAnswers();
  // The recording strip has one owner even when a question card is replaced.
  $("composer")?.prepend?.($("voice-panel"));
  lastCards = h;
  $("dockcards").innerHTML = h;
  for (const qq of $("dockcards").querySelectorAll(".qq[data-question-key]")) {
    const key = qq.dataset.questionKey;
    const draft = answerDrafts.get(key);
    const inputEl = qq.querySelector("[data-other]");
    if (inputEl) {
      const voice = store.get(voiceDraftKey(S.sid, S.id, S.provider, key), null);
      inputEl.value = draft?.text ?? voice?.text ?? "";
    }
    if (qq.dataset.multi === "1" && Array.isArray(draft?.values) && draft.values.length) {
      const chosen = new Set(draft.values);
      qq.dataset.values = JSON.stringify(draft.values);
      for (const button of qq.querySelectorAll("[data-pick]")) {
        const on = chosen.has(button.dataset.pick);
        button.classList.toggle("on", on);
        button.setAttribute("aria-pressed", String(on));
        button.setAttribute("aria-checked", String(on));
      }
    } else if (draft?.value) {
      qq.dataset.value = draft.value;
      for (const button of qq.querySelectorAll("[data-pick]")) {
        const on = button.dataset.pick === draft.value;
        button.classList.toggle("on", on);
        button.setAttribute("aria-pressed", String(on));
      }
    }
  }
  renderVoice();
  if (place) restoreReadingPlace(feed, place);
  else if (S.stick && feed) feed.scrollTop = feed.scrollHeight;
}
$("dockcards").addEventListener("click", async (e) => {
  const t = e.target;
  const mic = t.closest('[data-answer-voice]');
  if (mic) { startVoice(mic.dataset.answerVoice); return; }
  const mn = t.closest("[data-min]");
  if (mn) {
    const k = mn.dataset.min;
    if (S.minCards.has(k)) S.minCards.delete(k); else S.minCards.add(k);
    renderCards();
    return;
  }
  const say = t.closest("[data-say]");
  if (say) { sendText(say.dataset.say); return; }
  if (t.closest("[data-sayother]")) { const v = $("ask-other").value.trim(); if (v) sendText(v); return; }
  const pick = t.closest("[data-pick]");
  if (pick) {
    const qq = pick.closest(".qq");
    if (qq.dataset.multi === "1") {
      const on = !pick.classList.contains("on");
      pick.classList.toggle("on", on);
      pick.setAttribute("aria-pressed", String(on));
      pick.setAttribute("aria-checked", String(on));
      const values = [...qq.querySelectorAll(".opt.on")].map((b) => b.dataset.pick);
      qq.dataset.values = JSON.stringify(values);
    } else {
      for (const b of qq.querySelectorAll(".opt")) { b.classList.toggle("on", b === pick); b.setAttribute("aria-pressed", String(b === pick)); }
      qq.dataset.value = pick.dataset.pick;
    }
    rememberAnswers();
    return;
  }
  if(t.closest('[data-async-answer]')) {
    if (voiceState.phase !== 'idle') return;
    const ask=pendingAsk();if(!ask?.item.id)return;
    const answers=[];
    for(const question of t.closest('.card').querySelectorAll('.qq')) {
      const value=question.querySelector('[data-other]').value.trim()||question.dataset.value;
      if(!value){toast('Answer Each Question');question.querySelector('[data-other]').focus();return;}
      answers.push({index:Number(question.dataset.async),question:question.dataset.title,answer:value});
    }
    const button=t.closest('[data-async-answer]');button.disabled=true;
    await sendText(asyncQuestionReply(ask.item.id,answers),{questionReply:true});
    if(button.isConnected)button.disabled=false;return;
  }
  const card = t.closest(".card");
  const q = card && ((S.meta && S.meta.requests) || []).find((r) => "r:" + r.id === card.dataset.card);
  if (!q) return;
  const dec = t.closest("[data-d]");
  if (dec) {
    buzz();
    card.style.opacity = 0.5;
    const payload = { op: "approve", provider: S.provider, id: S.id, reqId: q.id, method: q.method, decision: dec.dataset.d };
    if (dec.dataset.opt) payload.optionId = dec.dataset.opt;
    const a = await conn().call(payload);
    if (!a.ok) { card.style.opacity = 1; toast(nice(a.msg)); } else toast(dec.dataset.d === "decline" ? "Declined" : "Approved");
    return;
  }
  if (t.closest("[data-answer]")) {
    if (voiceState.phase !== 'idle') return;
    const answers = {};
    for (const el of card.querySelectorAll(".qq")) {
      const other = el.querySelector("[data-other]");
      const typed = other ? other.value.trim() : "";
      if (el.dataset.multi === "1") {
        let picked = [];
        try { picked = JSON.parse(el.dataset.values || "[]"); } catch {}
        if (!Array.isArray(picked)) picked = [];
        if (typed && !picked.includes(typed)) picked = [...picked, typed];
        answers[el.dataset.q] = picked;
      } else {
        const v = typed || el.dataset.value;
        answers[el.dataset.q] = v ? [v] : [];
      }
    }
    buzz();
    card.style.opacity = 0.5;
    const a = await conn().call({ op: "answer", provider: S.provider, id: S.id, reqId: q.id, answers });
    if (!a.ok) { card.style.opacity = 1; toast(nice(a.msg)); } else toast("Answer Sent");
  }
});
$("dockcards").addEventListener("keydown", (e) => {
  if (e.key === "Enter" && e.target.id === "ask-other") { e.preventDefault(); const v = e.target.value.trim(); if (v) sendText(v); }
});

// --------------------------------------------------------------- composer --

// Permission modes, as the desktop app presents them.
const PERMS = [
  { id: "default", icon: I.shield, name: "Default", short: "Default", d: "Sandboxed, asks to go further", set: { approvalPolicy: "on-request", sandbox: "workspaceWrite", reviewer: "user" } },
  { id: "auto", icon: I.shieldok, name: "Auto Review", short: "Auto Review", d: "A reviewer agent decides requests", set: { approvalPolicy: "on-request", sandbox: "workspaceWrite", reviewer: "auto_review" } },
  { id: "read", icon: I.lock, name: "Read Only", short: "Read Only", d: "Asks before edits and commands", set: { approvalPolicy: "on-request", sandbox: "readOnly", reviewer: "user" } },
  { id: "full", icon: I.rocket, name: "Full Access", short: "Full Access", d: "No sandbox, never asks", set: { approvalPolicy: "never", sandbox: "dangerFullAccess", reviewer: "user" } },
];
const CLAUDE_PERMS = [
 {id:'default',icon:I.shield,name:'Default',set:{permissionMode:'default'}},
 {id:'acceptEdits',icon:I.edit,name:'Accept Edits',set:{permissionMode:'acceptEdits'}},
 {id:'plan',icon:I.lock,name:'Plan Mode',set:{permissionMode:'plan'}},
 {id:'auto',icon:I.shieldok,name:'Auto Review',set:{permissionMode:'auto'}},
 {id:'bypassPermissions',icon:I.rocket,name:'Full Access',set:{permissionMode:'bypassPermissions'},warn:true}
];
const ANTIGRAVITY_PERMS = [
  { id: "default", icon: I.shield, name: "Default", short: "Default", d: "Asks Before Edits And Commands", set: { permissionMode: "default" } },
  { id: "accept-edits", icon: I.edit, name: "Accept Edits", short: "Accept Edits", d: "Approves File Edits Automatically", set: { permissionMode: "accept-edits" } },
  { id: "auto", icon: I.shieldok, name: "Auto", short: "Auto", d: "Runs Approved Actions Automatically", set: { permissionMode: "auto" }, warn: true },
  { id: "plan", icon: I.lock, name: "Plan", short: "Plan", d: "Plans Without Making Edits", set: { permissionMode: "plan" } },
  { id: "full-access", icon: I.rocket, name: "Turbo", short: "Turbo", d: "Auto-Approves All Edits And Commands", set: { permissionMode: "full-access" }, warn: true, optIn: true },
];
const GROK_PERMS = [
  { id: "default", icon: I.shield, name: "Default", short: "Default", d: "Asks Before Edits And Commands", set: { permissionMode: "default" } },
  { id: "acceptEdits", icon: I.edit, name: "Accept Edits", short: "Accept Edits", d: "Approves File Edits Automatically", set: { permissionMode: "acceptEdits" } },
  { id: "auto", icon: I.shieldok, name: "Auto", short: "Auto", d: "Runs Approved Actions Automatically", set: { permissionMode: "auto" }, warn: true },
  { id: "plan", icon: I.lock, name: "Plan", short: "Plan", d: "Plans Without Making Edits", set: { permissionMode: "plan" } },
  { id: "bypassPermissions", icon: I.rocket, name: "Full Access", short: "Full Access", d: "Skips All Permission Prompts", set: { permissionMode: "bypassPermissions" }, warn: true, optIn: true },
];
function antigravityPermsFor(meta = S.meta, modelsResp = conn()?.models) {
  const modes = Array.isArray(meta?.modes) ? meta.modes : Array.isArray(modelsResp?.modes) ? modelsResp.modes : null;
  const modeIds = modes ? new Set(modes.map((x) => (typeof x === "string" ? x : x?.id)).filter(Boolean)) : null;
  const explicitlyDisabled = meta ? (meta.allowFullAccess === false && modelsResp?.allowFullAccess === false) : (modelsResp?.allowFullAccess === false);
  const allowFull = !explicitlyDisabled || Boolean(modeIds?.has("full-access") || meta?.permissionMode === "full-access");
  return ANTIGRAVITY_PERMS.filter((p) => !p.optIn || allowFull).map((p) => {
    const live = modes?.find((x) => x && typeof x === "object" && x.id === p.id);
    return live?.description ? { ...p, d: live.description } : p;
  });
}
function grokPermsFor(meta = S.meta, modelsResp = conn()?.models) {
  const modes = Array.isArray(meta?.modes) ? meta.modes : Array.isArray(modelsResp?.modes) ? modelsResp.modes : null;
  const modeIds = modes ? new Set(modes.map((x) => (typeof x === "string" ? x : x?.id)).filter(Boolean)) : null;
  const allowFull = Boolean(meta?.allowFullAccess || modelsResp?.allowFullAccess || modeIds?.has("bypassPermissions") || meta?.permissionMode === "bypassPermissions");
  return GROK_PERMS.filter((p) => !p.optIn || allowFull).map((p) => {
    const live = modes?.find((x) => x && typeof x === "object" && x.id === p.id);
    return live?.description ? { ...p, d: live.description } : p;
  });
}
function permOf(m) {
  if (S.provider === "claude") return CLAUDE_PERMS.find((p) => p.id === (m?.permissionMode || "default")) || CLAUDE_PERMS[0];
  if (S.provider === "antigravity") {
    const list = antigravityPermsFor(m);
    const mode = m?.permissionMode || "default";
    return list.find((p) => p.id === mode) || ANTIGRAVITY_PERMS.find((p) => p.id === mode) || list[0];
  }
  if (S.provider === "grok") {
    const list = grokPermsFor(m);
    const mode = m?.permissionMode || "default";
    return list.find((p) => p.id === mode) || GROK_PERMS.find((p) => p.id === mode) || list[0];
  }
  if (!m || !m.approval) return null;
  if (m.approval === "never" && m.sandbox === "dangerFullAccess") return PERMS[3];
  if (m.reviewer === "auto_review") return PERMS[1];
  if (m.sandbox === "readOnly") return PERMS[2];
  if (m.sandbox === "workspaceWrite") return PERMS[0];
  return { id: "custom", icon: I.gear, name: "Custom", short: "Custom", d: `${m.approval}, ${m.sandbox || "default sandbox"}` };
}
function shortModel(slug) {
  const raw = String(slug || "").trim().replace(/\[\d+[km]\]/gi, "").replace(/-\d{8}(?=-|$)/g, "");
  if (/^gpt-oss\b/i.test(raw)) {
    return raw.replace(/-/g, " ").replace(/\b(gpt|oss)\b/gi, (s) => s.toUpperCase()).replace(/\b(\d+)b\b/gi, "$1B").replace(/\b[a-z]/g, (c) => c.toUpperCase());
  }
  if (/^grok-/i.test(raw)) {
    return raw.replace(/-build-(fast|mini|pro)\b/gi, "-$1").replace(/\b(\d+)-(\d+)(?=-|$)/g, "$1.$2").replace(/-/g, " ").replace(/\b[a-z]/g, (c) => c.toUpperCase());
  }
  return raw.replace(/^(gpt-|claude-)/i, "").replace(/(^|-)(\d+)-(\d+)(?=-|$)/g, "$1$2.$3").replace(/-/g, " ").replace(/\b[a-z]/g, (c) => c.toUpperCase());
}
function findModel(slug, models) {
  if (!slug || !Array.isArray(models) || !models.length) return undefined;
  return models.find((x) => x.slug === slug) || models.find((x) => x.slug !== "default" && x.resolved === slug) || models.find((x) => x.resolved === slug);
}
function modelDisplayName(slug, models = conn()?.models?.models) {
  if (!slug) return "Model";
  const mm = findModel(slug, models);
  if (mm && (mm.slug !== "default" || slug === "default")) {
    if (typeof sessionModelLabel === "function") return sessionModelLabel(mm);
    const name = String(mm.name || "").trim(), resolved = mm.resolved || mm.slug || slug;
    const rawSlugName = !!name && name === name.toLowerCase() && (name === mm.slug || name === mm.resolved);
    if (rawSlugName) return shortModel(mm.slug === "default" ? mm.slug : resolved);
    const alias = !!(mm.resolved && mm.resolved !== mm.slug);
    return alias && !/\d/.test(name) && /\d/.test(resolved) && mm.slug !== "default" ? shortModel(resolved) : name || shortModel(resolved);
  }
  return shortModel(slug);
}
const EFFORT_RANK = { minimal: 0, low: 1, medium: 2, high: 3, xhigh: 4, max: 5, ultra: 6, persistent: 7 };
function sortEffortsAscending(list) {
  const seen = new Set(), items = [];
  for (const raw of list || []) {
    const value = String(raw || "").trim().toLowerCase();
    if (!value || seen.has(value)) continue;
    seen.add(value);
    items.push({ value, rank: Object.prototype.hasOwnProperty.call(EFFORT_RANK, value) ? EFFORT_RANK[value] : 999, idx: items.length });
  }
  items.sort((a, b) => a.rank - b.rank || a.idx - b.idx);
  return items.map((x) => x.value);
}
function effortName(e) {
  const key = String(e || "").trim().toLowerCase();
  if (!key) return "Default";
  return { minimal: "Minimal", low: "Low", medium: "Medium", high: "High", xhigh: "Extra High", max: "Max", ultra: "Ultra", persistent: "Persistent" }[key] || cap(key);
}
function cap(s) { return String(s).replace(/(^|[\s-])\w/g, (c) => c.toUpperCase()); }
function providerEfforts(mm, provider = S.provider) {
  if (provider === "antigravity") {
    const baseEfforts = sortEffortsAscending(mm ? (mm.efforts || []) : ["low", "medium", "high", "xhigh"]);
    return baseEfforts.length ? ["", ...baseEfforts] : [];
  }
  if (provider === "grok") {
    const baseEfforts = sortEffortsAscending(mm ? (mm.efforts || []) : ["minimal", "low", "medium", "high", "xhigh"]);
    return baseEfforts.length ? ["", ...baseEfforts] : [];
  }
  return sortEffortsAscending(mm ? (mm.efforts || []) : ["low", "medium", "high", "xhigh", "max", "ultra", "persistent"]);
}
function effectiveEfforts(efforts, effortVal, hasDefaultEffort) {
  const list = Array.isArray(efforts) ? efforts : [];
  const val = String(effortVal || "").trim().toLowerCase();
  if (!val || !list.length || list.includes(val)) return list;
  return hasDefaultEffort ? ["", ...sortEffortsAscending([...list, val])] : sortEffortsAscending([...list, val]);
}

const input = $("input");
const slashState = { open: false, items: [], index: 0 };
function slashQuery(value, caret) {
  const text = String(value || "");
  const pos = typeof caret === "number" ? Math.max(0, Math.min(text.length, caret)) : text.length;
  if (!text.startsWith("/")) return null;
  const prefix = text.slice(0, pos);
  if (/\s/.test(prefix)) return null;
  return prefix.slice(1).toLowerCase();
}
function filterSlashCommands(commands, query) {
  if (!Array.isArray(commands) || !commands.length || query == null) return [];
  const q = String(query).toLowerCase();
  const starts = [], contains = [];
  for (const cmd of commands) {
    if (!cmd || !cmd.name) continue;
    const name = String(cmd.name).replace(/^\/+/, "");
    const low = name.toLowerCase(), desc = String(cmd.description || "").toLowerCase();
    if (!q || low.startsWith(q)) starts.push({ ...cmd, name });
    else if (low.includes(q) || desc.includes(q)) contains.push({ ...cmd, name });
  }
  return [...starts, ...contains].slice(0, 20);
}
function applySlashCommand(value, caret, name) {
  const text = String(value || "");
  const pos = typeof caret === "number" ? Math.max(0, Math.min(text.length, caret)) : text.length;
  const tokenEnd = (() => {
    const rest = text.slice(pos).match(/^\S*/);
    return pos + (rest ? rest[0].length : 0);
  })();
  const clean = String(name || "").replace(/^\/+/, "");
  const after = text.slice(tokenEnd);
  const inserted = "/" + clean + (after.startsWith(" ") ? "" : " ");
  return { value: inserted + after, caret: ("/" + clean + " ").length };
}
function closeSlashMenu() {
  slashState.open = false; slashState.items = []; slashState.index = 0;
  const menu = $("slash-menu");
  if (menu) { menu.classList.add("hidden"); menu.innerHTML = ""; }
  input?.setAttribute?.("aria-expanded", "false");
  input?.removeAttribute?.("aria-activedescendant");
}
function paintSlashActive() {
  const menu = $("slash-menu");
  if (!menu) return;
  const buttons = [...menu.querySelectorAll("[data-slash-cmd]")];
  buttons.forEach((b, i) => {
    const on = i === slashState.index;
    b.classList.toggle("active", on);
    b.setAttribute("aria-selected", String(on));
  });
  const active = buttons[slashState.index];
  if (active) {
    input?.setAttribute?.("aria-activedescendant", active.id);
    active.scrollIntoView?.({ block: "nearest" });
  }
}
function renderSlashMenu() {
  const menu = $("slash-menu");
  if (!menu || S.sheet || voiceState?.phase !== "idle") { closeSlashMenu(); return; }
  const q = slashQuery(input.value, input.selectionStart);
  const items = filterSlashCommands(S.meta?.commands, q);
  if (!items.length) { closeSlashMenu(); return; }
  slashState.open = true;
  slashState.items = items;
  if (slashState.index >= items.length) slashState.index = 0;
  menu.innerHTML = items.map((cmd, i) => `<button type="button" role="option" id="slash-opt-${i}" class="slash-item${i === slashState.index ? " active" : ""}" aria-selected="${i === slashState.index}" data-slash-cmd="${esc(cmd.name)}"><span class="slash-item-head"><span class="slash-name">/${esc(cmd.name)}</span>${cmd.inputHint ? `<span class="slash-hint">${esc(cmd.inputHint)}</span>` : ""}</span>${cmd.description ? `<span class="slash-desc">${esc(cmd.description)}</span>` : ""}</button>`).join("");
  menu.classList.remove("hidden");
  input?.setAttribute?.("aria-controls", "slash-menu");
  input?.setAttribute?.("aria-expanded", "true");
  paintSlashActive();
}
function pickSlashCommand(name) {
  const next = applySlashCommand(input.value, input.selectionStart, name);
  input.value = next.value;
  input.focus?.({ preventScroll: true });
  input.setSelectionRange?.(next.caret, next.caret);
  autosize();
  closeSlashMenu();
}
function renderComposer() {
  const m = S.meta || {};
  const running = !!m.running;
  $("voice").classList.toggle("hidden", !Native || !Native.startVoice);
  $("stop").classList.toggle("hidden", !running);
  const sendBtn = $("send");
  sendBtn.classList.toggle("steer", running && !m.exec);
  sendBtn.setAttribute("aria-label", running ? (m.exec || S.provider === "claude" ? "Queue" : "Steer") : "Send");
  input.placeholder = running ? (m.exec || S.provider === "claude" ? "Queue A Follow-Up" : "Steer") : "Message " + providerShortName(S.provider);
  const p = permOf(m);
  const pc = $("perm-chip");
  pc.innerHTML = p ? p.icon : I.shield;
  pc.className = "tool-chip icon" + (p && (p.warn || p.id === "full" || p.id === "bypassPermissions") ? " warn" : "");
  pc.setAttribute("aria-label", (S.provider === "antigravity" || S.provider === "grok" ? "Execution Mode: " : "Permissions: ") + (p ? p.name : "Unknown"));
  const models = conn()?.models?.models || [];
  const mm = findModel(m.model, models);
  const modelText = m.model ? modelDisplayName(m.model, models) : "Model";
  const mc = $("model-chip");
  mc.innerHTML = `<b>${esc(modelText)}</b>${I.down}`;
  mc.title = modelText;
  const hasDefaultEffort = S.provider === "antigravity" || S.provider === "grok";
  const effortVal = String(m.effort || "").trim().toLowerCase();
  const efforts = effectiveEfforts(providerEfforts(mm, S.provider), effortVal, hasDefaultEffort);
  const lvl = efforts.length ? Math.max(0, efforts.indexOf(effortVal)) : 0;
  $("effort-btn").innerHTML = gauge(efforts.length > 1 ? lvl / (efforts.length - 1) : 0);
  if (typeof renderChangesChip === "function") renderChangesChip();
  $("effort-btn").setAttribute("aria-label", "Intelligence: " + (effortVal ? effortName(effortVal) : hasDefaultEffort ? "Default" : "Unknown"));
  if (!mm && conn() && !conn().models?.models?.length && !conn().models?.error) conn().send({ op: "models" });
}
function autosize() { input.style.height = "auto"; input.style.height = Math.min(input.scrollHeight, innerHeight * 0.38) + "px"; }
input.addEventListener("input", () => { autosize(); renderSlashMenu(); });
input.addEventListener("blur", () => closeSlashMenu());
input.addEventListener("keydown", (e) => {
  if (slashState.open && slashState.items.length) {
    if (e.key === "ArrowDown") { e.preventDefault(); slashState.index = (slashState.index + 1) % slashState.items.length; paintSlashActive(); return; }
    if (e.key === "ArrowUp") { e.preventDefault(); slashState.index = (slashState.index - 1 + slashState.items.length) % slashState.items.length; paintSlashActive(); return; }
    if (e.key === "Escape") { e.preventDefault(); e.stopPropagation(); closeSlashMenu(); return; }
    if ((e.key === "Enter" && !e.shiftKey) || e.key === "Tab") { e.preventDefault(); pickSlashCommand(slashState.items[slashState.index].name); return; }
  }
  if (e.key === "Enter" && !e.shiftKey && matchMedia("(pointer: fine)").matches) { e.preventDefault(); $("composer").requestSubmit(); }
});
$("slash-menu")?.addEventListener("mousedown", (e) => { if (e.target.closest("[data-slash-cmd]")) e.preventDefault(); });
$("slash-menu")?.addEventListener("click", (e) => {
  const item = e.target.closest("[data-slash-cmd]");
  if (item) pickSlashCommand(item.dataset.slashCmd);
});
$("composer").addEventListener("submit", (e) => { e.preventDefault(); closeSlashMenu(); if (voiceState.phase === "idle") sendText(input.value.trim()); });
$("perm-chip").onclick = () => openSheet("perms");
$("model-chip").onclick = () => openSheet("model");
$("effort-btn").onclick = () => openSheet("effort");
$("t-ring").onclick = () => openSheet("context");

// Audio stays on the phone until Transcribe is pressed. The transcript is a
// draft in the composer, never a message sent automatically to Codex.
const voiceState = { phase: "idle", id: "", target:"", server: null, base: "", native:false, error:"", levels: Array(24).fill(0.08) };
let voicePageReady = false;
const cancelledVoices = new Set();
const dismissedVoiceReturnId = new Set();
let restoringVoiceSession = false;
function voiceDraftKey(server = S.sid, thread = S.id, provider = S.provider, target = "") { return "voice-draft:" + provider + ":" + server + ":" + thread + (target ? ":answer:" + target : ""); }
function voiceInput() { return voiceState.target ? answerInput(voiceState.target) : input; }
function currentVoiceDraftKey() { return voiceDraftKey(S.sid,S.id,S.provider,voiceState.target); }
function keepVoiceDraft(event) {
  if (!S.id) return;
  const field=voiceInput(); if (!field || (event && event.target !== field)) return;
  const key = currentVoiceDraftKey(), previous = store.get(key, null);
  if (!voiceState.target || voiceState.phase !== "idle" || (previous && event?.type === "input")) store.set(key, { id:previous?.id || "", text:field.value });
  if (voiceState.id && Native?.updateVoiceDraft) Native.updateVoiceDraft(voiceState.id, field.value);
}
input.addEventListener("input", e => {
  if (!voiceState.target) {keepVoiceDraft(e);return;}
  const key=voiceDraftKey(), previous=store.get(key,null);
  store.set(key,{id:previous?.id || voiceState.id,text:input.value});
});
$('dockcards').addEventListener('input', e => {
  if (!e.target.matches('[data-other]')) return;
  rememberAnswers();
  const key=voiceDraftKey(S.sid,S.id,S.provider,e.target.dataset.answerKey), previous=store.get(key,null);
  if (previous) store.set(key,{id:previous.id,text:e.target.value});
  keepVoiceDraft(e);
});
window.restoreVoiceSession = () => {
  if (!voicePageReady || !Native?.getVoiceSession || document.hidden) return;
  let state;
  try { state = JSON.parse(Native.getVoiceSession()); } catch { return; }
  if (!state.id) {
    if (voiceState.native && voiceState.phase !== "idle") { voiceState.phase="idle";voiceState.id="";voiceState.target="";renderVoice(); }
    return;
  }
  const terminal = ["transcript","error","cancelled"].includes(state.phase);
  if (state.phase === "cancelled" || cancelledVoices.has(state.id)) {
    if (voiceState.id === state.id) {voiceState.phase="idle";voiceState.id="";voiceState.target="";renderVoice();}
    if (terminal) Native.acknowledgeVoice(state.id);
    return;
  }
  const server = S.servers.find(s => s.id === state.server);
  if (!server) {
    Native.cancelVoiceSession?.(state.id); Native.acknowledgeVoice(state.id);
    voiceState.phase="idle";voiceState.id="";voiceState.target="";renderVoice();return;
  }
  const inVoiceThread = !state.thread || (S.view === "thread" && S.sid === state.server && S.id === state.thread && S.provider === state.provider);
  // Never change the chat underneath Live Screen.
  if (!inVoiceThread && (S.covered || dismissedVoiceReturnId.has(state.id))) return;
  if (!inVoiceThread) {
    voiceState.phase="idle";voiceState.id="";
    restoringVoiceSession = true;
    try {
      if (S.provider !== state.provider) selectProvider(state.provider, false);
      openThread(state.server, state.thread, false);
      history.replaceState({view:"thread",sid:state.server,id:state.thread,provider:state.provider}, "");
    } finally {
      restoringVoiceSession = false;
    }
  }
  const changed = voiceState.id !== state.id;
  voiceState.id=state.id;voiceState.target=store.get('voice-target:'+state.id,'');voiceState.server=server;voiceState.base=state.base;voiceState.native=true;
  voiceState.phase=terminal ? (state.retryable ? 'retry' : 'transcribing') : state.phase;
  if (changed) {
    const cached = store.get(currentVoiceDraftKey(), null), field=voiceInput();
    if (field && !field.value) field.value = cached?.text ?? state.draft ?? "";
    voiceState.levels=Array(24).fill(0.08);
  }
  if (Array.isArray(state.levels) && state.levels.length) {
    voiceState.levels=Array(24).fill(0.08).concat(state.levels.map(v=>Math.max(0.08,Math.min(1,Math.sqrt(v)*2.4)))).slice(-24);
  }
  $("voice-wave").innerHTML=voiceState.levels.map(v=>`<span style="transform:scaleY(${v})"></span>`).join("");
  const seconds=Math.floor(state.seconds || 0);$("voice-time").textContent=`${Math.floor(seconds/60)}:${String(seconds%60).padStart(2,"0")}`;
  renderVoice();autosize();
  if (terminal) window.onVoiceEvent({...state,type:state.phase});
};
function renderVoice() {
  const active = voiceState.phase !== "idle";
  const field=voiceState.target && answerInput(voiceState.target);
  const panel=$('voice-panel');
  const owner=active && field ? field.closest('.answer-field') : $('composer');
  if (panel.parentElement !== owner) owner.prepend(panel);
  panel.classList.toggle('answer-recording',!!field && active);
  $("voice-panel").classList.toggle("hidden", !active);
  input.classList.remove("hidden");
  $("composer").querySelector(".tools").classList.remove("hidden");
  const busy = voiceState.phase === 'transcribing' || voiceState.phase === 'preparing';
  $("voice").disabled = busy || voiceState.phase==='retry' || (active && !!voiceState.target);
  $("voice").classList.toggle("voice-active", active && !voiceState.target);
  $("voice").setAttribute("aria-pressed", String(active && !voiceState.target));
  for (const button of $('dockcards').querySelectorAll('[data-answer-voice]')) {
    const own=active && button.dataset.answerVoice===voiceState.target;
    button.disabled=busy || voiceState.phase==='retry' || (active && !own);
    button.classList.toggle('voice-active',own);
    button.setAttribute('aria-pressed',String(own));
    button.setAttribute('aria-label',own && voiceState.phase==='recording' ? 'Stop And Transcribe Answer' : 'Record Answer');
  }
  for (const button of $('dockcards').querySelectorAll('[data-answer], [data-async-answer]')) button.disabled=active;
  $("voice").setAttribute("aria-label", voiceState.phase === "recording" ? "Stop And Transcribe" : active ? "Transcribing Voice" : "Record Voice");
  $("send").disabled = active;
  $("voice-label").textContent = voiceState.phase === 'retry' ? 'Recording Saved' : voiceState.phase === "recording" ? "Listening" : voiceState.phase === "transcribing" ? "Transcribing" : "Starting";
  $('voice-retry').classList.toggle('hidden',voiceState.phase!=='retry');
  $('voice-wave').classList.toggle('hidden',voiceState.phase==='retry');
  $('voice-cancel').setAttribute('aria-label',voiceState.phase==='retry' ? 'Discard Saved Recording' : 'Cancel Recording');
  $("voice-wave").classList.toggle("transcribing", voiceState.phase === "transcribing");
  $("voice-spinner").classList.toggle("hidden", voiceState.phase !== "transcribing");
}
function cancelVoice() {
  if (voiceState.phase === "idle") return;
  const cancelledId = voiceState.id;
  cancelledVoices.add(cancelledId);
  dismissedVoiceReturnId.delete(cancelledId);
  while (cancelledVoices.size > 32) cancelledVoices.delete(cancelledVoices.values().next().value);
  keepVoiceDraft();
  voiceState.phase = "idle"; voiceState.id = ""; voiceState.target="";
  if (Native?.cancelVoiceSession) Native.cancelVoiceSession(cancelledId);
  else if (Native?.cancelVoice) Native.cancelVoice();
  renderVoice();
}
async function speechCapability(c) {
  if (c.speech && Date.now() - c.speechAt < (c.speech.available ? 30000 : 2000)) return c.speech;
  try {
    const r = await fetch(c.base + "/transcribe", { headers: { Authorization: "Bearer " + c.s.token }, signal: AbortSignal.timeout(5000) });
    c.speech = r.ok ? await r.json() : { available: false };
  } catch { c.speech = { available: false }; }
  c.speechAt = Date.now(); return c.speech;
}
$("voice").onclick = () => startVoice('');
async function startVoice(target = '') {
  if (voiceState.phase === "recording" && voiceState.target === target) { transcribeVoice(); return; }
  if (!Native?.startVoice || voiceState.phase !== "idle") return;
  const field=target ? answerInput(target) : input;
  if (!field || field.type === 'password') return;
  pauseChatAudio();
  voiceState.target=target;voiceState.error='';
  voiceState.id = sid(); voiceState.native=false; const request = voiceState.id;
  store.set('voice-target:'+request,target);
  if (target) {
    const key=voiceDraftKey(), previous=store.get(key,null);
    store.set(key,{id:previous?.id || request,text:input.value});
  }
  voiceState.phase = "preparing"; renderVoice();
  const c = conn();
  if (!c?.ok) {cancelVoice();toast("Connect To This Computer First");return;}
  const capability = await speechCapability(c);
  if (voiceState.id !== request) return;
  if (!capability.available) {cancelVoice();openSheet("speech",{server:c.s.id,target});return;}
  voiceState.server = c.s; voiceState.base = c.base;
  voiceState.levels.fill(0.08);
  $("voice-time").textContent = "0:00";
  $("voice-wave").innerHTML = voiceState.levels.map(() => '<span style="transform:scaleY(0.08)"></span>').join("");
  const draft=voiceInput();
  if (!draft) {cancelVoice();return;}
  buzz();
  keepVoiceDraft();
  if (Native.startVoiceSession) {
    voiceState.native=true;
    Native.startVoiceSession(request,c.s.id,c.base,S.id,S.provider,!!capability.formats?.includes("aac"),draft.value);
  }
  else if (capability.formats?.includes("aac") && Native.startVoiceCompressed) Native.startVoiceCompressed(request);
  else Native.startVoice(request);
}
$("voice-cancel").onclick = cancelVoice;
$('voice-retry').onclick=()=>{
  if(voiceState.phase!=='retry')return;
  const c=conns.get(voiceState.server?.id);
  if(!c?.ok){toast('Connect To This Computer To Retry');return;}
  dismissedVoiceReturnId.delete(voiceState.id);
  voiceState.phase='transcribing';renderVoice();
  Native?.retryVoiceSession?.(voiceState.id,c.s.id,c.base);
};
function transcribeVoice() {
  if (voiceState.phase !== "recording") return;
  voiceState.phase = "transcribing"; renderVoice();
  const current=conns.get(voiceState.server.id);
  const address=current?.ok ? current.base : voiceState.base;
  if (Native.stopVoiceSession) Native.stopVoiceSession(voiceState.id,voiceState.server.id,address);
  else Native.stopVoice(voiceState.server.id,address);
}
window.onVoiceEvent = (e) => {
  if (e.id !== voiceState.id || voiceState.phase === "idle") return;
  if (e.type === "recording" && voiceState.phase !== "transcribing") { voiceState.phase = "recording"; renderVoice(); }
  else if (e.type === "transcribing") { voiceState.phase="transcribing";renderVoice(); }
  else if (e.type === "level") {
    if (voiceState.phase !== "recording") return;
    voiceState.levels.shift(); voiceState.levels.push(Math.max(0.08, Math.min(1, Math.sqrt(e.level) * 2.4)));
    [...$("voice-wave").children].forEach((bar, i) => { bar.style.transform = `scaleY(${voiceState.levels[i]})`; });
    const sec = Math.floor(e.seconds); $("voice-time").textContent = `${Math.floor(sec / 60)}:${String(sec % 60).padStart(2, "0")}`;
  } else if (e.type === "transcript") {
    const transcript = (e.text || "").trim();
    const text = voiceState.target ? transcript.replace(/\s*[\r\n]+\s*/g, ' ') : transcript;
    const key=currentVoiceDraftKey(), cached=store.get(key,null), field=voiceInput();
    const value=cached?.id === e.id ? cached.text : [field?.value.trimEnd() ?? cached?.text ?? e.draft ?? '',text].filter(Boolean).join(' ');
    store.set(key,{id:e.id,text:value});
    if (field) field.value=value;
    if (voiceState.target) {const previous=answerDrafts.get(voiceState.target);answerDrafts.set(voiceState.target,{...previous,text:value});}
    const wasAnswer=!!voiceState.target;
    voiceState.phase = "idle"; voiceState.id = ""; voiceState.target=''; renderVoice(); autosize(); if (!document.hidden && field) field.focus();
    if (wasAnswer && !field) toast('Voice Answer Saved To Its Question');
    Native?.acknowledgeVoice?.(e.id);
    mark("voiceTranscript");
    window.lastVoiceTiming = { serverMs: e.durationMs, totalMs: e.totalMs, audioBytes:e.audioBytes, uploadBytes:e.uploadBytes };
  } else if (e.type === "error") {
    if(e.retryable && Native?.retryVoiceSession) {
      const show=voiceState.error!==e.message;voiceState.error=e.message;
      voiceState.phase='retry';renderVoice();if(show)toast(nice(e.message)+' (Recording Saved)');
    } else {
      voiceState.phase="idle";voiceState.id="";voiceState.target="";renderVoice();
      Native?.acknowledgeVoice?.(e.id);toast(nice(e.message));
    }
  }
};
window.onImageDownload = (e) => {
  if (S.sheet === "image") $("sheet").querySelector('[data-x="download"]').disabled = false;
  toast(e.message || (e.ok ? "Image Saved" : "Could Not Download Image"));
};
document.addEventListener("visibilitychange", () => {
  if (Native?.getVoiceSession) {
    if (document.hidden) keepVoiceDraft();
    else window.restoreVoiceSession();
  } else if (document.hidden && voiceState.phase !== "preparing") cancelVoice();
});

// gauge draws a speedometer whose arc and needle show the intelligence level (0..1).
function gauge(f) {
  const r = 8, c = 2 * Math.PI * r, arc = c * 0.75;
  const a = (135 + 270 * f) * Math.PI / 180;
  return `<svg class="ico" viewBox="0 0 24 24"><circle cx="12" cy="13" r="${r}" fill="none" stroke="currentColor" stroke-opacity=".3" stroke-dasharray="${arc.toFixed(2)} ${c.toFixed(2)}" transform="rotate(135 12 13)"/>` +
    `<circle class="g-on" cx="12" cy="13" r="${r}" fill="none" stroke-dasharray="${Math.max(0.01, arc * f).toFixed(2)} ${c.toFixed(2)}" transform="rotate(135 12 13)"/>` +
    `<path d="M12 13L${(12 + 5 * Math.cos(a)).toFixed(2)} ${(13 + 5 * Math.sin(a)).toFixed(2)}"/></svg>`;
}

async function sendText(text, options = {}) {
  if (voiceState.phase !== "idle") return;
  if (!S.id) return;
  const attachments=options.questionReply ? [] : S.attach;
  if (attachments.some((a) => a.uploading)) { toast("Waiting For Files To Upload"); return; }
  const images = attachments.filter(a => a.kind !== "file").map(a => a.path);
  const files = attachments.filter(a => a.kind === "file").map(a => a.path);
  if (!text && !images.length && !files.length) return;
  const external = S.meta?.mode === "external";
  if (external && S.meta?.running && !options.takeoverConfirmed) {
    openSheet("takeover", {
      computer: serverName(S.sid),
      onConfirm: () => sendText(text, { ...options, takeoverConfirmed: true }),
    });
    return;
  }
  const takeover = S.provider === "claude" ? !!options.takeoverConfirmed : (external || !!options.takeoverConfirmed);
  const sent={sid:S.sid,id:S.id,provider:S.provider,list:attachments,voiceKey:voiceDraftKey()};
  const sameChat=()=>S.sid===sent.sid&&S.id===sent.id&&S.provider===sent.provider;
  const steering = S.meta && S.meta.running;
  const place = !S.stick ? captureReadingPlace(feed) : null;
  buzz();
  // Show the message right away; the real one replaces it when the computer echoes it.
  const pending = document.createElement("div");
  pending.className = "u pending" + (steering ? " steer" : "");
  pending.innerHTML = messageHTML(text) + esc(attachments.map(a => "\n[" + (a.kind === "file" ? a.name : "Image") + "]").join(""));
  pending.dataset.preview = pending.textContent;
  pending.dataset.text = text;
  const empty = feed.querySelector(":scope > .empty");
  if (empty) empty.remove();
  feed.appendChild(pending);
  const waiting = null;
  renderActivity();
  $("send").disabled = true;
  const fromInput = !options.questionReply && input.value.trim() === text;
  const keep = input.value, savedVoiceDraft = store.get(voiceDraftKey(), null);
  if (fromInput) { input.value = ""; store.set(voiceDraftKey(), null); autosize(); }
  if (place) restoreReadingPlace(feed, place);
  else if (S.stick) {
    feed.scrollTop = feed.scrollHeight;
    if (!reducedMotion.matches && !document.hidden) pending.animate([
      {opacity:0.35,transform:'translateY(36px)'},
      {opacity:1,transform:'translateY(0)'}
    ],{duration:240,easing:'cubic-bezier(0.16,1,0.3,1)'});
  }
  let a = await conn().call({ op: "send", id: S.id, text, images, files, ...(takeover ? { takeover: true } : {}) }, 60000);
  if (!a.ok && takeover && /take over/i.test(a.msg || "")) {
    const woke = await conn().call({ op: "wake", id: S.id }, 20000);
    if (woke.ok) a = await conn().call({ op: "send", id: S.id, text, images, files }, 60000);
    else a = woke;
  }
  $("send").disabled = voiceState.phase!=='idle';
  if (!a.ok) {
    pending.remove();waiting?.remove();
    if(fromInput) {store.set(sent.voiceKey,savedVoiceDraft||{id:'',text:keep});if(sameChat()&&!input.value){input.value=keep;autosize();}}
    if (a.needsTakeover && !options.takeoverConfirmed) {
      renderActivity();
      openSheet("takeover", {
        computer: serverName(S.sid),
        reason: a.msg || "",
        onConfirm: () => sendText(text, { ...options, takeoverConfirmed: true }),
      });
      return;
    }
    toast(nice(a.msg));renderActivity();return;
  }
  for(const [batchId,batch] of attachmentBatches)if(batch.list===sent.list)attachmentBatches.delete(batchId);
  persistAttachmentBatches();
  if(S.attach===sent.list) {S.attach=[];renderAttachments();store.set('attachment-return',null);}
  if(fromInput)store.set(sent.voiceKey,null);
  renderActivity();
  if (a.queued) toast("Queued");
}
$("stop").onclick = async () => {
  buzz(20);
  const a = await conn().call({ op: "stop", id: S.id });
  toast(a.ok ? "Stopped" : nice(a.msg));
};

// applySettings changes thread settings right away, like the desktop menus.
async function applySettings(ch, label) {
  const m = S.meta || {};
  if (m.mode !== "live") toast(S.provider === "codex" ? "Opening On Computer" : "Updating Session");
  const a = await conn().call({ op: "settings", id: S.id, ...ch }, 30000);
  toast(a.ok ? label : nice(a.msg));
}

// Attachments stay on the selected computer. Android reads provider URIs directly.
let fileTarget = "thread";
const attachmentBatches = new Map();
let attachmentStateLoaded = false;
function attachmentOrigin(batch) { return JSON.stringify([batch.provider,batch.server.id,batch.thread,batch.target]); }
function persistAttachmentBatches() {
  if (!Native?.getAttachmentEvents) return;
  const saved=[];
  for (const [id,batch] of attachmentBatches) {
    if (batch.target==='thread' && batch.server.id===S.sid && batch.thread===S.id && batch.provider===S.provider) batch.draft=input.value;
    saved.push({id,target:batch.target,server:batch.server.id,thread:batch.thread,provider:batch.provider,draft:batch.draft,newDraft:batch.newDraft,selected:batch.selected,
      finished:[...batch.finished],list:batch.list.map(a=>({uploadId:a.uploadId,name:a.name,kind:a.kind,path:a.path,uploading:a.uploading}))});
  }
  store.set('attachment-batches',saved.slice(-16));
}
function attachmentPreview(a, server, address) {
  if (a.kind!=='image' || !a.path || a.url || a.previewing) return;
  a.previewing=true;
  fetch((address || conns.get(server.id)?.base || server.url)+'/image?path='+encodeURIComponent(a.path),{headers:{Authorization:'Bearer '+server.token}})
    .then(r=>{if(!r.ok)throw Error();return r.blob();})
    .then(blob=>{a.url=URL.createObjectURL(blob);renderAttachments();if(S.sheet==='new')redrawAttachments('new');})
    .catch(()=>{}).finally(()=>{a.previewing=false;});
}
function restoreThreadAttachments() {
  const batch=[...attachmentBatches.values()].find(b=>b.target==='thread' && b.server.id===S.sid && b.thread===S.id && b.provider===S.provider);
  if (!batch) return;
  S.attach=batch.list;
  if (!input.value && batch.draft) {input.value=batch.draft;autosize();}
  for(const a of batch.list)attachmentPreview(a,batch.server);
  renderAttachments();
}
function finishAttachmentBatch(id,batch) {
  persistAttachmentBatches();
  if (!batch.selected || batch.items.size) return;
  Native?.acknowledgeAttachments?.(id);
  if (!batch.list.length) {attachmentBatches.delete(id);persistAttachmentBatches();}
}
window.restoreAttachmentUploads = () => {
  if (!Native?.getAttachmentEvents || document.readyState!=='complete') return;
  let events;try {events=JSON.parse(Native.getAttachmentEvents());}catch{return;}
  if (!attachmentStateLoaded) {
    attachmentStateLoaded=true;
    const origins=new Map();
    for(const record of store.get('attachment-batches',[])) {
      const server=S.servers.find(s=>s.id===record.server);if(!server)continue;
      const batch={...record,server,items:new Map(),finished:new Set(record.finished||[])};
      const origin=attachmentOrigin(batch), list=origins.get(origin)||[];
      for(const a of record.list||[])if(!list.some(x=>a.uploadId ? x.uploadId===a.uploadId : x.path===a.path))list.push({...a,url:''});
      origins.set(origin,list);batch.list=list;
      for(const a of list)if(a.uploading && a.uploadId?.startsWith(record.id+':'))batch.items.set(a.uploadId,a);
      // A killed process cannot finish its old workers. Keep completed files,
      // remove interrupted placeholders and let the user choose those again.
      if(batch.selected && batch.items.size && !events.some(e=>e.batch===record.id)) {
        for(const a of batch.items.values()){const index=list.indexOf(a);if(index>=0)list.splice(index,1);}
        batch.items.clear();toast('Upload Interrupted. Choose The File Again');
      }
      attachmentBatches.set(record.id,batch);
    }
    const returnTo=store.get('attachment-return',null);
    const batch=returnTo && attachmentBatches.get(returnTo);
    if(batch && S.view!=='thread' && voiceState.phase==='idle') {
      if(batch.target==='new') {S.newDraft=batch.newDraft;S.newAttach=batch.list;openSheet('new');}
      else {if(S.provider!==batch.provider)selectProvider(batch.provider,false);openThread(batch.server.id,batch.thread,false);}
    }
  }
  for(const event of events)window.onImageUpload(event);
  restoreThreadAttachments();persistAttachmentBatches();
};
window.onImageUpload = (event) => {
  if(!attachmentStateLoaded) {window.restoreAttachmentUploads();if(!attachmentStateLoaded)return;}
  const batch = attachmentBatches.get(event.batch);
  if (!batch) {Native?.acknowledgeAttachments?.(event.batch);return;}
  if (event.type === 'selected') {
    if(!batch.items.has(event.id) && !batch.finished.has(event.id)) {
      const a={uploadId:event.id,url:'',kind:'file',name:'Uploading File',uploading:true,path:''};
      batch.list.push(a);batch.items.set(event.id,a);
    }
  } else if (event.type === 'selectionComplete') batch.selected=true;
  else if(batch.items.has(event.id)) {
    const a=batch.items.get(event.id);batch.items.delete(event.id);batch.finished.add(event.id);
    if(event.ok) {
      Object.assign(a,{uploading:false,path:event.path,name:event.name||base(event.path),kind:event.kind||'file'});
      attachmentPreview(a,batch.server,event.base);
    } else {
      const index=batch.list.indexOf(a);if(index>=0)batch.list.splice(index,1);
      toast('Upload Failed: '+(event.message||'Choose The File Again'));
    }
  }
  redrawAttachments(batch.target);finishAttachmentBatch(event.batch,batch);
};
async function uploadImage(blob, server, url, name) {
  if (blob.size > 25 * 1024 * 1024) throw new Error("Image Must Be Smaller Than 25 MB");
  const mime = blob.type || "application/octet-stream";
  const body = blob;
  const urls = [...new Set([url, server.url, ...(server.alts || [])])];
  for (const address of urls) {
    let response;
    try {
      response = await fetch(address + "/upload", { method:"POST", headers:{Authorization:"Bearer " + server.token, "Content-Type":mime, "X-File-Name":encodeURIComponent(name || "attachment")}, body, signal:AbortSignal.timeout(60000) });
    } catch { continue; }
    if (response.status >= 500) continue;
    if (!response.ok) throw new Error((await response.text()).trim() || "Could Not Upload File");
    const path = (await response.json()).path;
    if (!path) throw new Error("The Computer Did Not Return A File Path");
    return path;
  }
  throw new Error("Could Not Reach This Computer. Check Its Connection And Try Again");
}
function pickAttachments(target, kind) {
  fileTarget = target;
  if (!kind && Native?.pickPhotos) {openSheet('attachments',{target});return;}
  if (!Native?.pickAttachments) { $("file").click(); return; }
  const serverId = target === "new" ? S.newDraft?.sid : S.sid;
  const server = S.servers.find(s => s.id === serverId);
  if (!server) return;
  if([...attachmentBatches.values()].some(b=>!b.selected||b.items.size)) {toast('Waiting For Files To Upload');return;}
  const id = sid(), list = target === "new" ? S.newAttach : S.attach;
  attachmentBatches.set(id, {list,target,server,thread:S.id,provider:S.provider,draft:input.value,newDraft:S.newDraft,items:new Map(),finished:new Set(),selected:false});
  while(attachmentBatches.size>16) {const old=[...attachmentBatches].find(([key,b])=>key!==id&&b.selected&&!b.items.size);if(!old)break;attachmentBatches.delete(old[0]);}
  store.set('attachment-return',id);persistAttachmentBatches();
  try {
    const address=conns.get(server.id)?.base || server.url;
    if (kind === 'photos' && Native.pickPhotos) Native.pickPhotos(id,server.id,address);
    else Native.pickAttachments(id, server.id, address);
  }
  catch { attachmentBatches.delete(id);persistAttachmentBatches();toast("Could Not Open File Picker"); }
}
$("attach").onclick = () => pickAttachments("thread");
let imageSelection = 0;
$("file").addEventListener("change", async (e) => {
  const files = [...e.target.files];
  const selection = ++imageSelection, target = fileTarget;
  await Promise.all(files.map((file) => addAttachment(file, target)));
  if (selection === imageSelection) e.target.value = "";
});
async function addAttachment(file, target) {
  const image = /^image\/(jpeg|png|webp|gif|heic)$/.test(file.type);
  const a = { url: image ? URL.createObjectURL(file) : "", kind:image ? "image" : "file", name:file.name || "attachment", uploading: true, path: "" };
  const list = target === "new" ? S.newAttach : S.attach;
  const sidv = target === "new" ? S.newDraft && S.newDraft.sid : S.sid;
  const s = S.servers.find((x) => x.id === sidv);
  if (!s) { URL.revokeObjectURL(a.url); return; }
  list.push(a);
  redrawAttachments(target);
  try {
    const blob = await shrink(file);
    a.path = await uploadImage(blob, s, conns.get(s.id)?.base || s.url, a.name);
    a.uploading = false;
  } catch (err) {
    const index = list.indexOf(a);
    if (index >= 0) list.splice(index, 1);
    URL.revokeObjectURL(a.url);
    if ((target === "new" ? S.newAttach : S.attach) === list && index >= 0) toast("Upload Failed: " + String(err.message || err).slice(0, 120));
  }
  redrawAttachments(target);
}
function shrink(file) {
  return new Promise((res) => {
    if (!/^image\/(jpeg|png|webp)$/.test(file.type) || file.size < 400e3) { res(file); return; }
    const img = new Image();
    const url = URL.createObjectURL(file);
    img.onload = () => {
      const k = Math.min(1, 2048 / Math.max(img.width, img.height));
      const c = document.createElement("canvas");
      c.width = Math.round(img.width * k); c.height = Math.round(img.height * k);
      c.getContext("2d").drawImage(img, 0, 0, c.width, c.height);
      URL.revokeObjectURL(url);
      c.toBlob((b) => res(b || file), "image/jpeg", 0.86);
    };
    img.onerror = () => { URL.revokeObjectURL(url); res(file); };
    img.src = url;
  });
}
const attHTML = (list) => list.map((a, i) => `<div class="att${a.uploading ? " loading" : ""}${a.kind === "file" ? " document" : ""}" title="${esc(a.name || "Image")}">${a.url ? `<img src="${esc(a.url)}" alt="${esc(a.name || "Image")}">` : `<span>${a.uploading ? loadingHTML("Uploading") : esc(a.name || "Image")}</span>`}<button type="button" data-rm="${i}" aria-label="Remove Attachment">&times;</button></div>`).join("");
function renderAttachments() { $("attachments").innerHTML = attHTML(S.attach); }
function redrawAttachments(target) {
  persistAttachmentBatches();
  if (target === "new") { const el = document.getElementById("nt-att"); if (el) el.innerHTML = attHTML(S.newAttach); }
  else renderAttachments();
}
function removeAttachment(list,index) {
  const [removed]=list.splice(index,1);
  if(removed?.uploadId)for(const batch of attachmentBatches.values())if(batch.list===list){batch.finished.add(removed.uploadId);batch.items.delete(removed.uploadId);}
  if(removed?.url)URL.revokeObjectURL(removed.url);
  persistAttachmentBatches();
}
$("attachments").addEventListener("click", (e) => {
  const b = e.target.closest("[data-rm]");
  if (b) { removeAttachment(S.attach,+b.dataset.rm);renderAttachments(); }
});

// ------------------------------------------------------------------- diff --

function requestDiff(key, source = null) {
  S.diffSource = source || {server:S.sid,id:S.id,cwd:S.meta?.cwd || ""};
  openSheet("diff", {});
  conns.get(S.diffSource.server)?.send({ op: "diff", id: S.diffSource.id, key: key || "" });
}
function showDiff(m) {
  if (S.sheet !== "diff") return;
  const text = m.diff || m.text || "";
  const cwd = S.diffSource?.cwd || (S.meta && S.meta.cwd) || "";
  const files = [];
  let h = "";
  for (const l of text.split("\n")) {
    if (l.startsWith("+++") || l.startsWith("diff --git")) continue;
    if (l.startsWith("--- ")) {
      let name = l.slice(4).replace(/^a\//, "");
      if (cwd && name.startsWith(cwd + "/")) name = name.slice(cwd.length + 1);
      files.push(name);
      h += `<div class="dl file" id="df${files.length - 1}">${esc(name)}</div>`;
      continue;
    }
    const c = l.startsWith("+") ? "add" : l.startsWith("-") ? "del" : l.startsWith("@@") ? "hunk" : "";
    h += `<div class="dl ${c}">${esc(l) || " "}</div>`;
  }
  const sh = $("sheet");
  const fl = sh.querySelector(".diff-files");
  fl.innerHTML = files.length > 1 ? files.map((f, i) => `<button class="chip" data-f="${i}">${esc(base(f))}</button>`).join("") : "";
  fl.classList.toggle("hidden", files.length < 2);
  sh.querySelector(".diff-body").innerHTML = text ? h : '<div class="empty"><b>No Changes</b>This turn did not change any files.</div>';
  const lines = text.split("\n");
  const adds = lines.filter((l) => l.startsWith("+") && !l.startsWith("+++")).length, dels = lines.filter((l) => l.startsWith("-") && !l.startsWith("---")).length;
  sh.querySelector("h2").textContent = `${files.length} ${files.length === 1 ? "File" : "Files"}, +${adds} -${dels}`;
}

// ----------------------------------------------------------------- sheets --

let sheetGeneration = 0;
let navStack = [];
let sheetStack = [];
let sheetHistoryDepth = 0;
const NESTED_SHEETS = {
  macs: new Set(["update"]),
  agents: new Set(["agent"]),
  menu: new Set(["rename", "diff"]),
  document: new Set(["image"]),
};
function currentViewEntry() {
  if (S.view === "swarm") return { view: "swarm", sid: S.sid, id: S.id, provider: S.provider, tab: S.swarmTab || "overview" };
  if (S.view === "thread") return { view: "thread", sid: S.sid, id: S.id, provider: S.provider };
  if (S.view === "project") {
    return S.group
      ? { view: "project", group: { server: S.group.server, id: S.group.id }, cwd: S.cwd, provider: S.provider }
      : { view: "project", cwd: S.cwd, provider: S.provider };
  }
  if (S.view === "panel") return { view: "panel", server: S.panelServer, provider: S.provider };
  if (S.view === "providers") return { view: "providers", provider: S.provider };
  return { view: "home", provider: S.provider };
}
function sameNavEntry(a, b) {
  if (!a || !b || a.view !== b.view || a.provider !== b.provider) return false;
  if (a.view === "swarm") return a.sid === b.sid && a.id === b.id;
  if (a.view === "panel") return a.server === b.server;
  if (a.view === "thread") return a.sid === b.sid && a.id === b.id;
  if (a.view === "project") return (a.cwd || "") === (b.cwd || "") && (a.group?.server || "") === (b.group?.server || "") && (a.group?.id || "") === (b.group?.id || "");
  return true;
}
function pushNavSnapshot(entry = currentViewEntry()) {
  if (!entry || sameNavEntry(navStack[navStack.length - 1], entry)) return;
  navStack.push(entry);
  if (navStack.length > 32) navStack.shift();
}
function resetSheetSwipeStyles(sh, scrim) {
  if (sh) {
    sh.style.transform = "";
    sh.style.transition = "";
  }
  if (scrim) scrim.style.opacity = "";
}
function sheetScrollAtTop(target, sheet) {
  let el = target;
  while (el) {
    if ((el.scrollTop || 0) > 0) return false;
    if (el === sheet) break;
    el = el.parentElement;
  }
  return (sheet.scrollTop || 0) <= 0;
}
function bindSheetSwipe(sh, scrim) {
  if (!sh || !scrim || sh.__swipeBound) return;
  sh.__swipeBound = true;
  const drag = { active: false, via: "", id: null, startX: 0, startY: 0, lastY: 0, lastT: 0, vy: 0, dy: 0, engaged: false, fromHandle: false, startTarget: null };
  let suppressClickUntil = 0;
  let snapTimer = 0;

  const isHandle = (target) => !!(target?.closest && target.closest(".grip, .sheet > h2, .new-chat-head"));
  const isBlockedControl = (target) => !!(target?.closest && target.closest('input[type="range"], .eo-track, select, textarea, input'));
  const resetDrag = () => {
    drag.active = false;
    drag.engaged = false;
    drag.via = "";
    drag.id = null;
    drag.dy = 0;
    drag.vy = 0;
    drag.startTarget = null;
  };
  const startGesture = (via, id, x, y, target) => {
    if (!S.sheet || sh.classList.contains("full")) return;
    const fromHandle = isHandle(target);
    if (!fromHandle && isBlockedControl(target)) return;
    clearTimeout(snapTimer);
    const now = Date.now();
    drag.active = true;
    drag.via = via;
    drag.id = id;
    drag.startX = x;
    drag.startY = y;
    drag.lastY = y;
    drag.lastT = now;
    drag.vy = 0;
    drag.dy = 0;
    drag.engaged = false;
    drag.fromHandle = fromHandle;
    drag.startTarget = target;
  };
  const moveGesture = (x, y, e) => {
    if (!drag.active || !S.sheet || sh.classList.contains("full")) { resetDrag(); return; }
    const dx = x - drag.startX;
    const dy = y - drag.startY;
    if (!drag.engaged) {
      if (dy <= 0) return;
      const minDy = drag.fromHandle ? 4 : 8;
      if (dy <= minDy || dy <= Math.abs(dx) * 1.25) return;
      if (!drag.fromHandle && !sheetScrollAtTop(drag.startTarget, sh)) { resetDrag(); return; }
      drag.engaged = true;
      sh.style.transition = "none";
    }
    if (e?.cancelable !== false && typeof e?.preventDefault === "function") e.preventDefault();
    const now = Date.now();
    const dt = Math.max(1, now - drag.lastT);
    drag.vy = (y - drag.lastY) / dt;
    drag.lastY = y;
    drag.lastT = now;
    drag.dy = Math.max(0, dy);
    sh.style.transform = `translateY(${drag.dy}px)`;
    const h = Math.max(1, sh.offsetHeight || 360);
    scrim.style.opacity = String(Math.max(0, 1 - drag.dy / h));
  };
  const finishGesture = (cancelled) => {
    if (!drag.active) return;
    const wasEngaged = drag.engaged;
    const dy = drag.dy;
    const vy = drag.vy;
    resetDrag();
    if (!wasEngaged) return;
    suppressClickUntil = Date.now() + 350;
    const threshold = Math.min(110, (sh.offsetHeight || 360) * 0.28);
    if (!cancelled && (dy >= threshold || (dy >= 40 && vy >= 0.45))) {
      closeSheet();
      return;
    }
    sh.style.transition = "transform 180ms cubic-bezier(0.22, 1, 0.36, 1)";
    sh.style.transform = "translateY(0)";
    scrim.style.opacity = "";
    snapTimer = setTimeout(() => {
      if (!drag.active) resetSheetSwipeStyles(sh, scrim);
    }, 190);
  };

  sh.addEventListener("touchstart", (e) => {
    if (!e.touches || e.touches.length !== 1) return;
    const t = e.touches[0];
    startGesture("touch", t.identifier, t.clientX, t.clientY, e.target);
  }, { passive: true });
  sh.addEventListener("touchmove", (e) => {
    if (!drag.active || drag.via !== "touch") return;
    const list = e.touches || [];
    let t = null;
    for (let i = 0; i < list.length; i++) if (list[i].identifier === drag.id) { t = list[i]; break; }
    if (!t) return;
    moveGesture(t.clientX, t.clientY, e);
  }, { passive: false });
  sh.addEventListener("touchend", () => { if (drag.via === "touch") finishGesture(false); }, { passive: true });
  sh.addEventListener("touchcancel", () => { if (drag.via === "touch") finishGesture(true); }, { passive: true });

  sh.addEventListener("pointerdown", (e) => {
    if (e.pointerType === "touch") return;
    if (typeof e.button === "number" && e.button !== 0) return;
    startGesture("pointer", e.pointerId, e.clientX, e.clientY, e.target);
  });
  sh.addEventListener("pointermove", (e) => {
    if (!drag.active || drag.via !== "pointer" || e.pointerId !== drag.id) return;
    moveGesture(e.clientX, e.clientY, e);
  });
  sh.addEventListener("pointerup", (e) => {
    if (drag.via === "pointer" && e.pointerId === drag.id) finishGesture(false);
  });
  sh.addEventListener("pointercancel", (e) => {
    if (drag.via === "pointer" && e.pointerId === drag.id) finishGesture(true);
  });
  sh.addEventListener("click", (e) => {
    if (Date.now() < suppressClickUntil) {
      e.preventDefault?.();
      e.stopPropagation?.();
    }
  }, true);
}

function openSheet(name, opts = {}, fromBack = false) {
  if (typeof closeSlashMenu === "function") closeSlashMenu();
  if(!S.sheet && S.view==='thread' && S.id) {
    S.sheetReading={server:S.sid,id:S.id,provider:S.provider,follow:S.stick};
    S.stick=false;
  }
  if (S.sheet === "agent" && name !== "agent") window.disposeAgentViewer?.();
  if (S.sheet === "document") window.disposeDocumentViewer?.();
  if (S.sheet === "onboarding" && name !== "onboarding") window.disposeMacOnboarding?.();
  sheetGeneration++;
  if (!S.sheet) {
    sheetStack = [];
    sheetHistoryDepth = 1;
    history.pushState({ ...(history.state || {}), sheet: name }, "");
  } else {
    if (!fromBack && NESTED_SHEETS[S.sheet]?.has(name)) {
      sheetStack.push({ name: S.sheet, opts: S.sheetOpts || {} });
    } else if (!fromBack && sheetStack.length && sheetStack[sheetStack.length - 1].name === name) {
      sheetStack.pop();
    } else if (!fromBack) {
      sheetStack = [];
    }
    history.replaceState({ ...(history.state || {}), sheet: name }, "");
  }
  S.sheet = name; S.sheetOpts = opts; S.redraw = null;
  const sh = $("sheet"), scrim = $("scrim");
  if (sh.getAnimations) for (const animation of sh.getAnimations()) animation.cancel();
  resetSheetSwipeStyles(sh, scrim);
  sh.inert = false;
  scrim.style.pointerEvents = "";
  sh.className = "sheet" + (["diff","image","usage","agents","agent","document"].includes(name) ? " full" : name === "effort" ? " effort" : name === "onboarding" ? " onboard-sheet" : "");
  sh.style.bottom = name === "effort" ? `${$("composer").offsetHeight + 24}px` : "";
  sh.onclick = null;
  sh.onkeydown = null;
  scrim.classList.toggle("dark", name === "effort");
  scrim.classList.remove("hidden");
  SHEETS[name](sh, opts);
  if (S.sheet === name) sh.classList.remove("hidden");
}
function closeSheet(fromPop) {
  if (!S.sheet) return;
  if (S.sheet === 'update') {
   appUpdateInstallWanted = false;
   if(['available','ready','downloading','installing'].includes(appUpdate.phase))Native?.deferAppUpdate?.();
  }
  if (S.sheet === "agent") window.disposeAgentViewer?.();
  if (S.sheet === "document") window.disposeDocumentViewer?.();
  if (S.sheet === "onboarding") window.disposeMacOnboarding?.();
  S.sheet = null; S.sheetOpts = null; S.redraw = null;
  sheetStack = [];
  const reading=S.sheetReading;S.sheetReading=null;
  if(reading && reading.server===S.sid && reading.id===S.id && reading.provider===S.provider) {
    S.stick=reading.follow && feed.scrollHeight-feed.clientHeight-feed.scrollTop<=4;
    $('jump').classList.toggle('hidden',S.stick);
  }
  const generation = ++sheetGeneration, sh = $("sheet"), scrim = $("scrim");
  sh.inert = true; scrim.style.pointerEvents = "none";
  const hide = () => { if (generation === sheetGeneration) { resetSheetSwipeStyles(sh, scrim); sh.classList.add("hidden"); scrim.classList.add("hidden"); } };
  if (reducedMotion.matches || document.hidden) hide();
  else {
    const dragged = sh.style.transform && sh.style.transform !== "none" ? sh.style.transform : "";
    const transform = dragged || getComputedStyle(sh).transform;
    const endTransform = sh.classList.contains("full") ? "translateX(24px)" : dragged ? `translateY(${Math.max(sh.offsetHeight || 360, 200)}px)` : "translateY(32px)";
    if (sh.getAnimations) for (const animation of sh.getAnimations()) animation.cancel();
    sh.animate([{ transform, opacity: 1 }, { transform: endTransform, opacity: 0 }], { duration: 160, easing: "cubic-bezier(0.3, 0, 0.8, 0.15)", fill: "forwards" }).finished.then(hide, () => {});
  }
  if (!fromPop && sheetHistoryDepth > 0 && history.state && history.state.sheet) {
    sheetHistoryDepth = 0;
    history.back();
  } else {
    sheetHistoryDepth = 0;
  }
}
window.handleAndroidBack = () => {
  if (typeof slashState !== "undefined" && slashState.open) {
    closeSlashMenu();
    return true;
  }
  if (S.sheet) {
    if (sheetStack.length > 0) {
      const parent = sheetStack.pop();
      openSheet(parent.name, parent.opts || {}, true);
      return true;
    }
    const hadSheetHistory = sheetHistoryDepth > 0;
    closeSheet(true);
    if (hadSheetHistory && history.state && history.state.sheet) {
      history.replaceState(currentViewEntry(), "");
    }
    return true;
  }
  if (S.view !== "home") {
    const cur = currentViewEntry();
    let prev = null;
    while (navStack.length > 0) {
      const candidate = navStack.pop();
      if (!sameNavEntry(candidate, cur)) { prev = candidate; break; }
    }
    if (S.view === "swarm") {
      window.closeSwarmView?.();
      if (prev && prev.view === "thread" && prev.sid === S.sid && prev.id === S.id) {
        show("thread");
        renderThreadHeader();
        window.refreshThreadSwarm?.();
      } else if (prev && prev.view === "thread" && prev.sid && prev.id) {
        openThread(prev.sid, prev.id, false);
      } else if (S.sid && S.id) {
        show("thread");
        renderThreadHeader();
        window.refreshThreadSwarm?.();
      } else {
        show("home");
        renderHome();
      }
      try { history.replaceState(currentViewEntry(), "", location.pathname + location.search); }
      catch { history.replaceState(currentViewEntry(), ""); }
      return true;
    }
    const resetURL = () => {
      try { history.replaceState(currentViewEntry(), "", location.pathname + location.search); }
      catch { history.replaceState(currentViewEntry(), ""); }
    };
    if (S.view === "panel" && S.id && prev && (prev.view === "thread" || prev.view === "swarm") && prev.sid === S.sid && prev.id === S.id) {
      // The chat stayed open under the Control Panel, so its scroll position is intact.
      if (prev.view === "swarm") window.openSwarm(prev.sid, prev.id, false, prev.provider, prev.tab);
      else { show("thread", -1); renderThreadHeader(); }
      resetURL();
      return true;
    }
    if (S.view === "thread" || (S.view === "panel" && S.id)) leaveThread();
    if (prev && prev.view !== "thread" && prev.provider !== S.provider && typeof applyProvider === "function") applyProvider(prev.provider);
    if (prev && prev.view === "panel" && typeof window.openPanel === "function") {
      window.openPanel(prev.server, false);
      return true;
    }
    if (prev && prev.view === "project") {
      if (prev.group && typeof window.openNativeGroup === "function") window.openNativeGroup(prev.group.server, prev.group.id, false);
      else if (prev.cwd) openProject(prev.cwd, false);
      else { show("home"); renderHome(); }
    } else if (prev && prev.view === "thread" && prev.sid && prev.id) {
      openThread(prev.sid, prev.id, false);
    } else {
      show("home");
      renderHome();
    }
    resetURL();
    return true;
  }
  return false;
};
bindSheetSwipe($("sheet"), $("scrim"));
$("scrim").onclick = () => closeSheet();

const DESKTOP_ZOOM_MIN = 0.85;
const DESKTOP_ZOOM_MAX = 1.6;
const DESKTOP_ZOOM_STEP = 0.1;
const supportsDesktopZoom = () => !Native || isDesktopPlatform();
let desktopZoom = 1;
function applyDesktopZoom(next, announce = false) {
  const num = Number(next);
  const clamped = Number.isFinite(num)
    ? Math.max(DESKTOP_ZOOM_MIN, Math.min(DESKTOP_ZOOM_MAX, Math.round(num * 100) / 100))
    : 1;
  desktopZoom = Math.abs(clamped - 1) < 0.01 ? 1 : clamped;
  document.documentElement?.style?.setProperty("--fc-zoom", String(desktopZoom));
  store.set("desktopZoom", desktopZoom);
  if (announce) toast(`Zoom ${Math.round(desktopZoom * 100)}%`);
  return desktopZoom;
}
if (supportsDesktopZoom()) {
  applyDesktopZoom(store.get("desktopZoom", 1), false);
}
window.fcAdjustZoom = (delta) => {
  if (!supportsDesktopZoom()) return 1;
  return applyDesktopZoom(desktopZoom + Number(delta || 0), true);
};
window.fcResetZoom = () => {
  if (!supportsDesktopZoom()) return 1;
  return applyDesktopZoom(1, true);
};
window.fcGetZoom = () => desktopZoom;

document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && S.sheet) {
    closeSheet();
    return;
  }
  if (!supportsDesktopZoom()) return;
  if (!(e.metaKey || e.ctrlKey) || e.altKey) return;
  if (e.key === "+" || e.key === "=" || e.code === "Equal" || e.code === "NumpadAdd") {
    e.preventDefault();
    window.fcAdjustZoom(DESKTOP_ZOOM_STEP);
  } else if (e.key === "-" || e.key === "_" || e.code === "Minus" || e.code === "NumpadSubtract") {
    e.preventDefault();
    window.fcAdjustZoom(-DESKTOP_ZOOM_STEP);
  } else if (e.key === "0" || e.code === "Digit0" || e.code === "Numpad0") {
    e.preventDefault();
    window.fcResetZoom();
  }
});
const mi = (act, icon, name, d = "", side = "", cls = "") => `<button class="mi ${cls}" data-act="${act}">${icon || ""}<span class="txt">${name}${d ? `<span class="d">${d}</span>` : ""}</span>${side}</button>`;

const SHEETS = {
 update(sh) {
  const draw = () => {
   const u=appUpdate, busy=['checking','downloading','installing'].includes(u.phase);
   const progress=sh.querySelector('.app-update-body progress');
   if(u.phase==='downloading' && sh.dataset.updatePhase===u.phase && progress) {
    progress.value=u.progress || 0;
    sh.querySelector('.speech-install-progress').textContent=`${u.progress || 0}%`;
    return;
   }
   sh.dataset.updatePhase=u.phase;
   const title={available:'Update Available',ready:'Update Ready',current:'No Update Available',checking:'Checking For Updates',downloading:'Downloading Update',installing:'Android Installer',error:'App Update'}[u.phase] || 'App Updates';
   const size=u.size ? `${(u.size/1048576).toFixed(1)} MB` : '';
   const description=u.message || ({available:'Android will ask you to approve installation after the download.',ready:'Android will ask you to approve installation.',current:'You have the latest version of fastcontrol.',checking:'Checking GitHub releases.',downloading:'You can close this panel while the download finishes.',installing:'Finish or cancel installation in Android.'}[u.phase] || 'Check GitHub for the latest version.');
   const action={available:'Download Update',ready:'Install Update',error:'Try Again',idle:'Check For Updates'}[u.phase];
   sh.innerHTML=`<div class="grip"></div><h2>${title}</h2><div class="app-update-body"><p class="update-version">fastcontrol ${esc((u.phase==='current' ? u.installed : u.version) || u.installed || '')}</p><p class="hint">Installed ${esc(u.installed || '')}${size ? ', '+size+' download' : ''}</p><p role="status">${esc(description)}</p>${busy ? `<div class="speech-install-progress">${u.phase==='downloading' ? `${u.progress || 0}%` : loadingHTML('Please wait')}</div>` : ''}${u.phase==='downloading' ? `<progress max="100" value="${u.progress || 0}" aria-label="Downloading Update"></progress>` : ''}<a class="link-btn" href="${esc(u.url || 'https://github.com/qazi0/fastcontrol/releases/latest')}" target="_blank" rel="noopener">Download From GitHub</a></div><div class="sheet-actions"><button class="btn" data-update-later>${['available','ready','downloading'].includes(u.phase) ? 'Later' : 'Close'}</button><span class="grow"></span>${action ? `<button class="btn primary" data-update-action>${action}</button>` : ''}</div>`;
  };
  S.redraw=draw;draw();
  sh.onclick=e=>{
   if(e.target.closest('[data-update-later]')){closeSheet();return;}
   if(!e.target.closest('[data-update-action]'))return;
   if(appUpdate.phase==='ready'){requestAppUpdateInstall();return;}
   if(appUpdate.phase==='available'){appUpdateInstallWanted=true;Native.downloadAppUpdate();return;}
   Native.checkAppUpdates(true);
  };
 },
 attachments(sh, {target}) {
  sh.innerHTML='<div class="grip"></div><h2>Add Attachment</h2>'+mi('photos',I.photo,'Photos')+mi('files',I.folder,'Files','PDFs, Documents And Other Files');
  sh.onclick=e=>{
    const choice=e.target.closest('[data-act]');if(!choice)return;
    if(target==='new')openSheet('new');else closeSheet();
    pickAttachments(target,choice.dataset.act);
  };
 },
 speech(sh, opts) {
  const c=conns.get(opts.server),generation=sheetGeneration;
  if(!c){closeSheet(true);return;}
  let timer=0,requesting=false;
  const active=()=>S.sheet==='speech'&&sheetGeneration===generation;
  const draw=(status)=>{
   if(!active())return;
   const downloading=status.installing,ready=status.available,progress=Math.max(0,Math.min(100,Number(status.progress)||0));
   sh.innerHTML='<div class="grip"></div><h2>'+ (ready?'Speech Is Ready':downloading?'Installing Speech Model':'Speech Model Not Installed')+'</h2>'+`<p class="hint">${ready?'You can now record voice on ':downloading?'Downloading and preparing the model on ':'Install the local speech model on '}${esc(c.s.name)}.${!ready&&!downloading?' The download is about 57 MiB.':''}</p>`+
    (downloading?`<div class="speech-install-progress" role="status"><span class="voice-spinner"></span><span>${progress>=95?'Preparing Model':`Downloading ${Math.min(95,progress)}%`}</span></div><progress max="100" value="${progress}"></progress>`:'')+
    (status.error?`<p class="err">${esc(status.error)}</p>`:'')+
    `<div class="sheet-actions"><button class="btn" data-x="close">${downloading||ready?'Close':'Later'}</button><span class="grow"></span>${ready&&opts.panel?'':`<button class="btn primary" data-x="install" ${downloading||requesting?'disabled':''}>${ready?'Record Voice':status.error?'Retry':'Install Speech Model'}</button>`}</div>`;
  };
  const poll=async()=>{
   if(!active())return;
   try{const r=await fetch(c.base+'/speech/install',{headers:{Authorization:'Bearer '+c.s.token},signal:AbortSignal.timeout(5000)});const status=await r.json();if(!r.ok)throw Error(status.error||'Could Not Check Speech Setup');c.speech=status;c.speechAt=Date.now();draw(status);if(status.installing&&active())timer=setTimeout(poll,1000);}
   catch(error){draw({...c.speech,error:error.message});}
  };
  draw(c.speech||{});poll();
  sh.onclick=async(event)=>{
   const button=event.target.closest('[data-x]');if(!button)return;
   if(button.dataset.x==='close'){clearTimeout(timer);closeSheet();return;}
   if(button.dataset.x!=='install'||requesting)return;
   if(c.speech?.available){closeSheet(true);startVoice(opts.target || '');return;}
   requesting=true;button.disabled=true;
   try{const r=await fetch(c.base+'/speech/install',{method:'POST',headers:{Authorization:'Bearer '+c.s.token},signal:AbortSignal.timeout(10000)});const status=await r.json();if(!r.ok)throw Error(status.error||'Could Not Install Speech Model');c.speech=status;c.speechAt=Date.now();requesting=false;clearTimeout(timer);draw(status);if(status.installing)timer=setTimeout(poll,500);}
   catch(error){requesting=false;draw({...c.speech,error:error.message});}
  };
 },
 providers(sh) {
  const opts = arguments[1] || {};
  const forNew = !!opts?.forNew;
  const forFilter = !!opts?.forFilter;
  const draw = () => {
    const list = availableProviders();
    const active = forFilter ? (S.agentFilter || "all") : S.provider;
    const allRow = forNew ? "" : mi("all", providerLogoSVG("all"), "All Agents", "Show All Agents Across Computers", active === "all" ? I.check : "");
    sh.innerHTML = `<div class="grip"></div><h2>${forNew ? "Start Chat With" : "Choose Agent"}</h2>` +
      allRow +
      list.map((provider) => mi(provider, providerLogoSVG(provider), providerName(provider), providerSupported(provider) ? "" : "Unavailable On Connected Computers", !forNew && active === provider ? I.check : "")).join("");
  };
  S.redraw = draw;
  draw();
  sh.onclick = (event) => {
    const button = event.target.closest("[data-act]");
    if (!button) return;
    const chosen = button.dataset.act;
    closeSheet(true);
    if (forNew) {
      activateConcreteProvider(chosen);
      openSheet("new", { cwd: opts.cwd, sid: opts.sid });
      return;
    }
    if (forFilter) {
      setAgentFilter(chosen);
      return;
    }
    selectProvider(chosen, false);
    history.replaceState({ view: "home", provider: S.provider }, "");
  };
 },
  image(sh, { src, path, server }) {
    sh.innerHTML = `<header class="diff-head"><button class="icon-btn" data-x="close" aria-label="Back">${I.chev}</button><h2>Image</h2><button class="icon-btn" data-x="download" aria-label="Download Image">${I.download}</button></header><div class="image-stage"><img src="${esc(src)}" alt="Image" draggable="false" referrerpolicy="no-referrer"></div><div class="image-zoom"><button class="icon-btn" data-x="minus" aria-label="Zoom Out">${I.minus}</button><button class="chip" data-x="fit">Fit</button><button class="icon-btn" data-x="plus" aria-label="Zoom In">${I.plus}</button></div>`;
    const stage = sh.querySelector(".image-stage"), img = stage.querySelector("img"), fit = sh.querySelector('[data-x="fit"]');
    const pointers = new Map(); let scale = 1, x = 0, y = 0, previous = null;
    const clamp = () => {
      const maxX = Math.max(0, (img.offsetWidth * scale - stage.clientWidth) / 2), maxY = Math.max(0, (img.offsetHeight * scale - stage.clientHeight) / 2);
      x = Math.max(-maxX, Math.min(maxX, x)); y = Math.max(-maxY, Math.min(maxY, y));
      img.style.transform = `translate(${x}px, ${y}px) scale(${scale})`;
      fit.textContent = scale === 1 ? "Fit" : Math.round(scale * 100) + "%";
    };
    const zoom = (next, px = 0, py = 0) => { next = Math.max(1, Math.min(8, next)); const ratio = next / scale; x = px - (px - x) * ratio; y = py - (py - y) * ratio; scale = next; clamp(); };
    const gesture = () => {
      const p = [...pointers.values()];
      if (!p.length) return null;
      if (p.length === 1) return { x: p[0].x, y: p[0].y, distance: 0 };
      return { x: (p[0].x + p[1].x) / 2, y: (p[0].y + p[1].y) / 2, distance: Math.hypot(p[0].x - p[1].x, p[0].y - p[1].y) };
    };
    stage.onpointerdown = (e) => { e.preventDefault(); stage.setPointerCapture(e.pointerId); pointers.set(e.pointerId, { x: e.clientX, y: e.clientY }); previous = gesture(); };
    stage.onpointermove = (e) => {
      if (!pointers.has(e.pointerId)) return;
      pointers.set(e.pointerId, { x: e.clientX, y: e.clientY }); const next = gesture();
      if (previous?.distance && next.distance) { const r = stage.getBoundingClientRect(); zoom(scale * next.distance / previous.distance, next.x - r.left - r.width / 2, next.y - r.top - r.height / 2); }
      if (previous) { x += next.x - previous.x; y += next.y - previous.y; clamp(); }
      previous = next;
    };
    stage.onpointerup = stage.onpointercancel = (e) => { pointers.delete(e.pointerId); previous = gesture(); };
    stage.ondblclick = (e) => { const r = stage.getBoundingClientRect(); zoom(scale > 1 ? 1 : 2, e.clientX - r.left - r.width / 2, e.clientY - r.top - r.height / 2); };
    stage.onwheel = (e) => { e.preventDefault(); const r = stage.getBoundingClientRect(); zoom(scale * Math.exp(-e.deltaY * 0.002), e.clientX - r.left - r.width / 2, e.clientY - r.top - r.height / 2); };
    img.onload = clamp;
    sh.onclick = (e) => {
      const button = e.target.closest("[data-x]"); if (!button) return;
      const action = button.dataset.x;
      if (action === "close") {
        if (sheetStack.length > 0) {
          const parent = sheetStack.pop();
          openSheet(parent.name, parent.opts || {}, true);
        } else {
          closeSheet();
        }
      }
      else if (action === "plus") zoom(scale * 1.5);
      else if (action === "minus") zoom(scale / 1.5);
      else if (action === "fit") { x = y = 0; zoom(1); }
      else if (action === "download") {
        if (Native?.downloadImage && path && server) { button.disabled = true; Native.downloadImage(server, conns.get(server).base, path); }
        else if (Native?.downloadRemoteImage && /^https:\/\//.test(src)) { button.disabled = true; Native.downloadRemoteImage(src); }
        else { const a = document.createElement("a"); a.href = src; a.download = path ? base(path) : "Image.png"; a.click(); }
      }
    };
  },
  context(sh) {
    const m = S.meta || {}, { used, max, known } = contextMetrics(m);
    const last = S.turns[S.turns.length - 1];
    sh.innerHTML = '<div class="grip"></div><h2>Context And Activity</h2>' +
      `<div class="mi"><span class="txt">Context Used<span class="d">${known ? `${Math.round(used / max * 100)}% (${used.toLocaleString()} of ${max.toLocaleString()} Tokens)` : "Unavailable"}</span></span></div>` +
      `<div class="mi"><span class="txt">${m.running ? "Running" : "Last Turn"}<span class="d">${m.running && m.turnAt ? `<span data-since="${m.turnAt}">${dur(Date.now() - m.turnAt)}</span>` : last?.durationMs ? dur(last.durationMs) : "No Duration Available"}</span></span></div>` + '<section id="context-weekly" class="context-weekly" aria-label="Weekly Usage"></section>';
    showContextWeekly(sh, S.sid, S.provider);
  },
  menu(sh) {
    const m = S.meta || {}, { used, max, known } = contextMetrics(m);
    const t = findThread(S.sid, S.id);
    sh.innerHTML = `<div class="grip"></div>` +
      (!m.readOnly ? mi("rename", I.edit, "Rename Chat") + mi("fork", I.fork, "Fork Chat") : "") +
      mi("diff", I.diff, "View Latest Changes") +
      mi("compact", I.squash, "Compact Context", known ? `${Math.round((used || 0) / max * 100)}% Used` : "") +
      (m.mode !== "live" && canWake(m, S.provider) ? mi("wake", I.mac, wakeActionLabel(m, S.provider)) : "") +
      (window.threadHasSwarm?.() ? mi("agents", I.agent, "Subsessions") : "") +
      (typeof window.openPanel === "function" ? mi("panel", I.mac, "Control Panel") : "") +
      mi("copy", I.copy, "Copy Thread ID") +
      (Native ? mi("share", I.share, "Share Last Reply") : "") +
      mi("archive", I.box, t ? "Archive Thread" : "Unarchive Thread", "", "", "danger");
    sh.onclick = async (e) => {
      const b = e.target.closest("[data-act]");
      if (!b) return;
      const act = b.dataset.act, c = conn();
      if(act==='rename'){openSheet('rename');return;}
      if(act==='agents'){openSheet('agents',{server:S.sid,parent:S.id,provider:S.provider});return;}
      if(act==='panel'){window.openPanel(S.sid,true);return;}
      if(act==='fork'){
        const source={server:S.sid,id:S.id,provider:S.provider};
        b.disabled=true;b.innerHTML=loadingHTML('Creating Fork');
        const ok=await forkConversation(source,{fromMenu:true});
        if(!ok && b.isConnected){b.disabled=false;b.innerHTML=`${I.fork}<span class="txt">Fork Chat</span>`;}
        return;
      }
      if (act === "diff") { openSheet("diff", {}); c.send({ op: "diff", id: S.id, key: "" }); return; }
      closeSheet();
      if (act === "copy") copyText(S.id);
      if (act === "share") {
        const last = [...S.turns].reverse().flatMap((t) => [...(t.items || [])].reverse()).find((i) => i && i.k === "assistant" && i.text);
        if (last) try { Native.share(last.text); } catch {}
      }
      if (act === "wake") { toast(S.provider === "antigravity" ? "Reconnecting" : S.provider === "grok" ? (m.mode === "external" ? "Taking Over Chat" : "Reconnecting") : S.provider === "claude" ? "Resuming Chat" : "Opening On Computer"); const a = await c.call({ op: "wake", id: S.id }, 20000); if (!a.ok) toast(nice(a.msg)); }
      if (act === "compact") {
        const external = m.mode === "external";
        const runCompact = async (confirmed = false) => {
          const takeover = S.provider === "claude" ? confirmed : (external || confirmed);
          let a = await c.call({ op: "compact", id: S.id, ...(takeover ? { takeover: true } : {}) }, 60000);
          if (!a.ok && takeover && /take over/i.test(a.msg || "")) {
            const woke = await c.call({ op: "wake", id: S.id }, 20000);
            if (woke.ok) a = await c.call({ op: "compact", id: S.id }, 60000);
            else a = woke;
          }
          if (!a.ok && a.needsTakeover && !confirmed) {
            openSheet("takeover", { computer: serverName(S.sid), reason: a.msg || "", onConfirm: () => runCompact(true) });
            return;
          }
          toast(a.ok ? "Compacting" : nice(a.msg));
        };
        if (external && m.running) {
          openSheet("takeover", { computer: serverName(S.sid), onConfirm: () => runCompact(true) });
        } else {
          await runCompact(false);
        }
      }
      if (act === "archive") {
        const op = t ? "archive" : "unarchive", id = S.id;
        const a = await c.call({ op, id }, 30000);
        if (!a.ok) { toast(nice(a.msg)); return; }
        toast(op === "archive" ? "Archived, Tap To Undo" : "Unarchived", op === "archive" ? () => c.call({ op: "unarchive", id }) : null);
        if (op === "archive") history.back();
      }
    };
  },

  takeover(sh, opts = {}) {
    const computer = opts.computer || "Your Computer";
    const lead = opts.reason
      ? `<p>${esc(opts.reason)}</p>`
      : `<p>This chat is open in another session on ${esc(computer)}.</p>`;
    sh.innerHTML = `<div class="grip"></div><h2>Continue Here?</h2>` +
      `<div class="app-update-body">${lead}` +
      `<p class="hint">Taking over closes that session and resumes the same chat in fastcontrol so only one copy edits your files. Any turn or background helper running there stops.</p></div>` +
      `<div class="sheet-actions"><button type="button" class="btn" data-takeover-cancel>Cancel</button><span class="grow"></span><button type="button" class="btn primary" data-takeover-confirm style="white-space:nowrap">Take Over</button></div>`;
    sh.onclick = (e) => {
      if (e.target.closest("[data-takeover-cancel]")) { closeSheet(); return; }
      if (e.target.closest("[data-takeover-confirm]")) {
        closeSheet();
        opts.onConfirm?.();
      }
    };
  },

  rename(sh) {
    const source={server:S.sid,id:S.id,provider:S.provider};
    const t=findThread(source.server,source.id) || {};
    const rawRenameTitle=cleanThreadText(t.displayTitle) || cleanThreadText(S.meta?.title) || cleanThreadText(t.title) || '';
    const title=typeof stripInlineMarkdown === "function" ? stripInlineMarkdown(rawRenameTitle) : rawRenameTitle;
    sh.innerHTML=`<div class="grip"></div><h2>Rename Chat</h2><div class="field"><label for="chat-title">Title</label><input id="chat-title" value="${esc(title)}" autocomplete="off"></div><p class="rename-error" role="status"></p><div class="sheet-actions"><button class="btn" data-rename-cancel>Cancel</button><span class="grow"></span><button class="btn primary" data-rename-save>Save</button></div>`;
    const field=sh.querySelector('input'),save=sh.querySelector('[data-rename-save]');
    const submit=async()=>{
      const name=field.value.trim();if(!name){field.focus();return;}
      save.disabled=true;save.innerHTML=loadingHTML('Saving');
      const c=conns.get(source.server),result=c ? await c.call({op:'rename',id:source.id,provider:source.provider,text:name},70000) : {ok:false,msg:'This Computer Is No Longer Paired'};
      if(S.sheet!=='rename' || S.sid!==source.server || S.id!==source.id || S.provider!==source.provider)return;
      save.disabled=false;save.textContent='Save';
      if(!result.ok){sh.querySelector('.rename-error').textContent=nice(result.msg);return;}
      const current=findThread(source.server,source.id);if(current)current.displayTitle=name;
      if(S.meta)S.meta.title=name;renderThreadHeader();closeSheet();
    };
    sh.onclick=e=>{if(e.target.closest('[data-rename-cancel]'))closeSheet();if(e.target.closest('[data-rename-save]'))submit();};
    field.onkeydown=e=>{if(e.key==='Enter'){e.preventDefault();if(!save.disabled)submit();}};
  },

  perms(sh) {
    const cur = permOf(S.meta);
    const list = S.provider === "claude" ? CLAUDE_PERMS : S.provider === "antigravity" ? antigravityPermsFor(S.meta) : S.provider === "grok" ? grokPermsFor(S.meta) : PERMS;
    const title = S.provider === "antigravity" || S.provider === "grok" ? "Execution Mode" : "Permissions";
    sh.innerHTML = `<div class="grip"></div><h2>${title}</h2>` +
      list.map((p) => mi(p.id, p.icon, p.name, p.d, cur && cur.id === p.id ? I.check : "", p.warn || p.id === "full" || p.id === "bypassPermissions" ? "warn" : "")).join("") +
      (cur && cur.id === "custom" ? mi("custom", I.gear, "Custom", esc(cur.d), I.check) : "");
    sh.onclick = (e) => {
      const b = e.target.closest("[data-act]");
      if (!b) return;
      const p = list.find((x) => x.id === b.dataset.act);
      closeSheet();
      if (p && (!cur || cur.id !== p.id)) applySettings(p.set, `${title}: ${p.name}`);
    };
  },

  model(sh) {
    const draw = () => {
      const m = S.meta || {};
      const models = (conn().models && conn().models.models) || [];
      const selected = findModel(m.model, models);
      sh.innerHTML = `<div class="grip"></div><h2>Model</h2>` +
        (models.length ? models.map((x) => mi("m:" + x.slug, "", esc(typeof sessionModelLabel === "function" ? sessionModelLabel(x) : modelDisplayName(x.slug, [x])), esc(x.description || ""), x===selected ? I.check : "")).join("") : conn().models?.error ? `<p class="hint">Could not load models.</p><button class="btn" data-model-retry>Try Again</button>` : `<p class="hint">${loadingHTML("Loading Models")}</p>`);
    };
    S.redraw = draw;
    conn().send({ op: "models" });
    draw();
    sh.onclick = (e) => {
      if(e.target.closest('[data-model-retry]')){conn().send({op:'models'});return;}
      const b = e.target.closest("[data-act]");
      if (!b) return;
      const slug = b.dataset.act.slice(2);
      closeSheet();
      const m = S.meta || {};
      if (slug === m.model) return;
      const mm = findModel(slug, (conn().models && conn().models.models) || []);
      const ch = { model: slug };
      // Keep the intelligence level when the new model supports it.
      if (mm && m.effort && !(mm.efforts || []).includes(m.effort)) ch.effort = mm.defaultEffort;
      applySettings(ch, "Model: " + (mm ? (typeof sessionModelLabel === "function" ? sessionModelLabel(mm) : modelDisplayName(mm.slug, [mm])) : shortModel(slug)));
    };
  },

  // Intelligence: a large segmented slider floating above the composer, as in
  // the ChatGPT app. Drag or tap a stop; the level applies on release.
  effort(sh) {
    const m = S.meta || {};
    const mm = findModel(m.model, conn()?.models?.models);
    const hasDefaultEffort = S.provider === "antigravity" || S.provider === "grok";
    const currentEffort = String(m.effort || "").trim().toLowerCase();
    const efforts = effectiveEfforts(providerEfforts(mm, S.provider), currentEffort, hasDefaultEffort);
    if(!efforts?.length){sh.innerHTML='<div class="grip"></div><h2>Intelligence</h2><p class="hint">Set automatically for this model.</p>';return;}
    let idx = Math.max(0, efforts.indexOf(currentEffort));
    const start = idx;
    sh.innerHTML = `<div class="eo-label"><b id="eo-level"></b> Intelligence</div>` +
      `<div class="eo-track" id="eo-track" role="slider" aria-label="Intelligence" aria-valuemin="0" aria-valuemax="${efforts.length - 1}" tabindex="0">` +
      `<div class="eo-fill"></div>${efforts.map(() => '<span class="eo-dot"></span>').join("")}<div class="eo-knob"></div></div>`;
    const track = sh.querySelector("#eo-track");
    const fill = track.querySelector(".eo-fill"), knob = track.querySelector(".eo-knob");
    const dots = [...track.querySelectorAll(".eo-dot")];
    const geom = () => {
      const w = track.clientWidth, pad = 10, k = knob.offsetWidth;
      const x0 = pad + k / 2, x1 = w - pad - k / 2;
      return { pad, k, x0, step: efforts.length > 1 ? (x1 - x0) / (efforts.length - 1) : 0 };
    };
    const paint = () => {
      const g = geom();
      const cx = g.x0 + g.step * idx;
      knob.style.transform = `translateX(${cx - g.k / 2 - g.pad}px)`;
      fill.style.width = `${cx + g.k / 2 - g.pad}px`;
      dots.forEach((d, j) => { d.style.left = `${g.x0 + g.step * j - 5}px`; d.classList.toggle("in", j <= idx); });
      sh.querySelector("#eo-level").textContent = effortName(efforts[idx]);
      track.setAttribute("aria-valuenow", idx);
      track.setAttribute("aria-valuetext", effortName(efforts[idx]));
    };
    const at = (clientX) => {
      const g = geom(), r = track.getBoundingClientRect();
      const j = Math.round((clientX - r.left - g.x0) / (g.step || 1));
      return Math.max(0, Math.min(efforts.length - 1, j));
    };
    const set = (j) => { if (j !== idx) { idx = j; paint(); buzz(6); } };
    const commit = () => {
      setTimeout(() => { if (S.sheet === "effort") closeSheet(); }, 260);
      if (idx !== start) applySettings({ effort: efforts[idx] }, "Intelligence: " + effortName(efforts[idx]));
    };
    track.onpointerdown = (e) => { track.setPointerCapture(e.pointerId); track.classList.add("drag"); set(at(e.clientX)); };
    track.onpointermove = (e) => { if (track.hasPointerCapture(e.pointerId)) set(at(e.clientX)); };
    track.onpointerup = (e) => { track.classList.remove("drag"); if (track.hasPointerCapture(e.pointerId)) commit(); };
    track.onkeydown = (e) => {
      if (e.key === "ArrowRight" || e.key === "ArrowUp") { set(Math.min(efforts.length - 1, idx + 1)); e.preventDefault(); }
      if (e.key === "ArrowLeft" || e.key === "ArrowDown") { set(Math.max(0, idx - 1)); e.preventDefault(); }
      if (e.key === "Enter") commit();
    };
    requestAnimationFrame(() => { track.classList.add("still"); paint(); requestAnimationFrame(() => track.classList.remove("still")); });
  },

  diff(sh) {
    sh.innerHTML = `<div class="diff-head"><button class="icon-btn" data-x="close" aria-label="Close">${I.close}</button><h2>Changes</h2></div><div class="diff-files hidden"></div><div class="diff-body">${loadingHTML("Loading Changes")}</div>`;
    sh.onclick = (e) => {
      if (e.target.closest("[data-x=close]")) closeSheet();
      const f = e.target.closest("[data-f]");
      if (f) { const el = sh.querySelector("#df" + f.dataset.f); if (el) el.scrollIntoView({ block: "start" }); }
    };
  },

  computers(sh) {
    const iconFor = (x) => {
      const p = typeof x === "string"
        ? (window.panelState?.data?.get?.(x)?.platform || S.servers.find((s) => s.id === x)?.platform || "")
        : (x?.platform || "");
      return String(p).toLowerCase() === "android" ? (I.phone || I.mac) : I.mac;
    };
    const draw = () => {
      const multi = S.servers.length > 1;
      const rows = S.servers.map((s) => {
        const c = conns.get(s.id);
        const healthy = c?.ok && c.state !== "wait";
        const detail = healthy ? "" : computerStatus(c);
        const side = S.machine === s.id ? I.check : `<span class="dot ${computerDotClass(c)}"></span>`;
        return mi("m:" + s.id, iconFor(s), s.name || hostOf(s.url), detail, side);
      }).join("");
      const allRow = multi ? mi("m:all", I.mac, "All Computers", "", S.machine === "all" ? I.check : "") : "";
      const activeId = activeMacId();
      const panelRow = activeId && typeof window.openPanel === "function" ? mi("panel:" + activeId, iconFor(activeId), `Open ${serverName(activeId)} Control Panel`, "", I.chev) : "";
      const addRow = mi("add", I.plus, "Add Computer", "", I.chev);
      sh.innerHTML = `<div class="grip"></div><h2>Computers</h2>${rows}${allRow}${panelRow}${addRow}`;
    };
    S.redraw = draw;
    draw();
    sh.onclick = (event) => {
      const button = event.target.closest("[data-act]");
      if (!button) return;
      const act = button.dataset.act;
      if (act === "add") { closeSheet(true); openSheet("macs"); return; }
      if (act.startsWith("panel:")) { window.openPanel?.(act.slice(6), true); return; }
      if (act.startsWith("m:")) { closeSheet(true); setHomeMachine(act.slice(2)); }
    };
  },
  macs(sh) {
    const notifyItems = [
      { key: "completed", title: "Turn Completed", desc: "Notify When An Agent Finishes A Turn" },
      { key: "attention", title: "Questions And Approvals", desc: "Notify When An Agent Needs Input Or Permission" },
      { key: "failed", title: "Turn Failed", desc: "Notify When A Turn Fails" },
    ];
    const readPrefs = () => (typeof loadNotificationPrefs === "function" ? loadNotificationPrefs() : { completed: true, attention: true, failed: true });
    const readNearby = () => {
      if (!Native?.getDiscoveredRelays) return [];
      try {
        const list = JSON.parse(Native.getDiscoveredRelays());
        if (!Array.isArray(list)) return [];
        const pairedOrigins = new Set(S.servers.flatMap((s) => [s.url, ...(s.alts || [])]).map((u) => String(u || "").replace(/\/+$/, "").toLowerCase()));
        return list.filter((it) => it && it.url && !it.serverId && !pairedOrigins.has(String(it.url).replace(/\/+$/, "").toLowerCase()));
      } catch { return []; }
    };
    let localPairCode = null;
    const isDesktop = ["macos", "windows"].includes(Native?.clientPlatform?.());
    const localId = isDesktop ? (Native?.localServerId?.() || "this-mac") : "";
    const draw = () => {
      const notif = Native ? (() => { try { return Native.notificationsEnabled(); } catch { return false; } })() : true;
      const prefs = readPrefs();
      const nearby = readNearby();
      const prevUrl = sh.querySelector("#sv-url")?.value || "";
      const prevTok = sh.querySelector("#sv-token")?.value || "";
      const prevName = sh.querySelector("#sv-name")?.value || "";
      const prevPin = sh.querySelector("#sv-url")?.dataset.pin || "";
      const prevAlts = sh.querySelector("#sv-url")?.dataset.alts || "";
      const prevPlatform = sh.querySelector("#sv-url")?.dataset.platform || "";
      const notifyControls = `<h3>Notifications</h3>` +
        (Native && !isDesktop ? `<button type="button" role="switch" aria-checked="${notif}" class="switch-row" data-x="notif" title="Enable Background Alerts On This Phone"><span>Push Notifications</span><span class="switch" aria-hidden="true"></span></button>` : "") +
        notifyItems.map((item) => {
          const on = prefs[item.key] !== false;
          const dim = Native && !isDesktop && !notif ? " muted" : "";
          return `<button type="button" role="switch" aria-checked="${on}" class="switch-row${dim}" data-notify-pref="${item.key}" title="${item.desc}"><span>${item.title}</span><span class="switch" aria-hidden="true"></span></button>`;
        }).join("");
      const localConn = localId ? conns.get(localId) : [...conns.values()].find((x) => x?.ok);
      const pairCodeHTML = localConn?.ok
        ? `<h3>Pair Another Device</h3>` +
          (localPairCode
            ? `<div class="pair-code-box"><span class="pair-code-val mono">${esc(localPairCode.formatted)}</span><button type="button" class="btn" data-x="copy-pair-code">Copy Code</button><button type="button" class="btn" data-x="gen-pair-code">New Code</button></div>`
            : `<button type="button" class="mi" data-x="gen-pair-code">${I.lock}<span class="txt">Show 6-Digit Pairing Code</span>${I.chev}</button>`)
        : "";
      const iconFor = (x) => (String(x?.platform || "").toLowerCase() === "android" ? (I.phone || I.mac) : I.mac);
      const nearbyHTML = nearby.length
        ? `<h3>Nearby Computers</h3>` + nearby.map((n) =>
            `<button type="button" class="mi computer" data-nearby-url="${esc(n.url)}" data-nearby-name="${esc(n.name || n.host || "")}" data-nearby-alts="${esc(JSON.stringify(n.alts || []))}" data-nearby-platform="${esc(n.platform || "")}"${n.tls ? ' title="Enter The 6-Digit Pairing Code From This Computer"' : ""}>${iconFor(n) || ""}<span class="txt">${esc(n.name || n.host || hostOf(n.url))}<span class="d">${esc(n.url)}</span></span>${I.chev}</button>`
          ).join("")
        : "";

      const hostModeHTML = (!isDesktop && typeof Native?.openAndroidHostSettings === "function")
        ? (() => {
            let label = "Off";
            try {
              const hs = JSON.parse(Native.getAndroidHostState?.() || "null");
              if (hs && hs.enabled) {
                if (hs.streaming) label = "Streaming";
                else if (hs.running && hs.turboAvailable) label = "Turbo 120 FPS";
                else if (hs.running) label = "Ready";
                else label = "Starting";
              }
            } catch {}
            return `<h3>This Phone</h3>` + mi("host-mode", I.phone || I.mac, "Host Mode", label, I.chev);
          })()
        : "";
      const macSetupHTML = (isDesktop && Native?.clientPlatform?.() === "macos" && typeof Native?.getMacOnboardingState === "function")
        ? (() => {
            let label = "Ready";
            try {
              const st = JSON.parse(Native.getMacOnboardingState() || "null");
              if (st && (st.inReadOnlyVolume || !st.daemonRunning || !st.screenRecording || !st.accessibility)) label = "Action Needed";
            } catch {}
            return `<h3>This Mac</h3>` + mi("mac-onboarding", I.shieldok || I.gear, "Setup Guide", label, I.chev);
          })()
        : "";

      const rawVer = String((typeof Native?.appVersion === "function" ? Native.appVersion() : "") || "0.8.3").trim() || "0.8.3";
      const appVer = /^v/i.test(rawVer) ? "v" + rawVer.slice(1) : "v" + rawVer;
      const githubSVG = '<svg class="agent-ico" viewBox="0 0 24 24" aria-hidden="true"><path d="M12 .297c-6.63 0-12 5.373-12 12 0 5.303 3.438 9.8 8.205 11.385.6.113.82-.258.82-.577 0-.285-.01-1.04-.015-2.04-3.338.724-4.042-1.61-4.042-1.61C4.422 18.07 3.633 17.7 3.633 17.7c-1.087-.744.084-.729.084-.729 1.205.084 1.838 1.236 1.838 1.236 1.07 1.835 2.809 1.305 3.495.998.108-.776.417-1.305.76-1.605-2.665-.3-5.466-1.332-5.466-5.93 0-1.31.465-2.38 1.235-3.22-.135-.303-.54-1.523.105-3.176 0 0 1.005-.322 3.3 1.23.96-.267 1.98-.399 3-.405 1.02.006 2.04.138 3 .405 2.28-1.552 3.285-1.23 3.285-1.23.645 1.653.24 2.873.12 3.176.765.84 1.23 1.91 1.23 3.22 0 4.61-2.805 5.625-5.475 5.92.42.36.81 1.096.81 2.22 0 1.606-.015 2.896-.015 3.286 0 .315.21.69.825.57C20.565 22.092 24 17.592 24 12.297c0-6.627-5.373-12-12-12"/></svg>';
      const aboutHTML = `<h3>About</h3>` +
        `<div class="mi about-row"><img class="about-icon" src="icon.svg" alt="" width="20" height="20"><span class="txt">FastControl<span class="d">${esc(appVer)}</span></span></div>` +
        `<a class="mi about-link" href="https://github.com/qazi0/fastcontrol" target="_blank" rel="noopener noreferrer">${githubSVG}<span class="txt">GitHub<span class="d">github.com/qazi0/fastcontrol</span></span>${I.chev || ""}</a>`;

      sh.innerHTML = `<div class="grip"></div><h2>Settings</h2>` +
        (S.servers.length ? `<h3>Computers</h3>` : "") +
        S.servers.map((s) => {
          const c = conns.get(s.id);
          return `<button type="button" class="mi computer" data-panel="${esc(s.id)}">${iconFor(s) || ""}<span class="txt">${esc(s.name || hostOf(s.url))}<span class="d computer-status" data-computer-status="${esc(s.id)}">${esc(computerStatus(c))}</span></span><span class="dot ${computerDotClass(c)}"></span>${I.chev}</button>`;
        }).join("") +
        hostModeHTML +
        macSetupHTML +
        pairCodeHTML +
        notifyControls +
        (Native?.checkAppUpdates ? mi('app-updates',I.download,'Check For Updates','fastcontrol '+esc(Native.appVersion()),I.chev) : '') +
        nearbyHTML +
        `<h3>Add A Computer</h3>` +
        (Native?.scanPairingQr ? `<div class="field"><button type="button" class="btn primary scan-qr-btn scan-qr-block" data-x="scan-qr">${I.qr}<span>Scan QR Code</span></button></div>` : "") +
        `<div class="field"><input id="sv-url" placeholder="Pairing Link Or http://100.64.0.2:8787" autocomplete="off" autocapitalize="off" spellcheck="false" inputmode="url"></div>` +
        `<div class="field"><input id="sv-token" placeholder="6-Digit Pairing Code Or Token" autocomplete="off" autocapitalize="off" spellcheck="false"></div>` +
        `<div class="field"><input id="sv-name" placeholder="Name (Optional)" autocomplete="off"></div>` +
        `<div class="sheet-actions"><span class="grow"></span><button class="btn primary" data-x="add">Add Computer</button></div>` +
        aboutHTML;
      const u = sh.querySelector("#sv-url");
      if (u) {
        if (prevUrl) u.value = prevUrl;
        if (prevPin) u.dataset.pin = prevPin;
        if (prevAlts) u.dataset.alts = prevAlts;
        if (prevPlatform) u.dataset.platform = prevPlatform;
        if (prevTok) sh.querySelector("#sv-token").value = prevTok;
        if (prevName) sh.querySelector("#sv-name").value = prevName;
        u.oninput = () => {
          u.dataset.pin="";
          u.dataset.alts="";
          u.dataset.platform="";
          const m = u.value.match(/^(https?:\/\/[^/#?\s]+)\/?#t=([0-9a-f]+)/) || u.value.match(/^fastcontrol:\/\/pair\?(.*)$/);
          if (!m) return;
          if (m[2]) { const hp=new URLSearchParams(new URL(u.value).hash.slice(1));u.dataset.pin=hp.get("pin") || "";u.dataset.platform=hp.get("platform") || "";u.value = m[1]; sh.querySelector("#sv-token").value = m[2]; }
          else { const p = new URLSearchParams(m[1]); u.dataset.pin=p.get("pin") || ""; u.dataset.alts=p.get("alts") || ""; u.dataset.platform=p.get("platform") || ""; u.value = p.get("url") || ""; sh.querySelector("#sv-token").value = p.get("t") || ""; sh.querySelector("#sv-name").value = p.get("name") || ""; }
        };
      }
    };
    S.redraw = draw;
    draw();
    sh.onclick = async (e) => {
      if (e.target.closest('[data-act="host-mode"]')) { closeSheet(); try { Native.openAndroidHostSettings(); } catch {} return; }
      if (e.target.closest('[data-act="mac-onboarding"]')) { openSheet("onboarding"); return; }
      if(e.target.closest('[data-act="app-updates"]')){openSheet('update');Native.checkAppUpdates(true);return;}
      const nearbyBtn = e.target.closest("[data-nearby-url]");
      if (nearbyBtn) {
        const u = sh.querySelector("#sv-url");
        const n = sh.querySelector("#sv-name");
        const t = sh.querySelector("#sv-token");
        if (u) { u.value = nearbyBtn.dataset.nearbyUrl || ""; u.dataset.pin = ""; u.dataset.alts = nearbyBtn.dataset.nearbyAlts || ""; u.dataset.platform = nearbyBtn.dataset.nearbyPlatform || ""; }
        if (n) n.value = nearbyBtn.dataset.nearbyName || "";
        t?.focus();
        return;
      }
      const computer=e.target.closest("[data-panel]");
      if(computer){window.openPanel?.(computer.dataset.panel,true);return;}
      const prefBtn = e.target.closest("[data-notify-pref]");
      if (prefBtn) {
        const key = prefBtn.dataset.notifyPref;
        const current = readPrefs();
        const next = { ...current, [key]: !(current[key] !== false) };
        if (typeof saveNotificationPrefs === "function") saveNotificationPrefs(next);
        draw();
        const item = notifyItems.find((it) => it.key === key);
        if (item) toast(`${item.title} ${next[key] ? "On" : "Off"}`);
        return;
      }
      const xBtn = e.target.closest("[data-x]");
      const x = xBtn?.dataset.x;
      if (x === "scan-qr") {
        try { Native?.scanPairingQr?.(); } catch {}
        return;
      }
      if (x === "notif") {
        const on = xBtn.getAttribute("aria-checked") !== "true";
        try { Native.setNotifications(on); } catch {}
        draw();
        toast(on ? "Notifications On" : "Notifications Off");
      }
      if (x === "gen-pair-code") {
        const targetConn = localId ? conns.get(localId) : [...conns.values()].find((c) => c?.ok);
        if (!targetConn?.ok) { toast("Connect To This Computer First"); return; }
        xBtn.disabled = true;
        try {
          const r = await fetch(targetConn.base + "/api/pair/code", {
            method: "POST",
            headers: { Authorization: "Bearer " + targetConn.s.token },
            signal: AbortSignal.timeout(5000),
          });
          if (!r.ok) throw Error("Update This Computer's Relay First");
          const d = await r.json();
          if (!d?.code) throw Error("Could Not Generate Pairing Code");
          localPairCode = { code: d.code, formatted: d.formatted || d.code };
          draw();
        } catch (err) {
          toast(nice(err?.message || "Could Not Generate Pairing Code"));
          xBtn.disabled = false;
        }
        return;
      }
      if (x === "copy-pair-code") {
        if (localPairCode?.code) copyText(localPairCode.code);
        return;
      }
      if (x === "add") {
        const urlInput = sh.querySelector("#sv-url");
        let url = urlInput.value.trim();
        let token = sh.querySelector("#sv-token").value.trim();
        let pin = urlInput.dataset.pin || "";
        let platform = String(urlInput.dataset.platform || "").trim().toLowerCase();
        let alts = [];
        try { const parsed = JSON.parse(urlInput.dataset.alts || "[]"); if (Array.isArray(parsed)) alts = parsed; } catch {}
        let name = sh.querySelector("#sv-name").value.trim();
        if (!url || !token) { toast("Enter The Address And Pairing Code"); return; }
        if (!/^https?:\/\//.test(url)) url = "http://" + url;
        url = url.replace(/\/+$/, "");
        if (url.startsWith("http://") && !/:\d+$/.test(url)) url += ":8787";
        const digitsOnly = token.replace(/[\s-]+/g, "");
        const isSixDigitCode = /^\d{6}$/.test(digitsOnly);
        if (isSixDigitCode) {
          xBtn.disabled = true; xBtn.textContent = "Pairing";
          try {
            const r = await fetch(url + "/api/pair/exchange", {
              method: "POST",
              headers: { "Content-Type": "application/json" },
              body: JSON.stringify({ code: digitsOnly }),
              fcPinExchange: true,
              signal: AbortSignal.timeout(8000),
            });
            const d = await r.json().catch(() => null);
            if (!r.ok || !d?.ok || !d?.token) {
              throw Error(d?.error || (r.status === 404 ? "Update That Computer's Relay For 6-Digit Codes" : "Invalid Or Expired Pairing Code"));
            }
            const peerPin = (r.headers?.get?.("X-FC-Peer-Pin") || "").toLowerCase();
            if (url.startsWith("https://") && d.pin && peerPin && peerPin !== String(d.pin).toLowerCase()) {
              throw Error("Certificate Pin Mismatch");
            }
            token = d.token;
            pin = String(d.pin || peerPin || "").toLowerCase();
            if (!name && d.name) name = String(d.name);
            if (d.platform) platform = String(d.platform).trim().toLowerCase();
            if (Array.isArray(d.urls)) alts = [...alts, ...d.urls];
            const existed = findMatchingServer(url, token, pin, alts) >= 0;
            const s = addServer({ url, token, name, custom: !!sh.querySelector("#sv-name").value.trim(), pin, alts, platform });
            S.machine = s.id; store.set("machine", s.id);
            syncActiveConns(false);
            closeSheet(); renderHome();
            toast((existed ? "Updated " : "Paired With ") + (s.name || hostOf(s.url)));
          } catch (err) {
            toast(nice(err?.message || ("Cannot Reach " + url)));
          } finally {
            xBtn.disabled = false; xBtn.textContent = "Add Computer";
          }
          return;
        }
        if(pin && (!Native?.prepareRelayPairing || !Native.prepareRelayPairing(url,token,pin))){toast('Open this secure pairing link in the latest FastControl app');return;}
        xBtn.disabled = true; xBtn.textContent = "Checking";
        let ok = false, msg = "";
        try { const r = await fetch(url + "/auth?t=" + encodeURIComponent(token)); ok = r.ok; msg = r.status === 401 ? "Wrong Token" : "Relay Error " + r.status; }
        catch { msg = "Cannot Reach " + url; }
        xBtn.disabled = false; xBtn.textContent = "Add Computer";
        if (!ok) { Native?.clearRelayPairing?.();toast(msg); return; }
        const existed = findMatchingServer(url, token, pin, alts) >= 0;
        const s = addServer({ url, token, name, custom: !!name, pin, alts, platform });
        Native?.clearRelayPairing?.();
        S.machine = s.id; store.set("machine", s.id);
        syncActiveConns(false);
        closeSheet(); renderHome();
        toast((existed ? "Updated " : "Paired With ") + (s.name || hostOf(s.url)));
      }
    };
  },
  onboarding(sh, opts) {
    window.renderMacOnboardingSheet?.(sh, opts);
  },
};

// ------------------------------------------------------- Android intents --

window.onQrScanResult = function (result) {
  if (!result || typeof result !== "object") return;
  if (!result.ok) {
    if (!result.cancelled && result.message) toast(nice(result.message));
    return;
  }
  const url = String(result.url || "").trim();
  const token = String(result.token || "").trim();
  if (!url || !token) {
    toast("Invalid Pairing QR Code");
    return;
  }
  try {
    const name = String(result.name || "").trim();
    const pin = String(result.pin || "").trim();
    const alts = Array.isArray(result.alts) ? result.alts : [];
    const platform = String(result.platform || "").trim().toLowerCase();
    const existed = findMatchingServer(url, token, pin, alts) >= 0;
    const s = addServer({ url, token, name, custom: false, pin, alts, platform });
    S.machine = s.id;
    store.set("machine", s.id);
    syncActiveConns(false);
    if (S.sheet === "macs") closeSheet();
    renderHome();
    toast((existed ? "Updated " : "Paired With ") + (s.name || hostOf(s.url)));
  } catch (err) {
    toast(nice(err?.message || "Invalid Pairing QR Code"));
  }
};

window.onAndroidIntent = function () {
  if (!Native) return;
  let it;
  try { const j = Native.consumeLaunchIntent(); if (!j) return; it = JSON.parse(j); } catch { return; }
  if (it.type === "pair" && it.url && it.token) {
    const alts = Array.isArray(it.alts) ? it.alts : [];
    const platform = String(it.platform || "").trim().toLowerCase();
    const existed = findMatchingServer(it.url, it.token, it.pin || "", alts) >= 0;
    const s = addServer({ url: it.url, token: it.token, name: it.name || "", pin: it.pin || "", alts, platform });
    S.machine = s.id; store.set("machine", s.id);
    syncActiveConns(false);
    toast((existed ? "Updated " : "Paired With ") + (s.name || hostOf(s.url)));
    if (S.view === "home") renderHome();
  } else if (it.type === "thread" && it.thread) {
    const provider = PROVIDERS.includes(it.provider) ? it.provider : "codex";
    if (S.view === "thread" && S.sid === it.server && S.id === it.thread && S.provider === provider) {
      window.restoreVoiceSession(); return;
    }
    if (Native.getVoiceSession) {
      try {
        const capture=JSON.parse(Native.getVoiceSession());
        if (capture.id && capture.thread===it.thread && capture.server===it.server && capture.provider===provider) { dismissedVoiceReturnId.delete(capture.id);window.restoreVoiceSession();return; }
        if (capture.id && Native.cancelVoiceSession && !(capture.phase==='error' && capture.retryable)) {
          cancelledVoices.add(capture.id);
          while (cancelledVoices.size>32) cancelledVoices.delete(cancelledVoices.values().next().value);
          if (["transcript","error","cancelled"].includes(capture.phase)) {
            const key=voiceDraftKey(capture.server,capture.thread,capture.provider,store.get('voice-target:'+capture.id,'')), previous=store.get(key,null);
            if (previous?.id !== capture.id) store.set(key,{id:capture.id,text:[previous?.text ?? capture.draft ?? "",capture.phase === "transcript" ? (capture.text || "").trim() : ""].filter(Boolean).join(" ")});
            if (S.sid===capture.server && S.id===capture.thread && S.provider===capture.provider) {input.value="";voiceState.phase="idle";voiceState.id="";voiceState.target="";renderVoice();autosize();}
            Native.acknowledgeVoice(capture.id);
          } else Native.cancelVoiceSession(capture.id);
        }
      } catch {}
    }
    selectProvider(provider,false);
    // Reuse an open sheet's history entry; going back first would race the push.
    const reuse = !!S.sheet;
    if (reuse) closeSheet(true);
    if (reuse) { history.replaceState({ view: "thread", sid: it.server, id: it.thread, provider }, ""); openThread(it.server, it.thread, false); }
    else openThread(it.server, it.thread, true);
  }
};

// ------------------------------------------------------------------- boot --

let appUpdate = {phase:'idle'}, appUpdateOffered = '', appUpdateInstallWanted = false;
function requestAppUpdateInstall() {
 if(S.id && input.value.trim()) {
  const key=voiceDraftKey(), previous=store.get(key,null);
  store.set(key,{id:previous?.id || 'app-update',text:input.value});
 }
 Native.installAppUpdate();
}
function considerAppUpdate() {
 if(!Native?.checkAppUpdates || document.hidden || S.covered || S.sheet || voiceState.phase!=='idle' || input.value.trim() || S.meta?.running || S.meta?.requests?.length || pendingAsk()) return;
 if(appUpdate.automatic && appUpdate.offer && ['available','ready'].includes(appUpdate.phase) && appUpdateOffered!==appUpdate.version) {
  appUpdateOffered=appUpdate.version;openSheet('update');
 }
}
window.onAppUpdate = state => {
 appUpdate=state;
 if(S.sheet==='update')S.redraw?.();
 if(state.phase==='ready' && appUpdateInstallWanted && !document.hidden) {appUpdateInstallWanted=false;requestAppUpdateInstall();}
 if(state.phase==='error')appUpdateInstallWanted=false;
 considerAppUpdate();
};
window.restoreAppUpdates = () => {
 if(!Native?.appUpdateState || document.hidden)return;
 try{window.onAppUpdate(JSON.parse(Native.appUpdateState()));}catch{}
 Native.checkAppUpdates(false);
};
if(Native?.checkAppUpdates) {
 setTimeout(()=>window.restoreAppUpdates(),1500);
 setInterval(considerAppUpdate,15000);
 document.addEventListener('visibilitychange',()=>{if(!document.hidden)window.restoreAppUpdates();});
}

adoptPairingLink();
loadNotificationPrefs();
if (S.servers.length && Native?.getServers) {
  try { mergeNativeServers(S.servers, JSON.parse(Native.getServers())); } catch {}
}
history.replaceState({view:"home",provider:S.provider}, "");
syncConns();
if (Native) saveServers();
if (Native) syncNativeDiscoveries();
selectProvider(S.provider,false);
mark("firstRender");
if (Native) window.onAndroidIntent();
window.finishVoiceRestore = () => {
  voicePageReady = true;
  window.restoreVoiceSession();
  const cached = S.id && store.get(voiceDraftKey(), null);
  if (Native && !document.hidden && voiceState.phase === "idle" && cached?.id) { input.value=cached.text;autosize(); }
};
window.addEventListener("load", () => { voicePageReady=true;window.restoreVoiceSession();window.restoreAttachmentUploads(); }, {once:true});
if(document.readyState==='complete')window.restoreAttachmentUploads();
document.addEventListener('visibilitychange',()=>{if(document.hidden)persistAttachmentBatches();else window.restoreAttachmentUploads();});
if (document.readyState === "complete") window.finishVoiceRestore();
if (!Native && "serviceWorker" in navigator && window.isSecureContext && location.protocol === "https:") navigator.serviceWorker.register("sw.js").catch(() => {});
