package main

import (
	"bufio"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"testing"
	"time"
)

func TestRolloutOwnerProcess(t *testing.T) {
	if os.Getenv("FASTCONTROL_OWNER_HELPER") != "1" {
		return
	}
	f, err := os.OpenFile(os.Getenv("FASTCONTROL_OWNER_PATH"), os.O_WRONLY|os.O_APPEND, 0600)
	if err != nil {
		os.Exit(2)
	}
	fmt.Fprintln(os.Stdout, "ready")
	_, _ = io.Copy(io.Discard, os.Stdin)
	f.Close()
	os.Exit(0)
}

func TestNativeRolloutOwnerSurvivesLongSilenceAndDetectsExit(t *testing.T) {
	path := filepath.Join(t.TempDir(), "rollout.jsonl")
	if err := os.WriteFile(path, []byte("started\n"), 0600); err != nil {
		t.Fatal(err)
	}
	old := time.Now().Add(-177 * time.Hour)
	os.Chtimes(path, old, old)
	cmd := exec.Command(os.Args[0], "-test.run=^TestRolloutOwnerProcess$")
	cmd.Env = append(os.Environ(), "FASTCONTROL_OWNER_HELPER=1", "FASTCONTROL_OWNER_PATH="+path)
	stdin, err := cmd.StdinPipe()
	if err != nil {
		t.Fatal(err)
	}
	stdout, err := cmd.StdoutPipe()
	if err != nil {
		t.Fatal(err)
	}
	if err = cmd.Start(); err != nil {
		t.Fatal(err)
	}
	defer func() {
		stdin.Close()
		if cmd.ProcessState == nil {
			cmd.Process.Kill()
			cmd.Wait()
		}
	}()
	ready := make(chan bool, 1)
	go func() { scanner := bufio.NewScanner(stdout); ready <- scanner.Scan() && scanner.Text() == "ready" }()
	select {
	case ok := <-ready:
		if !ok {
			t.Fatal("owner did not open file")
		}
	case <-time.After(5 * time.Second):
		t.Fatal("owner helper timed out")
	}
	cache := &rolloutOwnerCache{entries: map[string]rolloutOwnerEvidence{}, pending: map[string]os.FileInfo{}, probe: platformRolloutOwners}
	info, _ := os.Stat(path)
	cache.refresh(map[string]os.FileInfo{path: info})
	if entry := cache.entries[path]; !entry.known || !entry.alive || !cache.running(path, info) {
		t.Fatalf("live owner of 177-hour-old transcript lost: %+v", entry)
	}
	stdin.Close()
	if err = cmd.Wait(); err != nil {
		t.Fatal(err)
	}
	entry := cache.entries[path]
	entry.checked = time.Time{}
	cache.entries[path] = entry
	cache.refresh(map[string]os.FileInfo{path: info})
	if entry := cache.entries[path]; !entry.known || entry.alive || cache.running(path, info) {
		t.Fatalf("exited owner remained active without file changes: %+v", entry)
	}
	reader, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer reader.Close()
	proof := platformRolloutOwners([]string{path})[path]
	if !proof.known || proof.alive {
		t.Fatal("relay's read-only descriptor counted as live work", proof)
	}
}

func TestRolloutOwnerDoesNotPublishEvidenceForReplacedFile(t *testing.T) {
	path := filepath.Join(t.TempDir(), "rollout.jsonl")
	os.WriteFile(path, []byte("old"), 0600)
	info, _ := os.Stat(path)
	started, release, done := make(chan struct{}), make(chan struct{}), make(chan struct{})
	cache := &rolloutOwnerCache{entries: map[string]rolloutOwnerEvidence{}, pending: map[string]os.FileInfo{}, probe: func([]string) map[string]rolloutOwnerEvidence {
		close(started)
		<-release
		return map[string]rolloutOwnerEvidence{path: {known: true, alive: false}}
	}}
	go func() { cache.refresh(map[string]os.FileInfo{path: info}); close(done) }()
	<-started
	os.Rename(path, path+".old")
	os.WriteFile(path, []byte("new"), 0600)
	close(release)
	<-done
	if len(cache.entries) != 0 {
		t.Fatal("replacement inherited old process evidence")
	}
}

