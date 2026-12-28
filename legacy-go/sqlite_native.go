package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"net/url"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	_ "modernc.org/sqlite"
)

const (
	sqliteQueryTimeout         = 5 * time.Second
	sqliteConnMaxIdleTime      = 20 * time.Second
	sqlitePoolMaxEntries       = 16
	sqliteReadOnlyQuery        = "mode=ro&_pragma=busy_timeout(1500)&_pragma=query_only(1)"
	sqliteImmutableQuery       = "immutable=1&_pragma=query_only(1)"
	sqliteErrCantOpen          = 14
	sqliteErrReadonlyRecovery  = 264  // SQLITE_READONLY_RECOVERY
	sqliteErrReadonlyCantInit  = 1288 // SQLITE_READONLY_CANTINIT
	sqliteErrReadonlyDirectory = 1544 // SQLITE_READONLY_DIRECTORY
	sqliteErrIOErrShmOpen      = 4618 // SQLITE_IOERR_SHMOPEN
	sqliteErrIOErrShmSize      = 4874 // SQLITE_IOERR_SHMSIZE
	sqliteErrIOErrShmLock      = 5130 // SQLITE_IOERR_SHMLOCK
	sqliteErrIOErrShmMap       = 5386 // SQLITE_IOERR_SHMMAP
)

type sqlitePoolKey struct {
	path  string
	query string
}

type sqlitePoolEntry struct {
	db       *sql.DB
	info     os.FileInfo
	lastUsed time.Time
}

var (
	sqlitePoolMu      sync.Mutex
	sqlitePool        = map[sqlitePoolKey]*sqlitePoolEntry{}
	sqliteDisablePool atomic.Bool
)

// sqliteShouldPool reports whether read-only SQLite handles may be kept open
// in sqlitePool across calls. On Windows, open file handles prevent deleting
// or renaming SQLite databases (blocking external apps and TempDir cleanup),
// so handles are closed immediately when withReadOnlySQLite returns.
func sqliteShouldPool() bool {
	return runtime.GOOS != "windows" && !sqliteDisablePool.Load()
}

func getPooledReadOnlySQLite(absolute, query string, info os.FileInfo) (*sql.DB, error) {
	key := sqlitePoolKey{path: absolute, query: query}
	now := time.Now()
	var toClose []*sql.DB

	sqlitePoolMu.Lock()
	if entry, ok := sqlitePool[key]; ok {
		if entry.info != nil && os.SameFile(entry.info, info) {
			entry.lastUsed = now
			db := entry.db
			sqlitePoolMu.Unlock()
			return db, nil
		}
		delete(sqlitePool, key)
		toClose = append(toClose, entry.db)
	}
	sqlitePoolMu.Unlock()

	for _, old := range toClose {
		_ = old.Close()
	}

	db, err := sql.Open("sqlite", sqliteFileURI(absolute, query))
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(1)
	db.SetMaxIdleConns(1)
	db.SetConnMaxIdleTime(sqliteConnMaxIdleTime)

	var evicted []*sql.DB
	sqlitePoolMu.Lock()
	if existing, ok := sqlitePool[key]; ok {
		if existing.info != nil && os.SameFile(existing.info, info) {
			existing.lastUsed = now
			ret := existing.db
			sqlitePoolMu.Unlock()
			_ = db.Close()
			return ret, nil
		}
		evicted = append(evicted, existing.db)
	}
	sqlitePool[key] = &sqlitePoolEntry{db: db, info: info, lastUsed: now}
	for len(sqlitePool) > sqlitePoolMaxEntries {
		var oldestKey sqlitePoolKey
		var oldestTime time.Time
		first := true
		for k, e := range sqlitePool {
			if k == key {
				continue
			}
			if first || e.lastUsed.Before(oldestTime) {
				oldestKey = k
				oldestTime = e.lastUsed
				first = false
			}
		}
		if first {
			break
		}
		evicted = append(evicted, sqlitePool[oldestKey].db)
		delete(sqlitePool, oldestKey)
	}
	sqlitePoolMu.Unlock()

	for _, old := range evicted {
		_ = old.Close()
	}
	return db, nil
}

