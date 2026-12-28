package main

import (
	"bufio"
	"bytes"
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/url"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode"
	"unicode/utf8"
)

const (
	antigravityAppDirDesktop = "antigravity"
	antigravityAppDirCLI     = "antigravity-cli"

	antigravityDefaultWindow         = 15
	antigravityDefaultTailBytes      = 2 << 20
	antigravityMaxTailBytes          = 32 << 20
	antigravityMaxLineBytes          = 4 << 20
	antigravityFullTranscriptMaxScan = 32 << 20
	antigravityAnnotationMaxBytes    = 64 << 10
	antigravityStaleRunningGrace     = 2 * time.Minute
	antigravityStaleProbeMaxAge      = 24 * time.Hour
	antigravityConvStepStatusRunning = 2
	antigravityTranscriptCacheMax    = 64
	antigravityPathCacheMax          = 50000
	antigravityAnnotationCacheMax    = 50000
)

// antigravityNow and antigravityOwners allow deterministic tests without
// mutating global runtime state outside package tests.
var (
	antigravityNow    = time.Now
	antigravityOwners = rolloutOwners
)

// antigravityRecord holds one deduplicated conversation summary row loaded
// read-only from ~/.gemini/<appDataDir>/conversation_summaries.db.
// Updated and Created are Unix seconds; Recency is Unix milliseconds to match
// ThreadInfo.Recency across Codex, Claude, and the web client.
type antigravityRecord struct {
	ID                   string
	Title                string
	Preview              string
	StepCount            int
	Updated              int64
	Created              int64
	Recency              int64
	LastUserInputTime    int64
	Cwd                  string
	WorkspacePaths       []string
	Status               string
	Source               string
	ProjectID            string
	AgentName            string
	ParentConversationID string
	NestingDepth         int
	NotFullyIdle         bool
	Killed               bool
	AppDataDir           string
	SourceDBDir          string
	GroupID              string
	Running              bool
	TranscriptPath       string
	ConvDBPath           string
	BrainDir             string
	AnnotationTitle      string
}

type antigravityTranscriptOptions struct {
	Limit          int
	TailBytes      int64
	FullPath       string
	AnnotationPath string
	BrainDir       string
	Cwd            string
	Title          string
}

type antigravityTranscript struct {
	Meta      Meta
	Turns     []Turn
	First     string
	More      bool
	Diffs     map[string]string
	Model     string
	InputTok  int64
	CacheTok  int64
	OutputTok int64

	cur     int
	pending [][2]int
}

type antigravityToolCall struct {
	Name string         `json:"name"`
	Args map[string]any `json:"args"`
}

type antigravityRawEntry struct {
	StepIndex       *int                  `json:"step_index"`
	Type            string                `json:"type"`
	Status          string                `json:"status"`
	Source          string                `json:"source"`
	CreatedAt       string                `json:"created_at"`
	Content         string                `json:"content"`
	Response        string                `json:"response"`
	Thinking        string                `json:"thinking"`
	Error           string                `json:"error"`
	Model           string                `json:"model"`
	InputTokens     int64                 `json:"input_tokens"`
	CacheReadTokens int64                 `json:"cache_read_tokens"`
	OutputTokens    int64                 `json:"output_tokens"`
	ToolCalls       []antigravityToolCall `json:"tool_calls"`
	TruncatedFields []string              `json:"truncated_fields"`
	lineIndex       int
}

func antigravityGeminiDir(home string) string {
	if strings.TrimSpace(home) == "" {
		home, _ = os.UserHomeDir()
	}
	return filepath.Join(home, ".gemini")
}

func antigravityDefaultAppDirs() []string {
	return []string{antigravityAppDirDesktop, antigravityAppDirCLI}
}

func antigravityValidAppDataDir(dir string) bool {
	if dir == "" || len(dir) > 128 || dir == "." || dir == ".." {
		return false
	}
	for _, r := range dir {
		if r == '/' || r == '\\' || r < 33 || r == 127 {
			return false
		}
		if !(r >= 'a' && r <= 'z' || r >= 'A' && r <= 'Z' || r >= '0' && r <= '9' || r == '-' || r == '_' || r == '.') {
			return false
		}
	}
	return true
}

func antigravityValidConversationID(id string) bool {
	if !organizationID(id) || id == "." || id == ".." {
		return false
	}
	return !strings.Contains(id, "..")
}

func antigravityDBPath(geminiDir, appDataDir string) string {
	return filepath.Join(geminiDir, appDataDir, "conversation_summaries.db")
}

func antigravityBrainDir(geminiDir, appDataDir, id string) string {
	return filepath.Join(geminiDir, appDataDir, "brain", id)
}

func antigravityTranscriptPath(geminiDir, appDataDir, id string) string {
	return filepath.Join(antigravityBrainDir(geminiDir, appDataDir, id), ".system_generated", "logs", "transcript.jsonl")
}

func antigravityFullTranscriptPath(geminiDir, appDataDir, id string) string {
	return filepath.Join(antigravityBrainDir(geminiDir, appDataDir, id), ".system_generated", "logs", "transcript_full.jsonl")
}

func antigravityAnnotationPath(geminiDir, appDataDir, id string) string {
	return filepath.Join(geminiDir, appDataDir, "annotations", id+".pbtxt")
}

// antigravityLoadRecords indexes both desktop ("antigravity") and CLI
// ("antigravity-cli") SQLite databases under ~/.gemini read-only.
func antigravityLoadRecords(ctx context.Context, liveCheck func(string) bool) ([]antigravityRecord, error) {
	return antigravityListRecords(ctx, antigravityGeminiDir(""), liveCheck)
}

type antigravityFileStamp struct {
	exists  bool
	size    int64
	modNano int64
}

func statAntigravityFile(path string) antigravityFileStamp {
	if path == "" {
		return antigravityFileStamp{}
	}
	st, err := os.Stat(path)
	if err != nil || !st.Mode().IsRegular() {
		return antigravityFileStamp{}
	}
	return antigravityFileStamp{
		exists:  true,
		size:    st.Size(),
		modNano: st.ModTime().UnixNano(),
	}
}

type antigravityDBPairStamp struct {
	db  antigravityFileStamp
	wal antigravityFileStamp
}

type antigravityDBListCacheKey struct {
	desktop antigravityDBPairStamp
	cli     antigravityDBPairStamp
}

type antigravityDBListCacheEntry struct {
	key     antigravityDBListCacheKey
	records []antigravityRecord
}

var (
	antigravityListCacheMu sync.Mutex
	antigravityListCache   = map[string]*antigravityDBListCacheEntry{}
)

func antigravityCurrentDBListStamp(geminiDir string) antigravityDBListCacheKey {
	desktopDB := antigravityDBPath(geminiDir, antigravityAppDirDesktop)
	cliDB := antigravityDBPath(geminiDir, antigravityAppDirCLI)
	return antigravityDBListCacheKey{
		desktop: antigravityDBPairStamp{
			db:  statAntigravityFile(desktopDB),
			wal: statAntigravityFile(desktopDB + "-wal"),
		},
		cli: antigravityDBPairStamp{
			db:  statAntigravityFile(cliDB),
			wal: statAntigravityFile(cliDB + "-wal"),
		},
	}
}

// antigravityListRecords reads conversation_summaries.db from both
// <geminiDir>/antigravity and <geminiDir>/antigravity-cli (when present),
// deduplicates by conversation_id, resolves brain/transcript/annotation paths,
// and applies stale-running protection.
func antigravityListRecords(ctx context.Context, geminiDir string, liveCheck func(string) bool) ([]antigravityRecord, error) {
	if strings.TrimSpace(geminiDir) == "" {
		geminiDir = antigravityGeminiDir("")
	}
	if ctx == nil {
		ctx = context.Background()
	}

	stampKey := antigravityCurrentDBListStamp(geminiDir)

	antigravityListCacheMu.Lock()
	cached := antigravityListCache[geminiDir]
	var cachedRecords []antigravityRecord
	cacheHit := cached != nil && cached.key == stampKey
	if cacheHit {
		cachedRecords = append([]antigravityRecord(nil), cached.records...)
	}
	antigravityListCacheMu.Unlock()

	if cacheHit {
		// DB and WAL files are unchanged; skip SQLite reads, path resolution,
		// and full stale-guard scans. Re-verify only currently-known running
		// records and liveCheck overrides.
		runningIdx := make([]int, 0, 4)
		runningSubset := make([]antigravityRecord, 0, 4)
		for i := range cachedRecords {
			if liveCheck != nil && liveCheck(cachedRecords[i].ID) {
				cachedRecords[i].Running = true
				continue
			}
			if cachedRecords[i].Running {
				runningIdx = append(runningIdx, i)
				runningSubset = append(runningSubset, cachedRecords[i])
			}
		}
		if len(runningSubset) > 0 {
			antigravityApplyStaleGuard(runningSubset, liveCheck, antigravityNow(), antigravityOwners)
			flipped := false
			for j, idx := range runningIdx {
				if cachedRecords[idx].Running != runningSubset[j].Running {
					cachedRecords[idx].Running = runningSubset[j].Running
					flipped = true
				}
			}
			if flipped {
				antigravityListCacheMu.Lock()
				if cur := antigravityListCache[geminiDir]; cur != nil && cur.key == stampKey && len(cur.records) == len(cachedRecords) {
					for j, idx := range runningIdx {
						cur.records[idx].Running = runningSubset[j].Running
					}
				}
				antigravityListCacheMu.Unlock()
			}
		}
		return cachedRecords, nil
	}

	byID := make(map[string]antigravityRecord, 32)
	var firstErr error
	foundAnyDB := false

	for _, appDir := range antigravityDefaultAppDirs() {
		dbPath := antigravityDBPath(geminiDir, appDir)
		if _, err := os.Stat(dbPath); err != nil {
			if os.IsNotExist(err) {
				continue
			}
			if firstErr == nil {
				firstErr = err
			}
			continue
		}
		foundAnyDB = true
		rows, err := readAntigravityDB(ctx, dbPath, appDir)
		if err != nil {
			if firstErr == nil {
				firstErr = err
			}
			continue
		}
		for _, rec := range rows {
			if existing, ok := byID[rec.ID]; ok {
				byID[rec.ID] = mergeAntigravityRecord(existing, rec)
			} else {
				byID[rec.ID] = rec
			}
		}
	}

	if !foundAnyDB {
		antigravityListCacheMu.Lock()
		delete(antigravityListCache, geminiDir)
		antigravityListCacheMu.Unlock()
		return []antigravityRecord{}, nil
	}

	records := make([]antigravityRecord, 0, len(byID))
	for _, rec := range byID {
		antigravityResolveRecordPaths(geminiDir, &rec)
		records = append(records, rec)
	}

	antigravityApplyStaleGuard(records, liveCheck, antigravityNow(), antigravityOwners)

	sort.Slice(records, func(i, j int) bool {
		if records[i].Recency != records[j].Recency {
			return records[i].Recency > records[j].Recency
		}
		return records[i].ID < records[j].ID
	})

	if len(records) == 0 && firstErr != nil {
		return nil, firstErr
	}

	if firstErr == nil {
		snapshot := append([]antigravityRecord(nil), records...)
		antigravityListCacheMu.Lock()
		if len(antigravityListCache) > 16 {
			antigravityListCache = map[string]*antigravityDBListCacheEntry{}
		}
		antigravityListCache[geminiDir] = &antigravityDBListCacheEntry{
			key:     stampKey,
			records: snapshot,
		}
		antigravityListCacheMu.Unlock()
	}

	return records, nil
}

