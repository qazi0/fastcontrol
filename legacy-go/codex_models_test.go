package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"reflect"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func resetModelsCacheForTest() {
	modelsCacheMu.Lock()
	modelsCache = modelsCacheEntry{}
	modelsCacheMu.Unlock()
}

func TestListModelsCodexHomeCachingAndSorting(t *testing.T) {
	resetModelsCacheForTest()
	t.Cleanup(resetModelsCacheForTest)

	dirA := t.TempDir()
	t.Setenv("CODEX_HOME", dirA)

	// Missing cache file returns non-nil empty slice (marshals as [], not null).
	missing := listModels()
	if missing == nil || len(missing) != 0 {
		t.Fatalf("expected non-nil empty slice when models_cache.json is missing, got %#v", missing)
	}
	if raw, err := json.Marshal(missing); err != nil || string(raw) != "[]" {
		t.Fatalf("expected JSON [], got %q (err=%v)", string(raw), err)
	}

	var readCount atomic.Int32
	origRead := readModelsCacheFile
	readModelsCacheFile = func(name string) ([]byte, error) {
		readCount.Add(1)
		return origRead(name)
	}
	t.Cleanup(func() { readModelsCacheFile = origRead })

	cachePathA := filepath.Join(dirA, "models_cache.json")
	payloadA := `{
		"models": [
			{
				"slug": "gpt-6.2-sol",
				"display_name": "GPT-6.2-Sol",
				"description": "Fast",
				"default_reasoning_level": "low",
				"visibility": "list",
				"priority": 2,
				"supported_reasoning_levels": [
					{"effort": "ultra"},
					{"effort": "low"},
					{"effort": ""},
					{"effort": "medium"}
				]
			},
			{
				"slug": "gpt-reserve",
				"display_name": "GPT-Reserve",
				"default_reasoning_level": "medium",
				"visibility": "hide",
				"priority": 0,
				"supported_reasoning_levels": [{"effort": "high"}]
			},
			{
				"slug": "gpt-6.3-astra",
				"display_name": "GPT-6.3-Astra",
				"description": "Flagship",
				"default_reasoning_level": "Medium",
				"visibility": "list",
				"priority": 1,
				"supported_reasoning_levels": [
					{"effort": "persistent"},
					{"effort": "  "},
					{"effort": "custom-z"},
					{"effort": "ultra"},
					{"effort": "max"},
					{"effort": "xhigh"},
					{"effort": "high"},
					{"effort": "medium"},
					{"effort": "low"},
					{"effort": "minimal"},
					{"effort": "HIGH"},
					{"effort": "custom-a"}
				]
			}
		]
	}`
	if err := os.WriteFile(cachePathA, []byte(payloadA), 0o600); err != nil {
		t.Fatal(err)
	}

	got := listModels()
	if readCount.Load() != 1 {
		t.Fatalf("expected 1 disk read, got %d", readCount.Load())
	}
	if len(got) != 2 {
		t.Fatalf("expected 2 visible models, got %d: %+v", len(got), got)
	}
	wantEfforts0 := []string{"minimal", "low", "medium", "high", "xhigh", "max", "ultra", "persistent", "custom-z", "custom-a"}
	if got[0].Slug != "gpt-6.3-astra" || got[0].DefaultEffort != "medium" || !reflect.DeepEqual(got[0].Efforts, wantEfforts0) {
		t.Fatalf("unexpected model[0]: %+v", got[0])
	}
	wantEfforts1 := []string{"low", "medium", "ultra"}
	if got[1].Slug != "gpt-6.2-sol" || !reflect.DeepEqual(got[1].Efforts, wantEfforts1) {
		t.Fatalf("unexpected model[1]: %+v", got[1])
	}

	// Mutating returned slice must not poison the cached copy.
	got[0].Efforts[0] = "mutated"

	// Repeated concurrent calls with unchanged mtime+size must hit cache without disk reads.
	var wg sync.WaitGroup
	for i := 0; i < 8; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			cached := listModels()
			if len(cached) != 2 || !reflect.DeepEqual(cached[0].Efforts, wantEfforts0) {
				t.Errorf("unexpected cached models: %+v", cached)
			}
		}()
	}
	wg.Wait()
	if readCount.Load() != 1 {
		t.Fatalf("expected cache hit with still 1 disk read, got %d", readCount.Load())
	}

	// Updating file size/mtime must invalidate cache and reload.
	payloadUpdated := `{"models":[{"slug":"gpt-6.3-astra","display_name":"GPT-6.3-Astra","default_reasoning_level":"high","visibility":"list","priority":1,"supported_reasoning_levels":[{"effort":"persistent"},{"effort":"ultra"}]}]}`
	if err := os.WriteFile(cachePathA, []byte(payloadUpdated), 0o600); err != nil {
		t.Fatal(err)
	}
	future := time.Now().Add(2 * time.Second)
	if err := os.Chtimes(cachePathA, future, future); err != nil {
		t.Fatal(err)
	}
	reloaded := listModels()
	if readCount.Load() != 2 {
		t.Fatalf("expected cache invalidation on mtime+size change (2 reads), got %d", readCount.Load())
	}
	if len(reloaded) != 1 || !reflect.DeepEqual(reloaded[0].Efforts, []string{"ultra", "persistent"}) {
		t.Fatalf("unexpected reloaded models: %+v", reloaded)
	}

	// Switching CODEX_HOME must miss cache and read from the new directory.
	dirB := t.TempDir()
	t.Setenv("CODEX_HOME", dirB)
	cachePathB := filepath.Join(dirB, "models_cache.json")
	if err := os.WriteFile(cachePathB, []byte(`{"models":[{"slug":"gpt-6.1-terra","display_name":"GPT-6.1 Terra","default_reasoning_level":"low","visibility":"list","priority":1,"supported_reasoning_levels":[{"effort":"low"}]}]}`), 0o600); err != nil {
		t.Fatal(err)
	}
	fromB := listModels()
	if readCount.Load() != 3 {
		t.Fatalf("expected 3 reads after switching CODEX_HOME, got %d", readCount.Load())
	}
	if len(fromB) != 1 || fromB[0].Slug != "gpt-6.1-terra" {
		t.Fatalf("unexpected models from CODEX_HOME dirB: %+v", fromB)
	}

	// Invalid JSON returns non-nil empty slice.
	if err := os.WriteFile(cachePathB, []byte(`{bad json`), 0o600); err != nil {
		t.Fatal(err)
	}
	futureB := future.Add(2 * time.Second)
	if err := os.Chtimes(cachePathB, futureB, futureB); err != nil {
		t.Fatal(err)
	}
	invalid := listModels()
	if invalid == nil || len(invalid) != 0 {
		t.Fatalf("expected non-nil empty slice on invalid JSON, got %#v", invalid)
	}

	// Deleting file returns non-nil empty slice (no stale cache).
	if err := os.Remove(cachePathB); err != nil {
		t.Fatal(err)
	}
	deleted := listModels()
	if deleted == nil || len(deleted) != 0 {
		t.Fatalf("expected non-nil empty slice after deletion, got %#v", deleted)
	}
}

