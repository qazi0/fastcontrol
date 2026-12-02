package main

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestGrokSendTakeoverClosesTerminalSessionFirst(t *testing.T) {
	h := newGrokTestHarness(t, true)
	cwd := t.TempDir()
	h.writeSession("sess-ext", cwd, "Terminal Chat", "grok-4.7", "high", h.clock, nil, nil)
	active := filepath.Join(h.grokHome, "active_sessions.json")
	row := mustJSON([]map[string]any{{"session_id": "sess-ext", "pid": os.Getpid(), "cwd": cwd, "opened_at": h.clock.Format("2006-01-02T15:04:05Z07:00")}})
	if err := os.WriteFile(active, row, 0o600); err != nil {
		t.Fatal(err)
	}

	var stops, prompts atomic.Int32
	stopErr := errors.New("denied")
	h.mgr.stopExternalFn = func(pid int) error {
		stops.Add(1)
		if stopErr != nil {
			return stopErr
		}
		return os.WriteFile(active, []byte("[]"), 0o600)
	}
	h.mgr.dialACP = func(ctx context.Context, cfg grokACPClientConfig) (*grokACPClient, *grokInitResult, error) {
		srv, cli := newMockGrokACPServer(t, cfg)
		setupStandardMockGrokServer(t, srv)
		srv.on("session/resume", func(msg mockACPRPCMessage) {
			var p map[string]any
			_ = json.Unmarshal(msg.Params, &p)
			_ = srv.sendResult(msg.ID, mockGrokSessionStatePayload(str(p, "sessionId"), "grok-4.7", "high"))
		})
		srv.on("session/prompt", func(msg mockACPRPCMessage) {
			prompts.Add(1)
			_ = srv.sendResult(msg.ID, map[string]any{"stopReason": "end_turn"})
		})
		srv.start()
		t.Cleanup(srv.close)
		initRes, err := cli.Initialize(ctx)
		if err != nil {
			_ = cli.Close()
			return nil, nil, err
		}
		return cli, initRes, nil
	}
	h.mgr.refresh()

	send := func(nonce string, takeover bool) map[string]any {
		h.send(h.client, map[string]any{"op": "send", "id": "sess-ext", "text": "go on", "takeover": takeover, "nonce": nonce})
		return waitAck(t, h.client, nonce)
	}

	if ack := send("plain", false); ack["ok"] != false || !strings.Contains(str(ack, "msg"), "Take Over") || stops.Load() != 0 {
		t.Fatalf("plain send must be refused untouched: %+v stops=%d", ack, stops.Load())
	}
	if ack := send("denied", true); ack["ok"] != false || prompts.Load() != 0 || stops.Load() != 1 {
		t.Fatalf("a terminal that cannot be closed must block the send: %+v prompts=%d stops=%d", ack, prompts.Load(), stops.Load())
	}
	stopErr = nil
	ack := send("takeover", true)
	for deadline := time.Now().Add(3 * time.Second); prompts.Load() == 0 && time.Now().Before(deadline); {
		time.Sleep(10 * time.Millisecond)
	}
	if ack["ok"] != true || prompts.Load() != 1 || stops.Load() != 2 {
		t.Fatalf("takeover send must close the terminal then deliver once: %+v prompts=%d stops=%d", ack, prompts.Load(), stops.Load())
	}
	if _, held := h.mgr.externalHolder("sess-ext"); held {
		t.Fatal("terminal session still registered after takeover")
	}
	if ack := send("again", true); ack["ok"] != true || stops.Load() != 2 {
		t.Fatalf("a session fastcontrol already owns must not be stopped again: %+v stops=%d", ack, stops.Load())
	}
}