func readAntigravityDB(ctx context.Context, dbPath, sourceDir string) ([]antigravityRecord, error) {
	var records []antigravityRecord
	err := withReadOnlySQLite(ctx, dbPath, func(ctx context.Context, db *sql.DB) error {
		var tableName string
		err := db.QueryRowContext(ctx, `select name from sqlite_master where type='table' and name='conversation_summaries' limit 1`).Scan(&tableName)
		if errors.Is(err, sql.ErrNoRows) {
			return nil
		}
		if err != nil {
			return err
		}

		colRows, err := db.QueryContext(ctx, `pragma table_info('conversation_summaries')`)
		if err != nil {
			return err
		}
		cols := map[string]bool{}
		for colRows.Next() {
			var (
				cid     int
				name    string
				colType string
				notNull int
				dflt    any
				pk      int
			)
			if err := colRows.Scan(&cid, &name, &colType, &notNull, &dflt, &pk); err != nil {
				colRows.Close()
				return err
			}
			cols[strings.ToLower(name)] = true
		}
		if err := colRows.Err(); err != nil {
			colRows.Close()
			return err
		}
		colRows.Close()

		if !cols["conversation_id"] {
			return errors.New("conversation_summaries table missing conversation_id column")
		}

		colExpr := func(name, fallback string) string {
			if cols[name] {
				return name
			}
			return fallback + " as " + name
		}

		selects := []string{
			"conversation_id",
			colExpr("title", "''"),
			colExpr("preview", "''"),
			colExpr("step_count", "0"),
			colExpr("last_modified_time", "''"),
			colExpr("workspace_uris", "''"),
			colExpr("status", "''"),
			colExpr("source", "''"),
			colExpr("project_id", "''"),
			colExpr("agent_name", "''"),
			colExpr("parent_conversation_id", "''"),
			colExpr("nesting_depth", "0"),
			colExpr("not_fully_idle", "0"),
			colExpr("killed", "0"),
			colExpr("last_user_input_time", "''"),
			colExpr("app_data_dir", "''"),
			colExpr("group_id", "''"),
		}
		if cols["raw_summary"] && cols["parent_conversation_id"] && cols["agent_name"] {
			selects = append(selects, "case when parent_conversation_id = '' and agent_name <> '' then raw_summary else null end as raw_summary")
		} else {
			selects = append(selects, "null as raw_summary")
		}

		query := "select " + strings.Join(selects, ", ") + " from conversation_summaries"
		if cols["last_modified_time"] {
			query += " order by last_modified_time desc"
		}
		query += fmt.Sprintf(" limit %d", organizationRowLimit)

		sqlRows, err := db.QueryContext(ctx, query)
		if err != nil {
			return err
		}
		defer sqlRows.Close()

		records = make([]antigravityRecord, 0, 32)
		for sqlRows.Next() {
			var (
				id, title, preview, workspaceURIs, status, source, projectID, agentName, parentID, appDataDir, groupID any
				stepCount, nestingDepth, notFullyIdle, killed                                                          any
				lastModified, lastUserInput                                                                            any
				rawSummary                                                                                             []byte
			)
			if err := sqlRows.Scan(
				&id, &title, &preview, &stepCount, &lastModified, &workspaceURIs,
				&status, &source, &projectID, &agentName, &parentID, &nestingDepth,
				&notFullyIdle, &killed, &lastUserInput, &appDataDir, &groupID, &rawSummary,
			); err != nil {
				return err
			}

			convID := strings.TrimSpace(antigravityScanString(id))
			if !antigravityValidConversationID(convID) {
				continue
			}

			modTime := parseAntigravityTime(lastModified)
			userInputTime := parseAntigravityTime(lastUserInput)

			updated := int64(0)
			recency := int64(0)
			if !modTime.IsZero() {
				updated = modTime.Unix()
				recency = modTime.UnixMilli()
			}
			lastInputSec := int64(0)
			if !userInputTime.IsZero() {
				lastInputSec = userInputTime.Unix()
				if updated == 0 {
					updated = lastInputSec
					recency = userInputTime.UnixMilli()
				}
			}
			created := updated
			if lastInputSec > 0 && (created == 0 || lastInputSec < created) {
				created = lastInputSec
			}

			paths := parseAntigravityWorkspaceURIs(antigravityScanString(workspaceURIs))
			cwd := ""
			if len(paths) > 0 {
				cwd = paths[0]
			}

			resolvedAppDir := strings.TrimSpace(antigravityScanString(appDataDir))
			if !antigravityValidAppDataDir(resolvedAppDir) {
				resolvedAppDir = sourceDir
			}

			resolvedParentID := strings.TrimSpace(antigravityScanString(parentID))
			if resolvedParentID == "" && len(rawSummary) > 0 {
				resolvedParentID = antigravityRawSummaryParentID(rawSummary, convID)
			}

			rec := antigravityRecord{
				ID:                   convID,
				Title:                cleanAntigravityTitle(antigravityScanString(title)),
				Preview:              cleanAntigravityTitle(antigravityScanString(preview)),
				StepCount:            int(antigravityScanInt64(stepCount)),
				Updated:              updated,
				Created:              created,
				Recency:              recency,
				LastUserInputTime:    lastInputSec,
				Cwd:                  cwd,
				WorkspacePaths:       paths,
				Status:               strings.TrimSpace(antigravityScanString(status)),
				Source:               strings.TrimSpace(antigravityScanString(source)),
				ProjectID:            strings.TrimSpace(antigravityScanString(projectID)),
				AgentName:            strings.TrimSpace(antigravityScanString(agentName)),
				ParentConversationID: resolvedParentID,
				NestingDepth:         int(antigravityScanInt64(nestingDepth)),
				NotFullyIdle:         antigravityScanBool(notFullyIdle),
				Killed:               antigravityScanBool(killed),
				AppDataDir:           resolvedAppDir,
				SourceDBDir:          sourceDir,
				GroupID:              strings.TrimSpace(antigravityScanString(groupID)),
			}
			records = append(records, rec)
		}
		return sqlRows.Err()
	})
	if err != nil {
		return nil, err
	}
	return records, nil
}

// antigravityRawSummaryParentID extracts the parent or root conversation ID
// from Antigravity's raw_summary protobuf blob (field 17 -> field 5 or field 6)
// when the SQL parent_conversation_id column is left empty (e.g. run_workflow
// self-agent children).
func antigravityRawSummaryParentID(raw []byte, selfID string) string {
	readVarint := func(b []byte, pos int) (uint64, int, bool) {
		var v uint64
		for shift := uint(0); shift < 64 && pos < len(b); shift += 7 {
			c := b[pos]
			pos++
			v |= uint64(c&0x7f) << shift
			if c&0x80 == 0 {
				return v, pos, true
			}
		}
		return 0, pos, false
	}
	skipField := func(b []byte, pos int, wtype uint64) (int, bool) {
		switch wtype {
		case 0:
			_, next, ok := readVarint(b, pos)
			return next, ok
		case 1:
			if pos+8 > len(b) {
				return pos, false
			}
			return pos + 8, true
		case 2:
			ln, next, ok := readVarint(b, pos)
			if !ok || next+int(ln) > len(b) {
				return pos, false
			}
			return next + int(ln), true
		case 5:
			if pos+4 > len(b) {
				return pos, false
			}
			return pos + 4, true
		default:
			return pos, false
		}
	}
	for pos := 0; pos < len(raw); {
		tag, next, ok := readVarint(raw, pos)
		if !ok {
			break
		}
		fnum := tag >> 3
		wtype := tag & 7
		if fnum == 17 && wtype == 2 {
			ln, start, ok := readVarint(raw, next)
			if !ok || start+int(ln) > len(raw) {
				break
			}
			meta := raw[start : start+int(ln)]
			var directParent, rootConv string
			for mpos := 0; mpos < len(meta); {
				mtag, mnext, mok := readVarint(meta, mpos)
				if !mok {
					break
				}
				mfnum := mtag >> 3
				mwtype := mtag & 7
				if (mfnum == 5 || mfnum == 6) && mwtype == 2 {
					mln, mstart, mok := readVarint(meta, mnext)
					if !mok || mstart+int(mln) > len(meta) {
						break
					}
					val := strings.TrimSpace(string(meta[mstart : mstart+int(mln)]))
					if antigravityValidConversationID(val) && val != selfID {
						if mfnum == 5 {
							directParent = val
						} else if rootConv == "" {
							rootConv = val
						}
					}
					mpos = mstart + int(mln)
					continue
				}
				mpos, mok = skipField(meta, mnext, mwtype)
				if !mok {
					break
				}
			}
			if directParent != "" {
				return directParent
			}
			if rootConv != "" {
				return rootConv
			}
			pos = start + int(ln)
			continue
		}
		pos, ok = skipField(raw, next, wtype)
		if !ok {
			break
		}
	}
	return ""
}

// antigravityBuildFTSQuery turns a free-text user search query into a safe
// SQLite FTS5 prefix-match expression so punctuation never triggers syntax errors.
func antigravityBuildFTSQuery(q string) string {
	fields := strings.Fields(q)
	if len(fields) == 0 {
		return ""
	}
	terms := make([]string, 0, len(fields))
	for _, f := range fields {
		clean := strings.TrimSpace(strings.ReplaceAll(f, `"`, ""))
		if clean == "" {
			continue
		}
		terms = append(terms, `"`+clean+`"*`)
	}
	return strings.Join(terms, " ")
}

// antigravitySearchFTS queries Antigravity's native SQLite FTS5 index across
// both desktop and CLI summary databases to match terms inside message bodies
// as well as titles and workspaces.
func antigravitySearchFTS(ctx context.Context, geminiRoot, q string, limit int) []string {
	ftsExpr := antigravityBuildFTSQuery(q)
	if ftsExpr == "" || geminiRoot == "" {
		return nil
	}
	if limit <= 0 || limit > 100 {
		limit = 60
	}
	seen := map[string]bool{}
	out := make([]string, 0, 16)
	for _, appDir := range []string{antigravityAppDirDesktop, antigravityAppDirCLI} {
		dbPath := antigravityDBPath(geminiRoot, appDir)
		if _, err := os.Stat(dbPath); err != nil {
			continue
		}
		_ = withReadOnlySQLite(ctx, dbPath, func(qctx context.Context, db *sql.DB) error {
			var tbl string
			if err := db.QueryRowContext(qctx, `select name from sqlite_master where type='table' and name='conversations_fts' limit 1`).Scan(&tbl); err != nil {
				return nil
			}
			rows, err := db.QueryContext(qctx,
				`select distinct conversation_id from conversations_fts where conversations_fts match ? order by last_modified_time desc limit ?`,
				ftsExpr, limit,
			)
			if err != nil {
				return nil
			}
			defer rows.Close()
			var cid sql.NullString
			for rows.Next() {
				if rows.Scan(&cid) == nil && cid.String != "" && !seen[cid.String] {
					seen[cid.String] = true
					out = append(out, cid.String)
					if len(out) >= limit {
						break
					}
				}
			}
			return nil
		})
		if len(out) >= limit {
			break
		}
	}
	return out
}

// mergeAntigravityRecord deduplicates records sharing a conversation_id.
// It prefers the desktop "antigravity" DB unless the other record has a
// strictly newer last_modified_time (Recency), and backfills blank fields.
func mergeAntigravityRecord(existing, candidate antigravityRecord) antigravityRecord {
	existingDesktop := existing.SourceDBDir == antigravityAppDirDesktop
	candidateDesktop := candidate.SourceDBDir == antigravityAppDirDesktop

	winner, loser := existing, candidate
	switch {
	case candidateDesktop && !existingDesktop:
		if candidate.Recency >= existing.Recency {
			winner, loser = candidate, existing
		}
	case existingDesktop && !candidateDesktop:
		if candidate.Recency > existing.Recency {
			winner, loser = candidate, existing
		}
	default:
		if candidate.Recency > existing.Recency {
			winner, loser = candidate, existing
		}
	}

	if winner.Title == "" {
		winner.Title = loser.Title
	}
	if winner.Preview == "" {
		winner.Preview = loser.Preview
	}
	if winner.Cwd == "" && loser.Cwd != "" {
		winner.Cwd = loser.Cwd
		winner.WorkspacePaths = append([]string(nil), loser.WorkspacePaths...)
	}
	if winner.ParentConversationID == "" {
		winner.ParentConversationID = loser.ParentConversationID
	}
	if winner.NestingDepth == 0 {
		winner.NestingDepth = loser.NestingDepth
	}
	if winner.AgentName == "" {
		winner.AgentName = loser.AgentName
	}
	if winner.ProjectID == "" {
		winner.ProjectID = loser.ProjectID
	}
	if winner.GroupID == "" {
		winner.GroupID = loser.GroupID
	}
	if winner.Source == "" {
		winner.Source = loser.Source
	}
	if winner.AppDataDir == "" {
		winner.AppDataDir = loser.AppDataDir
	}
	if winner.Created == 0 || (loser.Created > 0 && loser.Created < winner.Created) {
		winner.Created = loser.Created
	}
	return winner
}

func antigravityConvDBPath(geminiDir, appDataDir, convID string) string {
	return filepath.Join(geminiDir, appDataDir, "conversations", convID+".db")
}

type antigravityPathCacheKey struct {
	geminiDir   string
	id          string
	appDataDir  string
	sourceDBDir string
	recency     int64
}

type antigravityPathCacheEntry struct {
	brainDir        string
	transcriptPath  string
	convDBPath      string
	appDataDir      string
	annPath         string
	annotationTitle string
}

var (
	antigravityPathCacheMu sync.Mutex
	antigravityPathCache   = map[antigravityPathCacheKey]antigravityPathCacheEntry{}
)

