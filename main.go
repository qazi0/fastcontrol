// fastcontrol serves coding sessions from Codex, Claude Code, Antigravity, and Grok over LAN or Tailscale.
package main

import (
	"context"
	"crypto/rand"
	"crypto/subtle"
	"crypto/tls"
	"embed"
	"encoding/hex"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"io/fs"
	"log"
	"net"
	"net/http"
	neturl "net/url"
	"os"
	"os/signal"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"time"

	"github.com/coder/websocket"
	"github.com/mdp/qrterminal/v3"
)

//go:embed web
var webFS embed.FS

func loadToken(path string) (string, error) {
	if b, err := os.ReadFile(path); err == nil {
		if t := strings.TrimSpace(string(b)); len(t) >= 32 {
			return t, nil
		}
	}
	var b [24]byte
	if _, err := rand.Read(b[:]); err != nil {
		return "", err
	}
	t := hex.EncodeToString(b[:])
	if err := os.MkdirAll(filepath.Dir(path), 0o700); err != nil {
		return "", err
	}
	return t, os.WriteFile(path, []byte(t+"\n"), 0o600)
}

// autoAddrs picks loopback, Tailscale and physical LAN interfaces.
// A separate VPN default route must not hide Wi-Fi or Ethernet.
func autoAddrs() (addrs []string, preferred string) {
	addrs = []string{"127.0.0.1"}
	_, cgnat, _ := net.ParseCIDR("100.64.0.0/10")
	ifaces, _ := net.Interfaces()
	for _, ifc := range ifaces {
		if ifc.Flags&net.FlagUp == 0 || ifc.Flags&net.FlagLoopback != 0 {
			continue
		}
		as, _ := ifc.Addrs()
		for _, a := range as {
			if ipn, ok := a.(*net.IPNet); ok && ipn.IP.To4() != nil && (cgnat.Contains(ipn.IP.To4()) || (physicalLANInterface(ifc.Name) && ipn.IP.IsPrivate())) {
				addrs = append(addrs, ipn.IP.String())
				if preferred == "" || cgnat.Contains(ipn.IP) {
					preferred = ipn.IP.String()
				}
			}
		}
	}

	if preferred == "" {
		preferred = "127.0.0.1"
	}
	return addrs, preferred
}

