// Network-first cache for the app shell only. Relay responses are never cached,
// because they can hold chat data and their URLs can carry the pairing token.
const CACHE = "fastcontrol-v38";
const SHELL = ["./", "index.html", "messages.js", "app.js", "new-chat.js", "organization.js", "transcripts.js", "transcript-worker.js", "agents.js", "swarm.js", "usage.js", "panel.js", "documents.js", "style.css", "manifest.json", "icon.svg", "fonts/Ubuntu-R.woff2", "fonts/Ubuntu-M.woff2", "fonts/Ubuntu-B.woff2", "fonts/UbuntuMono-R.woff2"];
const SHELL_URLS = new Set(SHELL.map((path) => new URL(path, self.location.href).href));
self.addEventListener("install", (e) => e.waitUntil(caches.open(CACHE).then((c) => c.addAll(SHELL)).then(() => self.skipWaiting())));
self.addEventListener("activate", (e) => e.waitUntil(
  caches.keys()
    .then((keys) => Promise.all(keys.filter((key) => key.startsWith("fastcontrol-") && key !== CACHE).map((key) => caches.delete(key))))
    .then(() => self.clients.claim())
));
self.addEventListener("fetch", (e) => {
  if (e.request.method !== "GET" || !SHELL_URLS.has(e.request.url.split("#")[0])) return;
  e.respondWith(fetch(e.request).then((r) => {
    if (r.ok) {
      const copy = r.clone();
      e.waitUntil(caches.open(CACHE).then((c) => c.put(e.request, copy)));
    }
    return r;
  }).catch(() => caches.match(e.request)));
});
