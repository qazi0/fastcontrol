package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"strings"
)

// Codex reads native project, section and spawn data without changing Codex's
// database. localIDs is the relay's existing thread index, not remote group IDs.
func (r *OrganizationReader) Codex(db string, localIDs []string) (OrganizationSnapshot, error) {
	if len(localIDs) > organizationRowLimit {
		return emptyOrganization(), errors.New("too many indexed Codex sessions")
	}
	r.refreshMu.Lock()
	defer r.refreshMu.Unlock()
	known, ids := organizationIDs(localIDs)
	legacy := filepath.Join(r.home, ".codex", ".codex-global-state.json")
	key := "codex:" + db
	paths := []string{legacy}
	if db != "" {
		paths = append(paths, db, db+"-wal")
	}
	before, err := organizationStamps(paths)
	if err != nil {
		return r.previous(key, ids, err)
	}
	if s, ok := r.cached(key, ids, before); ok {
		return s, nil
	}
	s, err := loadCodexOrganization(db, legacy, known)
	if err != nil {
		return r.previous(key, ids, err)
	}
	after, err := organizationStamps(paths)
	if err != nil || !sameOrganizationStamps(before, after) {
		return r.previous(key, ids, errors.New("Codex organization changed during refresh"))
	}
	normalizeOrganization(&s)
	return r.publish(key, ids, after, s), nil
}

type codexOrganizationThread struct {
	ID       string
	Title    string
	Project  string
	Section  string
	Position int
	Archived int
	Source   string
	Kind     string
}

