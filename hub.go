package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"log"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const (
	windowTurns       = 15
	flushEvery        = 60 * time.Millisecond
	pollEvery         = 300 * time.Millisecond
	pollEveryIdle     = 1 * time.Second
	followRetry       = 5 * time.Second
	idleShutdown      = 60 * time.Second
	ipcTimeout        = 15 * time.Second
	turnSubmitTimeout = 45 * time.Second

	listPollIdle      = 2 * time.Second
	listPollActive    = 1 * time.Second
	listFallbackEvery = 30 * time.Second
)

var listBackoffSteps = []time.Duration{
	2 * time.Second,
	5 * time.Second,
	15 * time.Second,
	30 * time.Second,
}

type fileStamp struct {
	exists bool
	mod    time.Time
	size   int64
}

// ---- clients ----

type Client struct {
	hub    *Hub
	out    chan []byte
	subs   map[string]bool // guarded by hub.mu
	events bool            // wants {t:"event"} pushes; guarded by hub.mu
	// eventsOnly clients (the Android watch service) get events and nothing
	// else: no thread lists, which are large and change often.
	eventsOnly bool
	done       chan struct{}
	doneOnce   sync.Once
}

func (c *Client) push(b []byte) {
	select {
	case c.out <- b:
	default:
		// Slow consumer; the reader side will notice the closed channel.
		c.doneOnce.Do(func() { close(c.done) })
	}
}

func mustJSON(v any) []byte {
	b, _ := json.Marshal(v)
	return b
}

// ---- hub ----

type Hub struct {
	activity     *ActivityGate
	organization *OrganizationReader
	links        *sessionLinks
	claude       *ClaudeManager
	antigravity  *AntigravityManager
	grok         *GrokManager
	headless     *HeadlessCodex
	recovery     *recoveryManager
	ipc          *IPCClient
	db           string

	listMu      sync.Mutex  // serializes refreshList
	orgDB       string      // guarded by listMu
	orgStamps   []organizationStamp // guarded by listMu
	orgBase     OrganizationSnapshot // guarded by listMu
	orgCached   bool        // guarded by listMu
	listRefresh atomic.Bool // coalesces client and session refresh requests
	addrs       []string    // successful non-loopback listeners, guarded by mu

	mu       sync.Mutex
	clients  map[*Client]bool
	sessions map[string]*Session
	execs    map[string]*execRun
	threads  []ThreadInfo
	orgState OrganizationSnapshot // complete immutable snapshot, guarded by mu
	listJSON []byte
	prev     map[string]threadState // last state per thread, for events
}

func NewHub(ipc *IPCClient, db string) *Hub {
	home, _ := os.UserHomeDir()
	h := &Hub{activity: NewActivityGate(defaultDormancyGrace), organization: NewOrganizationReader(home), links: newSessionLinks(filepath.Join(home, ".fastcontrol/codex-forks.json")), recovery: newRecoveryManager(home), ipc: ipc, db: db, clients: map[*Client]bool{}, sessions: map[string]*Session{}, execs: map[string]*execRun{}}
	if ipc != nil {
		ipc.OnBroadcast = h.onBroadcast
		ipc.OnReset = h.onReset
	}
	h.activity.OnTurnCountChange(func(count int) {
		h.broadcastActivity(count)
	})
	h.activity.OnStateChange(func(active bool) {
		if !active {
			go h.updateWatch(nil)
		}
	})
	return h
}

func (h *Hub) broadcastActivity(count int) {
	b := mustJSON(map[string]any{"t": "activity", "running": count})
	h.mu.Lock()
	var cs []*Client
	for c := range h.clients {
		if c.events || c.eventsOnly {
			cs = append(cs, c)
		}
	}
	h.mu.Unlock()
	for _, c := range cs {
		c.push(b)
	}
}

func (h *Hub) onBroadcast(f *ipcFrame) {
	switch f.Method {
	case "thread-stream-state-changed", "thread-stream-following-changed":
		var p struct {
			ConversationID string `json:"conversationId"`
		}
		if json.Unmarshal(f.Params, &p) != nil {
			return
		}
		h.mu.Lock()
		s := h.sessions[p.ConversationID]
		h.mu.Unlock()
		if s != nil {
			select {
			case s.inbox <- f:
			default:
				log.Printf("session %s: inbox full, dropping %s", p.ConversationID, f.Method)
				s.requestResync()
			}
		}
	case "client-status-changed":
		var p struct {
			ClientID string `json:"clientId"`
			Status   string `json:"status"`
		}
		if json.Unmarshal(f.Params, &p) != nil || p.Status != "disconnected" {
			return
		}
		h.mu.Lock()
		defer h.mu.Unlock()
		for _, s := range h.sessions {
			select {
			case s.ownerGone <- p.ClientID:
			default:
			}
		}
	}
}

func (h *Hub) onReset() {
	h.mu.Lock()
	defer h.mu.Unlock()
	for _, s := range h.sessions {
		select {
		case s.ownerGone <- "*":
		default:
		}
	}
}

func (h *Hub) addClient(c *Client) {
	h.registerClient(c, nil)
}

// registerClient adds c to the hub and queues the initial hello frame before
// any thread snapshot or subsequent network broadcast. Holding h.mu across
// registration and initial queueing guarantees hello is always frame 1 and
// strictly serialized with Hub.setAddresses network updates.
func (h *Hub) registerClient(c *Client, buildHello func(addrs []string) []byte) {
	h.mu.Lock()
	h.clients[c] = true
	if buildHello != nil {
		addrs := make([]string, len(h.addrs))
		copy(addrs, h.addrs)
		if hello := buildHello(addrs); len(hello) > 0 {
			c.push(hello)
		}
	}
	lj := h.listJSON
	if lj != nil && !c.eventsOnly {
		c.push(lj)
	}
	h.mu.Unlock()
	if !c.eventsOnly {
		h.AddForeground(1)
		if lj == nil && (h.db != "" || h.headless != nil) {
			h.requestListRefresh()
		}
	}
}

func (h *Hub) removeClient(c *Client) {
	h.mu.Lock()
	_, existed := h.clients[c]
	delete(h.clients, c)
	var subs []*Session
	for id := range c.subs {
		if s := h.sessions[id]; s != nil {
			subs = append(subs, s)
		}
	}
	h.mu.Unlock()
	if existed && !c.eventsOnly {
		h.AddForeground(-1)
	}
	if h.claude != nil {
		h.claude.removeClient(c)
	}
	if h.antigravity != nil {
		h.antigravity.removeClient(c)
	}
	if h.grok != nil {
		h.grok.removeClient(c)
	}
	for _, s := range subs {
		s.unsubscribe(c)
	}
}

