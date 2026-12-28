package main

import (
	"context"
	"sync/atomic"
	"testing"
	"time"
)

func TestActivityGateLifecycle(t *testing.T) {
	g := NewActivityGate(40 * time.Millisecond)
	if g.IsActive() {
		t.Fatal("expected new gate to start dormant")
	}

	ctx, cancel := context.WithTimeout(context.Background(), 200*time.Millisecond)
	defer cancel()

	woke := make(chan bool, 1)
	go func() {
		woke <- g.WaitActive(ctx)
	}()

	time.Sleep(15 * time.Millisecond)
	select {
	case <-woke:
		t.Fatal("WaitActive returned while dormant")
	default:
	}

	var transitions atomic.Int32
	g.OnStateChange(func(active bool) {
		if active {
			transitions.Add(1)
		} else {
			transitions.Add(10)
		}
	})

	g.AddForeground(1)
	if !g.IsActive() {
		t.Fatal("expected active after AddForeground(1)")
	}
	if !<-woke {
		t.Fatal("expected WaitActive to return true")
	}

	// Keep active while a user turn is running even if foreground leaves.
	g.AddActiveTurn(1)
	g.AddForeground(-1)
	time.Sleep(70 * time.Millisecond)
	if !g.IsActive() {
		t.Fatal("expected active while active turn is still running")
	}

	// Turn finishes -> enters dormancy after grace period.
	g.AddActiveTurn(-1)
	if !g.IsActive() {
		t.Fatal("expected grace period before dormancy")
	}
	time.Sleep(80 * time.Millisecond)
	if g.IsActive() {
		t.Fatal("expected dormant after grace period")
	}
	if got := transitions.Load(); got != 11 {
		t.Fatalf("expected 1 wake + 1 dormant transition (11), got %d", got)
	}
}