func loadCodexOrganization(db, legacy string, known map[string]bool) (OrganizationSnapshot, error) {
	s := emptyOrganization()
	nativeProjects := false
	nativeThreads := false
	nativeGroups := map[string]bool{}
	if db != "" {
		if _, err := os.Stat(db); err == nil {
			err = withReadOnlySQLite(context.Background(), db, func(ctx context.Context, conn *sql.DB) error {
				has := map[string]bool{}
				tRows, err := conn.QueryContext(ctx, `select name from sqlite_master where type='table' and name in ('threads','projects','project_roots','thread_sections','thread_spawn_edges')`)
				if err != nil {
					return errors.New("could not read native Codex organization")
				}
				for tRows.Next() {
					var name sql.NullString
					if err := tRows.Scan(&name); err != nil {
						tRows.Close()
						return errors.New("could not read native Codex organization")
					}
					has[name.String] = true
				}
				if err := tRows.Err(); err != nil {
					tRows.Close()
					return errors.New("could not read native Codex organization")
				}
				tRows.Close()

				nativeProjects = has["projects"]
				if has["projects"] {
					pRows, err := conn.QueryContext(ctx, `select id,name,position from projects order by position,id limit 20001`)
					if err != nil {
						return errors.New("could not read native Codex organization")
					}
					count := 0
					for pRows.Next() {
						var id, name sql.NullString
						var pos sql.NullInt64
						if err := pRows.Scan(&id, &name, &pos); err != nil {
							pRows.Close()
							return errors.New("could not read native Codex organization")
						}
						count++
						if count > organizationRowLimit {
							pRows.Close()
							return errors.New("too many native Codex projects")
						}
						if !organizationID(id.String) {
							continue
						}
						gid := "codex:project:" + id.String
						nativeGroups[gid] = true
						s.Groups = append(s.Groups, OrganizationGroup{ID: gid, Name: name.String, Kind: "project", Order: int(pos.Int64)})
					}
					if err := pRows.Err(); err != nil {
						pRows.Close()
						return errors.New("could not read native Codex organization")
					}
					pRows.Close()
				}
				if has["project_roots"] {
					rRows, err := conn.QueryContext(ctx, `select project_id,path from project_roots order by project_id,position limit 20001`)
					if err != nil {
						return errors.New("could not read native Codex organization")
					}
					byGroup := map[string][]string{}
					count := 0
					for rRows.Next() {
						var projectID, rootPath sql.NullString
						if err := rRows.Scan(&projectID, &rootPath); err != nil {
							rRows.Close()
							return errors.New("could not read native Codex organization")
						}
						count++
						if count > organizationRowLimit {
							rRows.Close()
							return errors.New("too many native Codex project roots")
						}
						if rootPath.String != "" && len(rootPath.String) < 32768 {
							gid := "codex:project:" + projectID.String
							byGroup[gid] = append(byGroup[gid], rootPath.String)
						}
					}
					if err := rRows.Err(); err != nil {
						rRows.Close()
						return errors.New("could not read native Codex organization")
					}
					rRows.Close()
					for i := range s.Groups {
						s.Groups[i].Roots = byGroup[s.Groups[i].ID]
					}
				}
				if has["thread_sections"] {
					sRows, err := conn.QueryContext(ctx, `select id,name from thread_sections order by id limit 20001`)
					if err != nil {
						return errors.New("could not read native Codex organization")
					}
					count := 0
					for sRows.Next() {
						var id, name sql.NullString
						if err := sRows.Scan(&id, &name); err != nil {
							sRows.Close()
							return errors.New("could not read native Codex organization")
						}
						count++
						if count > organizationRowLimit {
							sRows.Close()
							return errors.New("too many native Codex sections")
						}
						if organizationID(id.String) {
							gid := "codex:section:" + id.String
							nativeGroups[gid] = true
							s.Groups = append(s.Groups, OrganizationGroup{ID: gid, Name: name.String, Kind: "group", Order: count - 1})
						}
					}
					if err := sRows.Err(); err != nil {
						sRows.Close()
						return errors.New("could not read native Codex organization")
					}
					sRows.Close()
				}
				if has["threads"] && len(known) > 0 {
					if len(known) > organizationRowLimit {
						return errors.New("too many indexed Codex sessions")
					}
					nativeThreads = true
					cRows, err := conn.QueryContext(ctx, `select name from pragma_table_info('threads')`)
					if err != nil {
						return errors.New("could not read native Codex organization")
					}
					cols := map[string]bool{}
					for cRows.Next() {
						var name sql.NullString
						if err := cRows.Scan(&name); err != nil {
							cRows.Close()
							return errors.New("could not read native Codex organization")
						}
						cols[name.String] = true
					}
					if err := cRows.Err(); err != nil {
						cRows.Close()
						return errors.New("could not read native Codex organization")
					}
					cRows.Close()

					col := func(name, fallback string) string {
						if cols[name] {
							return name
						}
						return fallback
					}
					title := []string{}
					for _, c := range []string{"name", "title"} {
						if cols[c] {
							title = append(title, "nullif("+c+",'')")
						}
					}
					title = append(title, "''")
					selects := []string{
						"id",
						"coalesce(" + strings.Join(title, ",") + ") as display_title",
						col("project_id", "''") + " as project_id",
						col("thread_section_id", "''") + " as section_id",
						col("section_position", "0") + " as position",
						col("archived", "0") + " as archived",
						col("source", "''") + " as source",
						col("thread_source", "''") + " as thread_source",
					}
					// SQLite coalesce requires at least two arguments on older schemas.
					if len(title) == 1 {
						selects[1] = "'' as display_title"
					}
					query := "select " + strings.Join(selects, ",") + " from threads"
					thRows, err := conn.QueryContext(ctx, query)
					if err != nil {
						return errors.New("could not read native Codex organization")
					}
					var threads []codexOrganizationThread
					for thRows.Next() {
						var id, displayTitle, projectID, sectionID, sourceRaw, kindRaw sql.NullString
						var pos, archived sql.NullInt64
						if err := thRows.Scan(&id, &displayTitle, &projectID, &sectionID, &pos, &archived, &sourceRaw, &kindRaw); err != nil {
							thRows.Close()
							return errors.New("could not read native Codex organization")
						}
						if !known[id.String] {
							continue
						}
						t := codexOrganizationThread{
							ID:       id.String,
							Title:    displayTitle.String,
							Project:  projectID.String,
							Section:  sectionID.String,
							Position: int(pos.Int64),
							Archived: int(archived.Int64),
							Source:   sourceRaw.String,
							Kind:     kindRaw.String,
						}
						threads = append(threads, t)
						p := SessionPlacement{DisplayTitle: t.Title, Archived: t.Archived != 0, Position: t.Position}
						project, section := "codex:project:"+t.Project, "codex:section:"+t.Section
						if !p.Archived && nativeGroups[project] {
							p.ProjectID = project
							p.GroupIDs = append(p.GroupIDs, project)
						}
						if !p.Archived && nativeGroups[section] {
							p.GroupIDs = append(p.GroupIDs, section)
						}
						var source struct {
							Fork     string `json:"forked_from_id"`
							Subagent struct {
								Spawn struct {
									Parent string `json:"parent_thread_id"`
								} `json:"thread_spawn"`
							} `json:"subagent"`
						}
						if t.Source != "" && t.Source[0] == '{' && json.Unmarshal([]byte(t.Source), &source) == nil {
							if source.Fork != "" {
								p.ParentID, p.Relation = source.Fork, "fork"
							} else if source.Subagent.Spawn.Parent != "" {
								p.ParentID, p.Relation = source.Subagent.Spawn.Parent, "subagent"
							}
						}
						s.Placements[t.ID] = p
					}
					if err := thRows.Err(); err != nil {
						thRows.Close()
						return errors.New("could not read native Codex organization")
					}
					thRows.Close()

					if has["thread_spawn_edges"] {
						eRows, err := conn.QueryContext(ctx, `select parent_thread_id,child_thread_id from thread_spawn_edges`)
						if err != nil {
							return errors.New("could not read native Codex organization")
						}
						parents := map[string]string{}
						ambiguous := map[string]bool{}
						edgeCount := 0
						for eRows.Next() {
							var parent, child sql.NullString
							if err := eRows.Scan(&parent, &child); err != nil {
								eRows.Close()
								return errors.New("could not read native Codex organization")
							}
							if !known[child.String] {
								continue
							}
							edgeCount++
							if edgeCount > organizationRowLimit {
								eRows.Close()
								return errors.New("too many Codex parent relations")
							}
							if old := parents[child.String]; old != "" && old != parent.String {
								ambiguous[child.String] = true
							}
							parents[child.String] = parent.String
						}
						if err := eRows.Err(); err != nil {
							eRows.Close()
							return errors.New("could not read native Codex organization")
						}
						eRows.Close()

						kinds := map[string]string{}
						sources := map[string]string{}
						for _, t := range threads {
							kinds[t.ID] = t.Kind
							sources[t.ID] = t.Source
						}
						for id, parent := range parents {
							p, ok := s.Placements[id]
							if !ok || p.Relation == "fork" {
								continue
							}
							if ambiguous[id] {
								p.ParentID, p.Relation = "", ""
							} else {
								isSubagent := p.Relation == "subagent"
								p.ParentID, p.Relation = parent, "delegated"
								if isSubagent || kinds[id] == "subagent" || kinds[id] == "guardian_review" || !codexFullChild(ThreadInfo{Kind: kinds[id], Source: sources[id]}) {
									p.Relation = "subagent"
								}
							}
							s.Placements[id] = p
						}
					}
				}
				return nil
			})
			if err != nil {
				return s, err
			}
		} else if !os.IsNotExist(err) {
			return s, fmt.Errorf("inspect Codex organization: %w", err)
		}
	}
	if !nativeProjects {
		eligible := known
		if nativeThreads {
			eligible = make(map[string]bool, len(s.Placements))
			for id := range s.Placements {
				eligible[id] = true
			}
		}
		if err := loadLegacyCodexProjects(legacy, eligible, &s); err != nil {
			return s, err
		}
	} else if err := loadCodexMigratingAssignments(legacy, db, known, &s); err != nil {
		return s, err
	}
	return s, nil
}