func antigravityResolveRecordPaths(geminiDir string, rec *antigravityRecord) {
	if rec == nil || !antigravityValidConversationID(rec.ID) {
		return
	}

	var cacheKey antigravityPathCacheKey
	canCache := rec.Recency > 0
	if canCache {
		cacheKey = antigravityPathCacheKey{
			geminiDir:   geminiDir,
			id:          rec.ID,
			appDataDir:  rec.AppDataDir,
			sourceDBDir: rec.SourceDBDir,
			recency:     rec.Recency,
		}
		antigravityPathCacheMu.Lock()
		entry, ok := antigravityPathCache[cacheKey]
		antigravityPathCacheMu.Unlock()
		if ok {
			rec.BrainDir = entry.brainDir
			rec.TranscriptPath = entry.transcriptPath
			rec.ConvDBPath = entry.convDBPath
			rec.AppDataDir = entry.appDataDir
			title := entry.annotationTitle
			if entry.annPath != "" {
				title = readAntigravityAnnotationTitle(entry.annPath)
			}
			rec.AnnotationTitle = title
			if rec.Title == "" && title != "" {
				rec.Title = title
			}
			return
		}
	}

	candidates := make([]string, 0, 3)
	addDir := func(d string) {
		if !antigravityValidAppDataDir(d) {
			return
		}
		for _, prev := range candidates {
			if prev == d {
				return
			}
		}
		candidates = append(candidates, d)
	}
	addDir(rec.AppDataDir)
	addDir(rec.SourceDBDir)
	addDir(antigravityAppDirDesktop)
	addDir(antigravityAppDirCLI)

	primaryDir := candidates[0]
	rec.BrainDir = antigravityBrainDir(geminiDir, primaryDir, rec.ID)
	rec.TranscriptPath = antigravityTranscriptPath(geminiDir, primaryDir, rec.ID)

	foundTranscript := false
	for _, dir := range candidates {
		tPath := antigravityTranscriptPath(geminiDir, dir, rec.ID)
		if st, err := os.Stat(tPath); err == nil && st.Mode().IsRegular() {
			rec.TranscriptPath = tPath
			rec.BrainDir = antigravityBrainDir(geminiDir, dir, rec.ID)
			rec.AppDataDir = dir
			if rec.Recency <= 0 && !st.ModTime().IsZero() {
				rec.Recency = st.ModTime().UnixMilli()
				rec.Updated = st.ModTime().Unix()
			}
			foundTranscript = true
			break
		}
		bDir := antigravityBrainDir(geminiDir, dir, rec.ID)
		if st, err := os.Stat(bDir); err == nil && st.IsDir() {
			rec.BrainDir = bDir
			rec.TranscriptPath = tPath
			if rec.AppDataDir == "" {
				rec.AppDataDir = dir
			}
			if rec.Recency <= 0 && !st.ModTime().IsZero() {
				rec.Recency = st.ModTime().UnixMilli()
				rec.Updated = st.ModTime().Unix()
			}
		}
	}

	for _, dir := range candidates {
		cPath := antigravityConvDBPath(geminiDir, dir, rec.ID)
		if st, err := os.Stat(cPath); err == nil && st.Mode().IsRegular() {
			rec.ConvDBPath = cPath
			if !foundTranscript {
				rec.AppDataDir = dir
			}
			if rec.Recency <= 0 && !st.ModTime().IsZero() {
				rec.Recency = st.ModTime().UnixMilli()
				rec.Updated = st.ModTime().Unix()
			}
			break
		}
		pbPath := antigravityConversationPBPath(geminiDir, dir, rec.ID)
		if st, err := os.Stat(pbPath); err == nil && st.Mode().IsRegular() {
			if !foundTranscript {
				rec.AppDataDir = dir
			}
			if rec.Recency <= 0 && !st.ModTime().IsZero() {
				rec.Recency = st.ModTime().UnixMilli()
				rec.Updated = st.ModTime().Unix()
			}
			break
		}
	}

	resolvedAnnPath := ""
	for _, dir := range candidates {
		annPath := antigravityAnnotationPath(geminiDir, dir, rec.ID)
		if title := readAntigravityAnnotationTitle(annPath); title != "" {
			resolvedAnnPath = annPath
			rec.AnnotationTitle = title
			if rec.Title == "" {
				rec.Title = title
			}
			break
		}
	}

	if canCache {
		antigravityPathCacheMu.Lock()
		if len(antigravityPathCache) >= antigravityPathCacheMax {
			antigravityPathCache = map[antigravityPathCacheKey]antigravityPathCacheEntry{}
		}
		antigravityPathCache[cacheKey] = antigravityPathCacheEntry{
			brainDir:        rec.BrainDir,
			transcriptPath:  rec.TranscriptPath,
			convDBPath:      rec.ConvDBPath,
			appDataDir:      rec.AppDataDir,
			annPath:         resolvedAnnPath,
			annotationTitle: rec.AnnotationTitle,
		}
		antigravityPathCacheMu.Unlock()
	}
}

func antigravityRecordIsDBRunning(rec antigravityRecord) bool {
	if rec.Killed {
		return false
	}
	return rec.Status == "CASCADE_RUN_STATUS_RUNNING" || rec.NotFullyIdle
}

func antigravityRecordIsBlankStatusCandidate(rec antigravityRecord) bool {
	return !rec.Killed && rec.Status == "" && !rec.NotFullyIdle
}

func antigravityConvDBHasRunningStep(convDBPath string) bool {
	if strings.TrimSpace(convDBPath) == "" {
		return false
	}
	ctx, cancel := context.WithTimeout(context.Background(), 500*time.Millisecond)
	defer cancel()
	found := false
	_ = withReadOnlySQLite(ctx, convDBPath, func(ctx context.Context, db *sql.DB) error {
		var one int
		err := db.QueryRowContext(ctx, `select 1 from steps where status = ? limit 1`, antigravityConvStepStatusRunning).Scan(&one)
		if err == nil && one == 1 {
			found = true
		}
		return nil
	})
	return found
}

func antigravityOwnerAliveStrict(owners *rolloutOwnerCache, path string, info os.FileInfo) (alive bool, known bool) {
	if owners == nil || path == "" || info == nil {
		return false, false
	}
	owners.mu.Lock()
	entry := owners.entries[path]
	owners.mu.Unlock()
	if !sameRolloutFile(entry.file, info) || !entry.known {
		return false, false
	}
	return entry.alive, true
}

func antigravityConvDBRecentlyModified(convDBPath string, now time.Time, window time.Duration) bool {
	if convDBPath == "" {
		return false
	}
	for _, p := range []string{convDBPath, convDBPath + "-wal"} {
		if st, err := os.Stat(p); err == nil && st.Mode().IsRegular() {
			if now.Sub(st.ModTime()) <= window {
				return true
			}
		}
	}
	return false
}

// antigravityApplyStaleGuard sets Running on each record while preventing
// abandoned CASCADE_RUN_STATUS_RUNNING or not_fully_idle rows from remaining
// stuck running when their transcript is untouched and has no live owner.
// It also handles Antigravity summary updates that temporarily write an empty
// status mid-turn, and probes conversations/<id>.db (held open by language_server)
// in addition to transcript.jsonl.
func antigravityApplyStaleGuard(records []antigravityRecord, liveCheck func(string) bool, now time.Time, owners *rolloutOwnerCache) {
	if now.IsZero() {
		now = time.Now()
	}
	type staleProbe struct {
		idx            int
		blankCandidate bool
		transcriptPath string
		convDBPath     string
	}
	staleFiles := map[string]os.FileInfo{}
	probes := make([]staleProbe, 0)

	for i := range records {
		rec := &records[i]
		if liveCheck != nil && liveCheck(rec.ID) {
			rec.Running = true
			continue
		}
		dbRunning := antigravityRecordIsDBRunning(*rec)
		blankCandidate := !dbRunning && antigravityRecordIsBlankStatusCandidate(*rec)
		if !dbRunning && !blankCandidate {
			rec.Running = false
			continue
		}
		// Never probe ancient (>24h) rows; prevents fail-open cascades on historical conversations.
		if rec.Recency <= 0 || now.Sub(time.UnixMilli(rec.Recency)) > antigravityStaleProbeMaxAge {
			rec.Running = false
			continue
		}

		// Verify transcript freshness or live owner (on transcript or conversation DB).
		var latestInfo os.FileInfo
		var latestPath string
		if rec.TranscriptPath != "" {
			if st, err := os.Stat(rec.TranscriptPath); err == nil && st.Mode().IsRegular() {
				latestInfo = st
				latestPath = rec.TranscriptPath
			}
			fullPath := filepath.Join(filepath.Dir(rec.TranscriptPath), "transcript_full.jsonl")
			if st, err := os.Stat(fullPath); err == nil && st.Mode().IsRegular() {
				if latestInfo == nil || st.ModTime().After(latestInfo.ModTime()) {
					latestInfo = st
					latestPath = fullPath
				}
			}
		}

		if latestInfo != nil && now.Sub(latestInfo.ModTime()) <= antigravityStaleRunningGrace {
			rec.Running = true
			continue
		}

		var convInfo os.FileInfo
		if rec.ConvDBPath != "" {
			if st, err := os.Stat(rec.ConvDBPath); err == nil && st.Mode().IsRegular() {
				convInfo = st
			}
		}

		if owners != nil && (latestInfo != nil || convInfo != nil) {
			p := staleProbe{idx: i, blankCandidate: blankCandidate}
			if latestInfo != nil {
				staleFiles[latestPath] = latestInfo
				p.transcriptPath = latestPath
			}
			if convInfo != nil {
				staleFiles[rec.ConvDBPath] = convInfo
				p.convDBPath = rec.ConvDBPath
			}
			probes = append(probes, p)
			continue
		}

		// Transcript file does not exist yet: allow brief grace from DB updated time
		// only for explicitly DB-running rows (never legacy blank-status rows).
		if dbRunning && rec.Updated > 0 && now.Sub(time.Unix(rec.Updated, 0)) <= antigravityStaleRunningGrace {
			rec.Running = true
		} else {
			rec.Running = false
		}
	}

	if len(staleFiles) == 0 || owners == nil {
		return
	}
	owners.refresh(staleFiles)
	for _, p := range probes {
		rec := &records[p.idx]
		if p.blankCandidate {
			// For blank-status candidates, do NOT fail-open when lsof is unknown/timed out
			// unless conversations/<id>.db or -wal was modified within the last 2 minutes.
			convAlive, convKnown := antigravityOwnerAliveStrict(owners, p.convDBPath, staleFiles[p.convDBPath])
			if !convKnown && p.convDBPath != "" {
				convAlive = antigravityConvDBRecentlyModified(p.convDBPath, now, antigravityStaleRunningGrace)
			}
			transcriptAlive, transcriptKnown := antigravityOwnerAliveStrict(owners, p.transcriptPath, staleFiles[p.transcriptPath])
			if !transcriptKnown {
				transcriptAlive = false
			}
			rec.Running = (convAlive && antigravityConvDBHasRunningStep(p.convDBPath)) ||
				(transcriptAlive && p.convDBPath == "")
		} else {
			transcriptAlive := p.transcriptPath != "" && owners.running(p.transcriptPath, staleFiles[p.transcriptPath])
			convAlive := p.convDBPath != "" && owners.running(p.convDBPath, staleFiles[p.convDBPath])
			rec.Running = transcriptAlive || convAlive
		}
	}
}

// parseAntigravityWorkspaceURIs decodes a JSON array of file:// URIs into
// clean local filesystem paths, rejecting non-file or non-local URIs.
func parseAntigravityWorkspaceURIs(raw string) []string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return nil
	}
	var uris []string
	if err := json.Unmarshal([]byte(raw), &uris); err != nil {
		return nil
	}
	out := make([]string, 0, len(uris))
	seen := make(map[string]bool, len(uris))
	for _, item := range uris {
		p, ok := parseAntigravityFileURI(item)
		if !ok || seen[p] {
			continue
		}
		seen[p] = true
		out = append(out, p)
	}
	return out
}

func parseAntigravityFileURI(raw string) (string, bool) {
	raw = strings.TrimSpace(raw)
	if raw == "" || strings.ContainsRune(raw, '\x00') {
		return "", false
	}
	u, err := url.Parse(raw)
	if err != nil || !strings.EqualFold(u.Scheme, "file") {
		return "", false
	}
	if u.Host != "" && !strings.EqualFold(u.Host, "localhost") {
		return "", false
	}
	p := u.Path
	if p == "" || strings.ContainsRune(p, '\x00') {
		return "", false
	}
	// Handle Windows drive URIs such as file:///C:/Users/name/repo.
	if len(p) >= 3 && p[0] == '/' && antigravityIsASCIILetter(p[1]) && p[2] == ':' {
		p = p[1:]
		if len(p) == 2 {
			p += "/"
		}
		return filepath.Clean(filepath.FromSlash(p)), true
	}
	if !strings.HasPrefix(p, "/") {
		return "", false
	}
	cleaned := filepath.Clean(filepath.FromSlash(p))
	return cleaned, true
}

