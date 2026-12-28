package main

import (
	"context"
	"database/sql"
	"os"
	"path/filepath"
	"sync"
	"testing"
	"time"
)

func TestAntigravityDefaultPrewarmOffAndPollIntervals(t *testing.T) {
	mgr := newAntigravityManager(nil)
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

func TestAntigravityDormancyBlocksRunAndReapsIdleDaemon(t *testing.T) {
	home := t.TempDir()
	geminiDir := filepath.Join(home, ".gemini")
	dbPath := antigravityDBPath(geminiDir, antigravityAppDirDesktop)
	createAntigravityTestDB(t, dbPath, []antigravityTestRow{
		{id: "conv-dormant-1", title: "Dormant Chat", lastMod: "2026-11-27 12:00:00+00:00", status: "CASCADE_RUN_STATUS_IDLE", appDataDir: "antigravity"},
	})

	state, err := newAntigravityState(filepath.Join(home, "agy-state.json"))
	if err != nil {
		t.Fatalf("newAntigravityState: %v", err)
	}
	hub := &Hub{
		activity: NewActivityGate(0), // starts dormant, immediate dormancy on 0 clients/turns
		clients:  map[*Client]bool{},
		sessions: map[string]*Session{},
		execs:    map[string]*execRun{},
	}
	stopCtx, stopCancel := context.WithCancel(context.Background())
	mgr := &AntigravityManager{
		hub:              hub,
		bin:              "/fake/agy",
		geminiDir:        geminiDir,
		customGeminiDir:  true,
		state:            state,
		supportsACP:      func(string) bool { return true },
		pollInterval:     15 * time.Millisecond,
		workPollInterval: 15 * time.Millisecond,
		records:          map[string]antigravityRecord{},
		runs:             map[string]*antigravityRun{},
		daemons:          map[acpDaemonKey]*acpDaemon{},
		daemonDial:       map[acpDaemonKey]*acpDaemonDial{},
		watch:            map[*Client]map[string]int{},
		watchGen:         map[*Client]map[string]uint64{},
		workWatch:        map[*Client]map[string]antigravityWorkWatch{},
		watchedStamp:     map[string]antigravityWatchStamp{},
		gates:            map[string]*antigravityGate{},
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

	// While dormant, run() must stay blocked and NOT refresh records.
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

	// Register an idle daemon with 0 runs and 0 watchers, then go dormant.
	key := acpDaemonKey{appDataDir: antigravityAppDirDesktop}
	idleDaemon := &acpDaemon{
		manager: mgr,
		key:     key,
		runs:    map[string]*antigravityRun{},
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
		t.Fatalf("expected idle daemon to be reaped on dormancy, got %d remaining", remaining)
	}
}

func TestAntigravityStaleGuardNoFailOpenCascadeOnBlankAncientOrUnknownLsof(t *testing.T) {
	geminiDir := t.TempDir()
	now := time.Date(2026, 11, 28, 12, 0, 0, 0, time.UTC)

	// Simulate lsof timeout / unknown for all paths.
	withAntigravityTestClockAndOwners(t, now, func(paths []string) map[string]rolloutOwnerEvidence {
		res := make(map[string]rolloutOwnerEvidence, len(paths))
		for _, p := range paths {
			res[p] = rolloutOwnerEvidence{known: false, alive: false}
		}
		return res
	})

	createConvDBWithMtime := func(id string, stepStatus int, mtime time.Time) {
		p := antigravityConvDBPath(geminiDir, antigravityAppDirDesktop, id)
		if err := os.MkdirAll(filepath.Dir(p), 0700); err != nil {
			t.Fatal(err)
		}
		db, err := sql.Open("sqlite", p)
		if err != nil {
			t.Fatal(err)
		}
		defer db.Close()
		if _, err := db.Exec(`create table steps (idx integer primary key, step_type integer, status integer)`); err != nil {
			t.Fatal(err)
		}
		if _, err := db.Exec(`insert into steps (idx, step_type, status) values (1, 132, ?)`, stepStatus); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(p, mtime, mtime); err != nil {
			t.Fatal(err)
		}
	}

	// 1. Ancient (>24h) blank-status row with a running step in convDB must NOT be marked Running.
	createConvDBWithMtime("conv-ancient-blank", antigravityConvStepStatusRunning, now.Add(-48*time.Hour))
	// 2. Recent blank-status row with stale (>2m) convDB and unknown lsof must NOT fail-open.
	createConvDBWithMtime("conv-unknown-stale", antigravityConvStepStatusRunning, now.Add(-10*time.Minute))
	// 3. Recent blank-status row with fresh (<2m) convDB and unknown lsof SHOULD be detected as Running.
	createConvDBWithMtime("conv-unknown-fresh", antigravityConvStepStatusRunning, now.Add(-30*time.Second))

	createAntigravityTestDB(t, antigravityDBPath(geminiDir, antigravityAppDirDesktop), []antigravityTestRow{
		{id: "conv-ancient-blank", title: "Ancient Blank", lastMod: "2026-11-26 10:00:00+00:00", status: ""},
		{id: "conv-unknown-stale", title: "Unknown Stale", lastMod: "2026-11-28 11:50:00+00:00", status: ""},
		{id: "conv-unknown-fresh", title: "Unknown Fresh", lastMod: "2026-11-28 11:59:30+00:00", status: ""},
	})

	records, err := antigravityListRecords(context.Background(), geminiDir, nil)
	if err != nil {
		t.Fatalf("antigravityListRecords: %v", err)
	}
	byID := map[string]antigravityRecord{}
	for _, r := range records {
		byID[r.ID] = r
	}
	if byID["conv-ancient-blank"].Running {
		t.Fatalf("expected ancient blank-status row (>24h) to remain Running=false")
	}
	if byID["conv-unknown-stale"].Running {
		t.Fatalf("expected blank-status row with unknown lsof and >2m convDB to NOT fail-open")
	}
	if !byID["conv-unknown-fresh"].Running {
		t.Fatalf("expected blank-status row with unknown lsof and <2m convDB + running step to stay Running=true")
	}
}

func TestAntigravityTranscriptCacheReturnsIsolatedClones(t *testing.T) {
	dir := t.TempDir()
	tp := filepath.Join(dir, "transcript.jsonl")
	writeTestTranscript(t, tp, []string{
		`{"step_index":0,"type":"USER_INPUT","status":"DONE","source":"USER_EXPLICIT","created_at":"2026-11-27T13:59:00Z","content":"hello"}`,
		`{"step_index":1,"type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-11-27T13:59:02Z","response":"world"}`,
	}, time.Now())

	v1, err := readAntigravityTranscriptWithOptions(tp, antigravityTranscriptOptions{Limit: 10})
	if err != nil {
		t.Fatalf("first read: %v", err)
	}
	v1.Meta.Title = "Mutated By Caller"

	v2, err := readAntigravityTranscriptWithOptions(tp, antigravityTranscriptOptions{Limit: 10})
	if err != nil {
		t.Fatalf("second read: %v", err)
	}
	if v2.Meta.Title == "Mutated By Caller" {
		t.Fatalf("expected cached transcript clone to isolate caller mutations")
	}
}

func TestAntigravityRefreshWorkMissingTranscriptNoReparseLoop(t *testing.T) {
	h := newAgyTestHarness(t)
	h.mgr.mu.Lock()
	parentRec := antigravityRecord{ID: "parent-1", Title: "Parent"}
	subRec := antigravityRecord{
		ID:                   "sub-1",
		Title:                "Sub",
		ParentConversationID: "parent-1",
		NestingDepth:         1,
		TranscriptPath:       filepath.Join(h.home, "does-not-exist.jsonl"),
		Status:               "CASCADE_RUN_STATUS_IDLE",
	}
	h.mgr.records["parent-1"] = parentRec
	h.mgr.records["sub-1"] = subRec
	h.mgr.recordSlice = []antigravityRecord{parentRec, subRec}
	w := antigravityWorkWatch{
		Gate:       &sync.Mutex{},
		Parent:     "parent-1",
		Window:     15,
		Generation: 1,
	}
	h.mgr.workWatch[h.client] = map[string]antigravityWorkWatch{"sub-1": w}
	h.mgr.mu.Unlock()

	if err := h.mgr.refreshWork(h.client, "sub-1", w, false); err != nil {
		t.Fatalf("first refreshWork: %v", err)
	}
	h.mgr.mu.Lock()
	after := h.mgr.workWatch[h.client]["sub-1"]
	h.mgr.mu.Unlock()
	if !after.Loaded {
		t.Fatalf("expected workWatch.Loaded=true after first refresh even when transcript file is missing")
	}
	if !after.Mod.IsZero() {
		t.Fatalf("expected zero Mod for missing transcript file")
	}
	// Second refresh with unchanged missing file must hit the early-return path cleanly.
	if err := h.mgr.refreshWork(h.client, "sub-1", w, false); err != nil {
		t.Fatalf("second refreshWork: %v", err)
	}
}