func main() {
	home, _ := os.UserHomeDir()
	port := flag.Int("port", 8787, "port to listen on")
	bind := flag.String("bind", "auto", "comma-separated IPs to bind, or 'auto' for loopback, Tailscale and physical LAN addresses")
	tokenFile := flag.String("token-file", filepath.Join(home, ".fastcontrol", "token"), "pairing token file (created if missing)")
	ipcPath := flag.String("ipc", defaultIPCPath(), "desktop app IPC socket")
	asarFlag := flag.String("asar", "", "desktop app bundle, checked for IPC protocol changes")
	installSpeech := flag.Bool("install-speech", false, "download and prepare the local speech model")
	speechStatus := flag.Bool("speech-status", false, "print local speech model availability and exit")
	usageJSON := flag.Bool("usage-json", false, "print this computer usage and limits as JSON, then exit")
	secure := flag.Bool("tls", false, "encrypt network connections; pair Android with the printed certificate fingerprint")
	noQR := flag.Bool("no-qr", false, "do not print the pairing QR code")
	pair := flag.Bool("pair", false, "show the running relay's pairing QR and exit")
	flag.Parse()
	if *pair {
		data, err := os.ReadFile(*tokenFile)
		if err != nil {
			log.Fatal("Install and start fastcontrol before pairing")
		}
		ctx, cancel := context.WithTimeout(context.Background(), 8*time.Second)
		defer cancel()
		if err = printPairing(ctx, *port, strings.TrimSpace(string(data)), os.Stdout); err != nil {
			log.Fatal(err)
		}
		return
	}
	if *installSpeech {
		if err := newSpeech().install(); err != nil {
			log.Fatal(err)
		}
		fmt.Println("Local Speech Transcription Is Ready")
		return
	}
	if *speechStatus {
		fmt.Println(string(mustJSON(newSpeech().capability())))
		return
	}
	if *usageJSON {
		fmt.Println(string(mustJSON(newUsageManager(home).collect(time.Now()))))
		return
	}
	log.SetFlags(log.Ltime)

	token, err := loadToken(*tokenFile)
	if err != nil {
		log.Fatalf("token: %v", err)
	}
	db := stateDBPath()
	_, codexErr := codexBin()
	if db == "" && claudeBinary() == "" && codexErr != nil && agyBinary() == "" && !antigravityHasDB("") && grokBinary() == "" && !grokHasSessions("") {
		log.Fatalf("Install Codex, Claude Code, Antigravity, Or Grok Before Starting fastcontrol")
	}

	asar := *asarFlag
	if asar == "" {
		asar = desktopBundlePath()
	}
	if asar == "" {
		log.Printf("Codex Uses The Local CLI On This Platform")
	} else if drift, err := checkProtocolDrift(asar); err != nil {
		log.Printf("WARNING: could not verify the desktop IPC protocol (%v); live mode may fail", err)
	} else if len(drift) > 0 {
		log.Printf("WARNING: the desktop app changed its IPC protocol; live mode may fail until ipc.go is updated:")
		for _, d := range drift {
			log.Printf("  %s", d)
		}
	} else {
		log.Printf("desktop IPC protocol versions match")
	}

	runCtx, stopSignals := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stopSignals()

	ipc := NewIPCClient(*ipcPath)
	hub := NewHub(ipc, db)
	ipc.SetActivity(hub.activity)
	if runtime.GOOS == "linux" {
		hub.headless = newHeadlessCodex(hub)
	} else {
		go ipc.RunContext(runCtx)
	}
	hub.claude = newClaudeManager(hub)
	go hub.claude.run(runCtx)
	hub.antigravity = newAntigravityManager(hub)
	antigravityDone := make(chan struct{})
	go func() {
		defer close(antigravityDone)
		hub.antigravity.run(runCtx)
	}()
	hub.grok = newGrokManager(hub)
	grokDone := make(chan struct{})
	go func() {
		defer close(grokDone)
		hub.grok.run(runCtx)
	}()
	go hub.RunList(runCtx)

	sub, _ := fs.Sub(webFS, "web")
	static := http.FileServer(http.FS(sub))
	mux := http.NewServeMux()
	mux.Handle("/", http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-cache")
		static.ServeHTTP(w, r)
	}))
	authed := func(r *http.Request) bool {
		t := r.URL.Query().Get("t")
		if b, ok := strings.CutPrefix(r.Header.Get("Authorization"), "Bearer "); ok {
			t = b
		}
		return subtle.ConstantTimeCompare([]byte(t), []byte(token)) == 1
	}
	mux.HandleFunc("/auth", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		w.WriteHeader(http.StatusNoContent)
	}))
	speech := newSpeech()
	usage := newUsageManager(home)
	mux.HandleFunc("/usage", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		usage.serve(w, r)
	}))
	mux.HandleFunc("/image", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		serveImage(w, r)
	}))
	mux.HandleFunc("/audio", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		serveAudio(w, r)
	}))
	mux.HandleFunc("/file", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		serveFile(w, r)
	}))
	mux.HandleFunc("/speech/install", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		speech.serveInstall(w, r)
	}))
	mux.HandleFunc("/transcribe", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		speech.serve(w, r)
	}))
	mux.HandleFunc("/upload", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		if r.Method != http.MethodPost {
			http.Error(w, "POST a file", http.StatusMethodNotAllowed)
			return
		}
		path, err := saveUpload(r)
		if err != nil {
			http.Error(w, err.Error(), http.StatusBadRequest)
			return
		}
		w.Header().Set("Content-Type", "application/json")
		kind := "file"
		if imageExts[strings.ToLower(strings.TrimSpace(strings.Split(r.Header.Get("Content-Type"), ";")[0]))] != "" {
			kind = "image"
		}
		_, _ = w.Write(mustJSON(map[string]string{"path": path, "kind": kind}))
	}))
	mux.HandleFunc("/ws", func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		// Origins are not checked: the Android app loads the UI from
		// https://appassets.androidplatform.net and a browser may switch between
		// Macs. The token is the authentication.
		conn, err := websocket.Accept(w, r, &websocket.AcceptOptions{CompressionMode: websocket.CompressionContextTakeover, InsecureSkipVerify: true})
		if err != nil {
			return
		}
		conn.SetReadLimit(1 << 20)
		serveClient(r.Context(), hub, conn, r.URL.Query().Get("events") == "1")
	})

	var addrs []string
	preferred := ""
	if *bind == "auto" {
		addrs, preferred = autoAddrs()
	} else {
		addrs = strings.Split(*bind, ",")
		preferred = addrs[len(addrs)-1]
	}
	scheme, pin := "http", ""
	var tlsConfig *tls.Config
	var identity *relayTLS
	hostResolver := newSystemHostnameResolver()
	if *secure {
		var err error
		wantedLAN, wantedTS := listenerKinds(addrs)
		var initialHosts relayHostnames
		if wantedLAN || wantedTS {
			initialHosts = sanitizeRelayHostnames(hostResolver(wantedLAN, wantedTS))
		}
		names := relayCertNames(addrs, initialHosts)
		tlsConfig, pin, identity, err = newRelayTLSIdentity(filepath.Join(home, ".fastcontrol", "tls"), names)
		if err != nil {
			log.Fatalf("TLS identity: %v", err)
		}
		scheme = "https"
	}
	mux.HandleFunc("/pairing", cors(func(w http.ResponseWriter, r *http.Request) {
		if !authed(r) {
			http.Error(w, "bad token", http.StatusUnauthorized)
			return
		}
		hub.TouchActivity()
		if r.Method != "GET" {
			http.Error(w, "GET required", http.StatusMethodNotAllowed)
			return
		}
		w.Header().Set("Cache-Control", "no-store")
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(pairingInfo{Host: hostName(), URLs: hub.addresses(), Pin: pin})
	}))
	srv := &http.Server{Handler: mux, ReadHeaderTimeout: 10 * time.Second}
	resolve := func() []string { return addrs }
	if *bind == "auto" {
		resolve = func() []string { next, _ := autoAddrs(); return next }
	}
	mdns := newMDNSAdvertiser(mdnsServiceConfig{
		Instance: hostName(),
		Host:     localHostLabel(),
		Port:     *port,
		TLS:      *secure,
		Token:    token,
	})
	defer mdns.Close()
	network := newRelayListeners(srv, *port, tlsConfig, identity, hub.setAddresses)
	network.activity = hub.activity
	network.hostnames = hostResolver
	network.onLANState = mdns.SetLANState
	network.reconcile(resolve())
	go network.run(runCtx, resolve, 5*time.Second)

	if ip := net.ParseIP(preferred); ip != nil && ip.IsLoopback() {
		scheme = "http"
	}
	base := fmt.Sprintf("%s://%s", scheme, net.JoinHostPort(preferred, fmt.Sprint(*port)))
	url := fmt.Sprintf("%s/#t=%s", base, token)
	app := fmt.Sprintf("fastcontrol://pair?url=%s&t=%s&name=%s", neturl.QueryEscape(base), token, neturl.QueryEscape(hostName()))
	if pin != "" {
		url += "&pin=" + pin
		app += "&pin=" + pin
	}
	if fullApp, err := (pairingInfo{Host: hostName(), URLs: hub.addresses(), Pin: pin}).link(token); err == nil && fullApp != "" {
		app = fullApp
	}
	fmt.Printf("\nOpen on your phone:\n  %s\n\nPair the Android app:\n  %s\n\n", url, app)
	if !*noQR {
		qrURL := app
		if qrURL == "" {
			qrURL = url
		}
		qrterminal.GenerateHalfBlock(qrURL, qrterminal.L, os.Stdout)
	}
	<-runCtx.Done()
	mdns.Close()
	shutCtx, shutCancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer shutCancel()
	_ = srv.Shutdown(shutCtx)
	mgrShutCtx, mgrShutCancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer mgrShutCancel()
	for _, done := range []<-chan struct{}{antigravityDone, grokDone} {
		select {
		case <-done:
		case <-mgrShutCtx.Done():
		}
	}
}