func (h *Hub) dbStamp() [2]fileStamp {
	var out [2]fileStamp
	if h.db == "" {
		return out
	}
	for i, f := range []string{h.db, h.db + "-wal"} {
		if st, err := os.Stat(f); err == nil {
			out[i] = fileStamp{exists: true, mod: st.ModTime(), size: st.Size()}
		}
	}
	return out
}

// RunList refreshes the thread list and pushes it to clients when it changes.
func (h *Hub) RunList(ctx context.Context) {
	var lastStamp [2]fileStamp
	var hasStamp bool
	var lastFull time.Time
	errCount := 0
	for {
		if ctx.Err() != nil {
			return
		}
		woke := false
		if !h.IsActive() {
			if !h.WaitActive(ctx) {
				return
			}
			woke = true
		}
		stamp := h.dbStamp()
		stale := !hasStamp || stamp != lastStamp || lastFull.IsZero() || time.Since(lastFull) >= listFallbackEvery || h.runningRolloutsChanged()
		if woke && time.Since(lastFull) >= listPollIdle {
			stale = true
		}
		var wait time.Duration
		if stale {
			err := h.refreshListErr()
			lastFull = time.Now()
			if err != nil {
				idx := errCount
				if idx >= len(listBackoffSteps) {
					idx = len(listBackoffSteps) - 1
				}
				wait = listBackoffSteps[idx]
				errCount++
			} else {
				errCount = 0
				lastStamp = stamp
				hasStamp = true
			}
		}
		if wait == 0 {
			if h.ActiveTurnCount() > 0 {
				wait = listPollActive
			} else {
				wait = listPollIdle
			}
		}
		timer := time.NewTimer(wait)
		select {
		case <-ctx.Done():
			timer.Stop()
			return
		case <-timer.C:
		}
	}
}

// A slow database refresh must not hold the socket reader ahead of open, stop
// or answer operations. The existing list is sent when the client connects.
func (h *Hub) requestListRefresh() {
	if !h.listRefresh.CompareAndSwap(false, true) {
		return
	}
	go func() { defer h.listRefresh.Store(false); h.refreshList() }()
}

func (h *Hub) refreshList() {
	_ = h.refreshListErr()
}

func (h *Hub) useHeadlessFor(id string) bool {
	if h == nil || h.headless == nil {
		return false
	}
	if h.ipc == nil || h.ipc.ClientID() == "" {
		return true
	}
	return id != "" && h.headless.ownsThread(id)
}

func (h *Hub) refreshListErr() error {
	h.listMu.Lock()
	defer h.listMu.Unlock()
	var ts []ThreadInfo
	var err error
	if h.db != "" {
		ts, err = listThreads(h.db)
	} else if h.headless != nil {
		ts, err = h.headless.listThreads()
	} else {
		ts = []ThreadInfo{}
	}
	if err != nil {
		log.Printf("thread list: %v", err)
		return err
	}
	organization := emptyOrganization()
	if h.organization != nil && h.db != "" && len(ts) > 0 {
		stamps, stampErr := codexOrganizationStamps(h.organization.home, h.db)
		if h.orgCached && h.orgDB == h.db && stampErr == nil && sameOrganizationStamps(h.orgStamps, stamps) {
			organization = cloneOrganization(h.orgBase)
		} else {
			ids := codexOrganizationIDs(h.db, ts)
			var orgErr error
			organization, orgErr = h.organization.Codex(h.db, ids)
			if orgErr == nil && stampErr == nil {
				h.orgBase = cloneOrganization(organization)
				h.orgStamps = stamps
				h.orgDB = h.db
				h.orgCached = true
			}
		}
		h.links.apply(&organization)
		ts = applyThreadOrganization(ts, organization)
	}
	h.mu.Lock()
	for i := range ts {
		t := &ts[i]
		if s := h.sessions[t.ID]; s != nil {
			st := s.listState()
			t.Live = st.live
			if st.known && st.live {
				t.Running, t.Attention = st.running, st.attention
			}
			if st.hasTurn {
				t.TurnAt = st.turnAt
			}
		}
		if x := h.execs[t.ID]; x != nil && x.running() {
			t.Exec = true
			// codex exec lingers for seconds after the turn ends; trust the
			// rollout once it records the end of the turn.
			if !t.Active || t.Running || t.TurnAt == 0 {
				t.Running = true
			}
		}
	}
	b := mustJSON(map[string]any{"t": "threads", "threads": ts, "groups": organization.Groups})
	changed := !bytes.Equal(b, h.listJSON)
	h.threads = ts
	h.orgState = organization
	h.listJSON = b
	var cs []*Client
	if changed {
		for c := range h.clients {
			if !c.eventsOnly {
				cs = append(cs, c)
			}
		}
	}
	events, watch := h.diffStates(ts)
	h.mu.Unlock()
	for _, c := range cs {
		c.push(b)
	}
	h.emit(events)
	h.updateWatch(watch)
	return nil
}

func (h *Hub) threadInfo(id string) (ThreadInfo, bool) {
	h.mu.Lock()
	defer h.mu.Unlock()
	for _, t := range h.threads {
		if t.ID == id {
			return t, true
		}
	}
	return ThreadInfo{}, false
}

