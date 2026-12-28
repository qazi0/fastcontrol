package main

import (
	"testing"
	"time"
)

func TestGrokUsageUpdateDoesNotBumpRecency(t *testing.T) {
	old := time.Date(2026, 11, 1, 10, 0, 0, 0, time.UTC)
	now := old.Add(5 * time.Hour)
	m := &GrokManager{now: func() time.Time { return now }}
	r := newGrokRun(m, "sess-1", "")
	r.mu.Lock()
	r.recency = old.UnixMilli()
	r.mu.Unlock()
	r.onUpdate(grokSessionUpdate{Kind: "usage_update", Usage: &acpUsageUpdate{Used: 100, Size: 1000}})
	r.mu.Lock()
	got := r.recency
	r.mu.Unlock()
	if got != old.UnixMilli() {
		t.Fatalf("usage_update recency = %d, want %d", got, old.UnixMilli())
	}
	r.onUpdate(grokSessionUpdate{Kind: "agent_message_chunk", Text: "hello"})
	r.mu.Lock()
	got = r.recency
	r.mu.Unlock()
	if got != now.UnixMilli() {
		t.Fatalf("agent_message_chunk recency = %d, want %d", got, now.UnixMilli())
	}
}

func TestAntigravityUsageUpdateDoesNotBumpRecency(t *testing.T) {
	old := time.Date(2026, 11, 1, 10, 0, 0, 0, time.UTC)
	now := old.Add(5 * time.Hour)
	m := &AntigravityManager{now: func() time.Time { return now }}
	r := newAntigravityRun(m, "sess-1", "", "")
	r.mu.Lock()
	r.recency = old.UnixMilli()
	r.mu.Unlock()
	r.onUpdate(acpSessionUpdate{Kind: "usage_update", Usage: &acpUsageUpdate{Used: 100, Size: 1000}})
	r.mu.Lock()
	got := r.recency
	r.mu.Unlock()
	if got != old.UnixMilli() {
		t.Fatalf("usage_update recency = %d, want %d", got, old.UnixMilli())
	}
	r.onUpdate(acpSessionUpdate{Kind: "agent_message_chunk", Text: "hello"})
	r.mu.Lock()
	got = r.recency
	r.mu.Unlock()
	if got != now.UnixMilli() {
		t.Fatalf("agent_message_chunk recency = %d, want %d", got, now.UnixMilli())
	}
}
