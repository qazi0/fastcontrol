//go:build windows

package main

func releaseCodexWriterLock(id string, ownPID int) (bool, error) {
	return false, nil
}