func TestDefaultModelTOMLParsing(t *testing.T) {
	dir := t.TempDir()
	t.Setenv("CODEX_HOME", dir)

	if got := defaultModel(); got != nil {
		t.Fatalf("expected nil when config.toml is missing, got %+v", got)
	}

	configPath := filepath.Join(dir, "config.toml")

	t.Run("double quotes and inline comments", func(t *testing.T) {
		toml := "\ufeff# Top-level comment\n" +
			"# model = \"commented-out\"\n" +
			"model = \"gpt-6.3-astra\" # flagship model\n" +
			"model_reasoning_effort = \"persistent\"   # deepest effort\n" +
			"approval_policy = \"on-request\" # prompt before exec\n" +
			"sandbox_mode = \"workspace-write\" # workspace only\n" +
			"\n" +
			"[profiles.alt]\n" +
			"model = \"should-ignore-section\"\n" +
			"model_reasoning_effort = \"low\"\n"
		if err := os.WriteFile(configPath, []byte(toml), 0o600); err != nil {
			t.Fatal(err)
		}
		got := defaultModel()
		want := map[string]string{
			"model":    "gpt-6.3-astra",
			"effort":   "persistent",
			"approval": "on-request",
			"sandbox":  "workspace-write",
		}
		if !reflect.DeepEqual(got, want) {
			t.Fatalf("got %+v, want %+v", got, want)
		}
	})

	t.Run("single quotes and hashes inside quotes", func(t *testing.T) {
		toml := "" +
			"model = 'gpt-6.2-sol#beta' # inline comment after single quotes\n" +
			"model_reasoning_effort = 'ultra' # single-quoted effort\n" +
			"approval_policy = \"never#tag\" # hash inside double quotes\n" +
			"sandbox_mode = read-only # unquoted with inline comment\n"
		if err := os.WriteFile(configPath, []byte(toml), 0o600); err != nil {
			t.Fatal(err)
		}
		got := defaultModel()
		want := map[string]string{
			"model":    "gpt-6.2-sol#beta",
			"effort":   "ultra",
			"approval": "never#tag",
			"sandbox":  "read-only",
		}
		if !reflect.DeepEqual(got, want) {
			t.Fatalf("got %+v, want %+v", got, want)
		}
	})

	t.Run("escaped double quote inside double quotes", func(t *testing.T) {
		toml := "model = \"custom\\\"quoted\" # comment\nmodel_reasoning_effort = 'high'\n"
		if err := os.WriteFile(configPath, []byte(toml), 0o600); err != nil {
			t.Fatal(err)
		}
		got := defaultModel()
		if got["model"] != `custom"quoted` || got["effort"] != "high" {
			t.Fatalf("unexpected escaped parse: %+v", got)
		}
	})
}
