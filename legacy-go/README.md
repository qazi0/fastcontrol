# Legacy Go Relay Fallback

This directory preserves the v0.2.35 Go implementation as an in-tree fallback and continues to power Windows packaging (`scripts/build-windows.ps1`) until the C17 relay has a native Win32 port.

The primary server on macOS and Linux is the C17 relay at the repository root (`include/`, `src/`, `CMakeLists.txt`).

## Building And Testing

From the repository root (keeps `web/` as a single source of truth without committing duplicates):

```sh
make legacy-go       # Copies web/ into legacy-go/web and builds legacy-go/fastcontrol
make legacy-go-test  # Runs go vet and go test inside legacy-go/
```