func serveClient(ctx context.Context, hub *Hub, conn *websocket.Conn, eventsOnly bool) {
	c := &Client{hub: hub, out: make(chan []byte, 1024), done: make(chan struct{}), eventsOnly: eventsOnly, events: eventsOnly}
	// addrs lets clients fall back between Wi-Fi, .local and Tailscale with one pairing.
	host, desktop := hostName(), hub.ipc != nil && hub.ipc.ClientID() != ""
	var recoveryPeers []publicRecoveryPeer
	if hub.recovery != nil {
		recoveryPeers = hub.recovery.public
	}
	providers := map[string]bool{
		"codex":       hub.db != "",
		"claude":      hub.claude != nil && hub.claude.bin != "",
		"antigravity": hub.antigravity != nil && hub.antigravity.available(),
		"grok":        hub.grok != nil && hub.grok.available(),
	}
	// Register c and enqueue hello atomically under hub.mu before any initial
	// thread snapshot or subsequent network update can reach c.out.
	hub.registerClient(c, func(addrs []string) []byte {
		return mustJSON(map[string]any{
			"t":             "hello",
			"host":          host,
			"desktop":       desktop,
			"v":             3,
			"addrs":         addrs,
			"heartbeat":     true,
			"platform":      runtime.GOOS,
			"recoveryPeers": recoveryPeers,
			"providers":     providers,
			"running":       hub.ActiveTurnCount(),
		})
	})
	defer hub.removeClient(c)
	ctx, cancel := context.WithCancel(ctx)
	defer cancel()
	go func() {
		defer cancel()
		ping := time.NewTicker(20 * time.Second)
		defer ping.Stop()
		for {
			select {
			case b := <-c.out:
				wctx, wc := context.WithTimeout(ctx, 15*time.Second)
				err := conn.Write(wctx, websocket.MessageText, b)
				wc()
				if err != nil {
					return
				}
			case <-ping.C:
				pctx, pc := context.WithTimeout(ctx, 10*time.Second)
				err := conn.Ping(pctx)
				pc()
				if err != nil {
					return
				}
			case <-c.done:
				return
			case <-ctx.Done():
				return
			}
		}
	}()
	for {
		_, data, err := conn.Read(ctx)
		if err != nil {
			conn.CloseNow()
			return
		}
		hub.handle(c, data)
	}
}