func antigravityIsASCIILetter(b byte) bool {
	return (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z')
}

// parseAntigravityTime parses SQLite datetime strings, RFC3339 timestamps, and
// numeric Unix timestamps (seconds/ms/us/ns). Zero/pre-epoch sentinel values
// such as 0001-01-01 00:00:00+00:00 or 1970-01-01T00:00:00Z return time.Time{}.
func parseAntigravityTime(raw any) time.Time {
	switch v := raw.(type) {
	case nil:
		return time.Time{}
	case time.Time:
		if v.Unix() <= 0 || v.Year() <= 1970 {
			return time.Time{}
		}
		return v.UTC()
	case int64:
		return antigravityUnixToTime(v)
	case int:
		return antigravityUnixToTime(int64(v))
	case uint64:
		if v > (1<<63)-1 {
			return time.Time{}
		}
		return antigravityUnixToTime(int64(v))
	case float64:
		return antigravityFloatUnixToTime(v)
	case []byte:
		return parseAntigravityTimeString(string(v))
	case string:
		return parseAntigravityTimeString(v)
	default:
		return parseAntigravityTimeString(fmt.Sprint(v))
	}
}

func parseAntigravityUnix(raw any) int64 {
	t := parseAntigravityTime(raw)
	if t.IsZero() {
		return 0
	}
	return t.Unix()
}

func parseAntigravityUnixMilli(raw any) int64 {
	t := parseAntigravityTime(raw)
	if t.IsZero() {
		return 0
	}
	return t.UnixMilli()
}

func antigravityUnixToTime(n int64) time.Time {
	if n <= 0 {
		return time.Time{}
	}
	switch {
	case n >= 100_000_000_000_000_000: // nanoseconds
		return time.Unix(0, n).UTC()
	case n >= 100_000_000_000_000: // microseconds
		return time.UnixMicro(n).UTC()
	case n >= 100_000_000_000: // milliseconds
		return time.UnixMilli(n).UTC()
	default: // seconds
		return time.Unix(n, 0).UTC()
	}
}

func antigravityFloatUnixToTime(f float64) time.Time {
	if f <= 0 {
		return time.Time{}
	}
	if f >= 1e11 {
		return antigravityUnixToTime(int64(f))
	}
	sec := int64(f)
	nsec := int64((f - float64(sec)) * 1e9)
	return time.Unix(sec, nsec).UTC()
}

var antigravityTimeLayouts = []string{
	time.RFC3339Nano,
	time.RFC3339,
	"2006-01-02 15:04:05.999999999Z07:00",
	"2006-01-02 15:04:05Z07:00",
	"2006-01-02 15:04:05.999999999-0700",
	"2006-01-02 15:04:05-0700",
	"2006-01-02 15:04:05.999999999",
	"2006-01-02 15:04:05",
	"2006-01-02T15:04:05.999999999",
	"2006-01-02T15:04:05",
}

func parseAntigravityTimeString(s string) time.Time {
	s = strings.TrimSpace(s)
	if s == "" {
		return time.Time{}
	}
	if n, err := strconv.ParseInt(s, 10, 64); err == nil {
		return antigravityUnixToTime(n)
	}
	if f, err := strconv.ParseFloat(s, 64); err == nil && !strings.ContainsAny(s, "-:T ") {
		return antigravityFloatUnixToTime(f)
	}
	for _, layout := range antigravityTimeLayouts {
		if t, err := time.Parse(layout, s); err == nil {
			if t.Unix() <= 0 || t.Year() <= 1970 {
				return time.Time{}
			}
			return t.UTC()
		}
	}
	return time.Time{}
}

func antigravityScanString(v any) string {
	switch x := v.(type) {
	case nil:
		return ""
	case string:
		return x
	case []byte:
		return string(x)
	default:
		return fmt.Sprint(x)
	}
}

func antigravityScanInt64(v any) int64 {
	switch x := v.(type) {
	case nil:
		return 0
	case int64:
		return x
	case int:
		return int64(x)
	case float64:
		return int64(x)
	case bool:
		if x {
			return 1
		}
		return 0
	case []byte:
		n, _ := strconv.ParseInt(strings.TrimSpace(string(x)), 10, 64)
		return n
	case string:
		n, _ := strconv.ParseInt(strings.TrimSpace(x), 10, 64)
		return n
	default:
		return 0
	}
}

func antigravityScanBool(v any) bool {
	switch x := v.(type) {
	case nil:
		return false
	case bool:
		return x
	case int64:
		return x != 0
	case int:
		return x != 0
	case float64:
		return x != 0
	case []byte:
		s := strings.ToLower(strings.TrimSpace(string(x)))
		return s == "1" || s == "true" || s == "t" || s == "yes"
	case string:
		s := strings.ToLower(strings.TrimSpace(x))
		return s == "1" || s == "true" || s == "t" || s == "yes"
	default:
		return false
	}
}

// ---- transcript reader ----

func newAntigravityTranscript() *antigravityTranscript {
	return &antigravityTranscript{
		Meta:  Meta{Provider: "antigravity", Mode: "tail", PermissionMode: "default"},
		Turns: []Turn{},
		Diffs: map[string]string{},
		cur:   -1,
	}
}

func readAntigravityTranscript(path string, limit int) (*antigravityTranscript, error) {
	return readAntigravityTranscriptWithOptions(path, antigravityTranscriptOptions{Limit: limit})
}

func readAntigravityTranscriptForRecord(geminiDir string, rec antigravityRecord, limit int) (*antigravityTranscript, error) {
	if strings.TrimSpace(geminiDir) == "" {
		geminiDir = antigravityGeminiDir("")
	}
	if rec.TranscriptPath == "" || rec.BrainDir == "" {
		antigravityResolveRecordPaths(geminiDir, &rec)
	}
	annPath := ""
	if antigravityValidAppDataDir(rec.AppDataDir) && antigravityValidConversationID(rec.ID) {
		annPath = antigravityAnnotationPath(geminiDir, rec.AppDataDir, rec.ID)
	}
	opts := antigravityTranscriptOptions{
		Limit:          limit,
		FullPath:       filepath.Join(filepath.Dir(rec.TranscriptPath), "transcript_full.jsonl"),
		AnnotationPath: annPath,
		BrainDir:       rec.BrainDir,
		Cwd:            rec.Cwd,
		Title:          rec.Title,
	}
	view, err := readAntigravityTranscriptWithOptions(rec.TranscriptPath, opts)
	if err != nil {
		return nil, err
	}
	if view.Meta.Title == "" && rec.AnnotationTitle != "" {
		view.Meta.Title = rec.AnnotationTitle
	}
	if view.Meta.Cwd == "" {
		view.Meta.Cwd = rec.Cwd
	}
	view.Meta.Running = rec.Running
	return view, nil
}

type antigravityTranscriptCacheKey struct {
	path      string
	size      int64
	modNano   int64
	fullPath  string
	fullSize  int64
	fullMod   int64
	annPath   string
	annSize   int64
	annMod    int64
	limit     int
	tailBytes int64
	brainDir  string
	cwd       string
	title     string
}

var (
	antigravityTranscriptCacheMu    sync.Mutex
	antigravityTranscriptCache      = map[antigravityTranscriptCacheKey]*antigravityTranscript{}
	antigravityTranscriptCacheOrder []antigravityTranscriptCacheKey
)

func cloneAntigravityTranscript(src *antigravityTranscript) *antigravityTranscript {
	if src == nil {
		return nil
	}
	cp := *src
	if src.Turns != nil {
		cp.Turns = append([]Turn(nil), src.Turns...)
	}
	if src.Diffs != nil {
		cp.Diffs = make(map[string]string, len(src.Diffs))
		for k, v := range src.Diffs {
			cp.Diffs[k] = v
		}
	}
	return &cp
}

func readAntigravityTranscriptWithOptions(path string, opts antigravityTranscriptOptions) (*antigravityTranscript, error) {
	limit := opts.Limit
	if limit <= 0 {
		limit = antigravityDefaultWindow
	}
	tailBytes := opts.TailBytes
	if tailBytes <= 0 {
		pages := int64((limit + antigravityDefaultWindow - 1) / antigravityDefaultWindow)
		if pages < 1 {
			pages = 1
		}
		tailBytes = pages * antigravityDefaultTailBytes
		if tailBytes > antigravityMaxTailBytes {
			tailBytes = antigravityMaxTailBytes
		}
	}

	fullPath := opts.FullPath
	if fullPath == "" {
		fullPath = filepath.Join(filepath.Dir(path), "transcript_full.jsonl")
	}

	st, err := os.Stat(path)
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() {
		return nil, errors.New("Antigravity Transcript Is Not A Regular File")
	}
	fullStamp := statAntigravityFile(fullPath)
	annStamp := statAntigravityFile(opts.AnnotationPath)

	cacheKey := antigravityTranscriptCacheKey{
		path:      path,
		size:      st.Size(),
		modNano:   st.ModTime().UnixNano(),
		fullPath:  fullPath,
		fullSize:  fullStamp.size,
		fullMod:   fullStamp.modNano,
		annPath:   opts.AnnotationPath,
		annSize:   annStamp.size,
		annMod:    annStamp.modNano,
		limit:     limit,
		tailBytes: tailBytes,
		brainDir:  opts.BrainDir,
		cwd:       opts.Cwd,
		title:     opts.Title,
	}

	antigravityTranscriptCacheMu.Lock()
	if cached, ok := antigravityTranscriptCache[cacheKey]; ok {
		antigravityTranscriptCacheMu.Unlock()
		return cloneAntigravityTranscript(cached), nil
	}
	antigravityTranscriptCacheMu.Unlock()

	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	st, err = f.Stat()
	if err != nil {
		return nil, err
	}
	if !st.Mode().IsRegular() {
		return nil, errors.New("Antigravity Transcript Is Not A Regular File")
	}

	v := newAntigravityTranscript()
	v.Meta.Title = cleanAntigravityTitle(opts.Title)
	v.Meta.Cwd = opts.Cwd

	start := st.Size() - tailBytes
	if start < 0 {
		start = 0
	}
	v.More = start > 0

	if start > 0 {
		head := make([]byte, 64<<10)
		n, _ := f.ReadAt(head, 0)
		for _, line := range bytes.Split(head[:n], []byte{'\n'}) {
			var entry antigravityRawEntry
			if json.Unmarshal(bytes.TrimSpace(line), &entry) == nil {
				v.applyHeadMetadata(entry)
			}
		}
	}

	if _, err = f.Seek(start, io.SeekStart); err != nil {
		return nil, err
	}
	reader := bufio.NewReaderSize(f, 64<<10)
	if start > 0 {
		_, _, _ = antigravityReadBoundedLine(reader, antigravityMaxLineBytes)
	}

	rawEntries := make([]antigravityRawEntry, 0, 64)
	lineNo := 0
	for {
		line, overlong, readErr := antigravityReadBoundedLine(reader, antigravityMaxLineBytes)
		if len(line) > 0 && !overlong {
			trimmed := bytes.TrimSpace(line)
			if len(trimmed) > 0 {
				var entry antigravityRawEntry
				if json.Unmarshal(trimmed, &entry) == nil {
					entry.lineIndex = lineNo
					rawEntries = append(rawEntries, entry)
				}
			}
		}
		lineNo++
		if readErr != nil {
			if errors.Is(readErr, io.EOF) {
				break
			}
			return nil, readErr
		}
	}

	// Retain only the entries needed for the last `limit` turns before
	// selectively expanding truncated entries from transcript_full.jsonl.
	windowStart := antigravityWindowStartIndex(rawEntries, limit)
	if windowStart > 0 {
		for _, e := range rawEntries[:windowStart] {
			v.applyHeadMetadata(e)
		}
		rawEntries = rawEntries[windowStart:]
		v.More = true
	}

	antigravityExpandTruncatedEntries(rawEntries, fullPath, opts.BrainDir, start == 0)

	for _, entry := range rawEntries {
		v.applyEntry(entry)
	}

	if len(v.Turns) > limit {
		v.Turns = v.Turns[len(v.Turns)-limit:]
		v.More = true
		kept := make(map[string]bool, len(v.Turns))
		for _, t := range v.Turns {
			kept[t.Key] = true
		}
		for k := range v.Diffs {
			if !kept[k] {
				delete(v.Diffs, k)
			}
		}
	}

	v.Meta.HasOlder = v.More
	if v.Meta.Title == "" && opts.AnnotationPath != "" {
		v.Meta.Title = readAntigravityAnnotationTitle(opts.AnnotationPath)
	}
	if v.Meta.Title == "" {
		v.Meta.Title = v.First
	}
	cacheKey.size = st.Size()
	cacheKey.modNano = st.ModTime().UnixNano()
	antigravityTranscriptCacheMu.Lock()
	if _, exists := antigravityTranscriptCache[cacheKey]; !exists {
		if len(antigravityTranscriptCacheOrder) >= antigravityTranscriptCacheMax {
			evict := antigravityTranscriptCacheOrder[0]
			antigravityTranscriptCacheOrder = antigravityTranscriptCacheOrder[1:]
			delete(antigravityTranscriptCache, evict)
		}
		antigravityTranscriptCacheOrder = append(antigravityTranscriptCacheOrder, cacheKey)
	}
	antigravityTranscriptCache[cacheKey] = cloneAntigravityTranscript(v)
	antigravityTranscriptCacheMu.Unlock()
	return v, nil
}

// antigravityReadBoundedLine reads one newline-delimited line capped at maxBytes.
// If a line exceeds maxBytes, the remaining bytes up to '\n' are discarded
// and overlong is reported as true so memory stays strictly bounded.
func antigravityReadBoundedLine(r *bufio.Reader, maxBytes int) ([]byte, bool, error) {
	var buf []byte
	overlong := false
	for {
		chunk, err := r.ReadSlice('\n')
		if len(chunk) > 0 && !overlong {
			if len(buf)+len(chunk) > maxBytes {
				overlong = true
				buf = nil
			} else {
				buf = append(buf, chunk...)
			}
		}
		if errors.Is(err, bufio.ErrBufferFull) {
			continue
		}
		return buf, overlong, err
	}
}

// antigravityWindowStartIndex finds the earliest entry index that belongs to
// the last `limit` USER_INPUT turns. Entries before the first USER_INPUT are
// kept only if the total number of turns fits within `limit`.
func antigravityWindowStartIndex(entries []antigravityRawEntry, limit int) int {
	if limit <= 0 || len(entries) == 0 {
		return 0
	}
	turnStarts := make([]int, 0, 16)
	hasLeading := false
	for i, e := range entries {
		if e.Type == "USER_INPUT" {
			if len(e.TruncatedFields) > 0 || cleanAntigravityUserText(e.Content) != "" {
				turnStarts = append(turnStarts, i)
			}
		} else if len(turnStarts) == 0 && e.Type != "" {
			hasLeading = true
		}
	}
	totalTurns := len(turnStarts)
	if hasLeading {
		totalTurns++
	}
	if totalTurns <= limit {
		return 0
	}
	if len(turnStarts) >= limit {
		return turnStarts[len(turnStarts)-limit]
	}
	return 0
}

func antigravityExpandTruncatedEntries(entries []antigravityRawEntry, fullPath, brainDir string, allowLineFallback bool) {
	if fullPath == "" || len(entries) == 0 {
		return
	}
	byStep := map[int][]int{}
	byLine := map[int]int{}
	needed := 0
	for i := range entries {
		if len(entries[i].TruncatedFields) == 0 {
			continue
		}
		if entries[i].StepIndex != nil {
			step := *entries[i].StepIndex
			if len(byStep[step]) == 0 {
				needed++
			}
			byStep[step] = append(byStep[step], i)
		} else if allowLineFallback {
			byLine[entries[i].lineIndex] = i
			needed++
		}
	}
	if needed == 0 {
		return
	}
	if brainDir != "" && !withinDirectory(brainDir, fullPath) {
		return
	}
	st, err := os.Lstat(fullPath)
	if err != nil || !st.Mode().IsRegular() {
		return
	}
	f, err := os.Open(fullPath)
	if err != nil {
		return
	}
	defer f.Close()

	reader := bufio.NewReaderSize(f, 64<<10)
	var scanned int64
	lineNo := 0
	for needed > 0 && scanned < antigravityFullTranscriptMaxScan {
		line, overlong, readErr := antigravityReadBoundedLine(reader, antigravityMaxLineBytes)
		scanned += int64(len(line))
		if len(line) > 0 && !overlong {
			trimmed := bytes.TrimSpace(line)
			if len(trimmed) > 0 {
				matchedIndices := []int(nil)
				var matchedStep *int
				if len(byStep) > 0 {
					var header struct {
						StepIndex *int `json:"step_index"`
					}
					if json.Unmarshal(trimmed, &header) == nil && header.StepIndex != nil {
						if idxs := byStep[*header.StepIndex]; len(idxs) > 0 {
							matchedIndices = idxs
							matchedStep = header.StepIndex
						}
					}
				}
				if len(matchedIndices) == 0 && len(byLine) > 0 {
					if idx, ok := byLine[lineNo]; ok {
						matchedIndices = []int{idx}
						delete(byLine, lineNo)
					}
				}
				if len(matchedIndices) > 0 {
					var fullEntry antigravityRawEntry
					if json.Unmarshal(trimmed, &fullEntry) == nil {
						for _, idx := range matchedIndices {
							antigravityApplyExpandedFields(&entries[idx], fullEntry)
						}
					}
					if matchedStep != nil {
						delete(byStep, *matchedStep)
					}
					needed--
				}
			}
		}
		lineNo++
		if readErr != nil {
			break
		}
	}
}

func antigravityApplyExpandedFields(dst *antigravityRawEntry, full antigravityRawEntry) {
	wanted := make(map[string]bool, len(dst.TruncatedFields))
	for _, field := range dst.TruncatedFields {
		wanted[strings.ToLower(strings.TrimSpace(field))] = true
	}
	if wanted["content"] && full.Content != "" {
		dst.Content = full.Content
	}
	if wanted["response"] && full.Response != "" {
		dst.Response = full.Response
	}
	if wanted["thinking"] && full.Thinking != "" {
		dst.Thinking = full.Thinking
	}
	if wanted["tool_calls"] && len(full.ToolCalls) > 0 {
		dst.ToolCalls = full.ToolCalls
	}
	if wanted["error"] && full.Error != "" {
		dst.Error = full.Error
	}
	// Fallback when truncated_fields used a non-standard field label.
	if full.Content != "" && len(full.Content) > len(dst.Content) {
		dst.Content = full.Content
	}
	if full.Response != "" && len(full.Response) > len(dst.Response) {
		dst.Response = full.Response
	}
	if full.Thinking != "" && len(full.Thinking) > len(dst.Thinking) {
		dst.Thinking = full.Thinking
	}
	if len(full.ToolCalls) > 0 && len(dst.ToolCalls) == 0 {
		dst.ToolCalls = full.ToolCalls
	}
	if full.Error != "" && len(full.Error) > len(dst.Error) {
		dst.Error = full.Error
	}
	dst.TruncatedFields = nil
}

func (v *antigravityTranscript) applyHeadMetadata(entry antigravityRawEntry) {
	if entry.Type == "USER_INPUT" && v.First == "" {
		if text := cleanAntigravityTitle(entry.Content); text != "" {
			v.First = clipPlain(text, 160)
		}
	}
	if entry.Type == "PLANNER_RESPONSE" {
		if entry.Model != "" {
			base, effort := splitAntigravityModelEffortSlug(entry.Model)
			if base == "" {
				base = entry.Model
			}
			v.Model = base
			v.Meta.Model = base
			if effort != "" {
				v.Meta.Effort = effort
			}
		}
		if used := entry.InputTokens + entry.CacheReadTokens; used > 0 {
			v.Meta.CtxUsed = used
		}
	}
}

func (v *antigravityTranscript) startTurn(key string, startedAt int64, status string) *Turn {
	if key == "" {
		key = fmt.Sprintf("turn-%d", len(v.Turns))
	}
	if status == "" {
		status = "completed"
	}
	v.Turns = append(v.Turns, Turn{
		Key:       key,
		TurnID:    key,
		StartedAt: startedAt,
		Status:    status,
		Items:     []Item{},
	})
	v.cur = len(v.Turns) - 1
	v.pending = nil
	return &v.Turns[v.cur]
}

func (v *antigravityTranscript) currentTurn(fallbackKey string, startedAt int64) *Turn {
	if v.cur < 0 || v.cur >= len(v.Turns) {
		return v.startTurn(fallbackKey, startedAt, "completed")
	}
	return &v.Turns[v.cur]
}

func (v *antigravityTranscript) appendItem(it Item) [2]int {
	t := v.currentTurn("earlier", 0)
	t.Items = append(t.Items, it)
	return [2]int{v.cur, len(t.Items) - 1}
}

func (v *antigravityTranscript) applyEntry(entry antigravityRawEntry) {
	stepKey := fmt.Sprintf("line-%d", entry.lineIndex)
	if entry.StepIndex != nil {
		stepKey = fmt.Sprintf("step-%d", *entry.StepIndex)
	}
	tsMs := parseAntigravityUnixMilli(entry.CreatedAt)
	status := mapAntigravityStatus(entry.Status)

	switch entry.Type {
	case "USER_INPUT":
		text := cleanAntigravityUserText(entry.Content)
		if text == "" {
			break
		}
		v.startTurn(stepKey, tsMs, status)
		v.appendItem(Item{
			ID:     stepKey + ":user",
			K:      "user",
			Text:   text,
			Status: status,
		})
		if v.First == "" {
			if first := cleanAntigravityTitle(text); first != "" {
				v.First = clipPlain(first, 160)
			}
		}

	case "PLANNER_RESPONSE":
		if entry.Model != "" {
			base, effort := splitAntigravityModelEffortSlug(entry.Model)
			if base == "" {
				base = entry.Model
			}
			v.Model = base
			v.Meta.Model = base
			if effort != "" {
				v.Meta.Effort = effort
			}
		}
		v.InputTok += entry.InputTokens
		v.CacheTok += entry.CacheReadTokens
		v.OutputTok += entry.OutputTokens
		if used := entry.InputTokens + entry.CacheReadTokens; used > 0 {
			v.Meta.CtxUsed = used
		}

		turn := v.currentTurn(stepKey, tsMs)
		if turn.StartedAt == 0 && tsMs > 0 {
			turn.StartedAt = tsMs
		}
		if status == "inProgress" || status == "failed" {
			turn.Status = status
		}

		if strings.TrimSpace(entry.Thinking) != "" {
			v.appendItem(Item{
				ID:   stepKey + ":thinking",
				K:    "reasoning",
				Text: entry.Thinking,
			})
		}

		for i, tc := range entry.ToolCalls {
			itemID := fmt.Sprintf("%s:tool:%d", stepKey, i)
			it, fullDiff := antigravityToolCallItem(tc, itemID, status)
			pos := v.appendItem(it)
			v.pending = append(v.pending, pos)
			if it.K == "file" {
				turn := &v.Turns[pos[0]]
				turn.HasDiff = true
				if fullDiff != "" {
					v.Diffs[turn.Key] += fullDiff
					if !strings.HasSuffix(fullDiff, "\n") {
						v.Diffs[turn.Key] += "\n"
					}
				}
			}
		}

		reply := entry.Content
		if reply == "" {
			reply = entry.Response
		}
		if strings.TrimSpace(reply) != "" {
			v.appendItem(Item{
				ID:     stepKey + ":assistant",
				K:      "assistant",
				Text:   reply,
				Status: status,
			})
		}
		if strings.TrimSpace(entry.Error) != "" {
			v.appendItem(Item{
				ID:     stepKey + ":error",
				K:      "error",
				Text:   entry.Error,
				Status: "failed",
			})
		}

	case "GENERIC":
		if len(v.pending) > 0 && (entry.Source == "" || entry.Source == "MODEL" || entry.Source == "TOOL") {
			pos := v.pending[0]
			v.pending = v.pending[1:]
			if pos[0] >= 0 && pos[0] < len(v.Turns) && pos[1] >= 0 && pos[1] < len(v.Turns[pos[0]].Items) {
				item := &v.Turns[pos[0]].Items[pos[1]]
				failed := strings.TrimSpace(entry.Error) != "" || status == "failed"
				if failed {
					item.Status = "failed"
					code := 1
					item.Exit = &code
					errMsg := strings.TrimSpace(entry.Error)
					if errMsg == "" {
						errMsg = strings.TrimSpace(entry.Content)
					}
					if errMsg != "" {
						if item.K == "file" && item.Body != "" {
							item.Body = clipHead(item.Body+"\nerror: "+errMsg, maxDiff)
						} else {
							item.Body = clipTail(errMsg, maxOutput)
						}
					}
				} else {
					item.Status = status
					if item.K == "cmd" {
						if entry.Content != "" {
							item.Body = clipTail(entry.Content, maxOutput)
						}
						if item.Exit == nil && item.Status == "completed" {
							code := 0
							item.Exit = &code
						}
					} else if item.K != "file" && strings.TrimSpace(entry.Content) != "" {
						item.Body = clipTail(entry.Content, maxOutput)
					}
				}
				return
			}
		}

		if strings.TrimSpace(entry.Error) != "" {
			turn := v.currentTurn(stepKey, tsMs)
			if turn.Error == "" {
				turn.Error = clipPlain(entry.Error, 300)
			}
			v.appendItem(Item{
				ID:     stepKey + ":error",
				K:      "error",
				Text:   entry.Error,
				Status: "failed",
			})
		} else if strings.TrimSpace(entry.Content) != "" {
			v.currentTurn(stepKey, tsMs)
			v.appendItem(Item{
				ID:     stepKey + ":info",
				K:      "info",
				Text:   clipHead(strings.TrimSpace(entry.Content), maxOutput),
				Status: status,
			})
		}

	case "SYSTEM_MESSAGE":
		v.currentTurn(stepKey, tsMs)
		if strings.TrimSpace(entry.Error) != "" {
			v.appendItem(Item{
				ID:     stepKey + ":error",
				K:      "error",
				Text:   entry.Error,
				Status: "failed",
			})
		} else if strings.TrimSpace(entry.Content) != "" {
			v.appendItem(Item{
				ID:     stepKey + ":system",
				K:      "info",
				Title:  "System",
				Text:   clipHead(strings.TrimSpace(entry.Content), maxOutput),
				Status: status,
			})
		}

	case "CHECKPOINT":
		v.currentTurn(stepKey, tsMs)
		text := strings.TrimSpace(entry.Content)
		if text == "" {
			text = "Checkpoint"
		}
		v.appendItem(Item{
			ID:     stepKey + ":checkpoint",
			K:      "info",
			Title:  "Checkpoint",
			Text:   clipHead(text, maxOutput),
			Status: status,
		})

	case "ERROR_MESSAGE":
		turn := v.currentTurn(stepKey, tsMs)
		text := strings.TrimSpace(entry.Error)
		if text == "" {
			text = strings.TrimSpace(entry.Content)
		}
		if text == "" {
			text = "Error"
		}
		turn.Status = "failed"
		if turn.Error == "" {
			turn.Error = clipPlain(text, 300)
		}
		v.appendItem(Item{
			ID:     stepKey + ":error",
			K:      "error",
			Text:   text,
			Status: "failed",
		})

	default:
		if strings.TrimSpace(entry.Error) != "" {
			v.currentTurn(stepKey, tsMs)
			v.appendItem(Item{
				ID:     stepKey + ":error",
				K:      "error",
				Text:   entry.Error,
				Status: "failed",
			})
		} else if strings.TrimSpace(entry.Content) != "" {
			v.currentTurn(stepKey, tsMs)
			title := humanize(strings.ToLower(strings.ReplaceAll(entry.Type, "_", " ")))
			v.appendItem(Item{
				ID:     stepKey + ":info",
				K:      "info",
				Title:  title,
				Text:   clipHead(strings.TrimSpace(entry.Content), maxOutput),
				Status: status,
			})
		}
	}
}

func mapAntigravityStatus(raw string) string {
	switch strings.ToUpper(strings.TrimSpace(raw)) {
	case "RUNNING", "IN_PROGRESS", "PENDING", "CASCADE_RUN_STATUS_RUNNING":
		return "inProgress"
	case "ERROR", "FAILED":
		return "failed"
	case "CANCELLED", "CANCELED", "ABORTED":
		return "interrupted"
	default:
		return "completed"
	}
}

func antigravityToolCallItem(tc antigravityToolCall, id, status string) (Item, string) {
	name := strings.TrimSpace(tc.Name)
	args := tc.Args
	if args == nil {
		args = map[string]any{}
	}
	it := Item{
		ID:     id,
		Status: status,
	}
	if it.Status == "" {
		it.Status = "completed"
	}

	switch name {
	case "run_command", "Bash", "bash", "execute_command", "terminal":
		it.K = "cmd"
		cmdText := antigravityFirstNonEmpty(
			str(args, "CommandLine"),
			str(args, "command"),
			str(args, "cmd"),
			str(args, "toolSummary"),
			name,
		)
		it.Title = clipHead(shellScript(cmdText), 800)
		return it, ""

	case "edit_file", "write_file", "replace_file_content", "multi_replace_file_content", "write_to_file", "Edit", "Write":
		it.K = "file"
		path := antigravityFirstNonEmpty(
			str(args, "Path"),
			str(args, "TargetFile"),
			str(args, "file_path"),
			str(args, "path"),
		)
		diff, prefix := buildAntigravityToolDiff(name, path, args)
		if path != "" {
			it.Title = prefix + " " + path
		} else {
			it.Title = name
		}
		it.Body = clipHead(diff, maxDiff)
		return it, diff

	case "search_web", "grep_search", "find_by_name", "WebSearch":
		it.K = "search"
		it.Title = antigravityFirstNonEmpty(
			str(args, "query"),
			str(args, "Query"),
			str(args, "Pattern"),
			name,
		)
		if len(args) > 1 {
			it.Body = compactJSON(args, maxArgs)
		}
		return it, ""

	case "invoke_subagent", "Agent", "Task":
		it.K = "agent"
		it.Title = antigravityFirstNonEmpty(
			str(args, "description"),
			str(args, "Name"),
			str(args, "name"),
			name,
		)
		it.AgentID = antigravityFirstNonEmpty(
			str(args, "conversation_id"),
			str(args, "agent_id"),
			str(args, "resume"),
		)
		it.Body = compactJSON(args, maxArgs)
		return it, ""

	default:
		it.K = "tool"
		it.Title = name
		if it.Title == "" {
			it.Title = "Tool"
		}
		it.Body = compactJSON(args, maxArgs)
		return it, ""
	}
}

func buildAntigravityToolDiff(name, path string, args map[string]any) (string, string) {
	var b strings.Builder
	prefix := "M"
	if path != "" {
		fmt.Fprintf(&b, "--- %s\n+++ %s\n", path, path)
	}
	switch name {
	case "edit_file", "Edit":
		oldText := antigravityFirstNonEmpty(str(args, "Target"), str(args, "old_string"))
		newText := antigravityFirstNonEmpty(str(args, "Replacement"), str(args, "new_string"))
		if oldText != "" {
			b.WriteString(prefixLines(oldText, "-"))
		}
		if newText != "" {
			b.WriteString(prefixLines(newText, "+"))
		}
	case "write_file", "write_to_file", "Write":
		prefix = "A"
		if overwrite, _ := args["Overwrite"].(bool); overwrite {
			prefix = "M"
		}
		if appendMode, _ := args["Append"].(bool); appendMode {
			prefix = "M"
		}
		content := antigravityFirstNonEmpty(str(args, "Content"), str(args, "CodeContent"), str(args, "content"))
		if content != "" {
			b.WriteString(prefixLines(content, "+"))
		}
	case "replace_file_content":
		oldText := str(args, "TargetContent")
		newText := str(args, "ReplacementContent")
		if oldText != "" {
			b.WriteString(prefixLines(oldText, "-"))
		}
		if newText != "" {
			b.WriteString(prefixLines(newText, "+"))
		}
	case "multi_replace_file_content":
		for _, rawChunk := range arrayValue(args["ReplacementChunks"]) {
			cm := mapValue(rawChunk)
			if oldText := str(cm, "TargetContent"); oldText != "" {
				b.WriteString(prefixLines(oldText, "-"))
			}
			if newText := str(cm, "ReplacementContent"); newText != "" {
				b.WriteString(prefixLines(newText, "+"))
			}
		}
	}
	return b.String(), prefix
}

func antigravityFirstNonEmpty(values ...string) string {
	for _, v := range values {
		if strings.TrimSpace(v) != "" {
			return v
		}
	}
	return ""
}

// ---- annotation (.pbtxt) title reader ----

type antigravityAnnotationCacheEntry struct {
	size    int64
	modNano int64
	title   string
}

var (
	antigravityAnnotationCacheMu sync.Mutex
	antigravityAnnotationCache   = map[string]antigravityAnnotationCacheEntry{}
)

func readAntigravityAnnotationTitle(path string) string {
	if path == "" {
		return ""
	}
	st, err := os.Lstat(path)
	if err != nil || !st.Mode().IsRegular() || st.Size() <= 0 || st.Size() > antigravityAnnotationMaxBytes {
		return ""
	}
	size := st.Size()
	modNano := st.ModTime().UnixNano()

	antigravityAnnotationCacheMu.Lock()
	if cached, ok := antigravityAnnotationCache[path]; ok && cached.size == size && cached.modNano == modNano {
		antigravityAnnotationCacheMu.Unlock()
		return cached.title
	}
	antigravityAnnotationCacheMu.Unlock()

	data, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	title := parseAntigravityPbtxtTitle(data)

	antigravityAnnotationCacheMu.Lock()
	if len(antigravityAnnotationCache) >= antigravityAnnotationCacheMax {
		antigravityAnnotationCache = map[string]antigravityAnnotationCacheEntry{}
	}
	antigravityAnnotationCache[path] = antigravityAnnotationCacheEntry{
		size:    size,
		modNano: modNano,
		title:   title,
	}
	antigravityAnnotationCacheMu.Unlock()
	return title
}

// parseAntigravityPbtxtTitle extracts a top-level `title: "..."` string value
// from a protobuf text-format (.pbtxt) annotation file.
func parseAntigravityPbtxtTitle(data []byte) string {
	s := string(data)
	depth := 0
	i := 0
	n := len(s)

	skipSpaceAndComments := func() {
		for i < n {
			c := s[i]
			if c == ' ' || c == '\t' || c == '\r' || c == '\n' {
				i++
				continue
			}
			if c == '#' {
				for i < n && s[i] != '\n' {
					i++
				}
				continue
			}
			break
		}
	}

	readQuoted := func() (string, bool) {
		if i >= n || (s[i] != '"' && s[i] != '\'') {
			return "", false
		}
		quote := s[i]
		i++
		var out strings.Builder
		for i < n {
			c := s[i]
			if c == quote {
				i++
				return out.String(), true
			}
			if c == '\n' {
				return "", false
			}
			if c == '\\' && i+1 < n {
				i++
				esc := s[i]
				switch esc {
				case 'n':
					out.WriteByte('\n')
					i++
				case 'r':
					out.WriteByte('\r')
					i++
				case 't':
					out.WriteByte('\t')
					i++
				case '\\', '"', '\'':
					out.WriteByte(esc)
					i++
				case 'x':
					if i+2 < n {
						if b, err := strconv.ParseUint(s[i+1:i+3], 16, 8); err == nil {
							out.WriteByte(byte(b))
							i += 3
							continue
						}
					}
					out.WriteByte(esc)
					i++
				case 'u':
					if i+4 < n {
						if r, err := strconv.ParseUint(s[i+1:i+5], 16, 32); err == nil {
							out.WriteRune(rune(r))
							i += 5
							continue
						}
					}
					out.WriteByte(esc)
					i++
				case '0', '1', '2', '3', '4', '5', '6', '7':
					end := i + 1
					for end < n && end < i+3 && s[end] >= '0' && s[end] <= '7' {
						end++
					}
					if b, err := strconv.ParseUint(s[i:end], 8, 8); err == nil {
						out.WriteByte(byte(b))
						i = end
						continue
					}
					out.WriteByte(esc)
					i++
				default:
					out.WriteByte(esc)
					i++
				}
				continue
			}
			r, size := utf8.DecodeRuneInString(s[i:])
			out.WriteRune(r)
			i += size
		}
		return "", false
	}

	for {
		skipSpaceAndComments()
		if i >= n {
			return ""
		}
		switch s[i] {
		case '{', '<':
			depth++
			i++
			continue
		case '}', '>':
			if depth > 0 {
				depth--
			}
			i++
			continue
		case '"', '\'':
			_, _ = readQuoted()
			continue
		}

		start := i
		for i < n && (antigravityIsASCIILetter(s[i]) || (s[i] >= '0' && s[i] <= '9') || s[i] == '_') {
			i++
		}
		if i == start {
			i++
			continue
		}
		ident := s[start:i]
		skipSpaceAndComments()
		if i >= n || s[i] != ':' {
			continue
		}
		i++ // consume ':'
		skipSpaceAndComments()

		if depth == 0 && ident == "title" && i < n && (s[i] == '"' || s[i] == '\'') {
			var parts strings.Builder
			for {
				part, ok := readQuoted()
				if !ok {
					break
				}
				parts.WriteString(part)
				saved := i
				skipSpaceAndComments()
				if i >= n || (s[i] != '"' && s[i] != '\'') {
					i = saved
					break
				}
			}
			return cleanAntigravityTitle(parts.String())
		}
	}
}

// ---- Antigravity XML envelope stripping ----

var antigravityDropBlockTags = map[string]bool{
	"ADDITIONAL_METADATA":  true,
	"USER_SETTINGS_CHANGE": true,
	"SYSTEM_MESSAGE":       true,
	"EPHEMERAL_MESSAGE":    true,
	"ATTACHED_FILES":       true,
	"CURRENT_EDITOR":       true,
	"OPEN_FILES":           true,
	"USER_CONTEXT":         true,
	"CONTEXT":              true,
	"SKILL":                true,
}

// antigravityStrictUnclosedDropTags may drop an unclosed truncated tail even
// when appearing alone at the start of a compact transcript or DB preview.
var antigravityStrictUnclosedDropTags = map[string]bool{
	"ADDITIONAL_METADATA":  true,
	"USER_SETTINGS_CHANGE": true,
	"SYSTEM_MESSAGE":       true,
	"EPHEMERAL_MESSAGE":    true,
	"ATTACHED_FILES":       true,
	"CURRENT_EDITOR":       true,
	"OPEN_FILES":           true,
	"USER_CONTEXT":         true,
}

var antigravityPartialTagPrefixes = []string{
	"</USER_REQUEST>",
	"<USER_REQUEST>",
	"<ADDITIONAL_METADATA>",
	"</ADDITIONAL_METADATA>",
	"<USER_SETTINGS_CHANGE>",
	"</USER_SETTINGS_CHANGE>",
	"<SYSTEM_MESSAGE>",
	"</SYSTEM_MESSAGE>",
	"<EPHEMERAL_MESSAGE>",
	"</EPHEMERAL_MESSAGE>",
	"<ATTACHED_FILES>",
	"</ATTACHED_FILES>",
	"<CURRENT_EDITOR>",
	"</CURRENT_EDITOR>",
	"<OPEN_FILES>",
	"</OPEN_FILES>",
	"<USER_CONTEXT>",
	"</USER_CONTEXT>",
	"<CONTEXT>",
	"</CONTEXT>",
	"<SKILL>",
	"</SKILL>",
	"<BEGIN_CHAT>",
	"</BEGIN_CHAT>",
	"<END_CHAT>",
	"</END_CHAT>",
	"<BEGIN-CHAT>",
	"</BEGIN-CHAT>",
	"<END-CHAT>",
	"</END-CHAT>",
}

func antigravityIsChatBoundaryTag(upper string) bool {
	return upper == "BEGIN_CHAT" || upper == "END_CHAT" || upper == "BEGIN-CHAT" || upper == "END-CHAT"
}

func antigravityIsEnvelopeTag(upper string) bool {
	return upper == "USER_REQUEST" || antigravityIsChatBoundaryTag(upper) || antigravityDropBlockTags[upper]
}

// cleanAntigravityUserText strips Antigravity XML prompt envelopes (such as
// <USER_REQUEST>, <ADDITIONAL_METADATA>, <USER_SETTINGS_CHANGE>,
// <SYSTEM_MESSAGE>, <EPHEMERAL_MESSAGE>, <ATTACHED_FILES>, <CURRENT_EDITOR>,
// <OPEN_FILES>, <USER_CONTEXT>, <CONTEXT>, <SKILL>) and BEGIN CHAT / END CHAT
// delimiters while preserving markdown code fences, inline code, and normal
// user text. Returns "" when input contains only system or metadata wrappers.
func cleanAntigravityUserText(raw string) string {
	if strings.TrimSpace(raw) == "" {
		return ""
	}
	s := strings.ReplaceAll(raw, "\r\n", "\n")
	s = strings.ReplaceAll(s, "\r", "\n")

	var (
		userRequests []string
		plainBuf     strings.Builder
		sawEnvelope  bool
		sawUserReq   bool
		fenceChar    byte
		fenceLen     int
		pos          int
		atLineStart  = true
	)

	n := len(s)
	for pos < n {
		// Find current line bounds from pos.
		nl := strings.IndexByte(s[pos:], '\n')
		lineEnd := n
		nextLine := n
		if nl >= 0 {
			lineEnd = pos + nl
			nextLine = lineEnd + 1
		}
		seg := s[pos:lineEnd]

		if fenceChar != 0 {
			if atLineStart {
				fenceChar, fenceLen, _ = antigravityUpdateFence(seg, fenceChar, fenceLen)
			}
			plainBuf.WriteString(seg)
			if nl >= 0 {
				plainBuf.WriteByte('\n')
			}
			pos = nextLine
			atLineStart = true
			continue
		}

		if atLineStart {
			if fc, fl, isFence := antigravityUpdateFence(seg, 0, 0); isFence {
				fenceChar, fenceLen = fc, fl
				plainBuf.WriteString(seg)
				if nl >= 0 {
					plainBuf.WriteByte('\n')
				}
				pos = nextLine
				atLineStart = true
				continue
			}

			if antigravityIsChatBoundaryLine(seg) {
				sawEnvelope = true
				pos = nextLine
				atLineStart = true
				continue
			}

			if antigravityIsSystemPreambleLine(seg) && antigravityNextNonBlankStartsWithTag(s, nextLine, "SYSTEM_MESSAGE") {
				sawEnvelope = true
				pos = nextLine
				atLineStart = true
				continue
			}
		}

		// Skip leading spaces/tabs when positioned at a logical tag boundary.
		scanPos := pos
		for scanPos < lineEnd && (s[scanPos] == ' ' || s[scanPos] == '\t') {
			scanPos++
		}

		if scanPos < lineEnd && s[scanPos] == '<' {
			if name, closing, tagEnd, ok := antigravityParseTagAt(s, scanPos); ok && antigravityIsEnvelopeTag(name) {
				switch {
				case name == "USER_REQUEST" && !closing:
					sawEnvelope = true
					sawUserReq = true
					closeStart, closeEnd, found := antigravityFindClosingTag(s, tagEnd, "USER_REQUEST", true)
					if found {
						inner := antigravityStripChatBoundaries(s[tagEnd:closeStart])
						if inner != "" {
							userRequests = append(userRequests, inner)
						}
						pos = antigravitySkipBlankLineTail(s, closeEnd)
						atLineStart = true
						continue
					}
					// Truncated or unclosed <USER_REQUEST>: strip any unclosed trailing
					// metadata/system block or partial closing tag at EOF.
					inner := antigravityCleanUnclosedUserRequest(s[tagEnd:])
					if inner != "" {
						userRequests = append(userRequests, inner)
					}
					pos = n
					continue

				case name == "USER_REQUEST" && closing:
					rest := strings.TrimSpace(s[tagEnd:lineEnd])
					if sawEnvelope || rest == "" || antigravityStartsWithEnvelopeMarker(rest) {
						sawEnvelope = true
						pos = antigravitySkipBlankLineTail(s, tagEnd)
						atLineStart = true
						continue
					}

				case antigravityIsChatBoundaryTag(name):
					sawEnvelope = true
					pos = antigravitySkipBlankLineTail(s, tagEnd)
					atLineStart = true
					continue

				case antigravityDropBlockTags[name] && !closing:
					closeStart, closeEnd, found := antigravityFindClosingTag(s, tagEnd, name, false)
					if found {
						sawEnvelope = true
						_ = closeStart
						pos = antigravitySkipBlankLineTail(s, closeEnd)
						atLineStart = true
						continue
					}
					// Unclosed metadata/system tag: drop truncated tail when unambiguously
					// Antigravity metadata, already inside an envelope, or tag is alone on line.
					aloneOnLine := strings.TrimSpace(s[tagEnd:lineEnd]) == ""
					if antigravityStrictUnclosedDropTags[name] || sawEnvelope || aloneOnLine {
						sawEnvelope = true
						pos = n
						continue
					}

				case antigravityDropBlockTags[name] && closing:
					if sawEnvelope {
						pos = antigravitySkipBlankLineTail(s, tagEnd)
						atLineStart = true
						continue
					}
				}
			}

			// If we already matched an Antigravity envelope and hit a truncated
			// trailing partial envelope tag at EOF (e.g. "<ADDITIONAL_ME"), drop it.
			if sawEnvelope && nl < 0 && antigravityIsPartialEnvelopeTag(strings.TrimSpace(s[scanPos:])) {
				pos = n
				continue
			}
		}

		// Plain content line (preserve inline code; strip trailing chat boundary tag
		// or partial closing tag only when we already recognized an envelope).
		outSeg := seg
		if sawEnvelope {
			outSeg = antigravityTrimTrailingBoundaryTag(outSeg)
			if nl < 0 {
				outSeg = antigravityTrimTrailingPartialTag(outSeg)
			}
		}
		plainBuf.WriteString(outSeg)
		if nl >= 0 {
			plainBuf.WriteByte('\n')
		}
		pos = nextLine
		atLineStart = true
	}

	if !sawEnvelope {
		return strings.TrimSpace(raw)
	}
	if sawUserReq {
		return strings.TrimSpace(strings.Join(userRequests, "\n\n"))
	}
	return strings.TrimSpace(plainBuf.String())
}

func antigravitySkipBlankLineTail(s string, pos int) int {
	n := len(s)
	if pos >= n {
		return n
	}
	tailEnd := n
	if nl := strings.IndexByte(s[pos:], '\n'); nl >= 0 {
		tailEnd = pos + nl
	}
	if strings.TrimSpace(s[pos:tailEnd]) == "" {
		if tailEnd < n {
			return tailEnd + 1
		}
		return n
	}
	return pos
}

func antigravityUpdateFence(line string, fenceChar byte, fenceLen int) (byte, int, bool) {
	i := 0
	for i < len(line) && i < 3 && line[i] == ' ' {
		i++
	}
	if i >= len(line) || (line[i] != '`' && line[i] != '~') {
		return fenceChar, fenceLen, false
	}
	ch := line[i]
	j := i
	for j < len(line) && line[j] == ch {
		j++
	}
	count := j - i
	if count < 3 {
		return fenceChar, fenceLen, false
	}
	rest := line[j:]
	if fenceChar == 0 {
		if ch == '`' && strings.IndexByte(rest, '`') >= 0 {
			return 0, 0, false
		}
		return ch, count, true
	}
	if ch == fenceChar && count >= fenceLen && strings.TrimSpace(rest) == "" {
		return 0, 0, true
	}
	return fenceChar, fenceLen, false
}

func antigravityParseTagAt(s string, pos int) (string, bool, int, bool) {
	n := len(s)
	if pos < 0 || pos >= n || s[pos] != '<' {
		return "", false, 0, false
	}
	i := pos + 1
	closing := false
	if i < n && s[i] == '/' {
		closing = true
		i++
	}
	if i >= n || !antigravityIsASCIILetter(s[i]) {
		return "", false, 0, false
	}
	nameStart := i
	for i < n && (antigravityIsASCIILetter(s[i]) || (s[i] >= '0' && s[i] <= '9') || s[i] == '_' || s[i] == '-') {
		i++
		if i-nameStart > 64 {
			return "", false, 0, false
		}
	}
	upper := strings.ToUpper(s[nameStart:i])
	if closing {
		for i < n && (s[i] == ' ' || s[i] == '\t') {
			i++
		}
		if i < n && s[i] == '>' {
			return upper, true, i + 1, true
		}
		return "", false, 0, false
	}
	if i < n && s[i] == '>' {
		return upper, false, i + 1, true
	}
	if i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '/') {
		limit := pos + 256
		if limit > n {
			limit = n
		}
		for i < limit {
			c := s[i]
			if c == '>' {
				return upper, false, i + 1, true
			}
			if c == '<' || c == '\n' || c == '\r' {
				return "", false, 0, false
			}
			i++
		}
	}
	return "", false, 0, false
}

