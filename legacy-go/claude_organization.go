package main

import (
	"bytes"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"
	"unicode/utf16"
	"unicode/utf8"

	"github.com/syndtr/goleveldb/leveldb"
	"github.com/syndtr/goleveldb/leveldb/journal"
	"github.com/syndtr/goleveldb/leveldb/opt"
	"github.com/syndtr/goleveldb/leveldb/storage"
)

type claudeDesktopOrganization struct {
	SessionID string   `json:"sessionId"`
	CLI       string   `json:"cliSessionId"`
	BridgeIDs []string `json:"bridgeSessionIds"`
	Title     string   `json:"title"`
	Archived  bool     `json:"isArchived"`
	Detached  bool     `json:"lineageDetached"`
	Fork      string   `json:"forkedFromSessionId"`
	Spawn     *struct {
		SessionID     string          `json:"sessionId"`
		Side          bool            `json:"sideSession"`
		UserFork      bool            `json:"userFork"`
		DeletedParent json.RawMessage `json:"deletedParent"`
	} `json:"spawnedFrom"`
	Lineage *struct {
		SessionID string `json:"sessionId"`
		Kind      string `json:"kind"`
	} `json:"lineage"`
	scope string
	path  string
}

type claudeSidebarStore struct {
	State struct {
		Current map[string]json.RawMessage `json:"codeSidebarByScope"`
		Legacy  map[string]json.RawMessage `json:"customGroupsByScope"`
	} `json:"state"`
}

type claudeSidebarSection struct {
	ID      string   `json:"id"`
	Name    string   `json:"name"`
	Kind    string   `json:"kind"`
	Order   int      `json:"order"`
	Members []string `json:"members"`
}

const defaultClaudeOrgSidebarDebounce = 20 * time.Second

var (
	claudeOrgNow             = time.Now
	claudeOrgSidebarDebounce = defaultClaudeOrgSidebarDebounce
	claudeOrgStatesMu        sync.Mutex
	claudeOrgStates          = map[*OrganizationReader]*claudeOrgState{}
)

type claudeOrgState struct {
	rootCached      string
	rootMod         time.Time
	rootValid       bool
	orgDirs         []string
	orgDirMods      map[string]time.Time
	acctDirsByOrg   map[string][]string
	acctDirMods     map[string]time.Time
	filesByAcct     map[string][]string
	storeCached     string
	storeMod        time.Time
	storeValid      bool
	storeFiles      []string
	sidebarLoaded   bool
	sidebarAt       time.Time
	sidebarStamps   []organizationStamp
	sidebarData     []byte
	sidebarNotExist bool
}

func claudeOrgStateFor(r *OrganizationReader) *claudeOrgState {
	claudeOrgStatesMu.Lock()
	defer claudeOrgStatesMu.Unlock()
	if st, ok := claudeOrgStates[r]; ok {
		return st
	}
	if len(claudeOrgStates) >= 64 {
		claudeOrgStates = map[*OrganizationReader]*claudeOrgState{}
	}
	st := &claudeOrgState{}
	claudeOrgStates[r] = st
	return st
}

