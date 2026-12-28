package main

import (
	"encoding/json"
	"reflect"
	"sync"
	"testing"
)

func TestHeadlessResponsePublishesBeforeApprovalReplay(t *testing.T) {
	h := NewHub(NewIPCClient(""), "")
	a := newHeadlessCodex(h)
	a.pending["resume"] = make(chan rpcResult, 1)
	a.receive([]byte(`{"id":"resume","result":{"thread":{"id":"chat","cwd":"/tmp","turns":[]},"model":"test","approvalPolicy":"on-request","sandbox":{"type":"readOnly"}}}`))
	a.receive([]byte(`{"id":7,"method":"item/commandExecution/requestApproval","params":{"threadId":"chat","turnId":"turn","command":"echo hello"}}`))
	a.mu.Lock()
	data := a.stateLocked("chat")
	a.mu.Unlock()
	var state map[string]any
	if err := json.Unmarshal(data, &state); err != nil {
		t.Fatal(err)
	}
	meta := desktopMeta(state, "")
	if meta.Model != "test" || len(meta.Requests) != 1 || meta.Requests[0].ID != "7" {
		t.Fatalf("lost resumed metadata or approval: %+v", meta)
	}
	a.receive([]byte(`{"method":"serverRequest/resolved","params":{"threadId":"chat","requestId":7}}`))
	if len(a.requests) != 0 {
		t.Fatal("resolved approval remained")
	}
}
func TestHeadlessStreamingAndCompletion(t *testing.T) {
	h := NewHub(NewIPCClient(""), "")
	a := newHeadlessCodex(h)
	messages := []string{
		`{"method":"thread/started","params":{"thread":{"id":"chat","turns":[]}}}`,
		`{"method":"turn/started","params":{"threadId":"chat","turn":{"id":"turn","status":"inProgress","startedAt":12,"items":[]}}}`,
		`{"method":"item/started","params":{"threadId":"chat","turnId":"turn","item":{"id":"message","type":"agentMessage","text":""}}}`,
		`{"method":"item/agentMessage/delta","params":{"threadId":"chat","turnId":"turn","itemId":"message","delta":"Hello "}}`,
		`{"method":"item/agentMessage/delta","params":{"threadId":"chat","turnId":"turn","itemId":"message","delta":"world"}}`,
	}
	for _, message := range messages {
		a.receive([]byte(message))
	}
	var state map[string]any
	_ = json.Unmarshal(a.stateLocked("chat"), &state)
	turn := desktopTurn("turn", desktopEntities(state)["turn"])
	if turn.Items[0].Text != "Hello world" || !desktopMeta(state, "").Running || turn.StartedAt != 12000 {
		t.Fatalf("streaming state: %+v", turn)
	}
	a.receive([]byte(`{"method":"turn/completed","params":{"threadId":"chat","turn":{"id":"turn","status":"completed","items":[]}}}`))
	_ = json.Unmarshal(a.stateLocked("chat"), &state)
	if desktopMeta(state, "").Running || desktopTurn("turn", desktopEntities(state)["turn"]).Items[0].Text != "Hello world" {
		t.Fatal("completion lost output or stayed running")
	}
}
func TestHeadlessConcurrentSnapshotAndDelta(t *testing.T) {
	a := newHeadlessCodex(NewHub(NewIPCClient(""), ""))
	a.receive([]byte(`{"method":"thread/started","params":{"thread":{"id":"chat","turns":[{"id":"turn","status":"inProgress","items":[{"id":"message","type":"agentMessage","text":""}]}]}}}`))
	var workers sync.WaitGroup
	workers.Add(2)
	go func() {
		defer workers.Done()
		for i := 0; i < 100; i++ {
			a.receive([]byte(`{"method":"item/agentMessage/delta","params":{"threadId":"chat","turnId":"turn","itemId":"message","delta":"x"}}`))
		}
	}()
	go func() {
		defer workers.Done()
		for i := 0; i < 100; i++ {
			a.mu.Lock()
			data := a.stateLocked("chat")
			a.mu.Unlock()
			var value map[string]any
			if json.Unmarshal(data, &value) != nil {
				t.Error("partially published snapshot")
			}
		}
	}()
	workers.Wait()
}

func TestHeadlessTurnResponsePrecedesImmediateStop(t *testing.T) {
	a := newHeadlessCodex(NewHub(NewIPCClient(""), ""))
	a.threads["chat"] = map[string]any{"id": "chat", "turns": []any{}}
	a.pending["start"] = make(chan rpcResult, 1)
	a.pendingThreads["start"] = "chat"
	a.receive([]byte(`{"id":"start","result":{"turn":{"id":"turn","status":"inProgress","items":[]}}}`))
	<-a.pending["start"]
	if id := lastTurnIDJSON(a.threads["chat"]); id != "turn" {
		t.Fatalf("immediate Stop cannot find acknowledged turn: %q", id)
	}
}

