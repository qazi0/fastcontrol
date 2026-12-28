package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestClaudeCatalogExpiresAndPreservesNativeNames(t *testing.T) {
	h := NewHub(NewIPCClient(""), "")
	m := newClaudeManager(h)
	m.bin = filepath.Join(t.TempDir(), "missing-claude")
	m.setModels([]any{map[string]any{"value": "opus", "resolvedModel": "claude-opus-5-5", "displayName": "Opus 5.5", "supportsEffort": true, "supportedEffortLevels": []any{"low", "high", "max"}}, map[string]any{"value": "fable", "resolvedModel": "claude-fable-5-1", "displayName": "Fable 5.1", "supportsEffort": true, "supportedEffortLevels": []any{"low", "high", "max"}}, map[string]any{"value": "legacy", "supportsEffort": false, "supportedEffortLevels": []any{"high"}}})
	if err := m.discoverModels(); err != nil {
		t.Fatal("fresh catalog unnecessarily started CLI", err)
	}
	if m.models[0].Name != "Opus 5.5" || m.models[1].Name != "Fable 5.1" || len(m.models[2].Efforts) != 0 || m.models[2].DefaultEffort != "" {
		t.Fatalf("catalog lost names or capabilities: %+v", m.models)
	}
	// Cache TTL is 5 minutes: 2 minutes old must remain cached without invoking CLI.
	m.modelsAt = time.Now().Add(-2 * time.Minute)
	if err := m.discoverModels(); err != nil {
		t.Fatalf("catalog within 5m TTL unnecessarily refreshed: %v", err)
	}
	// Past 5 minutes must refresh and preserve usable catalog if CLI fails.
	m.modelsAt = time.Now().Add(-6 * time.Minute)
	if err := m.discoverModels(); err == nil {
		t.Fatal("stale catalog never refreshed")
	}
	if m.models[0].Name != "Opus 5.5" {
		t.Fatal("failed refresh erased usable catalog")
	}
}

func TestClaudeSetModelsSortsDeduplicatesAndDynamicEfforts(t *testing.T) {
	h := NewHub(NewIPCClient(""), "")
	m := newClaudeManager(h)

	// Canonical levels including ultra and persistent are accepted before catalog loads.
	for _, eff := range []string{"minimal", "low", "medium", "high", "xhigh", "max", "ultra", "persistent", " ULTRA ", "Persistent"} {
		if !m.validClaudeEffort(eff) {
			t.Fatalf("expected canonical effort %q to be valid before catalog load", eff)
		}
	}
	for _, bad := range []string{"", "   ", "turbo", "bogus"} {
		if m.validClaudeEffort(bad) {
			t.Fatalf("expected effort %q to be rejected before catalog load", bad)
		}
	}

	// Populate catalog matching Claude Code 2.1.357 (Opus 5.6, Sonnet 5.6, Fable 5.2 without [1m])
	// plus unordered/duplicate/mixed-case and unknown CLI-advertised efforts.
	m.setModels([]any{
		map[string]any{
			"value":                 "default",
			"resolvedModel":         "claude-opus-5-6",
			"displayName":           "Default (recommended)",
			"supportsEffort":        true,
			"supportedEffortLevels": []any{"max", "LOW", "xhigh", "medium", "high", "low"},
		},
		map[string]any{
			"value":                 "opus",
			"resolvedModel":         "claude-opus-5-6",
			"displayName":           "Opus",
			"supportsEffort":        true,
			"supportedEffortLevels": []any{"persistent", "turbo", "HIGH", "ultra", "max", "minimal", "deep", "low", "medium", "xhigh", "TURBO", " "},
		},
		map[string]any{
			"value":                 "sonnet",
			"resolvedModel":         "claude-sonnet-5-6",
			"displayName":           "Sonnet",
			"supportsEffort":        true,
			"supportedEffortLevels": []any{"high", "low", "medium", "xhigh", "max"},
		},
		map[string]any{
			"value":                 "fable",
			"resolvedModel":         "claude-fable-5-2",
			"displayName":           "Fable",
			"supportsEffort":        true,
			"supportedEffortLevels": []any{"max", "xhigh", "high", "medium", "low"},
		},
	})

	wantOpusEfforts := "minimal,low,medium,high,xhigh,max,ultra,persistent,turbo,deep"
	if got := strings.Join(m.models[1].Efforts, ","); got != wantOpusEfforts {
		t.Fatalf("opus sorted efforts = %q, want %q", got, wantOpusEfforts)
	}
	if m.models[1].DefaultEffort != "minimal" {
		t.Fatalf("opus defaultEffort = %q, want minimal", m.models[1].DefaultEffort)
	}
	if m.models[3].Slug != "fable" || m.models[3].Resolved != "claude-fable-5-2" {
		t.Fatalf("unexpected fable model entry: %+v", m.models[3])
	}
	if got := strings.Join(m.models[3].Efforts, ","); got != "low,medium,high,xhigh,max" {
		t.Fatalf("fable sorted efforts = %q, want low,medium,high,xhigh,max", got)
	}

	// Catalog-advertised unknown efforts are now accepted case-insensitively.
	for _, eff := range []string{"turbo", " TURBO ", "deep", "DEEP"} {
		if !m.validClaudeEffort(eff) {
			t.Fatalf("expected catalog-advertised effort %q to be valid", eff)
		}
	}
	if m.validClaudeEffort("unadvertised") {
		t.Fatal("unadvertised effort should still be rejected")
	}
}