func (st *claudeOrgState) metaPaths(root string) ([]string, error) {
	scanStart := time.Now()
	if root != st.rootCached {
		st.rootCached = root
		st.rootValid = false
		st.orgDirs = nil
		st.orgDirMods = nil
		st.acctDirsByOrg = nil
		st.acctDirMods = nil
		st.filesByAcct = nil
	}
	paths := []string{root}
	rootInfo, err := os.Stat(root)
	if err != nil {
		if os.IsNotExist(err) {
			st.rootValid = false
			st.orgDirs = nil
			st.orgDirMods = nil
			st.acctDirsByOrg = nil
			st.acctDirMods = nil
			st.filesByAcct = nil
			return paths, nil
		}
		return nil, err
	}
	if !rootInfo.IsDir() {
		return paths, nil
	}
	if st.orgDirMods == nil {
		st.orgDirMods = map[string]time.Time{}
		st.acctDirsByOrg = map[string][]string{}
		st.acctDirMods = map[string]time.Time{}
		st.filesByAcct = map[string][]string{}
	}
	if !st.rootValid || !rootInfo.ModTime().Equal(st.rootMod) {
		entries, readErr := os.ReadDir(root)
		if readErr != nil {
			return nil, readErr
		}
		nextOrgs := make([]string, 0, len(entries))
		seenOrgs := make(map[string]bool, len(entries))
		for _, e := range entries {
			if !e.IsDir() {
				continue
			}
			orgDir := filepath.Join(root, e.Name())
			nextOrgs = append(nextOrgs, orgDir)
			seenOrgs[orgDir] = true
		}
		for orgDir := range st.acctDirsByOrg {
			if !seenOrgs[orgDir] {
				for _, acctDir := range st.acctDirsByOrg[orgDir] {
					delete(st.acctDirMods, acctDir)
					delete(st.filesByAcct, acctDir)
				}
				delete(st.acctDirsByOrg, orgDir)
				delete(st.orgDirMods, orgDir)
			}
		}
		st.orgDirs = nextOrgs
		st.rootMod = rootInfo.ModTime()
		st.rootValid = fsMtimeStable(scanStart, rootInfo.ModTime())
	}
	for _, orgDir := range st.orgDirs {
		orgInfo, statErr := os.Stat(orgDir)
		if statErr != nil {
			if os.IsNotExist(statErr) {
				for _, acctDir := range st.acctDirsByOrg[orgDir] {
					delete(st.acctDirMods, acctDir)
					delete(st.filesByAcct, acctDir)
				}
				delete(st.acctDirsByOrg, orgDir)
				delete(st.orgDirMods, orgDir)
				continue
			}
			return nil, statErr
		}
		if !orgInfo.IsDir() {
			continue
		}
		prevOrgMod, hasOrgMod := st.orgDirMods[orgDir]
		if !hasOrgMod || !orgInfo.ModTime().Equal(prevOrgMod) {
			entries, readErr := os.ReadDir(orgDir)
			if readErr != nil && !os.IsNotExist(readErr) {
				return nil, readErr
			}
			nextAccts := make([]string, 0, len(entries))
			seenAccts := make(map[string]bool, len(entries))
			for _, e := range entries {
				if !e.IsDir() {
					continue
				}
				acctDir := filepath.Join(orgDir, e.Name())
				nextAccts = append(nextAccts, acctDir)
				seenAccts[acctDir] = true
			}
			for _, oldAcct := range st.acctDirsByOrg[orgDir] {
				if !seenAccts[oldAcct] {
					delete(st.acctDirMods, oldAcct)
					delete(st.filesByAcct, oldAcct)
				}
			}
			st.acctDirsByOrg[orgDir] = nextAccts
			if fsMtimeStable(scanStart, orgInfo.ModTime()) {
				st.orgDirMods[orgDir] = orgInfo.ModTime()
			} else {
				delete(st.orgDirMods, orgDir)
			}
		}
		for _, acctDir := range st.acctDirsByOrg[orgDir] {
			acctInfo, acctErr := os.Stat(acctDir)
			if acctErr != nil {
				if os.IsNotExist(acctErr) {
					delete(st.acctDirMods, acctDir)
					delete(st.filesByAcct, acctDir)
					continue
				}
				return nil, acctErr
			}
			if !acctInfo.IsDir() {
				continue
			}
			prevAcctMod, hasAcctMod := st.acctDirMods[acctDir]
			if !hasAcctMod || !acctInfo.ModTime().Equal(prevAcctMod) {
				entries, readErr := os.ReadDir(acctDir)
				if readErr != nil && !os.IsNotExist(readErr) {
					return nil, readErr
				}
				files := make([]string, 0, len(entries))
				for _, e := range entries {
					name := e.Name()
					if (strings.HasPrefix(name, "local_") && strings.HasSuffix(name, ".json")) || strings.HasPrefix(name, "deleted_") {
						files = append(files, filepath.Join(acctDir, name))
					}
				}
				st.filesByAcct[acctDir] = files
				if fsMtimeStable(scanStart, acctInfo.ModTime()) {
					st.acctDirMods[acctDir] = acctInfo.ModTime()
				} else {
					delete(st.acctDirMods, acctDir)
				}
			}
			paths = append(paths, st.filesByAcct[acctDir]...)
			if len(paths) > organizationRowLimit {
				return nil, errors.New("Claude organization has too many source files")
			}
		}
	}
	return paths, nil
}

