package main

import (
	"testing"
	"time"
)

func TestSlowListRefreshDoesNotBlockSocketControl(t *testing.T) {
	hub := &Hub{clients: map[*Client]bool{}, sessions: map[string]*Session{}, execs: map[string]*execRun{}}
	client := &Client{hub: hub, subs: map[string]bool{"old": true}, out: make(chan []byte, 8), done: make(chan struct{})}
	hub.clients[client] = true
	hub.listMu.Lock()
	released := false
	defer func() {
		if !released {
			hub.listMu.Unlock()
		}
	}()
	done := make(chan struct{})
	go func() {
		hub.handle(client, []byte(`{"op":"threads"}`))
		hub.handle(client, []byte(`{"op":"close","id":"old"}`))
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(2 * time.Second):
		t.Fatal("a blocked list refresh held later socket commands")
	}
	hub.mu.Lock()
	subscribed := client.subs["old"]
	hub.mu.Unlock()
	if subscribed {
		t.Fatal("close was not processed")
	}
	if !hub.listRefresh.Load() {
		t.Fatal("refresh was not queued")
	}
	for i := 0; i < 20; i++ {
		hub.requestListRefresh()
	}
	hub.listMu.Unlock()
	released = true
	deadline := time.Now().Add(2 * time.Second)
	for hub.listRefresh.Load() && time.Now().Before(deadline) {
		time.Sleep(time.Millisecond)
	}
	if hub.listRefresh.Load() {
		t.Fatal("refresh did not finish")
	}
}

func TestForegroundVsPassiveClientGatingAndActivityBroadcast(t *testing.T) {
	hub := NewHub(nil, "")
	hub.activity.SetGrace(0)

	if hub.IsActive() {
		t.Fatal("new hub should start dormant")
	}

	// Passive eventsOnly client must not wake the hub or increment foreground count.
	passive := &Client{hub: hub, out: make(chan []byte, 16), done: make(chan struct{}), eventsOnly: true, events: true}
	hub.registerClient(passive, nil)
	if hub.IsActive() || hub.activity.ForegroundCount() != 0 {
		t.Fatalf("eventsOnly client woke hub: active=%v fg=%d", hub.IsActive(), hub.activity.ForegroundCount())
	}

	// Ping and events ops must not wake a dormant hub.
	hub.handle(passive, []byte(`{"op":"ping"}`))
	hub.handle(passive, []byte(`{"op":"events","on":true}`))
	if hub.IsActive() {
		t.Fatal("ping/events op should not wake dormant hub")
	}

	// Active turn increments wake the hub and push activity count to eventsOnly clients.
	hub.AddActiveTurn(1)
	if !hub.IsActive() || hub.ActiveTurnCount() != 1 {
		t.Fatalf("expected active turn to wake hub: active=%v turns=%d", hub.IsActive(), hub.ActiveTurnCount())
	}
	hub.AddActiveTurn(-1)
	if hub.IsActive() || hub.ActiveTurnCount() != 0 {
		t.Fatalf("expected hub to return dormant after active turns drop to 0: active=%v turns=%d", hub.IsActive(), hub.ActiveTurnCount())
	}

	// Drain passive.out and verify we saw activity running=1 then running=0.
	var sawRunning1, sawRunning0 bool
	for len(passive.out) > 0 {
		msg := string(<-passive.out)
		if msg == `{"running":1,"t":"activity"}` {
			sawRunning1 = true
		}
		if msg == `{"running":0,"t":"activity"}` {
			sawRunning0 = true
		}
	}
	if !sawRunning1 || !sawRunning0 {
		t.Fatalf("expected activity broadcasts running=1 and running=0, got saw1=%v saw0=%v", sawRunning1, sawRunning0)
	}

	// Foreground client wakes hub and disconnecting returns it to dormant.
	fg := &Client{hub: hub, out: make(chan []byte, 16), done: make(chan struct{}), eventsOnly: false}
	hub.registerClient(fg, nil)
	if !hub.IsActive() || hub.activity.ForegroundCount() != 1 {
		t.Fatalf("foreground client did not wake hub: active=%v fg=%d", hub.IsActive(), hub.activity.ForegroundCount())
	}
	hub.removeClient(fg)
	if hub.IsActive() || hub.activity.ForegroundCount() != 0 {
		t.Fatalf("removing foreground client did not return hub to dormant: active=%v fg=%d", hub.IsActive(), hub.activity.ForegroundCount())
	}
	hub.removeClient(passive)
}

func TestDiffStatesSkipsAutoWatchWhenDormant(t *testing.T) {
	hub := NewHub(nil, "")
	hub.activity.SetGrace(0)
	passive := &Client{hub: hub, out: make(chan []byte, 8), done: make(chan struct{}), eventsOnly: true, events: true}
	hub.registerClient(passive, nil)
	defer hub.removeClient(passive)

	hub.mu.Lock()
	_, watchDormant := hub.diffStates([]ThreadInfo{{ID: "t1", Running: true, Recency: 100}})
	hub.mu.Unlock()
	if len(watchDormant) != 0 {
		t.Fatalf("expected no auto-watched threads while dormant, got %v", watchDormant)
	}

	hub.AddActiveTurn(1)
	defer hub.AddActiveTurn(-1)
	hub.mu.Lock()
	_, watchActive := hub.diffStates([]ThreadInfo{{ID: "t1", Running: true, Recency: 100}})
	hub.mu.Unlock()
	if len(watchActive) != 1 || watchActive[0] != "t1" {
		t.Fatalf("expected t1 to be watched while active, got %v", watchActive)
	}
}

func TestSessionUserTurnTrackingLifecycle(t *testing.T) {
	hub := NewHub(nil, "")
	hub.activity.SetGrace(0)
	s := newSession(hub, ThreadInfo{ID: "t1", Title: "Test"})

	s.beginUserTurn()
	if hub.ActiveTurnCount() != 1 {
		t.Fatalf("expected ActiveTurnCount=1 after beginUserTurn, got %d", hub.ActiveTurnCount())
	}
	// First meta sees running=true.
	s.publishMeta(Meta{Running: true})
	if hub.ActiveTurnCount() != 1 {
		t.Fatalf("expected ActiveTurnCount=1 while running, got %d", hub.ActiveTurnCount())
	}
	// Turn finishes -> releases active turn.
	s.publishMeta(Meta{Running: false})
	if hub.ActiveTurnCount() != 0 {
		t.Fatalf("expected ActiveTurnCount=0 after turn finished, got %d", hub.ActiveTurnCount())
	}
}