func TestClaudeSettingsAndStartNormalizeDynamicEfforts(t *testing.T) {
	dir := t.TempDir()
	h := NewHub(NewIPCClient("/nonexistent"), "")
	m := newClaudeManager(h)
	m.preferencesPath = filepath.Join(dir, "claude-state.json")
	m.bin = filepath.Join(dir, "fake-claude")
	m.setModels([]any{
		map[string]any{
			"value":                 "opus",
			"resolvedModel":         "claude-opus-5-6",
			"displayName":           "Opus",
			"supportsEffort":        true,
			"supportedEffortLevels": []any{"low", "high", "max", "ultra", "persistent", "turbo"},
		},
		map[string]any{
			"value":                 "fable",
			"resolvedModel":         "claude-fable-5-2",
			"displayName":           "Fable",
			"supportsEffort":        true,
			"supportedEffortLevels": []any{"low", "medium", "high", "xhigh", "max"},
		},
	})

	sessPath := filepath.Join(dir, "sess.jsonl")
	data := mustJSON(map[string]any{
		"type":    "assistant",
		"message": map[string]any{"id": "a1", "model": "claude-opus-5-6", "content": []any{map[string]any{"type": "text", "text": "ok"}}},
	})
	if err := os.WriteFile(sessPath, append(data, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	m.entries["sess-1"] = claudeEntry{Path: sessPath, Meta: Meta{Model: "claude-opus-5-6"}}

	c := &Client{out: make(chan []byte, 16)}
	h.addClient(c)

	sendSettings := func(payload map[string]any) map[string]any {
		t.Helper()
		payload["op"] = "settings"
		payload["id"] = "sess-1"
		m.handle(c, mustJSON(payload))
		deadline := time.After(3 * time.Second)
		for {
			select {
			case raw := <-c.out:
				var msg map[string]any
				if json.Unmarshal(raw, &msg) == nil && str(msg, "t") == "ack" && str(msg, "nonce") == str(payload, "nonce") {
					return msg
				}
			case <-deadline:
				t.Fatalf("timed out waiting for settings ack %v", payload["nonce"])
			}
		}
	}

	// Accept canonical ultra/persistent and catalog-advertised turbo, normalizing to lowercase.
	for _, tc := range []struct {
		in   string
		want string
	}{
		{" ULTRA ", "ultra"},
		{"Persistent", "persistent"},
		{" TURBO ", "turbo"},
	} {
		ack := sendSettings(map[string]any{"model": "fable", "effort": tc.in, "nonce": "n-" + tc.want})
		if ack["ok"] != true {
			t.Fatalf("settings(%q) failed: %+v", tc.in, ack)
		}
		if pref := m.preference("sess-1"); pref.Effort != tc.want || pref.Model != "fable" {
			t.Fatalf("preference after %q = %+v, want effort=%q model=fable", tc.in, pref, tc.want)
		}
	}

	// Reject unknown unadvertised effort.
	badAck := sendSettings(map[string]any{"effort": "bogus", "nonce": "n-bad"})
	if badAck["ok"] != false || str(badAck, "msg") != "Unknown Claude Effort" {
		t.Fatalf("expected Unknown Claude Effort ack, got %+v", badAck)
	}

	// start() validates dynamic efforts and rejects unknown efforts before checking cwd.
	if _, err := m.start("s-bad", filepath.Join(dir, "missing-cwd"), claudePreference{Effort: "bogus"}, false); err == nil || err.Error() != "Unknown Claude Effort" {
		t.Fatalf("start with bogus effort = %v, want Unknown Claude Effort", err)
	}
	for _, eff := range []string{" PERSISTENT ", "ULTRA", "TURBO"} {
		_, err := m.start("s-ok-"+eff, filepath.Join(dir, "missing-cwd"), claudePreference{Effort: eff}, false)
		if err == nil || err.Error() != "Project Folder Is Unavailable" {
			t.Fatalf("start with valid effort %q = %v, want Project Folder Is Unavailable (past effort check)", eff, err)
		}
	}
}