func (st *claudeOrgState) storePaths(store string) ([]string, error) {
	scanStart := time.Now()
	if store != st.storeCached {
		st.storeCached = store
		st.storeValid = false
		st.storeFiles = nil
	}
	storeInfo, err := os.Stat(store)
	if err != nil {
		if os.IsNotExist(err) {
			st.storeValid = false
			st.storeFiles = nil
			return []string{store}, nil
		}
		return nil, err
	}
	if st.storeValid && storeInfo.ModTime().Equal(st.storeMod) {
		return st.storeFiles, nil
	}
	paths, err := claudeLevelPaths(store)
	if err != nil {
		return nil, err
	}
	st.storeFiles = paths
	st.storeMod = storeInfo.ModTime()
	st.storeValid = fsMtimeStable(scanStart, storeInfo.ModTime())
	return paths, nil
}

func combineOrganizationStamps(a, b []organizationStamp) []organizationStamp {
	out := make([]organizationStamp, 0, len(a)+len(b))
	out = append(out, a...)
	out = append(out, b...)
	return out
}

// Claude enriches only CLI IDs supplied by the relay's native transcript index.
// The metadata and sidebar databases are never used to create controllable chats.
func (r *OrganizationReader) Claude(localIDs []string) (OrganizationSnapshot, error) {
	if len(localIDs) > organizationRowLimit {
		return emptyOrganization(), errors.New("too many indexed Claude sessions")
	}
	r.refreshMu.Lock()
	defer r.refreshMu.Unlock()
	known, ids := organizationIDs(localIDs)
	root, store := organizationSourcePaths(r.home)
	state := claudeOrgStateFor(r)
	now := claudeOrgNow()

	metaPaths, err := state.metaPaths(root)
	if err != nil {
		return r.previous("claude", ids, err)
	}
	metaStamps, err := organizationStamps(metaPaths)
	if err != nil {
		return r.previous("claude", ids, err)
	}

	debounce := claudeOrgSidebarDebounce
	withinDebounce := state.sidebarLoaded && debounce > 0 && now.Sub(state.sidebarAt) < debounce
	var storeStamps []organizationStamp
	if withinDebounce {
		storeStamps = state.sidebarStamps
	} else {
		storePaths, sErr := state.storePaths(store)
		if sErr != nil {
			return r.previous("claude", ids, sErr)
		}
		if len(metaPaths)+len(storePaths) > organizationRowLimit {
			return r.previous("claude", ids, errors.New("Claude organization has too many source files"))
		}
		storeStamps, sErr = organizationStamps(storePaths)
		if sErr != nil {
			return r.previous("claude", ids, sErr)
		}
	}

	stamps := combineOrganizationStamps(metaStamps, storeStamps)
	if s, ok := r.cached("claude", ids, stamps); ok {
		return s, nil
	}

	var sidebarData []byte
	var sidebarNotExist bool
	if withinDebounce || (state.sidebarLoaded && sameOrganizationStamps(state.sidebarStamps, storeStamps)) {
		sidebarData = state.sidebarData
		sidebarNotExist = state.sidebarNotExist
	} else {
		data, readErr := readClaudeSidebarStore(store)
		if os.IsNotExist(readErr) {
			sidebarData = nil
			sidebarNotExist = true
		} else if readErr != nil {
			return r.previous("claude", ids, readErr)
		} else {
			sidebarData = data
			sidebarNotExist = false
		}
		afterStorePaths, sErr := state.storePaths(store)
		if sErr != nil {
			return r.previous("claude", ids, sErr)
		}
		afterStoreStamps, sErr := organizationStamps(afterStorePaths)
		if sErr != nil || !sameOrganizationStamps(storeStamps, afterStoreStamps) {
			return r.previous("claude", ids, errors.New("Claude sidebar changed during refresh"))
		}
		state.sidebarLoaded = true
		state.sidebarAt = now
		state.sidebarStamps = afterStoreStamps
		state.sidebarData = sidebarData
		state.sidebarNotExist = sidebarNotExist
		storeStamps = afterStoreStamps
	}

	s, err := loadClaudeOrganizationWithSidebar(root, metaPaths, known, sidebarData, sidebarNotExist)
	if err != nil {
		return r.previous("claude", ids, err)
	}
	afterMetaPaths, err := state.metaPaths(root)
	if err != nil {
		return r.previous("claude", ids, err)
	}
	afterMetaStamps, err := organizationStamps(afterMetaPaths)
	if err != nil || !sameOrganizationStamps(metaStamps, afterMetaStamps) {
		return r.previous("claude", ids, errors.New("Claude organization changed during refresh"))
	}
	normalizeOrganization(&s)
	return r.publish("claude", ids, combineOrganizationStamps(afterMetaStamps, storeStamps), s), nil
}