func TestRolloutOwnerProbeFailureKeepsLastKnownState(t *testing.T) {
	path := filepath.Join(t.TempDir(), "rollout.jsonl")
	os.WriteFile(path, []byte("started"), 0600)
	info, _ := os.Stat(path)
	cache := &rolloutOwnerCache{entries: map[string]rolloutOwnerEvidence{path: {file: info, known: true, alive: false}}, pending: map[string]os.FileInfo{}, probe: func([]string) map[string]rolloutOwnerEvidence { return nil }}
	cache.refresh(map[string]os.FileInfo{path: info})
	if cache.running(path, info) {
		t.Fatal("temporary process-probe failure resurrected abandoned work")
	}
}

func TestRolloutOwnerPermanentlyCachesDeadFileAndBacksOffOnFailure(t *testing.T) {
	path := filepath.Join(t.TempDir(), "dead.jsonl")
	if err := os.WriteFile(path, []byte("started\n"), 0600); err != nil {
		t.Fatal(err)
	}
	info, _ := os.Stat(path)
	probes := 0
	cache := &rolloutOwnerCache{
		entries: map[string]rolloutOwnerEvidence{},
		pending: map[string]os.FileInfo{},
		probe: func(paths []string) map[string]rolloutOwnerEvidence {
			probes++
			return map[string]rolloutOwnerEvidence{paths[0]: {known: true, alive: false}}
		},
	}
	cache.refresh(map[string]os.FileInfo{path: info})
	if probes != 1 {
		t.Fatalf("expected 1 probe, got %d", probes)
	}
	// Expire checked timestamp; unchanged dead file must NOT be re-probed.
	entry := cache.entries[path]
	entry.checked = time.Time{}
	cache.entries[path] = entry
	cache.refresh(map[string]os.FileInfo{path: info})
	if probes != 1 || cache.running(path, info) {
		t.Fatalf("dead historical file was re-probed (probes=%d)", probes)
	}

	// Modifying the file invalidates the permanent dead cache and probes again.
	if err := os.WriteFile(path, []byte("started\nmore\n"), 0600); err != nil {
		t.Fatal(err)
	}
	info2, _ := os.Stat(path)
	cache.refresh(map[string]os.FileInfo{path: info2})
	if probes != 2 {
		t.Fatalf("expected re-probe after file changed, got %d", probes)
	}

	// Failed probe (empty result) engages backoff and suppresses immediate retry.
	failPath := filepath.Join(t.TempDir(), "fail.jsonl")
	_ = os.WriteFile(failPath, []byte("started\n"), 0600)
	failInfo, _ := os.Stat(failPath)
	failProbes := 0
	failCache := &rolloutOwnerCache{
		entries: map[string]rolloutOwnerEvidence{},
		pending: map[string]os.FileInfo{},
		probe: func([]string) map[string]rolloutOwnerEvidence {
			failProbes++
			return map[string]rolloutOwnerEvidence{}
		},
	}
	failCache.refresh(map[string]os.FileInfo{failPath: failInfo})
	failCache.refresh(map[string]os.FileInfo{failPath: failInfo})
	if failProbes != 1 {
		t.Fatalf("expected backoff after probe failure, got %d probes", failProbes)
	}
}

func TestConfirmThreadActivitySkipsOldFiles(t *testing.T) {
	path := filepath.Join(t.TempDir(), "ancient.jsonl")
	if err := os.WriteFile(path, []byte("started\n"), 0600); err != nil {
		t.Fatal(err)
	}
	old := time.Now().Add(-48 * time.Hour)
	_ = os.Chtimes(path, old, old)
	threads := []ThreadInfo{{ID: "old", Running: true, Active: true, Rollout: path}}
	confirmThreadActivity(threads)
	if threads[0].Running || threads[0].Active || threads[0].LastErr != "Process exited" {
		t.Fatalf("expected >24h rollout to be marked exited without probing, got %+v", threads[0])
	}
}