func antigravityAdvanceInlineBackticks(line string, idx int) int {
	n := len(line)
	tickLen := 0
	for idx+tickLen < n && line[idx+tickLen] == '`' {
		tickLen++
	}
	i := idx + tickLen
	for i < n {
		if line[i] == '`' {
			run := 0
			for i+run < n && line[i+run] == '`' {
				run++
			}
			if run == tickLen {
				return i + run
			}
			i += run
			continue
		}
		i++
	}
	return idx + tickLen
}

func antigravityStartsWithEnvelopeMarker(rest string) bool {
	rest = strings.TrimSpace(rest)
	if rest == "" {
		return false
	}
	if antigravityIsChatBoundaryLine(rest) {
		return true
	}
	if rest[0] == '<' {
		if name, _, _, ok := antigravityParseTagAt(rest, 0); ok && antigravityIsEnvelopeTag(name) {
			return true
		}
		if antigravityIsPartialEnvelopeTag(rest) {
			return true
		}
	}
	return false
}

func antigravityFindClosingTag(s string, start int, targetUpper string, strictFollowing bool) (int, int, bool) {
	n := len(s)
	var fenceChar byte
	fenceLen := 0
	depth := 1
	pos := start
	for pos < n {
		nl := strings.IndexByte(s[pos:], '\n')
		lineEnd := n
		nextLine := n
		if nl >= 0 {
			lineEnd = pos + nl
			nextLine = lineEnd + 1
		}
		line := s[pos:lineEnd]
		atRealLineStart := pos == 0 || s[pos-1] == '\n'

		if atRealLineStart {
			fc, fl, isFence := antigravityUpdateFence(line, fenceChar, fenceLen)
			fenceChar, fenceLen = fc, fl
			if isFence || fenceChar != 0 {
				pos = nextLine
				continue
			}
		} else if fenceChar != 0 {
			pos = nextLine
			continue
		}

		for i := 0; i < len(line); {
			if line[i] == '`' {
				i = antigravityAdvanceInlineBackticks(line, i)
				continue
			}
			if line[i] == '<' {
				name, closing, tagEndRel, ok := antigravityParseTagAt(line, i)
				if ok && name == targetUpper {
					if !closing {
						if strings.TrimSpace(line[:i]) == "" {
							depth++
						}
						i = tagEndRel
						continue
					}
					if depth > 1 {
						depth--
						i = tagEndRel
						continue
					}
					if !strictFollowing {
						return pos + i, pos + tagEndRel, true
					}
					rest := strings.TrimSpace(line[tagEndRel:])
					if rest == "" || antigravityStartsWithEnvelopeMarker(rest) {
						return pos + i, pos + tagEndRel, true
					}
					i = tagEndRel
					continue
				}
			}
			i++
		}
		pos = nextLine
	}
	return 0, 0, false
}