func claudeOrganizationPaths(root, store string) ([]string, error) {
	paths := []string{root}
	for _, pattern := range []string{"local_*.json", "deleted_*"} {
		matched, err := filepath.Glob(filepath.Join(root, "*", "*", pattern))
		if err != nil {
			return nil, err
		}
		paths = append(paths, matched...)
	}
	storePaths, err := claudeLevelPaths(store)
	if err != nil {
		return nil, err
	}
	paths = append(paths, storePaths...)
	if len(paths) > organizationRowLimit {
		return nil, errors.New("Claude organization has too many source files")
	}
	return paths, nil
}

func claudeLevelPaths(store string) ([]string, error) {
	paths := []string{store}
	entries, err := os.ReadDir(store)
	if err != nil && !os.IsNotExist(err) {
		return nil, err
	}
	for _, entry := range entries {
		name := entry.Name()
		if name == "CURRENT" || strings.HasPrefix(name, "MANIFEST-") || strings.HasSuffix(name, ".ldb") || strings.HasSuffix(name, ".sst") || strings.HasSuffix(name, ".log") {
			paths = append(paths, filepath.Join(store, name))
		}
	}
	if len(paths) > 2048 {
		return nil, errors.New("Claude sidebar has too many source files")
	}
	return paths, nil
}

func claudeScope(root, path string) string {
	rel, err := filepath.Rel(root, filepath.Dir(path))
	if err != nil {
		return ""
	}
	parts := strings.Split(filepath.ToSlash(rel), "/")
	if len(parts) != 2 || !organizationUUID(parts[0]) || !organizationUUID(parts[1]) {
		return ""
	}
	return strings.Join(parts, "/")
}

func organizationUUID(id string) bool {
	if len(id) != 36 {
		return false
	}
	for i, c := range id {
		if i == 8 || i == 13 || i == 18 || i == 23 {
			if c != '-' {
				return false
			}
			continue
		}
		if !(c >= '0' && c <= '9' || c >= 'a' && c <= 'f' || c >= 'A' && c <= 'F') {
			return false
		}
	}
	return true
}

func loadClaudeOrganization(root, store string, known map[string]bool) (OrganizationSnapshot, error) {
	paths, _ := filepath.Glob(filepath.Join(root, "*", "*", "local_*.json"))
	data, err := readClaudeSidebarStore(store)
	if err != nil && !os.IsNotExist(err) {
		return emptyOrganization(), err
	}
	return loadClaudeOrganizationWithSidebar(root, paths, known, data, os.IsNotExist(err))
}

