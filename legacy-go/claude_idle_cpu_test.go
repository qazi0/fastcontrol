package main

import (
	"context"
	"errors"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"
)

type stubWriteCloser struct {
	mu     sync.Mutex
	closed bool
	err    error
}

func (s *stubWriteCloser) Write(p []byte) (int, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.closed {
		return 0, io.ErrClosedPipe
	}
	if s.err != nil {
		return 0, s.err
	}
	return len(p), nil
}

func (s *stubWriteCloser) Close() error {
	s.mu.Lock()
	s.closed = true
	s.mu.Unlock()
	return nil
}

func (s *stubWriteCloser) isClosed() bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.closed
}

func TestClaudeDormancyBlocksPollAndRefreshesOnWake(t *testing.T) {
	dir := t.TempDir()
	projectsDir := filepath.Join(dir, "projects")
	sessionsDir := filepath.Join(dir, "sessions")
	_ = os.MkdirAll(sessionsDir, 0700)

	id1 := uuid()
	writeClaudeSessionJSONL(t, projectsDir, "proj", id1, []map[string]any{
		{"type": "user", "uuid": uuid(), "sessionId": id1, "cwd": dir, "message": map[string]any{"content": "Dormant session"}},
	}, time.Now())

	h := NewHub(NewIPCClient(""), "")
	h.organization = nil
	h.activity.SetGrace(0)
	m := newClaudeManager(h)
	m.root = projectsDir
	m.sessionsDir = sessionsDir
	m.preferencesPath = filepath.Join(dir, "prefs.json")
	m.bin = ""
	m.pollInterval = 15 * time.Millisecond
	m.workPollInterval = 15 * time.Millisecond

	ctx, cancel := context.WithCancel(context.Background())
	done := make(chan struct{})
	go func() {
		defer close(done)
		m.run(ctx)
	}()
	defer func() {
		cancel()
		<-done
	}()

	// Starts dormant: zero refreshes should occur.
	time.Sleep(60 * time.Millisecond)
	m.mu.Lock()
	dormantEntries := len(m.entries)
	dormantList := len(m.lastList)
	m.mu.Unlock()
	if dormantEntries != 0 || dormantList != 0 {
		t.Fatalf("polled while dormant: entries=%d lastList=%d", dormantEntries, dormantList)
	}

	// Wake via foreground client: must refresh immediately.
	h.AddForeground(1)
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		m.mu.Lock()
		_, ok := m.entries[id1]
		m.mu.Unlock()
		if ok {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	m.mu.Lock()
	_, ok := m.entries[id1]
	m.mu.Unlock()
	if !ok {
		t.Fatal("did not refresh on wake from dormancy")
	}

	// Return to dormancy and add a second session: must not be discovered while dormant.
	h.AddForeground(-1)
	time.Sleep(30 * time.Millisecond)
	id2 := uuid()
	writeClaudeSessionJSONL(t, projectsDir, "proj", id2, []map[string]any{
		{"type": "user", "uuid": uuid(), "sessionId": id2, "cwd": dir, "message": map[string]any{"content": "Second session"}},
	}, time.Now())
	time.Sleep(60 * time.Millisecond)
	m.mu.Lock()
	_, foundWhileDormant := m.entries[id2]
	m.mu.Unlock()
	if foundWhileDormant {
		t.Fatal("discovered new session while dormant")
	}

	// Wake again: second session must be discovered immediately.
	h.AddForeground(1)
	deadline = time.Now().Add(time.Second)
	for time.Now().Before(deadline) {
		m.mu.Lock()
		_, ok = m.entries[id2]
		m.mu.Unlock()
		if ok {
			break
		}
		time.Sleep(5 * time.Millisecond)
	}
	m.mu.Lock()
	_, ok = m.entries[id2]
	m.mu.Unlock()
	if !ok {
		t.Fatal("did not discover second session on second wake")
	}
}

func TestClaudeRunActiveTurnBalance(t *testing.T) {
	h := NewHub(NewIPCClient(""), "")
	h.activity.SetGrace(0)
	m := newClaudeManager(h)

	stdin := &stubWriteCloser{}
	r := &ClaudeRun{
		manager:       m,
		id:            uuid(),
		cwd:           t.TempDir(),
		stdin:         stdin,
		view:          newClaudeTranscript(),
		ready:         make(chan struct{}),
		done:          make(chan struct{}),
		alive:         true,
		controls:      map[string]chan map[string]any{},
		permissions:   map[string]claudePermission{},
		blocks:        map[int]string{},
		lastPublished: map[string][]byte{},
		arguments:     map[int]string{},
		blockDefs:     map[int]map[string]any{},
	}
	close(r.ready)

	if h.ActiveTurnCount() != 0 {
		t.Fatalf("initial active turns = %d, want 0", h.ActiveTurnCount())
	}

	// Start turn -> +1
	if _, err := r.send("hello", nil); err != nil {
		t.Fatal(err)
	}
	if h.ActiveTurnCount() != 1 || !h.IsActive() {
		t.Fatalf("after send: activeTurns=%d active=%v, want 1/true", h.ActiveTurnCount(), h.IsActive())
	}

	// Result finishes turn -> -1
	r.consume(map[string]any{"type": "result", "result": "done"})
	if h.ActiveTurnCount() != 0 {
		t.Fatalf("after result: activeTurns=%d, want 0", h.ActiveTurnCount())
	}

	// Write error during dispatch -> balanced back to 0
	stdin.err = errors.New("broken pipe")
	if _, err := r.send("will fail", nil); err == nil {
		t.Fatal("expected write error")
	}
	if h.ActiveTurnCount() != 0 {
		t.Fatalf("after write error: activeTurns=%d, want 0", h.ActiveTurnCount())
	}

	// Reap while idle keeps balance at 0
	stdin.err = nil
	r.sendMu.Lock()
	r.reapLocked()
	r.sendMu.Unlock()
	if h.ActiveTurnCount() != 0 || !stdin.isClosed() {
		t.Fatalf("after reap: activeTurns=%d closed=%v", h.ActiveTurnCount(), stdin.isClosed())
	}
}

func TestClaudeRoutineActivePollSkipsCLISpam(t *testing.T) {
	if runtime.GOOS == "windows" {
		t.Skip("shell mock script test runs on unix")
	}
	dir := t.TempDir()
	sessionsDir := filepath.Join(dir, "sessions")
	_ = os.MkdirAll(sessionsDir, 0700)
	cliLog := filepath.Join(dir, "cli-calls.log")
	agentsFile := filepath.Join(dir, "agents.json")
	if err := os.WriteFile(agentsFile, []byte("[]"), 0600); err != nil {
		t.Fatal(err)
	}

	livePID := os.Getpid()
	sessID := uuid()
	if err := os.WriteFile(filepath.Join(sessionsDir, strconv.Itoa(livePID)+".json"), mustJSON(map[string]any{
		"pid":       livePID,
		"sessionId": sessID,
		"status":    "busy",
		"startedAt": int64(1795652928486),
	}), 0600); err != nil {
		t.Fatal(err)
	}

	clock := time.Date(2026, 12, 7, 12, 0, 0, 0, time.UTC)
	h := NewHub(NewIPCClient(""), "")
	h.organization = nil
	m := newClaudeManager(h)
	m.root = filepath.Join(dir, "projects")
	m.sessionsDir = sessionsDir
	m.preferencesPath = filepath.Join(dir, "prefs.json")
	m.bin = writeFakeClaudeCLI(t, `echo call >> "`+cliLog+`"; cat "`+agentsFile+`"`)
	m.now = func() time.Time { return clock }
	m.agentsCLIInterval = 45 * time.Second

	cliCalls := func() int {
		b, err := os.ReadFile(cliLog)
		if err != nil {
			return 0
		}
		trimmed := strings.TrimSpace(string(b))
		if trimmed == "" {
			return 0
		}
		return len(strings.Split(trimmed, "\n"))
	}

	// No foreground client: routine poll uses session files only, 0 CLI spawns.
	for i := 0; i < 4; i++ {
		clock = clock.Add(5 * time.Second)
		m.refreshActiveRoutine()
	}
	if got := cliCalls(); got != 0 {
		t.Fatalf("routine poll spawned CLI %d times without foreground client", got)
	}
	m.mu.Lock()
	_, hasSess := m.active[sessID]
	m.mu.Unlock()
	if !hasSess {
		t.Fatal("routine poll did not load live session file")
	}

	// Foreground client connected + Claude active: CLI runs at most once per 45s.
	h.AddForeground(1)
	m.refreshActiveRoutine()
	if got := cliCalls(); got != 1 {
		t.Fatalf("first foreground routine poll CLI calls = %d, want 1", got)
	}
	for _, step := range []time.Duration{5 * time.Second, 15 * time.Second, 20 * time.Second} {
		clock = clock.Add(step)
		m.refreshActiveRoutine()
	}
	if got := cliCalls(); got != 1 {
		t.Fatalf("CLI spawned inside 45s throttle window: got %d, want 1", got)
	}
	clock = clock.Add(6 * time.Second) // total 46s elapsed
	m.refreshActiveRoutine()
	if got := cliCalls(); got != 2 {
		t.Fatalf("CLI did not run after 45s throttle elapsed: got %d, want 2", got)
	}

	// Explicit on-demand refreshActive() runs immediately regardless of throttle.
	m.refreshActive()
	if got := cliCalls(); got != 3 {
		t.Fatalf("on-demand refreshActive() did not run CLI: got %d, want 3", got)
	}
}

func TestClaudeRefreshRoutineSkipsUnchangedProjectDirs(t *testing.T) {
	dir := t.TempDir()
	projectsDir := filepath.Join(dir, "projects")
	coldID := uuid()
	hotID := uuid()
	base := time.Date(2026, 12, 7, 12, 0, 0, 0, time.UTC)
	clock := base

	coldPath := writeClaudeSessionJSONL(t, projectsDir, "proj-cold", coldID, []map[string]any{
		{"type": "user", "uuid": uuid(), "sessionId": coldID, "cwd": "/tmp/cold", "message": map[string]any{"content": "Cold"}},
	}, base)
	hotPath := writeClaudeSessionJSONL(t, projectsDir, "proj-hot", hotID, []map[string]any{
		{"type": "user", "uuid": uuid(), "sessionId": hotID, "cwd": "/tmp/hot", "message": map[string]any{"content": "Hot"}},
	}, base)

	h := NewHub(NewIPCClient(""), "")
	h.organization = nil
	m := newClaudeManager(h)
	m.root = projectsDir
	m.sessionsDir = filepath.Join(dir, "sessions")
	m.preferencesPath = filepath.Join(dir, "prefs.json")
	m.bin = ""
	m.now = func() time.Time { return clock }

	// Initial full refresh
	m.refresh()

	// Watch hotID (coldID is unwatched and inactive)
	c := &Client{out: make(chan []byte, 16), done: make(chan struct{})}
	m.mu.Lock()
	m.watch[c] = map[string]int{hotID: 15}
	m.mu.Unlock()

	// Modify both files in place (directory mtimes do NOT change)
	clock = base.Add(3 * time.Second)
	appendTitle := func(path, id, title string) {
		f, err := os.OpenFile(path, os.O_APPEND|os.O_WRONLY, 0600)
		if err != nil {
			t.Fatal(err)
		}
		_, _ = f.Write(append(mustJSON(map[string]any{"type": "custom-title", "customTitle": title, "sessionId": id}), '\n'))
		_ = f.Close()
		_ = os.Chtimes(path, clock, clock)
	}
	appendTitle(coldPath, coldID, "Cold Updated")
	appendTitle(hotPath, hotID, "Hot Updated")

	// Routine refresh must stat hotID (watched) and skip unchanged proj-cold
	m.refreshRoutine()
	m.mu.Lock()
	hotTitle := m.entries[hotID].Info.Title
	coldTitle := m.entries[coldID].Info.Title
	m.mu.Unlock()
	if hotTitle != "Hot Updated" {
		t.Fatalf("watched session not refreshed on routine tick: got %q", hotTitle)
	}
	if coldTitle != "Cold" {
		t.Fatalf("unchanged cold project dir was re-statted on routine tick: got %q", coldTitle)
	}

	// After full-scan interval elapses, routine refresh picks up coldID
	clock = base.Add(defaultClaudeFullScanInterval + time.Second)
	m.refreshRoutine()
	m.mu.Lock()
	coldTitle = m.entries[coldID].Info.Title
	m.mu.Unlock()
	if coldTitle != "Cold Updated" {
		t.Fatalf("cold session not picked up after full-scan interval: got %q", coldTitle)
	}
}

func TestOrganizationClaudeSidebarDebounceAndMetaUpdates(t *testing.T) {
	home, db := organizationClaudeFixture(t)
	reader := NewOrganizationReader(home)
	clock := time.Date(2026, 12, 7, 12, 0, 0, 0, time.UTC)
	origNow := claudeOrgNow
	claudeOrgNow = func() time.Time { return clock }
	t.Cleanup(func() { claudeOrgNow = origNow })

	setGroup := func(name string) {
		organizationSidebar(t, db, map[string]any{"state": map[string]any{
			"codeSidebarByScope": map[string]any{organizationTestScope: map[string]any{"sections": []any{
				map[string]any{"id": "g1", "kind": "manual", "name": name, "order": 1, "members": []string{"code:session_" + organizationTestChild}},
			}}},
		}})
	}

	setGroup("Group One")
	s, err := reader.Claude([]string{organizationTestParent, organizationTestChild})
	if err != nil || len(s.Groups) != 1 || s.Groups[0].Name != "Group One" {
		t.Fatalf("initial load: %+v %v", s, err)
	}

	// Update LevelDB within 20s debounce window -> must NOT reload LevelDB yet.
	clock = clock.Add(5 * time.Second)
	setGroup("Group Two")
	s, err = reader.Claude([]string{organizationTestParent, organizationTestChild})
	if err != nil || len(s.Groups) != 1 || s.Groups[0].Name != "Group One" {
		t.Fatalf("expected debounced sidebar within 20s, got %+v %v", s, err)
	}

	// Metadata file change within 20s debounce window -> picks up metadata immediately without reloading LevelDB.
	clock = clock.Add(1 * time.Second)
	root, _ := organizationSourcePaths(home)
	metaPath := filepath.Join(root, filepath.FromSlash(organizationTestScope), "local_"+organizationTestParent+".json")
	organizationJSON(t, metaPath, map[string]any{
		"sessionId":        "local_" + organizationTestParent,
		"cliSessionId":     organizationTestParent,
		"bridgeSessionIds": []string{"session_" + organizationTestParent},
		"title":            "Renamed Parent",
	})
	s, err = reader.Claude([]string{organizationTestParent, organizationTestChild})
	if err != nil || s.Placements[organizationTestParent].DisplayTitle != "Renamed Parent" || s.Groups[0].Name != "Group One" {
		t.Fatalf("meta update during debounce mismatch: %+v %v", s, err)
	}

	// After 20s debounce elapses -> reloads LevelDB and sees Group Two.
	clock = clock.Add(20 * time.Second)
	s, err = reader.Claude([]string{organizationTestParent, organizationTestChild})
	if err != nil || len(s.Groups) != 1 || s.Groups[0].Name != "Group Two" {
		t.Fatalf("post-debounce reload failed: %+v %v", s, err)
	}
}

func TestClaudeListWorkCacheAndSingleflight(t *testing.T) {
	m, root, parent, _ := claudeWorkFixture(t)
	clock := time.Date(2026, 12, 7, 12, 0, 0, 0, time.UTC)
	m.now = func() time.Time { return clock }
	m.workListTTL = 4 * time.Second

	first, err := m.listWork(root)
	if err != nil || len(first) != 1 {
		t.Fatalf("initial listWork: %+v %v", first, err)
	}

	// Add a second subagent file inside the 4s TTL window: cache should serve the 1-entry result.
	secondAgent := filepath.Join(strings.TrimSuffix(parent, ".jsonl"), "subagents", "agent-worker2.jsonl")
	writeClaudeWorkRows(t, secondAgent, map[string]any{"type": "assistant", "isSidechain": true, "uuid": "r2", "message": map[string]any{"model": "claude-haiku-5-5", "content": []any{map[string]any{"type": "text", "text": "Second worker"}}}})

	clock = clock.Add(2 * time.Second)
	cached, err := m.listWork(root)
	if err != nil || len(cached) != 1 {
		t.Fatalf("expected 4s cached listWork (len 1), got len=%d err=%v", len(cached), err)
	}

	// After 4s TTL expires, concurrent callers coalesce and see both subagents.
	clock = clock.Add(3 * time.Second)
	var wg sync.WaitGroup
	results := make([][]ThreadInfo, 6)
	errs := make([]error, 6)
	for i := range results {
		wg.Add(1)
		go func(idx int) {
			defer wg.Done()
			results[idx], errs[idx] = m.listWork(root)
		}(i)
	}
	wg.Wait()
	for i := range results {
		if errs[i] != nil || len(results[i]) != 2 {
			t.Fatalf("concurrent listWork[%d]: len=%d err=%v", i, len(results[i]), errs[i])
		}
	}
}

func TestClaudeRunIdleReaper(t *testing.T) {
	var clockMu sync.Mutex
	clock := time.Date(2026, 12, 7, 12, 0, 0, 0, time.UTC)
	nowFn := func() time.Time {
		clockMu.Lock()
		defer clockMu.Unlock()
		return clock
	}
	advance := func(d time.Duration) {
		clockMu.Lock()
		clock = clock.Add(d)
		clockMu.Unlock()
	}

	h := NewHub(NewIPCClient(""), "")
	h.activity.SetGrace(5 * time.Millisecond)
	h.AddForeground(1) // active
	m := newClaudeManager(h)
	m.now = nowFn
	m.runIdleTimeout = 10 * time.Minute
	m.runDormantIdleTimeout = 30 * time.Millisecond

	makeRun := func(id string, running bool) (*ClaudeRun, *stubWriteCloser) {
		stdin := &stubWriteCloser{}
		r := &ClaudeRun{
			manager:      m,
			id:           id,
			cwd:          t.TempDir(),
			stdin:        stdin,
			view:         newClaudeTranscript(),
			ready:        make(chan struct{}),
			done:         make(chan struct{}),
			alive:        true,
			running:      running,
			lastActivity: nowFn(),
			permissions:  map[string]claudePermission{},
		}
		m.mu.Lock()
		m.runs[id] = r
		m.mu.Unlock()
		return r, stdin
	}

	idleID := uuid()
	watchedID := uuid()
	busyID := uuid()
	_, idleStdin := makeRun(idleID, false)
	_, watchedStdin := makeRun(watchedID, false)
	_, busyStdin := makeRun(busyID, true)

	c := &Client{out: make(chan []byte, 4), done: make(chan struct{})}
	m.mu.Lock()
	m.watch[c] = map[string]int{watchedID: 15}
	m.mu.Unlock()

	// At 9 minutes: none should be reaped.
	advance(9 * time.Minute)
	m.reapIdleRuns()
	if idleStdin.isClosed() || watchedStdin.isClosed() || busyStdin.isClosed() {
		t.Fatal("reaped run before 10m active idle timeout")
	}

	// At 10 minutes: only idle unwatched run is reaped; watched and busy runs remain.
	advance(1 * time.Minute)
	m.reapIdleRuns()
	if !idleStdin.isClosed() {
		t.Fatal("idle unwatched run was not reaped after 10m")
	}
	if watchedStdin.isClosed() || busyStdin.isClosed() {
		t.Fatal("watched or running ClaudeRun was erroneously reaped")
	}

	// Dormant reaper: remove watcher, enter dormancy, verify dormant reaper fires after runDormantIdleTimeout.
	dormantID := uuid()
	_, dormantStdin := makeRun(dormantID, false)
	m.mu.Lock()
	delete(m.watch, c)
	delete(m.runs, watchedID)
	delete(m.runs, busyID)
	m.mu.Unlock()

	h.activity.OnStateChange(m.onActivityStateChange)
	h.AddForeground(-1) // enters dormancy after 5ms grace

	// Wait until gate enters dormancy, then advance mock clock past runDormantIdleTimeout.
	deadline := time.Now().Add(time.Second)
	for time.Now().Before(deadline) && h.IsActive() {
		time.Sleep(2 * time.Millisecond)
	}
	advance(50 * time.Millisecond)

	deadline = time.Now().Add(time.Second)
	for time.Now().Before(deadline) && !dormantStdin.isClosed() {
		time.Sleep(5 * time.Millisecond)
	}
	if !dormantStdin.isClosed() {
		t.Fatal("idle run was not reaped after dormancy timeout")
	}
}