func antigravityIsChatBoundaryLine(line string) bool {
	s := strings.TrimSpace(line)
	if s == "" || len(s) > 80 {
		return false
	}
	if strings.HasPrefix(s, "<!--") && strings.HasSuffix(s, "-->") {
		s = strings.TrimSpace(s[4 : len(s)-3])
	}
	s = strings.TrimLeft(s, "-=*#<>[( \t")
	s = strings.TrimRight(s, "-=*#<>]) \t")
	s = strings.TrimSpace(s)
	if s == "" {
		return false
	}
	upper := strings.ToUpper(s)
	upper = strings.ReplaceAll(upper, "_", " ")
	upper = strings.ReplaceAll(upper, "-", " ")
	fields := strings.Fields(upper)
	return len(fields) == 2 && (fields[0] == "BEGIN" || fields[0] == "END") && fields[1] == "CHAT"
}

func antigravityIsSystemPreambleLine(line string) bool {
	s := strings.ToLower(strings.TrimSpace(line))
	if s == "" {
		return false
	}
	return strings.HasPrefix(s, "the following is a <system_message> not actually sent by the user") ||
		strings.HasPrefix(s, "the following system message was injected by a sessionstart hook")
}

func antigravityNextNonBlankStartsWithTag(s string, pos int, targetUpper string) bool {
	n := len(s)
	for pos < n {
		nl := strings.IndexByte(s[pos:], '\n')
		lineEnd := n
		nextLine := n
		if nl >= 0 {
			lineEnd = pos + nl
			nextLine = lineEnd + 1
		}
		trimmed := strings.TrimSpace(s[pos:lineEnd])
		if trimmed == "" {
			pos = nextLine
			continue
		}
		name, closing, _, ok := antigravityParseTagAt(trimmed, 0)
		return ok && !closing && name == targetUpper
	}
	return false
}