func loadClaudeOrganizationWithSidebar(root string, metaPaths []string, known map[string]bool, data []byte, sidebarNotExist bool) (OrganizationSnapshot, error) {
	s := emptyOrganization()
	paths := make([]string, 0, len(metaPaths))
	for _, p := range metaPaths {
		base := filepath.Base(p)
		if strings.HasPrefix(base, "local_") && strings.HasSuffix(base, ".json") {
			paths = append(paths, p)
		}
	}
	if len(paths) > organizationRowLimit {
		return s, errors.New("too many Claude desktop sessions")
	}
	byDesktop := map[string]claudeDesktopOrganization{}
	byCLI := map[string]claudeDesktopOrganization{}
	ambiguous := map[string]bool{}
	var bytesRead int64
	for _, path := range paths {
		scope := claudeScope(root, path)
		if scope == "" {
			continue
		}
		b, err := organizationReadFile(path, organizationFileLimit)
		if err != nil {
			return s, fmt.Errorf("read Claude session organization: %w", err)
		}
		bytesRead += int64(len(b))
		if bytesRead > organizationStoreLimit {
			return s, errors.New("Claude metadata exceeds its total size limit")
		}
		var record claudeDesktopOrganization
		if json.Unmarshal(b, &record) != nil || !known[record.CLI] || !strings.HasPrefix(record.SessionID, "local_") || !organizationUUID(strings.TrimPrefix(record.SessionID, "local_")) {
			continue
		}
		if strings.TrimSuffix(filepath.Base(path), ".json") != record.SessionID {
			continue
		}
		tombstone := filepath.Join(filepath.Dir(path), "deleted_"+strings.TrimPrefix(record.SessionID, "local_"))
		if _, err := os.Lstat(tombstone); err == nil {
			continue
		} else if !os.IsNotExist(err) {
			return s, err
		}
		record.scope, record.path = scope, path
		if _, ok := byCLI[record.CLI]; ok {
			ambiguous[record.CLI] = true
			continue
		}
		byCLI[record.CLI] = record
		byDesktop[scope+"/"+record.SessionID] = record
	}
	for id := range ambiguous {
		delete(byCLI, id)
	}
	for id, record := range byCLI {
		p := SessionPlacement{DisplayTitle: record.Title, Archived: record.Archived, Detached: record.Detached}
		parent, relation := "", ""
		if !record.Detached {
			if record.Lineage != nil && record.Lineage.SessionID != "" {
				parent = record.Lineage.SessionID
				relation = "delegated"
				if record.Lineage.Kind == "fork" || record.Lineage.Kind == "user_fork" {
					relation = "fork"
				}
			} else if record.Spawn != nil && (len(record.Spawn.DeletedParent) == 0 || string(record.Spawn.DeletedParent) == "null") {
				parent = record.Spawn.SessionID
				relation = "delegated"
				if record.Spawn.UserFork || record.Fork == parent {
					relation = "fork"
				}
			} else if record.Fork != "" {
				parent = record.Fork
				relation = "fork"
			}
		}
		if target, ok := byDesktop[record.scope+"/"+parent]; ok && !ambiguous[target.CLI] && !target.Archived {
			p.ParentID, p.Relation = target.CLI, relation
		}
		s.Placements[id] = p
	}
	if sidebarNotExist || len(data) == 0 {
		return s, nil
	}
	var sidebar claudeSidebarStore
	if err := json.Unmarshal(data, &sidebar); err != nil {
		return s, errors.New("Claude sidebar organization is not valid JSON")
	}
	if len(sidebar.State.Current) > 1000 || len(sidebar.State.Legacy) > 1000 {
		return s, errors.New("too many Claude sidebar scopes")
	}
	byMember := map[string]string{}
	for id, record := range byCLI {
		if record.Archived || len(record.BridgeIDs) > 1000 {
			continue
		}
		byMember[record.scope+"/code:"+record.SessionID] = id
		for _, bridge := range record.BridgeIDs {
			if !organizationID(bridge) {
				continue
			}
			key := record.scope + "/code:" + bridge
			if existing := byMember[key]; existing != "" && existing != id {
				byMember[key] = "!ambiguous"
			} else {
				byMember[key] = id
			}
		}
	}
	apply := func(scope string, sections []claudeSidebarSection) {
		if len(sections) > 1000 {
			return
		}
		for _, section := range sections {
			if section.Kind != "manual" || !organizationID(section.ID) || organizationText(section.Name) == "" || len(section.Members) > organizationRowLimit {
				continue
			}
			gid := organizationScopedID("claude", scope, section.ID)
			s.Groups = append(s.Groups, OrganizationGroup{ID: gid, Name: section.Name, Kind: "group", Order: section.Order})
			for pos, member := range section.Members {
				id := byMember[scope+"/"+member]
				p, ok := s.Placements[id]
				if !ok || p.Archived {
					continue
				}
				p.GroupIDs = append(p.GroupIDs, gid)
				p.Position = pos
				s.Placements[id] = p
			}
		}
	}
	for scope, raw := range sidebar.State.Current {
		if !claudeKnownScope(scope, byCLI) {
			continue
		}
		var current struct {
			Sections []claudeSidebarSection `json:"sections"`
		}
		if json.Unmarshal(raw, &current) != nil {
			return s, errors.New("invalid Claude sidebar sections")
		}
		apply(scope, current.Sections)
	}
	for scope, raw := range sidebar.State.Legacy {
		if _, current := sidebar.State.Current[scope]; current || !claudeKnownScope(scope, byCLI) {
			continue
		}
		var old struct {
			Groups      []struct{ ID, Name string } `json:"groups"`
			Assignments map[string]string           `json:"assignments"`
		}
		if json.Unmarshal(raw, &old) != nil || len(old.Groups) > 1000 || len(old.Assignments) > organizationRowLimit {
			return s, errors.New("invalid legacy Claude groups")
		}
		sections := make([]claudeSidebarSection, 0, len(old.Groups))
		for i, g := range old.Groups {
			sections = append(sections, claudeSidebarSection{ID: g.ID, Name: g.Name, Kind: "manual", Order: i})
		}
		for member, gid := range old.Assignments {
			for i := range sections {
				if sections[i].ID == gid {
					sections[i].Members = append(sections[i].Members, member)
					break
				}
			}
		}
		for i := range sections {
			sort.Strings(sections[i].Members)
		}
		apply(scope, sections)
	}
	return s, nil
}

