package main

import (
	"context"
	"sync"
	"time"
)

const defaultDormancyGrace = 15 * time.Second

// ActivityGate tracks whether any foreground client is connected or any
// user-initiated turn is actively running. When both drop to zero for the
// grace window, the daemon enters dormancy so background pollers block on
// WaitActive(ctx) with zero CPU usage.
type ActivityGate struct {
	mu                sync.Mutex
	foregroundClients int
	activeTurns       int
	grace             time.Duration
	dormant           bool
	graceTimer        *time.Timer
	waitCh            chan struct{} // closed while active; open while dormant
	onStateChange     []func(active bool)
	onTurnCount       []func(count int)
}

func NewActivityGate(grace time.Duration) *ActivityGate {
	if grace < 0 {
		grace = 0
	}
	return &ActivityGate{
		grace:   grace,
		dormant: true,
		waitCh:  make(chan struct{}),
	}
}

func (g *ActivityGate) IsActive() bool {
	if g == nil {
		return true
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	return !g.dormant
}

func (g *ActivityGate) ForegroundCount() int {
	if g == nil {
		return 0
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.foregroundClients
}

func (g *ActivityGate) ActiveTurnCount() int {
	if g == nil {
		return 0
	}
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.activeTurns
}

// WaitActive blocks until the gate is active or ctx is canceled.
// Returns true when active, false when ctx expired.
func (g *ActivityGate) WaitActive(ctx context.Context) bool {
	if g == nil {
		return ctx.Err() == nil
	}
	for {
		g.mu.Lock()
		if !g.dormant {
			g.mu.Unlock()
			return ctx.Err() == nil
		}
		ch := g.waitCh
		g.mu.Unlock()
		select {
		case <-ch:
			// Re-check under lock in case we transitioned back to dormant.
		case <-ctx.Done():
			return false
		}
	}
}

func (g *ActivityGate) OnStateChange(fn func(active bool)) {
	if g == nil || fn == nil {
		return
	}
	g.mu.Lock()
	g.onStateChange = append(g.onStateChange, fn)
	g.mu.Unlock()
}

func (g *ActivityGate) OnTurnCountChange(fn func(count int)) {
	if g == nil || fn == nil {
		return
	}
	g.mu.Lock()
	g.onTurnCount = append(g.onTurnCount, fn)
	g.mu.Unlock()
}

func (g *ActivityGate) AddForeground(delta int) {
	if g == nil || delta == 0 {
		return
	}
	var cbs []func(bool)
	var nextActive bool
	g.mu.Lock()
	g.foregroundClients += delta
	if g.foregroundClients < 0 {
		g.foregroundClients = 0
	}
	cbs, nextActive = g.recomputeLocked()
	g.mu.Unlock()
	for _, fn := range cbs {
		fn(nextActive)
	}
}

func (g *ActivityGate) AddActiveTurn(delta int) {
	if g == nil || delta == 0 {
		return
	}
	var stateCbs []func(bool)
	var nextActive bool
	var turnCbs []func(int)
	var count int
	g.mu.Lock()
	prev := g.activeTurns
	g.activeTurns += delta
	if g.activeTurns < 0 {
		g.activeTurns = 0
	}
	count = g.activeTurns
	stateCbs, nextActive = g.recomputeLocked()
	if count != prev && len(g.onTurnCount) > 0 {
		turnCbs = append([]func(int){}, g.onTurnCount...)
	}
	g.mu.Unlock()
	for _, fn := range stateCbs {
		fn(nextActive)
	}
	for _, fn := range turnCbs {
		fn(count)
	}
}

// Touch wakes the gate immediately (for one-off HTTP/WS ops) and arms the
// dormancy grace timer if no foreground clients or active turns are held.
func (g *ActivityGate) Touch() {
	if g == nil {
		return
	}
	var wakeCbs, dormantCbs []func(bool)
	g.mu.Lock()
	if g.dormant {
		g.dormant = false
		close(g.waitCh)
		if len(g.onStateChange) > 0 {
			wakeCbs = append([]func(bool){}, g.onStateChange...)
		}
	}
	if g.foregroundClients == 0 && g.activeTurns == 0 {
		dormantCbs = g.armGraceLocked()
	} else if g.graceTimer != nil {
		g.graceTimer.Stop()
		g.graceTimer = nil
	}
	g.mu.Unlock()
	for _, fn := range wakeCbs {
		fn(true)
	}
	for _, fn := range dormantCbs {
		fn(false)
	}
}

// SetGrace adjusts the dormancy grace duration (primarily for tests).
func (g *ActivityGate) SetGrace(d time.Duration) {
	if g == nil {
		return
	}
	if d < 0 {
		d = 0
	}
	g.mu.Lock()
	g.grace = d
	g.mu.Unlock()
}

func (g *ActivityGate) recomputeLocked() ([]func(bool), bool) {
	if g.foregroundClients > 0 || g.activeTurns > 0 {
		if g.graceTimer != nil {
			g.graceTimer.Stop()
			g.graceTimer = nil
		}
		if g.dormant {
			g.dormant = false
			close(g.waitCh)
			if len(g.onStateChange) > 0 {
				return append([]func(bool){}, g.onStateChange...), true
			}
		}
		return nil, true
	}
	if !g.dormant {
		return g.armGraceLocked(), false
	}
	return nil, false
}

func (g *ActivityGate) armGraceLocked() []func(bool) {
	if g.graceTimer != nil {
		g.graceTimer.Stop()
	}
	if g.grace == 0 {
		return g.enterDormantLocked()
	}
	g.graceTimer = time.AfterFunc(g.grace, func() {
		var cbs []func(bool)
		g.mu.Lock()
		if g.foregroundClients == 0 && g.activeTurns == 0 && !g.dormant {
			cbs = g.enterDormantLocked()
		}
		g.graceTimer = nil
		g.mu.Unlock()
		for _, fn := range cbs {
			fn(false)
		}
	})
	return nil
}

func (g *ActivityGate) enterDormantLocked() []func(bool) {
	if g.dormant {
		return nil
	}
	g.dormant = true
	g.waitCh = make(chan struct{})
	if len(g.onStateChange) > 0 {
		return append([]func(bool){}, g.onStateChange...)
	}
	return nil
}

// Hub convenience wrappers (nil-safe so unit tests with bare Hub structs never block).

func (h *Hub) IsActive() bool {
	if h == nil || h.activity == nil {
		return true
	}
	return h.activity.IsActive()
}

func (h *Hub) WaitActive(ctx context.Context) bool {
	if h == nil || h.activity == nil {
		return ctx.Err() == nil
	}
	return h.activity.WaitActive(ctx)
}

func (h *Hub) AddForeground(delta int) {
	if h != nil && h.activity != nil {
		h.activity.AddForeground(delta)
	}
}

func (h *Hub) AddActiveTurn(delta int) {
	if h != nil && h.activity != nil {
		h.activity.AddActiveTurn(delta)
	}
}

func (h *Hub) ActiveTurnCount() int {
	if h == nil || h.activity == nil {
		return 0
	}
	return h.activity.ActiveTurnCount()
}

func (h *Hub) TouchActivity() {
	if h != nil && h.activity != nil {
		h.activity.Touch()
	}
}
