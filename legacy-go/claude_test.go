package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestClaudeTranscriptPreservesToolResultsAndModel(t *testing.T) {
	v := newClaudeTranscript()
	v.apply(map[string]any{"type": "user", "uuid": "u", "cwd": "/tmp/test", "message": map[string]any{"content": "Test"}})
	v.apply(map[string]any{"type": "assistant", "effort": "low", "message": map[string]any{"id": "a", "model": "claude-haiku-5-5", "usage": map[string]any{"input_tokens": float64(20), "cache_read_input_tokens": float64(100)}, "content": []any{map[string]any{"type": "tool_use", "id": "tool", "name": "Bash", "input": map[string]any{"command": "pwd"}}}}})
	v.apply(map[string]any{"type": "user", "toolUseResult": map[string]any{"exitCode": float64(0)}, "message": map[string]any{"content": []any{map[string]any{"type": "tool_result", "tool_use_id": "tool", "content": "/tmp/test"}}}})
	v.apply(map[string]any{"type": "assistant", "message": map[string]any{"id": "answer", "model": "claude-haiku-5-5", "content": []any{map[string]any{"type": "text", "text": "DONE"}}}})
	if len(v.Turns) != 1 || len(v.Turns[0].Items) != 3 {
		t.Fatalf("duplicate tool-result turn: %+v", v.Turns)
	}
	tool := v.Turns[0].Items[1]
	if tool.K != "cmd" || tool.Body != "/tmp/test" || tool.Exit == nil || *tool.Exit != 0 {
		t.Fatalf("tool lost: %+v", tool)
	}
	if v.Meta.Model != "claude-haiku-5-5" || v.Meta.CtxUsed != 120 || v.Meta.Effort != "low" {
		t.Fatalf("metadata: %+v", v.Meta)
	}
}

func TestClaudeFileResultDoesNotReplaceDiff(t *testing.T) {
	v := newClaudeTranscript()
	v.ensureTurn("u", 0)
	v.apply(map[string]any{"type": "assistant", "message": map[string]any{"id": "a", "model": "claude-haiku-5-5", "content": []any{map[string]any{"type": "tool_use", "id": "edit", "name": "Edit", "input": map[string]any{"file_path": "/tmp/a", "old_string": "old", "new_string": "new"}}}}})
	v.apply(map[string]any{"type": "user", "message": map[string]any{"content": []any{map[string]any{"type": "tool_result", "tool_use_id": "edit", "content": "Success"}}}})
	if !strings.Contains(v.Turns[0].Items[0].Body, "-old") || !strings.Contains(v.Diffs["u"], "+new") {
		t.Fatal("file result discarded diff")
	}
}

func TestClaudeStreamingFinalMessageReconciles(t *testing.T) {
	h := NewHub(NewIPCClient("/nonexistent"), "")
	m := newClaudeManager(h)
	v := newClaudeTranscript()
	v.ensureTurn("u", 0)
	r := &ClaudeRun{manager: m, id: "test", cwd: "/tmp", alive: true, running: true, view: v, options: claudePreference{Model: "claude-haiku-5-5", Effort: "low", Permission: "default"}, permissions: map[string]claudePermission{}, controls: map[string]chan map[string]any{}, blocks: map[int]string{}, arguments: map[int]string{}, blockDefs: map[int]map[string]any{}, lastPublished: map[string][]byte{}}
	r.consume(map[string]any{"type": "stream_event", "event": map[string]any{"type": "message_start", "message": map[string]any{"id": "reply", "model": "claude-haiku-5-5"}}})
	r.consume(map[string]any{"type": "stream_event", "event": map[string]any{"type": "content_block_start", "index": float64(0), "content_block": map[string]any{"type": "text", "text": ""}}})
	r.consume(map[string]any{"type": "stream_event", "event": map[string]any{"type": "content_block_delta", "index": float64(0), "delta": map[string]any{"type": "text_delta", "text": "READY"}}})
	r.consume(map[string]any{"type": "assistant", "message": map[string]any{"id": "reply", "model": "claude-haiku-5-5", "content": []any{map[string]any{"type": "text", "text": "READY"}}}})
	meta, turns := r.snapshot()
	if meta.Model != "claude-haiku-5-5" || len(turns[0].Items) != 1 || turns[0].Items[0].Text != "READY" {
		t.Fatalf("stream duplication: %+v", turns)
	}
}