// Project definitions can migrate before membership. The native desktop keeps
// explicit pending assignments and their old-to-new ID map during that phase.
func loadCodexMigratingAssignments(path, db string, known map[string]bool, s *OrganizationSnapshot) error {
	data, err := organizationReadFile(path, organizationFileLimit)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return err
	}
	var state struct {
		Mappings  map[string]map[string]string `json:"app-server-project-id-by-legacy-project-id-by-host"`
		Migration map[string]struct {
			AssignmentsDone *bool `json:"threadAssignmentsMigrated"`
		} `json:"app-server-projects-migration-by-host"`
		Assignments map[string]struct {
			Kind string `json:"projectKind"`
			ID   string `json:"projectId"`
		} `json:"thread-project-assignments"`
		Hosts map[string]string `json:"thread-project-membership-host-ids"`
	}
	if json.Unmarshal(data, &state) != nil {
		return errors.New("invalid Codex project migration metadata")
	}
	host := "local:" + filepath.Clean(filepath.Dir(db))
	migration, ok := state.Migration[host]
	if !ok || migration.AssignmentsDone == nil || *migration.AssignmentsDone {
		return nil
	}
	groups := map[string]bool{}
	for _, group := range s.Groups {
		groups[group.ID] = true
	}
	for id, a := range state.Assignments {
		if !known[id] || a.Kind != "local" || (state.Hosts[id] != "" && state.Hosts[id] != "local") {
			continue
		}
		p, exists := s.Placements[id]
		if !exists || p.Archived || p.ProjectID != "" {
			continue
		}
		mapped := state.Mappings[host][a.ID]
		gid := "codex:project:" + mapped
		if mapped == "" || !groups[gid] {
			continue
		}
		p.ProjectID = gid
		p.GroupIDs = append(p.GroupIDs, gid)
		s.Placements[id] = p
	}
	return nil
}