func claudeKnownScope(scope string, records map[string]claudeDesktopOrganization) bool {
	for _, r := range records {
		if r.scope == scope {
			return true
		}
	}
	return false
}

// Copy complete source files to an isolated in-memory storage. Checking the
// complete inventory before and after rejects concurrent compaction or appends.
// The LevelDB reader locks only that copy, never Electron's live database.
func readClaudeSidebarStore(path string) ([]byte, error) {
	for attempt := 0; attempt < 3; attempt++ {
		b, err := readClaudeSidebarSnapshot(path)
		if err == nil || os.IsNotExist(err) {
			return b, err
		}
		if attempt == 2 {
			return nil, err
		}
	}
	return nil, errors.New("Claude sidebar snapshot is unavailable")
}

func readClaudeSidebarSnapshot(path string) ([]byte, error) {
	paths, err := claudeLevelPaths(path)
	if err != nil {
		return nil, err
	}
	before, err := organizationStamps(paths)
	if err != nil {
		return nil, err
	}
	current, err := organizationReadFile(filepath.Join(path, "CURRENT"), 4096)
	if err != nil {
		return nil, err
	}
	manifest, ok := claudeLevelFile(strings.TrimSpace(string(current)))
	if !ok || manifest.Type != storage.TypeManifest {
		return nil, errors.New("invalid Claude sidebar manifest")
	}
	mem := storage.NewMemStorage()
	defer mem.Close()
	var total int64
	descriptors := map[storage.FileDesc]bool{}
	for _, p := range paths {
		fd, ok := claudeLevelFile(filepath.Base(p))
		if !ok {
			continue
		}
		if descriptors[fd] {
			return nil, errors.New("duplicate Claude sidebar storage file")
		}
		descriptors[fd] = true
		data, err := organizationReadFile(p, organizationStoreLimit)
		if err != nil {
			return nil, err
		}
		if fd.Type == storage.TypeJournal {
			if err = validateClaudeJournal(data); err != nil {
				return nil, err
			}
		}
		total += int64(len(data))
		if total > organizationStoreLimit {
			return nil, errors.New("Claude sidebar exceeds its snapshot size limit")
		}
		w, err := mem.Create(fd)
		if err != nil {
			return nil, err
		}
		_, writeErr := w.Write(data)
		closeErr := w.Close()
		if writeErr != nil {
			return nil, writeErr
		}
		if closeErr != nil {
			return nil, closeErr
		}
	}
	afterPaths, err := claudeLevelPaths(path)
	if err != nil {
		return nil, err
	}
	after, err := organizationStamps(afterPaths)
	if err != nil || !sameOrganizationStamps(before, after) {
		return nil, errors.New("Claude sidebar changed during snapshot")
	}
	if err = mem.SetMeta(manifest); err != nil {
		return nil, err
	}
	// Chromium may retain valid batches older than its manifest checkpoint.
	// Validate their checksums and structure above, then let normal recovery
	// skip stale sequence numbers while keeping strict table/manifest checks.
	db, err := leveldb.Open(mem, &opt.Options{ReadOnly: true, ErrorIfMissing: true, Strict: opt.StrictAll &^ opt.StrictJournal, BlockCacheCapacity: 1 << 20, OpenFilesCacheCapacity: 32})
	if err != nil {
		return nil, fmt.Errorf("could not read the Claude sidebar snapshot: %w", err)
	}
	defer db.Close()
	value, err := db.Get([]byte("_https://claude.ai\x00\x01dframe-store"), nil)
	if errors.Is(err, leveldb.ErrNotFound) {
		return nil, nil
	}
	if err != nil {
		return nil, errors.New("could not read Claude sidebar preferences")
	}
	return decodeClaudeStorageValue(value)
}