func evictPooledReadOnlySQLite(absolute, query string, db *sql.DB) {
	key := sqlitePoolKey{path: absolute, query: query}
	var toClose *sql.DB
	sqlitePoolMu.Lock()
	if entry, ok := sqlitePool[key]; ok && (db == nil || entry.db == db) {
		toClose = entry.db
		delete(sqlitePool, key)
	}
	sqlitePoolMu.Unlock()
	if toClose != nil {
		_ = toClose.Close()
	}
}

func sqliteFileURI(absolute, query string) string {
	uriPath := filepath.ToSlash(absolute)
	if !strings.HasPrefix(uriPath, "/") {
		uriPath = "/" + uriPath
	}
	return (&url.URL{Scheme: "file", Path: uriPath}).String() + "?" + query
}

// shouldFallbackImmutable reports whether a mode=ro open or query failed
// because WAL shared-memory files cannot be opened or created (for example,
// inside a read-only directory or sandbox). Explicit write attempts return
// SQLITE_READONLY (8) and do not match.
func shouldFallbackImmutable(err error) bool {
	var coded interface{ Code() int }
	if !errors.As(err, &coded) {
		return false
	}
	code := coded.Code()
	if code&0xff == sqliteErrCantOpen {
		return true
	}
	switch code {
	case sqliteErrReadonlyRecovery,
		sqliteErrReadonlyCantInit,
		sqliteErrReadonlyDirectory,
		sqliteErrIOErrShmOpen,
		sqliteErrIOErrShmSize,
		sqliteErrIOErrShmLock,
		sqliteErrIOErrShmMap:
		return true
	}
	return false
}

// withReadOnlySQLite runs fn against a pooled read-only pure-Go SQLite
// connection for path within a bounded timeout. Idle connections close after
// sqliteConnMaxIdleTime so no file descriptors linger during dormancy.
func withReadOnlySQLite(ctx context.Context, path string, fn func(context.Context, *sql.DB) error) error {
	absolute, err := filepath.Abs(path)
	if err != nil {
		return err
	}
	info, err := os.Stat(absolute)
	if err != nil {
		evictPooledReadOnlySQLite(absolute, sqliteReadOnlyQuery, nil)
		evictPooledReadOnlySQLite(absolute, sqliteImmutableQuery, nil)
		return err
	}
	if ctx == nil {
		ctx = context.Background()
	}
	if _, ok := ctx.Deadline(); !ok {
		var cancel context.CancelFunc
		ctx, cancel = context.WithTimeout(ctx, sqliteQueryTimeout)
		defer cancel()
	}

	run := func(query string) error {
		if !sqliteShouldPool() {
			db, err := sql.Open("sqlite", sqliteFileURI(absolute, query))
			if err != nil {
				return err
			}
			defer db.Close()
			db.SetMaxOpenConns(1)
			return fn(ctx, db)
		}
		db, err := getPooledReadOnlySQLite(absolute, query, info)
		if err != nil {
			return err
		}
		err = fn(ctx, db)
		if err != nil && shouldFallbackImmutable(err) {
			evictPooledReadOnlySQLite(absolute, query, db)
		}
		return err
	}

	err = run(sqliteReadOnlyQuery)
	if err == nil || ctx.Err() != nil || !shouldFallbackImmutable(err) {
		return err
	}
	return run(sqliteImmutableQuery)
}

func sqliteJSON(path, query string) ([]byte, error) {
	var out []byte
	err := withReadOnlySQLite(context.Background(), path, func(ctx context.Context, db *sql.DB) error {
		rows, err := db.QueryContext(ctx, query)
		if err != nil {
			return err
		}
		defer rows.Close()
		names, err := rows.Columns()
		if err != nil {
			return err
		}
		result := make([]map[string]any, 0, 16)
		values := make([]any, len(names))
		targets := make([]any, len(names))
		for i := range values {
			targets[i] = &values[i]
		}
		for rows.Next() {
			if err := rows.Scan(targets...); err != nil {
				return err
			}
			row := make(map[string]any, len(names))
			for i, name := range names {
				if b, ok := values[i].([]byte); ok {
					row[name] = string(b)
				} else {
					row[name] = values[i]
				}
			}
			result = append(result, row)
		}
		if err := rows.Err(); err != nil {
			return err
		}
		out, err = json.Marshal(result)
		return err
	})
	if err != nil {
		return nil, err
	}
	return out, nil
}
