package main

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestGrokDefaultPrewarmOffAndPollIntervals(t *testing.T) {
	mgr := newGrokManager(nil)
	t.Cleanup(func() { mgr.shutdown() })

	if mgr.prewarmOnStart {
		t.Fatalf("expected prewarmOnStart=false by default")
	}
	if mgr.pollInterval != 3*time.Second {
		t.Fatalf("expected default pollInterval=3s, got %v", mgr.pollInterval)
	}
	if mgr.workPollInterval != 2*time.Second {
		t.Fatalf("expected default workPollInterval=2s, got %v", mgr.workPollInterval)
	}
	if mgr.daemonIdleTimeout != 3*time.Minute {
		t.Fatalf("expected default daemonIdleTimeout=3m, got %v", mgr.daemonIdleTimeout)
	}
}

func TestGrokDormancyBlocksRunAndReapsIdleDaemon(t *testing.T) {
	home := t.TempDir()
	grokHome := filepath.Join(home, ".grok")
	sessDir := filepath.Join(grokHome, "sessions", "proj", "sess-dormant-1")
	if err := os.MkdirAll(sessDir, 0700); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(sessDir, "summary.json"), []byte(`{"id":"sess-dormant-1","generated_title":"Dormant Grok","updated_at":"2026-11-27T18:00:00Z"}`), 0600); err != nil {
		t.Fatal(err)
	}

	state, err := newGrokState(filepath.Join(home, "grok-state.json"))
	if err != nil {
		t.Fatalf("newGrokState: %v", err)
	}
	hub := &Hub{
		activity: NewActivityGate(0),
		clients:  map[*Client]bool{},
		sessions: map[string]*Session{},
		execs:    map[string]*execRun{},
	}
	stopCtx, stopCancel := context.WithCancel(context.Background())
	mgr := &GrokManager{
		hub:              hub,
		bin:              filepath.Join(home, "grok"),
		grokHome:         grokHome,
		customGrokHome:   true,
		state:            state,
		supportsACP:      func(string) bool { return true },
		checkAuth:        func(string) bool { return false },
		pollInterval:     15 * time.Millisecond,
		workPollInterval: 15 * time.Millisecond,
		records:          map[string]grokRecord{},
		runs:             map[string]*grokRun{},
		daemons:          map[grokDaemonKey]*grokDaemon{},
		daemonDial:       map[grokDaemonKey]*grokDaemonDial{},
		watch:            map[*Client]map[string]int{},
		watchGen:         map[*Client]map[string]uint64{},
		workWatch:        map[*Client]map[string]grokWorkWatch{},
		watchedStamp:     map[string]grokWatchStamp{},
		gates:            map[string]*grokGate{},
		reconnecting:     map[string]bool{},
		orgState:         emptyOrganization(),
		stopCtx:          stopCtx,
		stopCancel:       stopCancel,
	}

	runCtx, cancelRun := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		defer close(done)
		mgr.run(runCtx)
	}()
	t.Cleanup(func() {
		cancelRun()
		<-done
	})

	// While dormant, run() stays blocked and does NOT refresh records.
	time.Sleep(60 * time.Millisecond)
	if got := len(mgr.snapshotRecords()); got != 0 {
		t.Fatalf("expected 0 records while dormant, got %d", got)
	}

	// Wake hub -> run() refreshes immediately.
	hub.AddForeground(+1)
	deadline := time.Now().Add(2 * time.Second)
	for len(mgr.snapshotRecords()) == 0 && time.Now().Before(deadline) {
		time.Sleep(10 * time.Millisecond)
	}
	if got := len(mgr.snapshotRecords()); got != 1 {
		t.Fatalf("expected 1 record after waking from dormancy, got %d", got)
	}

	// Attach an idle daemon and enter dormancy -> daemon reaped immediately.
	key := grokDaemonKey{alwaysApprove: false}
	idleDaemon := &grokDaemon{
		manager: mgr,
		key:     key,
		runs:    map[string]*grokRun{},
	}
	mgr.mu.Lock()
	mgr.daemons[key] = idleDaemon
	mgr.mu.Unlock()

	hub.AddForeground(-1)
	deadline = time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		mgr.mu.Lock()
		remaining := len(mgr.daemons)
		mgr.mu.Unlock()
		if remaining == 0 {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	mgr.mu.Lock()
	remaining := len(mgr.daemons)
	mgr.mu.Unlock()
	if remaining != 0 {
		t.Fatalf("expected idle grok daemon to be reaped on dormancy, got %d remaining", remaining)
	}
}