func TestHeadlessStopRetriesCodexStartupRace(t *testing.T) {
	a := newHeadlessCodex(NewHub(NewIPCClient(""), ""))
	a.threads["chat"] = map[string]any{"turns": []any{map[string]any{"id": "turn", "status": "inProgress"}}}
	attempts := 0
	a.write = func(data []byte) error {
		var request map[string]any
		if err := json.Unmarshal(data, &request); err != nil {
			return err
		}
		attempts++
		response := map[string]any{"id": request["id"], "result": map[string]any{}}
		if attempts == 1 {
			delete(response, "result")
			response["error"] = map[string]any{"message": "no active turn to interrupt"}
		}
		if attempts == 2 {
			delete(response, "result")
			response["error"] = map[string]any{"message": "expected active turn id new but found previous"}
		}
		a.receive(mustJSON(response))
		return nil
	}
	if err := a.interrupt("chat"); err != nil {
		t.Fatal(err)
	}
	if attempts != 3 {
		t.Fatalf("interrupt attempts: %d", attempts)
	}
}

func TestHeadlessThreadRecencyPrefersRecencyAt(t *testing.T) {
	got := headlessThreadRecencyMs(map[string]any{"updatedAt": float64(1_700_000_000), "recencyAt": float64(1_600_000_000)})
	if got != 1_600_000_000_000 {
		t.Fatalf("recencyAt seconds: got %d, want 1600000000000", got)
	}
	got = headlessThreadRecencyMs(map[string]any{"updatedAt": float64(1_700_000_000)})
	if got != 1_700_000_000_000 {
		t.Fatalf("updatedAt fallback: got %d, want 1700000000000", got)
	}
	got = headlessThreadRecencyMs(map[string]any{"recencyAt": float64(1_600_000_000_000)})
	if got != 1_600_000_000_000 {
		t.Fatalf("recencyAt millis: got %d, want 1600000000000", got)
	}
	if got := headlessThreadRecencyMs(map[string]any{"name": "New Chat"}); got != 0 {
		t.Fatalf("missing timestamps: got %d, want 0", got)
	}
}

func TestParseHeadlessModelsNormalizesAndSortsEfforts(t *testing.T) {
	empty := parseHeadlessModels(map[string]any{})
	if empty == nil || len(empty) != 0 {
		t.Fatalf("expected non-nil empty models slice, got %#v", empty)
	}

	result := map[string]any{
		"data": []any{
			map[string]any{
				"model":                  "gpt-6.3-astra",
				"displayName":            "GPT-6.3-Astra",
				"description":            "Flagship model",
				"defaultReasoningEffort": "Medium",
				"supportedReasoningEfforts": []any{
					map[string]any{"reasoningEffort": ""},
					map[string]any{"reasoningEffort": "  "},
					map[string]any{"reasoningEffort": "Persistent"},
					map[string]any{"reasoningEffort": "turbo"},
					map[string]any{"reasoningEffort": "ultra"},
					map[string]any{"reasoningEffort": "high"},
					map[string]any{"reasoningEffort": "low"},
					map[string]any{"reasoningEffort": "HIGH"},
					map[string]any{"reasoningEffort": "max"},
					map[string]any{"reasoningEffort": "xhigh"},
					map[string]any{"reasoningEffort": "medium"},
					map[string]any{"reasoningEffort": "minimal"},
					map[string]any{"reasoningEffort": "zen"},
				},
			},
			map[string]any{
				"model":                  "gpt-no-efforts",
				"displayName":            "No Efforts",
				"defaultReasoningEffort": "",
				"supportedReasoningEfforts": []any{
					map[string]any{"reasoningEffort": ""},
				},
			},
		},
	}

	models := parseHeadlessModels(result)
	if len(models) != 2 {
		t.Fatalf("expected 2 models, got %d", len(models))
	}
	wantEfforts := []string{"minimal", "low", "medium", "high", "xhigh", "max", "ultra", "persistent", "turbo", "zen"}
	if models[0].Slug != "gpt-6.3-astra" || models[0].DefaultEffort != "medium" || !reflect.DeepEqual(models[0].Efforts, wantEfforts) {
		t.Fatalf("unexpected model[0]: %+v", models[0])
	}
	if models[1].Efforts == nil || len(models[1].Efforts) != 0 {
		t.Fatalf("expected non-nil empty efforts slice, got %#v", models[1].Efforts)
	}
}
