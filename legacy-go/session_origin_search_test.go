package main

import (
	"context"
	"database/sql"
	"os"
	"path/filepath"
	"testing"
	"time"
)

func buildTestRawSummaryWithRootParent(rootConvID string) []byte {
	// Encode field 17 (length-delimited) -> subfield 6 (length-delimited string rootConvID).
	appendVarint := func(b []byte, v uint64) []byte {
		for v >= 0x80 {
			b = append(b, byte(v)|0x80)
			v >>= 7
		}
		return append(b, byte(v))
	}
	var meta []byte
	meta = appendVarint(meta, (6<<3)|2)
	meta = appendVarint(meta, uint64(len(rootConvID)))
	meta = append(meta, rootConvID...)

	var outer []byte
	outer = appendVarint(outer, (17<<3)|2)
	outer = appendVarint(outer, uint64(len(meta)))
	outer = append(outer, meta...)
	return outer
}

func TestAntigravityWorkflowSelfParentOriginAndFTSSearch(t *testing.T) {
	geminiRoot := t.TempDir()
	desktopDir := filepath.Join(geminiRoot, "antigravity")
	if err := os.MkdirAll(desktopDir, 0o755); err != nil {
		t.Fatal(err)
	}
	dbPath := filepath.Join(desktopDir, "conversation_summaries.db")
	db, err := sql.Open("sqlite", dbPath)
	if err != nil {
		t.Fatal(err)
	}
	defer db.Close()

	parentID := "2e694d97-14cc-4c17-9fca-ca12bd811513"
	workflowChildID := "e677b0f3-17e0-4df8-ad84-859181ce233d"
	cliID := "1a0c42d0-d340-4c8d-80bb-d2a9daf5386f"
	inverterID := "571f888d-382a-4495-91f2-221387472c43"

	_, err = db.Exec(`
		CREATE TABLE conversation_summaries (
			conversation_id TEXT PRIMARY KEY,
			title TEXT NOT NULL DEFAULT "",
			preview TEXT NOT NULL DEFAULT "",
			step_count INTEGER NOT NULL DEFAULT 0,
			last_modified_time DATETIME NOT NULL,
			workspace_uris TEXT NOT NULL,
			status TEXT NOT NULL DEFAULT "",
			source TEXT NOT NULL DEFAULT "",
			project_id TEXT NOT NULL DEFAULT "",
			agent_name TEXT NOT NULL DEFAULT "",
			parent_conversation_id TEXT NOT NULL DEFAULT "",
			nesting_depth INTEGER NOT NULL DEFAULT 0,
			not_fully_idle NUMERIC NOT NULL DEFAULT false,
			killed NUMERIC NOT NULL DEFAULT false,
			last_user_input_time DATETIME NOT NULL,
			app_data_dir TEXT NOT NULL DEFAULT "",
			raw_summary BLOB,
			group_id TEXT NOT NULL DEFAULT ""
		);
		CREATE VIRTUAL TABLE conversations_fts USING fts5(
			conversation_id UNINDEXED,
			last_modified_time UNINDEXED,
			title,
			workspace,
			user_body,
			agent_body
		);
	`)
	if err != nil {
		t.Fatal(err)
	}

	rawChild := buildTestRawSummaryWithRootParent(parentID)
	nowStr := time.Now().UTC().Format(time.RFC3339)

	// Insert parent desktop session, workflow self-agent child (empty parent_conversation_id), CLI session, and inverter session with empty timestamp fallback.
	_, err = db.Exec(`INSERT INTO conversation_summaries VALUES
		(?, 'Mairaj Workspace State', 'Familiarize yourself', 100, ?, '["file:///Users/siraj/devstuff/maarij"]', 'CASCADE_RUN_STATUS_IDLE', '', 'p1', '', '', 0, 0, 0, ?, 'antigravity', NULL, ''),
		(?, '', 'Author Native Pakistani Urdu Script for shard 020.', 12, ?, '["file:///Users/siraj/devstuff/maarij"]', 'CASCADE_RUN_STATUS_IDLE', '', 'p1', 'self', '', 0, 0, 0, ?, 'antigravity', ?, ''),
		(?, 'Stage CLI Job', 'Run automated check', 4, ?, '["file:///Users/siraj/stage/20261124-001"]', 'CASCADE_RUN_STATUS_IDLE', 'CORTEX_TRAJECTORY_SOURCE_CLI', 'default-cli-project', '', '', 0, 0, 0, ?, 'antigravity', NULL, ''),
		(?, 'Inverter App Improvements', '', 40, '', '["file:///Users/siraj/testing"]', 'CASCADE_RUN_STATUS_IDLE', '', 'p2', '', '', 0, 0, 0, '', 'antigravity', NULL, '')
	`,
		parentID, nowStr, nowStr,
		workflowChildID, nowStr, nowStr, rawChild,
		cliID, nowStr, nowStr,
		inverterID,
	)
	if err != nil {
		t.Fatal(err)
	}
	_, err = db.Exec(`INSERT INTO conversations_fts (conversation_id, last_modified_time, title, workspace, user_body, agent_body)
		VALUES (?, ?, 'Inverter App Improvements', 'testing', 'Check GoodWe solar inverter stats', 'Reading telemetry')`,
		inverterID, nowStr,
	)
	if err != nil {
		t.Fatal(err)
	}

	// Create transcript file for inverterID so zero last_modified_time falls back to file mtime.
	tp := antigravityTranscriptPath(geminiRoot, "antigravity", inverterID)
	if err := os.MkdirAll(filepath.Dir(tp), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(tp, []byte("{}\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	recs, err := antigravityListRecords(context.Background(), geminiRoot, nil)
	if err != nil {
		t.Fatalf("antigravityListRecords: %v", err)
	}
	threads, org := antigravityBuildOrganization(false, nil, recs)
	if len(threads) != 3 {
		t.Fatalf("expected 3 top-level threads (workflow child excluded), got %d: %+v", len(threads), threads)
	}

	byID := map[string]ThreadInfo{}
	for _, th := range threads {
		byID[th.ID] = th
	}
	if byID[parentID].SubagentCount != 1 {
		t.Fatalf("expected parent SubagentCount=1, got %d", byID[parentID].SubagentCount)
	}
	if byID[parentID].Origin != "app" {
		t.Fatalf("expected parent Origin=app, got %q", byID[parentID].Origin)
	}
	if byID[cliID].Origin != "cli" {
		t.Fatalf("expected CLI Origin=cli, got %q", byID[cliID].Origin)
	}
	if byID[inverterID].Recency <= 0 {
		t.Fatalf("expected inverter zero-timestamp fallback to file mtime, got %d", byID[inverterID].Recency)
	}

	// Verify subagent listing uses readable preview instead of generic "self".
	agents := antigravityListAgents(recs, parentID, nil)
	if len(agents) != 1 {
		t.Fatalf("expected 1 linked workflow agent under parent, got %d", len(agents))
	}
	if agents[0].AgentName == "self" || agents[0].AgentName == "" {
		t.Fatalf("expected non-generic agent name, got %q", agents[0].AgentName)
	}

	// Verify CLI-only project group is tagged origin=cli while desktop project is origin=app.
	groupOrigins := map[string]string{}
	for _, g := range org.Groups {
		groupOrigins[g.Name] = g.Origin
	}
	if groupOrigins["maarij"] != "app" {
		t.Fatalf("expected maarij group origin=app, got %q", groupOrigins["maarij"])
	}
	if groupOrigins["20261124-001"] != "cli" {
		t.Fatalf("expected stage CLI group origin=cli, got %q", groupOrigins["20261124-001"])
	}

	// Verify FTS search matches body term "goodwe" to inverterID.
	ftsHits := antigravitySearchFTS(context.Background(), geminiRoot, "goodwe", 20)
	if len(ftsHits) != 1 || ftsHits[0] != inverterID {
		t.Fatalf("expected FTS hit [%s] for 'goodwe', got %v", inverterID, ftsHits)
	}
}

func TestCodexAndClaudeOriginsAndSearch(t *testing.T) {
	if got := codexThreadOrigin("vscode", "user"); got != "app" {
		t.Fatalf("codex vscode origin=%q", got)
	}
	if got := codexThreadOrigin("exec", "user"); got != "cli" {
		t.Fatalf("codex exec origin=%q", got)
	}
	if got := codexThreadOrigin("cli", "user"); got != "cli" {
		t.Fatalf("codex cli origin=%q", got)
	}
	if got := codexThreadOrigin("vscode", "agent_created_thread"); got != "cli" {
		t.Fatalf("codex agent_created_thread origin=%q", got)
	}
	if got := claudeThreadOrigin("claude-desktop", "/Users/siraj/devstuff/fast-control", "/Users/siraj/.claude/projects/-Users-siraj-devstuff-fast-control/a.jsonl"); got != "app" {
		t.Fatalf("claude desktop origin=%q", got)
	}
	if got := claudeThreadOrigin("sdk-cli", "/Users/siraj/devstuff/fast-control", "/Users/siraj/.claude/projects/-Users-siraj-devstuff-fast-control/a.jsonl"); got != "cli" {
		t.Fatalf("claude sdk-cli origin=%q", got)
	}
	if got := claudeThreadOrigin("", "/private/var/folders/n7/abc/T/work", "/Users/siraj/.claude/projects/-private-var-folders-n7-abc-T-work/a.jsonl"); got != "cli" {
		t.Fatalf("claude temp dir origin=%q", got)
	}

	// Verify capBroadcastThreads keeps all app + running/pinned CLI threads while capping idle CLI threads.
	list := []ThreadInfo{
		{ID: "app-1", Origin: "app"},
		{ID: "cli-run", Origin: "cli", Running: true},
		{ID: "cli-1", Origin: "cli"},
		{ID: "cli-2", Origin: "cli"},
		{ID: "cli-3", Origin: "cli"},
	}
	capped := capBroadcastThreads(list, 2)
	if len(capped) != 4 {
		t.Fatalf("expected 4 threads (1 app + 1 running cli + 2 idle cli), got %d", len(capped))
	}
}