func antigravityIsPartialEnvelopeTag(s string) bool {
	s = strings.TrimSpace(s)
	s = strings.TrimSuffix(s, "…")
	s = strings.TrimSuffix(s, "...")
	s = strings.TrimSpace(s)
	if len(s) < 2 || s[0] != '<' || strings.ContainsAny(s, ">\n\r") {
		return false
	}
	upper := strings.ToUpper(s)
	for _, full := range antigravityPartialTagPrefixes {
		if strings.HasPrefix(full, upper) && len(upper) < len(full) {
			return true
		}
	}
	return false
}

func antigravityTrimTrailingPartialTag(s string) string {
	trimmed := strings.TrimRight(s, " \t")
	cut := strings.LastIndexByte(trimmed, '<')
	if cut < 0 {
		return s
	}
	// Do not strip inside an inline backtick span.
	if antigravityIndexInInlineBackticks(trimmed, cut) {
		return s
	}
	if antigravityIsPartialEnvelopeTag(trimmed[cut:]) {
		return strings.TrimRight(trimmed[:cut], " \t")
	}
	return s
}

func antigravityIndexInInlineBackticks(line string, target int) bool {
	for i := 0; i < len(line) && i < target; {
		if line[i] == '`' {
			end := antigravityAdvanceInlineBackticks(line, i)
			if target > i && target < end {
				return true
			}
			i = end
			continue
		}
		i++
	}
	return false
}