func (h *Hub) session(id string, create bool) *Session {
	var headlessInfo ThreadInfo
	if h.headless != nil {
		h.headless.mu.Lock()
		if thread := h.headless.threads[id]; thread != nil {
			headlessInfo = ThreadInfo{ID: id, Title: firstNonEmpty(str(thread, "name"), str(thread, "preview"), "New Chat"), Cwd: str(thread, "cwd"), Rollout: str(thread, "path")}
		}
		h.headless.mu.Unlock()
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	if s := h.sessions[id]; s != nil || !create {
		return s
	}
	info, ok := func() (ThreadInfo, bool) {
		for _, t := range h.threads {
			if t.ID == id {
				return t, true
			}
		}
		return ThreadInfo{}, false
	}()
	if !ok {
		if headlessInfo.ID != "" {
			info, ok = headlessInfo, true
		}
	}
	if !ok {
		// A codex exec run writes its rollout before the database lists it.
		r := findRollout(id)
		if r == "" {
			return nil
		}
		info = ThreadInfo{ID: id, Title: "New Thread", Rollout: r}
		if x := h.execs[id]; x != nil {
			info.Title = clipPlain(x.prompt, 80)
		}
	}
	s := newSession(h, info)
	h.sessions[id] = s
	go s.run()
	return s
}

func (h *Hub) dropSession(s *Session) {
	h.mu.Lock()
	if h.sessions[s.id] == s {
		delete(h.sessions, s.id)
	}
	h.mu.Unlock()
}

// handle processes one message from a phone.
func (h *Hub) handle(c *Client, raw []byte) {
	var route struct {
		Provider string `json:"provider"`
		Op       string `json:"op"`
		Nonce    string `json:"nonce"`
		ID       string `json:"id"`
	}
	if json.Unmarshal(raw, &route) != nil {
		return
	}
	if route.Op == "ping" {
		c.push(mustJSON(map[string]any{"t": "pong"}))
		return
	}
	if route.Op != "events" {
		h.TouchActivity()
	}
	if route.Op == "recover" {
		decoder := json.NewDecoder(bytes.NewReader(raw))
		decoder.DisallowUnknownFields()
		if decoder.Decode(&route) != nil || !recoveryID.MatchString(route.ID) {
			c.push(mustJSON(map[string]any{"t": "ack", "op": "recover", "nonce": route.Nonce, "ok": false, "msg": "Invalid recovery request"}))
			return
		}
		go func() {
			err := h.recovery.recover(route.ID)
			message := map[string]any{"t": "ack", "op": "recover", "nonce": route.Nonce, "ok": err == nil}
			if err != nil {
				message["msg"] = err.Error()
			}
			c.push(mustJSON(message))
		}()
		return
	}
	// File references are normalized once before routing to desktop, CLI or Claude.
	if route.Op == "send" || route.Op == "new" {
		var err error
		raw, err = withUploadedFiles(raw)
		if err != nil {
			c.push(mustJSON(map[string]any{"t": "ack", "op": route.Op, "id": route.ID, "nonce": route.Nonce, "provider": route.Provider, "ok": false, "msg": err.Error()}))
			return
		}
	}
	if route.Provider == "claude" && h.claude != nil && route.Op != "events" {
		h.claude.handle(c, raw)
		return
	}
	if route.Provider == "antigravity" && route.Op != "events" {
		if h.antigravity == nil {
			c.push(mustJSON(map[string]any{"t": "ack", "op": route.Op, "id": route.ID, "nonce": route.Nonce, "provider": "antigravity", "ok": false, "msg": "Antigravity Is Unavailable"}))
			return
		}
		h.antigravity.handle(c, raw)
		return
	}
	if route.Provider == "grok" && route.Op != "events" {
		if h.grok == nil {
			c.push(mustJSON(map[string]any{"t": "ack", "op": route.Op, "id": route.ID, "nonce": route.Nonce, "provider": "grok", "ok": false, "msg": "Grok Is Unavailable"}))
			return
		}
		h.grok.handle(c, raw)
		return
	}
	if route.Provider != "" && route.Provider != "codex" && route.Provider != "claude" && route.Provider != "antigravity" && route.Provider != "grok" {
		c.push(mustJSON(map[string]any{"t": "ack", "op": route.Op, "nonce": route.Nonce, "ok": false, "msg": "Unknown Provider"}))
		return
	}
	if agentControl(route.Op) && h.isSubagent(route.ID) {
		c.push(mustJSON(map[string]any{"t": "ack", "op": route.Op, "id": route.ID, "nonce": route.Nonce, "ok": false, "msg": "Subagent Chats Are Read Only. Use The Parent Chat To Direct The Agent"}))
		return
	}
	if h.handleAgents(c, raw) {
		return
	}
	if h.useHeadlessFor(route.ID) && h.headless.handle(c, raw) {
		return
	}
	var m struct {
		Op             string              `json:"op"`
		ID             string              `json:"id"`
		Text           string              `json:"text"`
		Query          string              `json:"query"`
		ReqID          string              `json:"reqId"`
		Method         string              `json:"method"`
		Decision       string              `json:"decision"`
		Nonce          string              `json:"nonce"`
		Key            string              `json:"key"`
		Cwd            string              `json:"cwd"`
		Model          *string             `json:"model"`
		Effort         *string             `json:"effort"`
		ApprovalPolicy *string             `json:"approvalPolicy"`
		Sandbox        *string             `json:"sandbox"`
		Reviewer       *string             `json:"reviewer"`
		Answers        map[string][]string `json:"answers"`
		Images         []string            `json:"images"`
		On             bool                `json:"on"`
	}
	if json.Unmarshal(raw, &m) != nil {
		return
	}
	ack := func(err error, extra map[string]any) {
		r := map[string]any{"t": "ack", "op": m.Op, "id": m.ID, "nonce": m.Nonce, "ok": err == nil}
		if err != nil {
			r["msg"] = err.Error()
		}
		for k, v := range extra {
			r[k] = v
		}
		c.push(mustJSON(r))
	}
	sess := func() *Session {
		if _, ok := h.threadInfo(m.ID); !ok {
			h.refreshList()
		}
		s := h.session(m.ID, true)
		if s == nil {
			ack(errors.New("thread not found"), nil)
		}
		return s
	}
	switch m.Op {
	case "threads":
		h.requestListRefresh()
	case "open":
		s := sess()
		if s == nil {
			return
		}
		h.mu.Lock()
		if c.subs == nil {
			c.subs = map[string]bool{}
		}
		c.subs[m.ID] = true
		h.mu.Unlock()
		s.subscribe(c)
	case "close":
		h.mu.Lock()
		delete(c.subs, m.ID)
		s := h.sessions[m.ID]
		h.mu.Unlock()
		if s != nil {
			s.unsubscribe(c)
		}
	case "events":
		h.mu.Lock()
		c.events = m.On
		h.mu.Unlock()
		ack(nil, nil)
		if h.IsActive() {
			h.requestListRefresh() // starts or stops auto-following running threads
		}
	case "models":
		def := defaultModel()
		c.push(mustJSON(map[string]any{"t": "models", "models": listModels(), "default": def}))
	case "projects":
		go func() {
			ps, err := listProjects(h.db)
			if err != nil {
				ack(err, nil)
				return
			}
			home, _ := os.UserHomeDir()
			c.push(mustJSON(map[string]any{"t": "projects", "projects": ps, "home": home}))
		}()
	case "group":
		go func() { threads, err := h.organizationGroup(m.ID); ack(err, map[string]any{"threads": threads}) }()
	case "search":
		go func() {
			ts, err := searchCodexThreads(h.db, m.Query, 60)
			if err != nil {
				ack(err, nil)
				return
			}
			h.mu.Lock()
			orgSnap := h.orgState
			liveByID := make(map[string]ThreadInfo, len(h.threads))
			for _, t := range h.threads {
				liveByID[t.ID] = t
			}
			h.mu.Unlock()
			ts = applyThreadOrganization(ts, orgSnap)
			for i := range ts {
				if lt, ok := liveByID[ts[i].ID]; ok {
					ts[i] = lt
				}
			}
			ack(nil, map[string]any{"threads": ts})
		}()
	case "project":
		go func() {
			ts, err := listProjectThreads(h.db, m.Cwd)
			if err != nil {
				ack(err, nil)
				return
			}
			// Overlay live state the database does not know about.
			h.mu.Lock()
			for i := range ts {
				for _, t := range h.threads {
					if t.ID == ts[i].ID {
						ts[i] = t
						break
					}
				}
			}
			h.mu.Unlock()
			c.push(mustJSON(map[string]any{"t": "project", "cwd": m.Cwd, "threads": ts}))
		}()
	case "archive", "unarchive":
		go func() {
			err := runCodex(m.Op, m.ID)
			if err == nil {
				h.refreshList()
			}
			ack(err, nil)
		}()
	case "new":
		go func() {
			h.AddActiveTurn(1)
			id, err := h.newThread(m.Cwd, m.Text, deref(m.Model), deref(m.Effort), m.Images)
			if err != nil {
				h.AddActiveTurn(-1)
			} else {
				h.trackExecTurn(id)
			}
			ack(err, map[string]any{"thread": id})
		}()
	case "rename":
		go func() { ack(h.renameSession(m.ID, m.Text), map[string]any{"title": m.Text}) }()
	case "fork":
		go func() { id, err := h.forkSession(m.ID); ack(err, map[string]any{"thread": id}) }()
	case "send":
		if x := h.execFor(m.ID); x != nil && x.queue(m.Text, m.Images) {
			ack(nil, map[string]any{"queued": true})
			return
		}
		s := sess()
		if s == nil {
			return
		}
		go func() { ack(s.sendMessage(m.Text, m.Images), nil) }()
	case "stop":
		if x := h.execFor(m.ID); x != nil && x.running() {
			x.stop()
			ack(nil, nil)
			return
		}
		s := sess()
		if s == nil {
			return
		}
		go func() { ack(s.interrupt(), nil) }()
	case "more":
		if s := sess(); s != nil {
			s.more()
		}
	case "diff":
		if s := sess(); s != nil {
			s.diff(c, m.Key)
		}
	case "approve", "wake", "compact", "answer", "settings":
		s := sess()
		if s == nil {
			return
		}
		go func() {
			var err error
			switch m.Op {
			case "approve":
				err = s.approve(m.ReqID, m.Method, m.Decision)
			case "wake":
				err = s.wake()
			case "compact":
				err = s.compact()
			case "answer":
				err = s.answer(m.ReqID, m.Answers)
			case "settings":
				err = s.updateSettings(m.Model, m.Effort, m.ApprovalPolicy, m.Sandbox, m.Reviewer)
			}
			ack(err, nil)
		}()
	default:
		ack(errors.New("unknown op "+m.Op), nil)
	}
}

func (h *Hub) trackExecTurn(id string) {
	x := h.execFor(id)
	if x == nil {
		h.AddActiveTurn(-1)
		return
	}
	go func() {
		defer h.AddActiveTurn(-1)
		t := time.NewTicker(500 * time.Millisecond)
		defer t.Stop()
		for range t.C {
			if !x.running() {
				return
			}
		}
	}()
}

func deref(s *string) string {
	if s == nil {
		return ""
	}
	return *s
}

// ---- sessions ----

type Session struct {
	hub     *Hub
	id      string
	title   string
	rollout string
	info    ThreadInfo

	inbox     chan *ipcFrame
	ownerGone chan string
	cmds      chan func()
	resync    chan struct{}

	mu                  sync.Mutex // guards subs, the list-state fields, watch, and user-turn tracking
	subs                map[*Client]bool
	live                bool
	metaKnown           bool
	run_                bool
	attn                bool   // waiting on an approval or a question
	attnMsg             string // what it is waiting on, for notifications
	turnAt              int64
	watch               bool // kept following for notifications even with no viewer
	userTurnActive      bool
	userTurnSeenRunning bool
	userTurnStartedAt   time.Time

	// Owned by the run goroutine.
	owner               string
	revision            int64
	state               map[string]any
	sentKeys            []string
	sentSet             map[string]bool
	dirtyT              map[string]bool
	dirtyI              map[string]map[int]bool
	dirtyH              map[string]bool
	dirtyMeta           bool
	dirtyOrd            bool
	lastMeta            []byte
	lastOpen            []byte
	rv                  *rolloutView
	following           bool
	awaitingSnapshot    bool
	connecting          bool
	snapshotMinRevision int64
	followAt            time.Time
	lastTry             time.Time
	waiters             []chan struct{} // notified when the session goes live
	window              int             // turns sent to clients
	moreAt              time.Time       // last Load Earlier request; full renders soon after keep the reader's place
}

func newSession(h *Hub, info ThreadInfo) *Session {
	return &Session{
		hub: h, id: info.ID, title: info.Title, rollout: info.Rollout, info: info, window: windowTurns,
		inbox: make(chan *ipcFrame, 4096), ownerGone: make(chan string, 8),
		cmds: make(chan func(), 64), resync: make(chan struct{}, 1),
		subs: map[*Client]bool{}, connecting: true,
	}
}

type sessionState struct {
	live, running, attention, hasTurn, known bool
	turnAt                                   int64
	attnMsg                                  string
}

func (s *Session) listState() sessionState {
	s.mu.Lock()
	defer s.mu.Unlock()
	return sessionState{live: s.live, running: s.run_, attention: s.attn, hasTurn: s.turnAt != 0, turnAt: s.turnAt, attnMsg: s.attnMsg, known: s.metaKnown}
}

// publishMeta records the list-visible parts of meta and refreshes the list
// when they change. Runs on the session goroutine.
func (s *Session) publishMeta(m Meta) {
	attn := len(m.Requests) > 0
	msg := ""
	if attn {
		r := m.Requests[0]
		msg = r.Title
		if r.Body != "" {
			msg += " " + clipPlain(strings.TrimSpace(r.Body), 200)
		} else if len(r.Questions) > 0 {
			msg += " " + clipPlain(r.Questions[0].Question, 200)
		}
	}
	s.mu.Lock()
	s.metaKnown = true
	changed := s.run_ != m.Running || s.attn != attn || (m.TurnAt != 0 && s.turnAt != m.TurnAt)
	s.run_, s.attn, s.attnMsg = m.Running, attn, msg
	if m.TurnAt != 0 {
		s.turnAt = m.TurnAt
	}
	releaseTurn := false
	if s.userTurnActive {
		if m.Running {
			s.userTurnSeenRunning = true
		} else if s.userTurnSeenRunning || time.Since(s.userTurnStartedAt) > 15*time.Second {
			s.userTurnActive = false
			s.userTurnSeenRunning = false
			releaseTurn = true
		}
	}
	s.mu.Unlock()
	if releaseTurn {
		s.hub.AddActiveTurn(-1)
	}
	if changed {
		s.hub.requestListRefresh()
	}
}

func (s *Session) beginUserTurn() {
	s.mu.Lock()
	inc := !s.userTurnActive
	s.userTurnActive = true
	s.userTurnSeenRunning = s.run_
	s.userTurnStartedAt = time.Now()
	s.mu.Unlock()
	if inc {
		s.hub.AddActiveTurn(1)
	}
}

func (s *Session) endUserTurn() {
	s.mu.Lock()
	dec := s.userTurnActive
	s.userTurnActive = false
	s.userTurnSeenRunning = false
	s.mu.Unlock()
	if dec {
		s.hub.AddActiveTurn(-1)
	}
}

func (s *Session) canFollow() bool {
	return s.hub.headless != nil || (s.hub.ipc != nil && s.hub.ipc.ClientID() != "")
}

func (s *Session) hasDirty() bool {
	return s.dirtyOrd || s.dirtyMeta || len(s.dirtyT) > 0 || len(s.dirtyI) > 0 || len(s.dirtyH) > 0
}

func (s *Session) isRunning() bool {
	s.mu.Lock()
	r := s.run_ || s.userTurnActive
	s.mu.Unlock()
	if r {
		return true
	}
	return s.rv != nil && s.rv.running()
}

func (s *Session) setWatch(on bool) {
	s.mu.Lock()
	s.watch = on
	s.mu.Unlock()
}

func (s *Session) requestResync() {
	select {
	case s.resync <- struct{}{}:
	default:
	}
}

func (s *Session) subscribe(c *Client) {
	s.cmds <- func() {
		s.hub.mu.Lock()
		wanted := s.hub.clients[c] && c.subs[s.id]
		s.hub.mu.Unlock()
		if !wanted {
			return
		}
		s.mu.Lock()
		s.subs[c] = true
		s.mu.Unlock()
		c.push(s.openMessage())
	}
}

func (s *Session) unsubscribe(c *Client) {
	select {
	case s.cmds <- func() {
		s.mu.Lock()
		delete(s.subs, c)
		s.mu.Unlock()
	}:
	default:
	}
}

func (s *Session) broadcast(b []byte) {
	s.mu.Lock()
	cs := make([]*Client, 0, len(s.subs))
	for c := range s.subs {
		cs = append(cs, c)
	}
	s.mu.Unlock()
	for _, c := range cs {
		c.push(b)
	}
}

func (s *Session) setLive(live bool) {
	s.mu.Lock()
	changed := s.live != live
	s.live = live
	s.mu.Unlock()
	if live {
		for _, w := range s.waiters {
			close(w)
		}
		s.waiters = nil
	}
	if changed {
		s.hub.requestListRefresh()
	}
}

func (s *Session) meta() Meta {
	var m Meta
	if s.state != nil {
		m = desktopMeta(s.state, s.title)
		if m.Cwd == "" {
			m.Cwd = s.info.Cwd
		}
		if m.Branch == "" {
			m.Branch = s.info.Branch
		}
		if len(desktopTurnOrder(s.state)) > s.window {
			m.HasOlder = true
		}
	} else {
		i := s.info
		m = Meta{Mode: "tail", Title: s.title, Cwd: i.Cwd, Branch: i.Branch, Model: i.Model, Effort: i.Effort, Approval: i.Approval, Sandbox: i.Sandbox}
		m.Connecting = s.connecting || s.awaitingSnapshot
		if s.rv != nil {
			m.Running = liveRolloutRunning(s.rollout, s.rv.running())
			m.CtxUsed, m.CtxMax = s.rv.ctxUsed, s.rv.ctxMax
			m.HasOlder = s.rv.hasOlder(s.window)
			if t := s.rv.lastTurn(); t != nil {
				m.TurnAt = t.StartedAt
			}
		}
	}
	if x := s.hub.execFor(s.id); x != nil && x.running() {
		m.Exec = true
		if s.rv == nil || s.rv.lastTurn() == nil || s.rv.running() {
			m.Running = true
		}
	}
	m.ReadOnly = s.info.Subagent
	return m
}

// openMessage renders the full window for a (re)subscribing client.
func (s *Session) openMessage() []byte {
	meta := s.meta()
	var turns []Turn
	if s.state != nil {
		keys := desktopTurnOrder(s.state)
		if len(keys) > s.window {
			keys = keys[len(keys)-s.window:]
		}
		ents := desktopEntities(s.state)
		for _, k := range keys {
			turns = append(turns, desktopTurn(k, ents[k]))
		}
		s.sentKeys = keys
		s.sentSet = map[string]bool{}
		for _, k := range keys {
			s.sentSet[k] = true
		}
	} else if s.rv != nil {
		turns = s.rv.snapshot(s.window)
		if !meta.Running && s.rv.running() && len(turns) > 0 {
			turns[len(turns)-1].Status = "interrupted"
		}
	}
	if turns == nil {
		turns = []Turn{}
	}
	s.lastMeta = mustJSON(meta)
	s.publishMeta(meta)
	msg := map[string]any{"t": "open", "id": s.id, "meta": meta, "turns": turns}
	if time.Since(s.moreAt) < 8*time.Second {
		msg["more"] = true
	}
	return mustJSON(msg)
}

func (s *Session) run() {
	defer s.hub.dropSession(s)
	defer s.endUserTurn()
	s.rv = newRolloutView(s.rollout)
	if err := s.rv.load(); err != nil {
		log.Printf("session %s: rollout: %v", s.id, err)
	}
	if s.canFollow() {
		go s.tryFollow()
	} else {
		s.connecting = false
	}

	var flushTimer *time.Timer
	var flushC <-chan time.Time
	armFlush := func() {
		if s.state == nil || !s.hasDirty() || flushTimer != nil {
			return
		}
		flushTimer = time.NewTimer(flushEvery)
		flushC = flushTimer.C
	}
	stopFlush := func() {
		if flushTimer != nil {
			if !flushTimer.Stop() {
				select {
				case <-flushTimer.C:
				default:
				}
			}
			flushTimer = nil
			flushC = nil
		}
	}
	defer stopFlush()

	nextPoll := func() time.Duration {
		if s.isRunning() {
			return pollEvery
		}
		return pollEveryIdle
	}
	poll := time.NewTimer(nextPoll())
	defer poll.Stop()
	idleSince := time.Time{}

	for {
		select {
		case f := <-s.inbox:
			s.onFrame(f)
			if s.state != nil && s.hasDirty() {
				armFlush()
			} else {
				stopFlush()
			}
		case who := <-s.ownerGone:
			if who == "*" || who == s.owner {
				stopFlush()
				s.dropLive()
			}
		case fn := <-s.cmds:
			fn()
			if s.state != nil && s.hasDirty() {
				armFlush()
			}
		case <-s.resync:
			if s.hub.useHeadlessFor(s.id) {
				go s.hub.headless.attach(s)
			} else if s.owner != "" {
				s.follow(s.owner, true)
			}
		case <-flushC:
			flushTimer = nil
			flushC = nil
			s.flush()
		case <-poll.C:
			s.mu.Lock()
			n := len(s.subs)
			if s.watch {
				n++
			}
			if s.userTurnActive {
				n++
			}
			s.mu.Unlock()
			if n == 0 && len(s.waiters) == 0 {
				if !s.hub.IsActive() {
					s.unfollow()
					return
				}
				if idleSince.IsZero() {
					idleSince = time.Now()
				} else if time.Since(idleSince) > idleShutdown {
					s.unfollow()
					return
				}
				poll.Reset(pollEveryIdle)
				continue
			}
			idleSince = time.Time{}
			if s.awaitingSnapshot && time.Since(s.followAt) >= ipcTimeout && time.Since(s.lastTry) > followRetry && s.canFollow() {
				go s.tryFollow()
			}
			if s.state == nil {
				s.pollRollout()
				if time.Since(s.lastTry) > followRetry && s.canFollow() {
					go s.tryFollow()
				}
			}
			poll.Reset(nextPoll())
		}
	}
}

func (s *Session) dropLive() {
	if s.state == nil && s.owner == "" {
		return
	}
	log.Printf("session %s: desktop owner went away, falling back to transcript tail", s.id)
	s.owner = ""
	s.state = nil
	s.lastOpen = nil
	s.following = false
	s.awaitingSnapshot = false
	s.snapshotMinRevision = 0
	s.setLive(false)
	_ = s.rv.load()
	s.broadcast(s.openMessage())
}

// tryFollow asks the IPC router which desktop window owns the thread and, if
// one does, subscribes as a follower. Runs off the session goroutine.
func (s *Session) tryFollow() {
	if s.hub.useHeadlessFor(s.id) {
		s.hub.headless.attach(s)
		return
	}
	s.cmds <- func() { s.lastTry = time.Now() }
	r, err := s.hub.ipc.Request("thread-owner-discovery", map[string]string{"hostId": "local", "conversationId": s.id}, "", 1500*time.Millisecond, nil)
	if err != nil || r.HandledBy == "" {
		s.cmds <- func() {
			if s.connecting {
				s.connecting = false
				s.sendMeta()
			}
		}
		return
	}
	owner := r.HandledBy
	s.cmds <- func() {
		if s.owner == owner && s.following && s.state != nil && !s.awaitingSnapshot {
			return
		}
		s.follow(owner, false)
	}
}

func (s *Session) follow(owner string, resync bool) {
	// A slow first snapshot must not cause another full snapshot on every
	// ensureLive tick. Keep one request in flight, with a bounded retry.
	if s.owner == owner && s.awaitingSnapshot && time.Since(s.followAt) < ipcTimeout {
		return
	}
	if s.owner != "" && s.owner != owner {
		s.unfollow()
		s.state = nil
		s.lastOpen = nil
		s.revision = -1
		s.snapshotMinRevision = 0
		s.setLive(false)
	}
	s.owner = owner
	s.connecting = false
	s.following = true
	s.awaitingSnapshot = true
	s.followAt = time.Now()
	// Preserve the last applied revision while resyncing, so late patches
	// cannot repeatedly force the same resync or roll the state backwards.
	err := s.hub.ipc.Broadcast("thread-stream-following-changed", map[string]any{"conversationId": s.id, "hostId": "local", "following": true}, []string{owner})
	if err != nil {
		s.following = false
		s.awaitingSnapshot = false
		log.Printf("session %s: follow: %v", s.id, err)
	}
	s.sendMeta()
}

func (s *Session) unfollow() {
	if s.owner != "" && s.following {
		_ = s.hub.ipc.Broadcast("thread-stream-following-changed", map[string]any{"conversationId": s.id, "hostId": "local", "following": false}, []string{s.owner})
	}
	s.following = false
	s.awaitingSnapshot = false
}

type streamChange struct {
	ConversationID string `json:"conversationId"`
	Following      *bool  `json:"following"`
	Change         *struct {
		Type         string          `json:"type"`
		Revision     int64           `json:"revision"`
		BaseRevision int64           `json:"baseRevision"`
		State        json.RawMessage `json:"conversationState"`
		Patches      []patch         `json:"patches"`
	} `json:"change"`
}

func (s *Session) onFrame(f *ipcFrame) {
	if f.Method != "thread-stream-state-changed" {
		return
	}
	var p streamChange
	if err := json.Unmarshal(f.Params, &p); err != nil || p.Change == nil {
		return
	}
	ch := p.Change
	switch ch.Type {
	case "snapshot":
		if s.owner != "" && f.SourceClientID != s.owner {
			return
		}
		if ch.Revision < s.snapshotMinRevision || s.state != nil && ch.Revision < s.revision {
			return
		}
		var st map[string]any
		if err := json.Unmarshal(ch.State, &st); err != nil {
			log.Printf("session %s: bad snapshot: %v", s.id, err)
			return
		}
		s.state = st
		s.owner = f.SourceClientID
		s.revision = ch.Revision
		s.awaitingSnapshot = false
		s.snapshotMinRevision = 0
		s.clearDirty()
		s.setLive(true)
		log.Printf("session %s: live (snapshot rev %d, %d bytes)", s.id, ch.Revision, len(ch.State))
		// The owner re-sends snapshots after history loads; skip identical ones.
		if b := s.openMessage(); !bytes.Equal(b, s.lastOpen) {
			s.lastOpen = b
			s.broadcast(b)
		}
	case "patches":
		if s.state == nil || f.SourceClientID != s.owner {
			return
		}
		if ch.Revision <= s.revision || s.awaitingSnapshot {
			return
		}
		if ch.BaseRevision != s.revision {
			s.snapshotMinRevision = ch.Revision
			log.Printf("session %s: revision gap (have %d, base %d), resyncing", s.id, s.revision, ch.BaseRevision)
			s.follow(s.owner, true)
			return
		}
		var root any = s.state
		for _, pt := range ch.Patches {
			nr, err := applyPatch(root, pt)
			if err != nil {
				log.Printf("session %s: patch failed (%v), resyncing", s.id, err)
				s.follow(s.owner, true)
				return
			}
			root = nr
			s.markDirty(pt)
		}
		if m, ok := root.(map[string]any); ok {
			s.state = m
		}
		s.revision = ch.Revision
	}
}

func (s *Session) clearDirty() {
	s.dirtyT = map[string]bool{}
	s.dirtyI = map[string]map[int]bool{}
	s.dirtyH = map[string]bool{}
	s.dirtyMeta = false
	s.dirtyOrd = false
}

func pathStrings(path []json.RawMessage) []string {
	out := make([]string, len(path))
	for i, p := range path {
		out[i], _, _ = pathKey(p)
	}
	return out
}

func (s *Session) markDirty(pt patch) {
	if s.dirtyT == nil {
		s.clearDirty()
	}
	p := pathStrings(pt.Path)
	if len(p) == 0 {
		s.dirtyOrd = true
		return
	}
	if p[0] != "turnHistory" {
		s.dirtyMeta = true
		return
	}
	if len(p) >= 4 && p[1] == "history" && p[2] == "entitiesByKey" {
		key := p[3]
		s.dirtyMeta = true // turn status drives the running flag
		switch {
		case len(p) == 4:
			s.dirtyT[key] = true
			s.dirtyOrd = true
		case p[4] != "items":
			s.dirtyH[key] = true
		case len(p) == 5:
			s.dirtyT[key] = true
		default:
			idx, err := strconv.Atoi(p[5])
			if err != nil || (len(p) == 6 && pt.Op == "remove") {
				s.dirtyT[key] = true
				return
			}
			if len(p) == 6 && pt.Op == "add" {
				// Appends are cheap item updates; inserts in the middle shift indexes.
				if items := s.turnItems(key); idx != len(items)-1 {
					s.dirtyT[key] = true
					return
				}
			}
			if s.dirtyI[key] == nil {
				s.dirtyI[key] = map[int]bool{}
			}
			s.dirtyI[key][idx] = true
		}
		return
	}
	s.dirtyOrd = true
}

func (s *Session) turnItems(key string) []any {
	t, _ := desktopEntities(s.state)[key].(map[string]any)
	items, _ := t["items"].([]any)
	return items
}

func equalPrefix(a, b []string) bool {
	if len(b) < len(a) {
		return false
	}
	for i := range a {
		if a[i] != b[i] {
			return false
		}
	}
	return true
}

func (s *Session) flush() {
	if s.state == nil || s.dirtyT == nil {
		return
	}
	if s.dirtyOrd || s.dirtyMeta || len(s.dirtyT) > 0 || len(s.dirtyI) > 0 || len(s.dirtyH) > 0 {
		s.lastOpen = nil // the client view has moved past the last full render
	}
	if !s.dirtyOrd && !s.dirtyMeta && len(s.dirtyT) == 0 && len(s.dirtyI) == 0 && len(s.dirtyH) == 0 {
		return
	}
	defer s.clearDirty()
	if s.dirtyOrd {
		keys := desktopTurnOrder(s.state)
		// Keep the client's window and append new turns; anything else is a full resend.
		start := len(keys) - len(s.sentKeys)
		if start < 0 || !equalPrefix(s.sentKeys, keys[start:]) {
			s.lastOpen = s.openMessage()
			s.broadcast(s.lastOpen)
			return
		}
		for _, k := range keys[start+len(s.sentKeys):] {
			s.sentKeys = append(s.sentKeys, k)
			s.sentSet[k] = true
			s.dirtyT[k] = true
		}
	}
	ents := desktopEntities(s.state)
	for _, k := range s.sentKeys {
		if s.dirtyT[k] {
			s.broadcast(mustJSON(map[string]any{"t": "turn", "id": s.id, "turn": desktopTurn(k, ents[k])}))
			continue
		}
		if s.dirtyH[k] {
			t := desktopTurn(k, ents[k])
			s.broadcast(mustJSON(map[string]any{"t": "head", "id": s.id, "key": k, "status": t.Status, "durationMs": t.DurationMs, "error": t.Error}))
		}
		if idxs := s.dirtyI[k]; idxs != nil {
			items := s.turnItems(k)
			for idx := range idxs {
				if idx < len(items) {
					s.broadcast(mustJSON(map[string]any{"t": "item", "id": s.id, "key": k, "idx": idx, "item": desktopItem(items[idx])}))
				}
			}
		}
	}
	s.sendMeta()
}

// sendMeta pushes meta to viewers when it changed since the last push.
func (s *Session) sendMeta() {
	meta := s.meta()
	mb := mustJSON(meta)
	if !bytes.Equal(mb, s.lastMeta) {
		s.lastMeta = mb
		s.publishMeta(meta)
		if s.state == nil && !meta.Running && s.rv != nil && s.rv.running() {
			if turn := s.rv.lastTurn(); turn != nil {
				s.broadcast(mustJSON(map[string]any{"t": "head", "id": s.id, "key": turn.Key, "status": "interrupted"}))
			}
		}
		s.broadcast(mustJSON(map[string]any{"t": "meta", "id": s.id, "meta": meta}))
	}
}

func (s *Session) pollRollout() {
	if s.rv == nil || s.rollout == "" {
		return
	}
	st, err := os.Stat(s.rollout)
	if err != nil {
		return
	}
	if st.Size() <= s.rv.offset {
		if s.rv.running() || s.listState().running {
			s.sendMeta()
		}
		return
	}
	ch, err := s.rv.poll()
	if err != nil {
		return
	}
	if ch == nil {
		s.sendMeta()
		return
	}
	newSet := map[*Turn]bool{}
	for _, t := range ch.newTurns {
		newSet[t] = true
		s.broadcast(mustJSON(map[string]any{"t": "turn", "id": s.id, "turn": t}))
	}
	for t := range ch.status {
		if !newSet[t] {
			s.broadcast(mustJSON(map[string]any{"t": "head", "id": s.id, "key": t.Key, "status": t.Status, "durationMs": t.DurationMs}))
		}
	}
	for t, idxs := range ch.items {
		if newSet[t] {
			continue
		}
		for _, i := range idxs {
			s.broadcast(mustJSON(map[string]any{"t": "item", "id": s.id, "key": t.Key, "idx": i, "item": t.Items[i]}))
		}
	}
	if len(ch.status) > 0 || ch.ctx {
		s.sendMeta()
	}
}

// ---- control ----

type liveInfo struct {
	owner   string
	running bool
	turnID  string
}

func (s *Session) snapshotLive() (liveInfo, bool) {
	res := make(chan liveInfo, 1)
	s.cmds <- func() {
		if s.state == nil || s.owner == "" {
			res <- liveInfo{}
			return
		}
		m := desktopMeta(s.state, s.title)
		res <- liveInfo{owner: s.owner, running: m.Running, turnID: lastTurnID(s.state)}
	}
	li := <-res
	return li, li.owner != ""
}

// ensureLive makes the desktop load the thread (via its codex:// deep link)
// when no window owns it yet, then waits for the follower snapshot.
func (s *Session) ensureLive(timeout time.Duration) (liveInfo, error) {
	if li, ok := s.snapshotLive(); ok {
		return li, nil
	}
	w := make(chan struct{})
	s.cmds <- func() { s.waiters = append(s.waiters, w) }
	if err := openDesktopThread(s.id); err != nil {
		return liveInfo{}, err
	}
	deadline := time.After(timeout)
	tick := time.NewTicker(700 * time.Millisecond)
	defer tick.Stop()
	go s.tryFollow()
	for {
		select {
		case <-w:
			if li, ok := s.snapshotLive(); ok {
				return li, nil
			}
		case <-tick.C:
			go s.tryFollow()
		case <-deadline:
			return liveInfo{}, errors.New("the desktop app did not open this thread; is it running?")
		}
	}
}

func (s *Session) wake() error {
	_, err := s.ensureLive(12 * time.Second)
	return err
}

func textInput(text string, images []string) []map[string]any {
	var in []map[string]any
	if text != "" {
		in = append(in, map[string]any{"type": "text", "text": text, "text_elements": []any{}})
	}
	for _, p := range images {
		in = append(in, map[string]any{"type": "localImage", "path": p})
	}
	return in
}

func (s *Session) sendMessage(text string, images []string) error {
	if text == "" && len(images) == 0 {
		return errors.New("empty message")
	}
	if err := checkUploads(images); err != nil {
		return err
	}
	li, err := s.ensureLive(12 * time.Second)
	if err != nil {
		return err
	}
	msgID := uuid()
	if li.running {
		started := time.Now()
		log.Printf("session %s: submitting steer (owner %s)", s.id, li.owner)
		_, err = s.hub.ipc.Request("thread-follower-steer-turn", map[string]any{
			"conversationId":      s.id,
			"input":               textInput(text, images),
			"restoreMessage":      map[string]any{"id": msgID, "text": text, "context": map[string]any{}},
			"attachments":         []any{},
			"clientUserMessageId": msgID,
		}, li.owner, turnSubmitTimeout, nil)
		log.Printf("session %s: steer acknowledgement after %s (failed=%t)", s.id, time.Since(started).Round(time.Millisecond), err != nil)
		if err == nil {
			s.beginUserTurn()
		}
		return err
	}
	_, err = s.hub.ipc.Request("thread-follower-start-turn", map[string]any{
		"conversationId": s.id,
		"turnStart": map[string]any{
			"request": map[string]any{"threadId": s.id, "input": textInput(text, images), "clientUserMessageId": msgID},
			"context": map[string]any{},
		},
	}, li.owner, turnSubmitTimeout, nil)
	if err == nil {
		s.beginUserTurn()
	}
	return err
}

func (s *Session) interrupt() error {
	li, ok := s.snapshotLive()
	if !ok {
		return errors.New("thread is not open in the desktop app")
	}
	params := map[string]any{"conversationId": s.id, "mode": "user-stop"}
	var version *int
	if li.turnID != "" {
		params["expectedTurnId"] = li.turnID
	} else {
		v := 3
		version = &v
	}
	_, err := s.hub.ipc.Request("thread-follower-interrupt-turn", params, li.owner, ipcTimeout, version)
	return err
}

func (s *Session) approve(reqID, method, decision string) error {
	li, ok := s.snapshotLive()
	if !ok {
		return errors.New("thread is not open in the desktop app")
	}
	var id any = reqID
	if n, err := strconv.ParseInt(reqID, 10, 64); err == nil {
		id = n
	}
	var m string
	switch {
	case bytes.Contains([]byte(method), []byte("commandExecution")):
		m = "thread-follower-command-approval-decision"
	case bytes.Contains([]byte(method), []byte("fileChange")):
		m = "thread-follower-file-approval-decision"
	default:
		return errors.New("unsupported request type: " + method)
	}
	_, err := s.hub.ipc.Request(m, map[string]any{"conversationId": s.id, "requestId": id, "decision": decision}, li.owner, ipcTimeout, nil)
	return err
}