func TestClaudeHistoryKeepsActualModelWhenSavedChoiceIsAlias(t *testing.T) {
	path := filepath.Join(t.TempDir(), "session.jsonl")
	data := mustJSON(map[string]any{"type": "assistant", "message": map[string]any{"id": "reply", "model": "claude-haiku-5-5", "content": []any{map[string]any{"type": "text", "text": "READY"}}}})
	if err := os.WriteFile(path, append(data, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	h := NewHub(NewIPCClient("/nonexistent"), "")
	m := newClaudeManager(h)
	m.prefs = map[string]claudePreference{"test": {Model: "haiku", Effort: "low"}}
	m.models = nil
	m.entries = map[string]claudeEntry{"test": {Path: path, Meta: Meta{Model: "claude-haiku-5-5"}}}
	c := &Client{out: make(chan []byte, 4)}
	h.addClient(c)
	if err := m.open(c, "test", false); err != nil {
		t.Fatal(err)
	}
	var message struct {
		Meta Meta `json:"meta"`
	}
	if err := json.Unmarshal(<-c.out, &message); err != nil {
		t.Fatal(err)
	}
	if message.Meta.Model != "claude-haiku-5-5" {
		t.Fatalf("alias replaced actual model: %s", message.Meta.Model)
	}
}

func TestClaudeOpusSonnet56AndFable52ModelResolution(t *testing.T) {
	path := filepath.Join(t.TempDir(), "session.jsonl")
	data := mustJSON(map[string]any{"type": "assistant", "message": map[string]any{"id": "reply", "model": "claude-haiku-5-5", "content": []any{map[string]any{"type": "text", "text": "READY"}}}})
	if err := os.WriteFile(path, append(data, '\n'), 0600); err != nil {
		t.Fatal(err)
	}
	h := NewHub(NewIPCClient("/nonexistent"), "")
	m := newClaudeManager(h)
	m.entries = map[string]claudeEntry{"test": {Path: path, Meta: Meta{Model: "claude-haiku-5-5"}}}
	c := &Client{out: make(chan []byte, 8)}
	h.addClient(c)

	openMeta := func() Meta {
		t.Helper()
		if err := m.open(c, "test", false); err != nil {
			t.Fatal(err)
		}
		var message struct {
			Meta Meta `json:"meta"`
		}
		if err := json.Unmarshal(<-c.out, &message); err != nil {
			t.Fatal(err)
		}
		return message.Meta
	}

	// With Claude Code 2.1.357 catalog loaded: aliases resolve to 5-6 and fable 5-2 (no [1m]).
	m.setModels([]any{
		map[string]any{"value": "default", "resolvedModel": "claude-opus-5-6", "displayName": "Default (recommended)", "supportsEffort": true, "supportedEffortLevels": []any{"low", "medium", "high", "xhigh", "max"}},
		map[string]any{"value": "opus", "resolvedModel": "claude-opus-5-6", "displayName": "Opus", "supportsEffort": true, "supportedEffortLevels": []any{"low", "medium", "high", "xhigh", "max"}},
		map[string]any{"value": "sonnet", "resolvedModel": "claude-sonnet-5-6", "displayName": "Sonnet", "supportsEffort": true, "supportedEffortLevels": []any{"low", "medium", "high", "xhigh", "max"}},
		map[string]any{"value": "fable", "resolvedModel": "claude-fable-5-2", "displayName": "Fable", "supportsEffort": true, "supportedEffortLevels": []any{"low", "medium", "high", "xhigh", "max"}},
	})
	for _, tc := range []struct {
		prefModel  string
		prefEffort string
		wantModel  string
		wantEffort string
	}{
		{"fable", " PERSISTENT ", "claude-fable-5-2", "persistent"},
		{"opus", " ULTRA ", "claude-opus-5-6", "ultra"},
		{"sonnet", "max", "claude-sonnet-5-6", "max"},
		{"default", "high", "claude-opus-5-6", "high"},
	} {
		m.prefs = map[string]claudePreference{"test": {Model: tc.prefModel, Effort: tc.prefEffort}}
		meta := openMeta()
		if meta.Model != tc.wantModel || meta.Effort != tc.wantEffort {
			t.Fatalf("pref (%q,%q) -> meta (%q,%q), want (%q,%q)", tc.prefModel, tc.prefEffort, meta.Model, meta.Effort, tc.wantModel, tc.wantEffort)
		}
	}

	// Direct concrete model slugs also work even before catalog is discovered.
	m.models = nil
	for _, direct := range []string{"claude-opus-5-6", "claude-sonnet-5-6", "claude-fable-5-2"} {
		m.prefs = map[string]claudePreference{"test": {Model: direct, Effort: "high"}}
		meta := openMeta()
		if meta.Model != direct {
			t.Fatalf("direct model %q -> got %q", direct, meta.Model)
		}
	}
}
