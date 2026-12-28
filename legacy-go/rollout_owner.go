package main

import (
	"os"
	"sort"
	"sync"
	"time"
)

const (
	maxRolloutProbeAge     = 24 * time.Hour
	probeInitialBackoff    = 10 * time.Second
	probeMaxBackoff        = 60 * time.Second
)

type rolloutOwnerEvidence struct {
	file    os.FileInfo
	checked time.Time
	alive   bool
	known   bool
}
type rolloutOwnerCache struct {
	mu                sync.Mutex
	probeMu           sync.Mutex
	entries           map[string]rolloutOwnerEvidence
	pending           map[string]os.FileInfo
	working           bool
	probe             func([]string) map[string]rolloutOwnerEvidence
	probeFailures     int
	probeBackoffUntil time.Time
}

var rolloutOwners = &rolloutOwnerCache{entries: map[string]rolloutOwnerEvidence{}, pending: map[string]os.FileInfo{}, probe: platformRolloutOwners}

func ownerEvidenceTTL() time.Duration {
	return 30 * time.Second
}

func sameRolloutFile(a, b os.FileInfo) bool {
	return a != nil && b != nil && os.SameFile(a, b) && a.Size() == b.Size() && a.ModTime().Equal(b.ModTime())
}

// Only list reads wait for a cold owner probe. Session goroutines consume the
// last immutable evidence and queue refreshes, so controls never wait on lsof.
func (c *rolloutOwnerCache) refresh(files map[string]os.FileInfo) {
	if len(files) == 0 {
		return
	}
	c.probeMu.Lock()
	defer c.probeMu.Unlock()
	if !c.probeBackoffUntil.IsZero() && time.Now().Before(c.probeBackoffUntil) {
		return
	}
	needed := map[string]os.FileInfo{}
	c.mu.Lock()
	for path, info := range files {
		old := c.entries[path]
		if sameRolloutFile(old.file, info) {
			if old.known && !old.alive {
				// Permanently cached dead for this (path, mtime, size).
				continue
			}
			if time.Since(old.checked) <= ownerEvidenceTTL() {
				continue
			}
		}
		if info != nil {
			// On Windows, os.SameFile loads file identity lazily by path;
			// resolve it before probing so replacements during the probe
			// cannot inherit stale owner evidence.
			_ = os.SameFile(info, info)
		}
		needed[path] = info
	}
	c.mu.Unlock()
	if len(needed) == 0 {
		return
	}
	paths := make([]string, 0, len(needed))
	for path := range needed {
		paths = append(paths, path)
	}
	results := c.probe(paths)
	anyKnown := false
	for _, r := range results {
		if r.known {
			anyKnown = true
			break
		}
	}
	if !anyKnown {
		c.probeFailures++
		backoff := probeInitialBackoff << min(c.probeFailures-1, 3)
		if backoff > probeMaxBackoff {
			backoff = probeMaxBackoff
		}
		c.probeBackoffUntil = time.Now().Add(backoff)
	} else {
		c.probeFailures = 0
		c.probeBackoffUntil = time.Time{}
	}
	checked := time.Now()
	updates := map[string]rolloutOwnerEvidence{}
	for path, info := range needed {
		after, err := os.Stat(path)
		if err != nil || !sameRolloutFile(info, after) {
			continue
		}
		result := results[path]
		result.file = info
		result.checked = checked
		updates[path] = result
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	for path, result := range updates {
		if old := c.entries[path]; !result.known && old.known && sameRolloutFile(old.file, result.file) {
			result.known = true
			result.alive = old.alive
		}
		c.entries[path] = result
	}
	if len(c.entries) > 2048 {
		keys := make([]string, 0, len(c.entries))
		for path := range c.entries {
			keys = append(keys, path)
		}
		sort.Slice(keys, func(i, j int) bool { return c.entries[keys[i]].checked.Before(c.entries[keys[j]].checked) })
		for _, path := range keys[:len(keys)-2048] {
			delete(c.entries, path)
		}
	}
}

func (c *rolloutOwnerCache) running(path string, info os.FileInfo) bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	entry := c.entries[path]
	valid := sameRolloutFile(entry.file, info)
	if valid && entry.known && !entry.alive {
		// Dead historical file with unchanged (mtime, size): never re-probe.
		return false
	}
	if !valid || time.Since(entry.checked) > ownerEvidenceTTL() {
		c.pending[path] = info
		if !c.working {
			c.working = true
			go c.work()
		}
	}
	// A failed/unsupported probe is not evidence that a live process exited.
	return !valid || !entry.known || entry.alive
}

func (c *rolloutOwnerCache) work() {
	for {
		// Coalesce session timers into one native owner query.
		time.Sleep(20 * time.Millisecond)
		c.mu.Lock()
		if len(c.pending) == 0 {
			c.working = false
			c.mu.Unlock()
			return
		}
		batch := c.pending
		c.pending = map[string]os.FileInfo{}
		c.mu.Unlock()
		c.refresh(batch)
	}
}

func confirmThreadActivity(threads []ThreadInfo) {
	files := map[string]os.FileInfo{}
	for i := range threads {
		thread := &threads[i]
		if !thread.Running {
			continue
		}
		info, err := os.Stat(thread.Rollout)
		if err != nil {
			thread.Running = false
			thread.Active = false
			continue
		}
		age := time.Since(info.ModTime())
		if age > maxRolloutProbeAge {
			thread.Running = false
			thread.Active = false
			thread.LastErr = "Process exited"
			continue
		}
		if age > time.Minute {
			files[thread.Rollout] = info
		}
	}
	if len(files) == 0 {
		return
	}
	rolloutOwners.refresh(files)
	for i := range threads {
		thread := &threads[i]
		if info := files[thread.Rollout]; thread.Running && info != nil && !rolloutOwners.running(thread.Rollout, info) {
			thread.Running = false
			thread.Active = false
			thread.LastErr = "Process exited"
		}
	}
}

func liveRolloutRunning(path string, started bool) bool {
	if !started {
		return false
	}
	info, err := os.Stat(path)
	if err != nil {
		return false
	}
	age := time.Since(info.ModTime())
	if age <= time.Minute {
		return true
	}
	if age > maxRolloutProbeAge {
		return false
	}
	return rolloutOwners.running(path, info)
}