func TestGrokSessionCacheAndBoundedEventsTail(t *testing.T) {
	dir := t.TempDir()
	sessDir := filepath.Join(dir, "sess-cache-1")
	if err := os.MkdirAll(sessDir, 0700); err != nil {
		t.Fatal(err)
	}
	summaryPath := filepath.Join(sessDir, "summary.json")
	if err := os.WriteFile(summaryPath, []byte(`{"id":"sess-cache-1","generated_title":"Initial Title"}`), 0600); err != nil {
		t.Fatal(err)
	}

	rec1, ok := grokLoadOneRecord(sessDir, "enc", "sess-cache-1", "/tmp")
	if !ok || rec1.Title != "Initial Title" {
		t.Fatalf("unexpected initial record: ok=%v rec=%+v", ok, rec1)
	}
	// Second call with identical file stamps hits cache.
	rec2, ok := grokLoadOneRecord(sessDir, "enc", "sess-cache-1", "/tmp")
	if !ok || rec2.Title != "Initial Title" {
		t.Fatalf("unexpected cached record: ok=%v rec=%+v", ok, rec2)
	}

	// Same-tick, same-size overwrite (simulating coarse Linux ext4 mtime) must NOT return stale record.
	beforeStat, err := os.Stat(summaryPath)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(summaryPath, []byte(`{"id":"sess-cache-1","generated_title":"Changed Title"}`), 0600); err != nil {
		t.Fatal(err)
	}
	if err := os.Chtimes(summaryPath, beforeStat.ModTime(), beforeStat.ModTime()); err != nil {
		t.Fatal(err)
	}
	recSameTick, ok := grokLoadOneRecord(sessDir, "enc", "sess-cache-1", "/tmp")
	if !ok || recSameTick.Title != "Changed Title" {
		t.Fatalf("expected same-tick same-size overwrite to bypass racy cache, got %+v", recSameTick)
	}

	// Update summary.json with different size -> cache invalidates.
	if err := os.WriteFile(summaryPath, []byte(`{"id":"sess-cache-1","generated_title":"Updated Longer Title"}`), 0600); err != nil {
		t.Fatal(err)
	}
	rec3, ok := grokLoadOneRecord(sessDir, "enc", "sess-cache-1", "/tmp")
	if !ok || rec3.Title != "Updated Longer Title" {
		t.Fatalf("expected cache invalidation after summary.json update, got %+v", rec3)
	}

	// Test bounded events.jsonl tail expansion (>32KB of non-lifecycle noise after turn_started).
	eventsPath := filepath.Join(sessDir, "events.jsonl")
	var sb strings.Builder
	sb.WriteString(`{"type":"turn_started","timestamp_ms":1764266400000}` + "\n")
	noiseLine := `{"type":"token_delta","payload":"` + strings.Repeat("x", 1024) + `"}` + "\n"
	for i := 0; i < 48; i++ {
		sb.WriteString(noiseLine)
	}
	if err := os.WriteFile(eventsPath, []byte(sb.String()), 0600); err != nil {
		t.Fatal(err)
	}
	st := grokInspectEventsTail(eventsPath)
	if !st.inFlight || st.turnAtMs != 1764266400000 {
		t.Fatalf("expected expanded tail scan to find turn_started >32KB back, got %+v", st)
	}
	// Cached hit returns identical state.
	st2 := grokInspectEventsTail(eventsPath)
	if st2 != st {
		t.Fatalf("expected cached events tail state %+v, got %+v", st, st2)
	}
}

func TestGrokRefreshWorkMissingFilesNoReparseLoop(t *testing.T) {
	h := newGrokTestHarness(t, true)
	h.mgr.mu.Lock()
	parentRec := grokRecord{ID: "parent-g1", Title: "Parent"}
	subRec := grokRecord{
		ID:              "sub-g1",
		Title:           "Sub",
		ParentSessionID: "parent-g1",
		SessionKind:     "subagent",
		UpdatesPath:     filepath.Join(h.home, "missing-updates.jsonl"),
		SummaryPath:     filepath.Join(h.home, "missing-summary.json"),
		SubagentStatus:  "completed",
	}
	h.mgr.records["parent-g1"] = parentRec
	h.mgr.records["sub-g1"] = subRec
	h.mgr.recordSlice = []grokRecord{parentRec, subRec}
	w := grokWorkWatch{
		Gate:       &sync.Mutex{},
		Parent:     "parent-g1",
		Window:     15,
		Generation: 1,
	}
	h.mgr.workWatch[h.client] = map[string]grokWorkWatch{"sub-g1": w}
	h.mgr.mu.Unlock()

	if err := h.mgr.refreshWork(h.client, "sub-g1", w, false); err != nil {
		t.Fatalf("first refreshWork: %v", err)
	}
	h.mgr.mu.Lock()
	after := h.mgr.workWatch[h.client]["sub-g1"]
	h.mgr.mu.Unlock()
	if !after.Loaded {
		t.Fatalf("expected grokWorkWatch.Loaded=true after first refresh even when files are missing")
	}
	if !after.Mod.IsZero() {
		t.Fatalf("expected zero Mod for missing subagent files")
	}
	if err := h.mgr.refreshWork(h.client, "sub-g1", w, false); err != nil {
		t.Fatalf("second refreshWork: %v", err)
	}
}