func validateClaudeJournal(data []byte) error {
	r := journal.NewReader(bytes.NewReader(data), nil, true, true)
	for {
		reader, err := r.Next()
		if err == io.EOF {
			return nil
		}
		if err != nil {
			return errors.New("invalid Claude sidebar journal checksum")
		}
		record, err := io.ReadAll(io.LimitReader(reader, organizationStoreLimit+1))
		if err != nil || len(record) < 12 || len(record) > organizationStoreLimit {
			return errors.New("invalid Claude sidebar journal record")
		}
		var batch leveldb.Batch
		seq, count := binary.LittleEndian.Uint64(record), binary.LittleEndian.Uint32(record[8:])
		if seq > (1<<56)-1 || uint64(count) > (1<<56)-1-seq || batch.Load(record[12:]) != nil || uint32(batch.Len()) != count {
			return errors.New("invalid Claude sidebar journal batch")
		}
	}
}

func claudeLevelFile(name string) (storage.FileDesc, bool) {
	var fd storage.FileDesc
	var number string
	if strings.HasPrefix(name, "MANIFEST-") {
		fd.Type = storage.TypeManifest
		number = strings.TrimPrefix(name, "MANIFEST-")
	} else {
		switch filepath.Ext(name) {
		case ".log":
			fd.Type = storage.TypeJournal
		case ".ldb", ".sst":
			fd.Type = storage.TypeTable
		default:
			return fd, false
		}
		number = strings.TrimSuffix(name, filepath.Ext(name))
	}
	if len(number) == 0 || len(number) > 20 {
		return fd, false
	}
	for _, c := range number {
		if c < '0' || c > '9' {
			return fd, false
		}
	}
	n, err := strconv.ParseInt(number, 10, 64)
	if err != nil || n < 0 {
		return fd, false
	}
	fd.Num = n
	return fd, true
}

func decodeClaudeStorageValue(value []byte) ([]byte, error) {
	if len(value) < 1 || len(value) > organizationFileLimit {
		return nil, errors.New("Claude sidebar preference exceeds its size limit")
	}
	switch value[0] {
	case 1:
		runes := make([]rune, len(value)-1)
		for i, b := range value[1:] {
			runes[i] = rune(b)
		}
		return []byte(string(runes)), nil
	case 0:
		if (len(value)-1)%2 != 0 {
			return nil, errors.New("invalid Claude UTF-16 preference")
		}
		units := make([]uint16, (len(value)-1)/2)
		for i := range units {
			units[i] = binary.LittleEndian.Uint16(value[1+2*i:])
		}
		return []byte(string(utf16.Decode(units))), nil
	case '{':
		if utf8.Valid(value) {
			return value, nil
		}
	}
	return nil, errors.New("unsupported Claude preference encoding")
}