// cors lets the Android app (https://appassets.androidplatform.net) and pages
// served by another Mac's relay call the HTTP endpoints. Private Network
// Access preflights need the extra header.
func cors(h http.HandlerFunc) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		if o := r.Header.Get("Origin"); o != "" {
			w.Header().Set("Access-Control-Allow-Origin", o)
			w.Header().Set("Vary", "Origin")
		}
		if r.Method == http.MethodOptions {
			w.Header().Set("Access-Control-Allow-Methods", "GET, POST, OPTIONS")
			w.Header().Set("Access-Control-Allow-Headers", "Authorization, Content-Type, X-File-Name")
			w.Header().Set("Access-Control-Allow-Private-Network", "true")
			w.Header().Set("Access-Control-Max-Age", "600")
			w.WriteHeader(http.StatusNoContent)
			return
		}
		h(w, r)
	}
}

var imageExts = map[string]string{"image/png": ".png", "image/jpeg": ".jpg", "image/gif": ".gif", "image/webp": ".webp", "image/heic": ".heic"}

// saveUpload publishes a complete private upload, retaining its display filename.
func saveUpload(r *http.Request) (string, error) {
	const limit = 25 << 20
	ct := strings.ToLower(strings.TrimSpace(strings.Split(r.Header.Get("Content-Type"), ";")[0]))
	name, _ := neturl.QueryUnescape(r.Header.Get("X-File-Name"))
	name = filepath.Base(strings.ReplaceAll(name, "\\", "/"))
	name = strings.Map(func(c rune) rune {
		if c < 32 || strings.ContainsRune("<>:\"|?*", c) {
			return '_'
		}
		return c
	}, name)
	name = strings.Trim(name, " .")
	if len(name) > 160 {
		ext := filepath.Ext(name)
		if len(ext) > 16 {
			ext = ""
		}
		name = "attachment" + ext
	}
	dir := uploadDir()
	if err := os.MkdirAll(dir, 0700); err != nil {
		return "", err
	}
	f, err := os.CreateTemp(dir, ".upload-")
	if err != nil {
		return "", err
	}
	defer os.Remove(f.Name())
	n, err := io.Copy(f, io.LimitReader(r.Body, limit+1))
	closeErr := f.Close()
	if err != nil {
		return "", fmt.Errorf("Could Not Read File: %w", err)
	}
	if closeErr != nil {
		return "", closeErr
	}
	if n > limit {
		return "", fmt.Errorf("File Must Be Smaller Than 25 MB")
	}
	if imageExts[ct] != "" {
		head := make([]byte, 512)
		read, openErr := os.Open(f.Name())
		if openErr != nil {
			return "", openErr
		}
		count, _ := read.Read(head)
		read.Close()
		actual := imageMIME(head[:count])
		if actual == "" {
			return "", fmt.Errorf("Unsupported Image. Choose a JPEG, PNG, WebP or GIF")
		}
		if name == "" {
			name = "image" + imageExts[actual]
		}
	}
	if name == "" {
		name = "attachment"
	}
	path := filepath.Join(dir, uuid()+"-"+name)
	if err := os.Rename(f.Name(), path); err != nil {
		return "", err
	}
	log.Printf("upload: %s (%d KB)", filepath.Base(path), n/1024)
	return path, nil
}