func loadLegacyCodexProjects(path string, known map[string]bool, s *OrganizationSnapshot) error {
	b, err := organizationReadFile(path, organizationFileLimit)
	if os.IsNotExist(err) {
		return nil
	}
	if err != nil {
		return err
	}
	var state struct {
		Projects map[string]struct {
			ID, Name string
			Roots    []string `json:"rootPaths"`
		} `json:"local-projects"`
		Assignments map[string]struct {
			Kind string `json:"projectKind"`
			ID   string `json:"projectId"`
		} `json:"thread-project-assignments"`
		Order []string `json:"project-order"`
	}
	if json.Unmarshal(b, &state) != nil {
		return errors.New("invalid legacy Codex project metadata")
	}
	if len(state.Projects) > organizationRowLimit || len(state.Assignments) > organizationRowLimit || len(state.Order) > organizationRowLimit {
		return errors.New("legacy Codex project metadata exceeds its row limit")
	}
	positions := map[string]int{}
	for i, id := range state.Order {
		positions[id] = i
	}
	groups := map[string]bool{}
	for key, p := range state.Projects {
		if p.ID != key || !organizationID(p.ID) || len(p.Roots) > 1000 {
			continue
		}
		id := "codex:project:" + p.ID
		groups[id] = true
		s.Groups = append(s.Groups, OrganizationGroup{ID: id, Name: p.Name, Kind: "project", Order: positions[key], Roots: p.Roots})
	}
	for id, a := range state.Assignments {
		if !known[id] || a.Kind != "local" {
			continue
		}
		gid := "codex:project:" + a.ID
		if !groups[gid] {
			continue
		}
		p := s.Placements[id]
		if p.Archived {
			continue
		}
		p.ProjectID = gid
		p.GroupIDs = append(p.GroupIDs, gid)
		s.Placements[id] = p
	}
	return nil
}