func antigravityTrimTrailingBoundaryTag(line string) string {
	for {
		trimmed := strings.TrimRight(line, " \t")
		if trimmed == "" || trimmed[len(trimmed)-1] != '>' {
			return line
		}
		cut := strings.LastIndexByte(trimmed, '<')
		if cut < 0 || antigravityIndexInInlineBackticks(trimmed, cut) {
			return line
		}
		name, _, endRel, ok := antigravityParseTagAt(trimmed, cut)
		if !ok || endRel != len(trimmed) || !antigravityIsChatBoundaryTag(name) {
			return line
		}
		line = strings.TrimRight(trimmed[:cut], " \t")
	}
}

func antigravityStripChatBoundaries(s string) string {
	lines := strings.Split(s, "\n")
	var out []string
	var fenceChar byte
	fenceLen := 0
	for i, line := range lines {
		if fenceChar != 0 {
			fenceChar, fenceLen, _ = antigravityUpdateFence(line, fenceChar, fenceLen)
			out = append(out, line)
			continue
		}
		if fc, fl, isFence := antigravityUpdateFence(line, 0, 0); isFence {
			fenceChar, fenceLen = fc, fl
			out = append(out, line)
			continue
		}
		if antigravityIsChatBoundaryLine(line) {
			continue
		}
		work := line
		for {
			trimmed := strings.TrimLeft(work, " \t")
			name, _, endRel, ok := antigravityParseTagAt(trimmed, 0)
			if ok && antigravityIsChatBoundaryTag(name) {
				work = trimmed[endRel:]
				continue
			}
			break
		}
		work = antigravityTrimTrailingBoundaryTag(work)
		if strings.TrimSpace(work) == "" && strings.TrimSpace(line) != "" {
			continue
		}
		if i == len(lines)-1 && strings.TrimSpace(work) != "" {
			work = antigravityTrimTrailingPartialTag(work)
		}
		out = append(out, work)
	}
	return strings.TrimSpace(strings.Join(out, "\n"))
}

func antigravityCleanUnclosedUserRequest(s string) string {
	// If an unclosed <USER_REQUEST> was followed by a known metadata block on a
	// later line outside code fences, cut before that metadata block.
	lines := strings.Split(s, "\n")
	var out []string
	var fenceChar byte
	fenceLen := 0
	for _, line := range lines {
		if fenceChar != 0 {
			fenceChar, fenceLen, _ = antigravityUpdateFence(line, fenceChar, fenceLen)
			out = append(out, line)
			continue
		}
		if fc, fl, isFence := antigravityUpdateFence(line, 0, 0); isFence {
			fenceChar, fenceLen = fc, fl
			out = append(out, line)
			continue
		}
		trimmed := strings.TrimSpace(line)
		if trimmed != "" && trimmed[0] == '<' {
			if name, closing, _, ok := antigravityParseTagAt(trimmed, 0); ok && !closing && antigravityStrictUnclosedDropTags[name] {
				break
			}
		}
		out = append(out, line)
	}
	cleaned := antigravityStripChatBoundaries(strings.Join(out, "\n"))
	return strings.TrimSpace(antigravityTrimTrailingPartialTag(cleaned))
}

func cleanAntigravityTitle(s string) string {
	s = cleanAntigravityUserText(s)
	s = strings.Map(func(r rune) rune {
		if unicode.IsControl(r) {
			return ' '
		}
		return r
	}, s)
	s = strings.Join(strings.Fields(s), " ")
	return organizationText(s)
}

// ---- symlink-safe artifact containment ----

// resolveAntigravityArtifactPath resolves a relative, brain/<id>/..., or
// file:// artifact reference for conversationID inside
// <geminiDir>/<appDataDir>/brain/<conversationID> and verifies symlink-safe
// containment so files.go can serve the artifact safely.
func resolveAntigravityArtifactPath(geminiDir, appDataDir, conversationID, rawRef string) (string, error) {
	if strings.TrimSpace(geminiDir) == "" {
		geminiDir = antigravityGeminiDir("")
	}
	if !antigravityValidAppDataDir(appDataDir) {
		return "", errors.New("Invalid Antigravity App Data Directory")
	}
	if !antigravityValidConversationID(conversationID) {
		return "", errors.New("Invalid Antigravity Conversation ID")
	}
	brainDir := antigravityBrainDir(geminiDir, appDataDir, conversationID)
	return resolveAntigravityArtifactInBrain(brainDir, conversationID, rawRef)
}

func resolveAntigravityArtifactInBrain(brainDir, conversationID, rawRef string) (string, error) {
	if !antigravityValidConversationID(conversationID) {
		return "", errors.New("Invalid Antigravity Conversation ID")
	}
	ref := strings.TrimSpace(rawRef)
	if ref == "" || strings.ContainsRune(ref, '\x00') {
		return "", errors.New("Invalid Artifact Path")
	}

	var candidate string
	if strings.Contains(ref, "://") {
		decoded, ok := parseAntigravityFileURI(ref)
		if !ok {
			return "", errors.New("Unsupported Artifact URI")
		}
		candidate = decoded
	} else {
		// Reject non-file schemes like javascript: or data: (allowing Windows drive letters).
		if colon := strings.IndexByte(ref, ':'); colon > 1 && !strings.ContainsAny(ref[:colon], `/\`) {
			return "", errors.New("Unsupported Artifact Scheme")
		}
		if hash := strings.IndexByte(ref, '#'); hash >= 0 {
			ref = ref[:hash]
		}
		if query := strings.IndexByte(ref, '?'); query >= 0 {
			ref = ref[:query]
		}
		ref = strings.TrimSpace(ref)
		if ref == "" {
			return "", errors.New("Invalid Artifact Path")
		}
		if filepath.IsAbs(ref) {
			candidate = filepath.Clean(ref)
		} else {
			slashed := filepath.ToSlash(ref)
			slashed = strings.TrimPrefix(slashed, "./")
			if strings.HasPrefix(slashed, "brain/") {
				expectedPrefix := "brain/" + conversationID + "/"
				if !strings.HasPrefix(slashed, expectedPrefix) {
					return "", errors.New("Artifact Path Escapes Conversation Brain")
				}
				slashed = strings.TrimPrefix(slashed, expectedPrefix)
			}
			candidate = filepath.Join(brainDir, filepath.FromSlash(slashed))
		}
	}

	realBrain, err := filepath.EvalSymlinks(brainDir)
	if err != nil {
		return "", errors.New("Conversation Brain Directory Is Unavailable")
	}
	brainStat, err := os.Stat(realBrain)
	if err != nil || !brainStat.IsDir() {
		return "", errors.New("Conversation Brain Directory Is Unavailable")
	}

	realTarget, err := filepath.EvalSymlinks(candidate)
	if err != nil {
		return "", errors.New("Artifact Is Unavailable")
	}
	rel, err := filepath.Rel(realBrain, realTarget)
	if err != nil || rel == "." || rel == ".." || strings.HasPrefix(rel, ".."+string(filepath.Separator)) || filepath.IsAbs(rel) {
		return "", errors.New("Artifact Path Escapes Conversation Brain")
	}

	st, err := os.Stat(realTarget)
	if err != nil || !st.Mode().IsRegular() {
		return "", errors.New("Artifact Is Not A Regular File")
	}
	return realTarget, nil
}
