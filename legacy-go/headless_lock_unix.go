//go:build !windows

package main

import (
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"
)

// releaseCodexWriterLock finds the external `codex app-server` process holding
// ~/.codex/thread-writer-locks/<id>.lock, sends SIGTERM only to that child
// process (never ChatGPT.app itself or our own HeadlessCodex PID), and waits
// up to 3 seconds for the lock to clear.
func releaseCodexWriterLock(id string, ownPID int) (bool, error) {
	if id == "" || filepath.Base(id) != id || strings.ContainsAny(id, `/\`) {
		return false, nil
	}
	lockPath := filepath.Join(codexHome(), "thread-writer-locks", id+".lock")
	if _, err := os.Stat(lockPath); err != nil {
		return false, nil
	}
	pids := codexLockHolderPIDs(lockPath)
	if len(pids) == 0 {
		return false, nil
	}
	myPID := os.Getpid()
	var signaled []int
	for _, pid := range pids {
		if pid <= 1 || pid == myPID || (ownPID > 0 && pid == ownPID) {
			continue
		}
		if !isExternalCodexProcess(pid) {
			continue
		}
		if err := syscall.Kill(pid, syscall.SIGTERM); err == nil {
			signaled = append(signaled, pid)
		}
	}
	if len(signaled) == 0 {
		return false, nil
	}
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		remaining := codexLockHolderPIDs(lockPath)
		stillHeld := false
		for _, r := range remaining {
			for _, s := range signaled {
				if r == s {
					stillHeld = true
					break
				}
			}
			if stillHeld {
				break
			}
		}
		if !stillHeld {
			return true, nil
		}
		time.Sleep(100 * time.Millisecond)
	}
	return false, fmt.Errorf("timed out waiting for external codex process to release thread lock")
}

func codexLockHolderPIDs(lockPath string) []int {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	lsofBin := "/usr/sbin/lsof"
	if _, err := os.Stat(lsofBin); err != nil {
		lsofBin = "lsof"
	}
	out, err := exec.CommandContext(ctx, lsofBin, "-t", "--", lockPath).Output()
	if err != nil && len(out) == 0 {
		return nil
	}
	var pids []int
	seen := map[int]bool{}
	for _, line := range strings.Fields(string(out)) {
		pid, err := strconv.Atoi(strings.TrimSpace(line))
		if err == nil && pid > 1 && !seen[pid] {
			seen[pid] = true
			pids = append(pids, pid)
		}
	}
	return pids
}

func isExternalCodexProcess(pid int) bool {
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	out, err := exec.CommandContext(ctx, "/bin/ps", "-ww", "-p", strconv.Itoa(pid), "-o", "command=").Output()
	if err != nil {
		return false
	}
	cmd := strings.TrimSpace(string(out))
	if cmd == "" {
		return false
	}
	fields := strings.Fields(cmd)
	if len(fields) == 0 {
		return false
	}
	exe := strings.ToLower(filepath.Base(fields[0]))
	if exe == "codex" || exe == "codex.exe" {
		return true
	}
	lower := strings.ToLower(cmd)
	return strings.Contains(lower, "/codex ") && (strings.Contains(lower, "app-server") || strings.Contains(lower, " exec"))
}
