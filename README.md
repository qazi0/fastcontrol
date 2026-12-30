# fastcontrol

Control your Codex, Claude Code, Antigravity, and Grok sessions and stream your desktop at 60 to 144 FPS from Android or a browser. fastcontrol connects directly to your computer over LAN or Tailscale with zero cloud relay and 0.0% idle CPU.

## Features

- Browse projects and chats across multiple computers. Send messages, stop tasks, answer questions, and approve tool requests.
- Follow Codex and Claude subagent transcripts, Claude workflow workers, background command output, and Antigravity swarms (`Overview`, `Board`, `Members`, `Graph`, colored `@handles`, `#seq` jump links, and live `@member` steering).
- Stream your full desktop or a single cropped window at 60 to 144 FPS over authenticated UDP (`47910`) with synchronized remote audio and automatic host speaker silencing: ScreenCaptureKit and VideoToolbox HEVC/H.264 on macOS, DXGI Desktop Duplication and zero-copy NVENC (with Media Foundation hardware fallback) on Windows, and async `MediaCodec` on Android.
- Observe and automate macOS and Windows desktops from AI agents via the dormant `/api/gui/*` HTTP plane, native OS OCR (Apple Vision and `Windows.Media.Ocr`), the `fastcontrol gui` CLI, and the built-in `fastcontrol mcp` JSON-RPC 2.0 stdio server with zero idle overhead.
- Control mouse (trackpad, drag, or direct touch), keyboard, window focus, and clipboard sync directly from Android, with Live Screen preserved across app switches and Recents.
- Check subscription usage limits, reset times, local token counts, and estimated API costs for today and the last 30 days.
- Dictate voice messages transcribed locally via Whisper Base Q5 (`56.94 MiB`), Apple Neural Engine Parakeet v3 (`parakeet-ane` on macOS), or on-device Android speech. On macOS, optional Freefall integration runs voice-driven desktop tasks.
- Attach images, PDFs, and local files to chats, view images full-screen, play generated audio, read local Markdown files, and receive notifications when tasks finish or need attention.

## GUI Automation, Native OCR, And MCP Server (v0.7.0)

FastControl v0.7.0 embeds a dormant-by-default desktop observation and automation stack inside the single native C17 binary (0.0% idle CPU, zero UDP stream startup):

- **HTTP API (`/api/gui/*`)**: `GET /api/gui/{status,displays,windows,screenshot,ax,ocr,inspect}` and `POST /api/gui/{observe,act,wait}` behind Bearer auth. Supports dual `host` / `image` / `norm` coordinate transforms (Retina 2x, Windows Per-Monitor V2 DPI, negative multi-monitor origins), Set-Of-Mark (SoM) numbered badges, coordinate ruler grids, cursor crosshair overlays, `ETag` / `If-None-Match` (`304 Not Modified`), 8-slot 120 s LRU snapshot refs with `409 Conflict` stale-ref and modal-blocked guards, compound `act + wait + verify`, and fail-closed password redaction (`[REDACTED]`).
- **Native Zero-Dependency OS OCR**: Apple `Vision.framework` on macOS and inbox WinRT `Windows.Media.Ocr` on Windows power `GET /api/gui/ocr`, `observe` `ocrFallback` (when AX returns `<= 3` interactive controls), visual `--text` / `"text"` click targeting (AX match first, OCR fallback), and `wait` `ocrAppear`, failing closed with HTTP `403` on password and security applications.
- **Native CLI (`fastcontrol gui`)**: Zero-config discovery across local and saved paired hosts with strict OpenSSL SPKI SHA-256 pinning:

```sh
fastcontrol gui targets
fastcontrol gui status --target <host>
fastcontrol gui observe --target <host> --som --grid --cursor --ocr-fallback --out frame.jpg
fastcontrol gui ocr --target <host> --accurate
fastcontrol gui click --target <host> --text "Save" --settle 150 --return-ax
fastcontrol gui wait --target <host> --ocr-appear "Done" --timeout 5000
```

- **Native MCP Stdio Server (`fastcontrol mcp`)**: Exposes 9 tools (`gui_targets`, `gui_windows`, `gui_observe`, `gui_screenshot`, `gui_ax_tree`, `gui_ocr`, `gui_act`, `gui_wait`, `gui_inspect_point`) over newline-delimited JSON-RPC 2.0 (`2025-06-18` with fallback to `2025-03-26` / `2024-11-05`) with strict SPKI pinning and multimodal image responses.

### MCP Client Registration

- **Claude Code**:

```sh
claude mcp add fastcontrol -- fastcontrol mcp
```

- **Codex (`~/.codex/config.toml`)**:

```toml
[mcp_servers.fastcontrol]
command = "fastcontrol"
args = ["mcp"]
```

- **Antigravity (`mcp_config.json`)**:

```json
{
  "mcpServers": {
    "fastcontrol": {
      "command": "fastcontrol",
      "args": ["mcp"]
    }
  }
}
```

### Other v0.7.0 Fixes

- **Remote Audio And Host Speaker Silencing**: Decoupled macOS ScreenCaptureKit audio from VideoToolbox encoding, added `seq`-ordered adaptive jitter buffering with smooth fade/PLC in the macOS viewer, upgraded Windows WASAPI loopback to native `GetMixFormat` + 48 kHz resampling + silent render keepalive, and added crash-safe host speaker silencing (CoreAudio mute-and-restore on macOS, `IPolicyConfig` virtual-sink routing such as VB-Audio Virtual Cable with `audio_restore.txt` recovery on Windows).
- **Windows XAML Pointer Drag Fix**: Fixed synthesized mouse movement and dragging on WinUI/XAML/UWP controls and scrollbars.
- **macOS `-600` Reopen Fix**: Added an accessory `NSApplication` daemon runloop (`host_run_daemon_loop`) so opening `FastControl.app` from Finder, Dock, or Spotlight reliably launches or activates the desktop window after GUI API calls without leaking daemon sockets.
- **Android Live Screen Fixes**: Fixed soft keyboard input, Delete/Backspace handling, and voice dictation microphone spinner state in Live Screen.

## Install With An AI Agent

Copy this prompt into Claude Code, Codex, Antigravity, or Cursor on the computer you want to control. The agent handles installation, local speech setup, permissions, firewall rules, optional macOS Parakeet ANE and Freefall setup, verification, and prints the pairing QR.

```text
Install and configure fastcontrol on this computer, then verify everything works end-to-end:

1. Detect my OS and architecture, and check which coding agents are installed (Codex, Claude Code, Antigravity, Grok).
2. Run the official installer:
   - macOS (Apple Silicon, macOS 14.0+) or Linux (ARM64/x86_64, glibc 2.35+):
     curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
   - Windows (Windows 10/11 64-bit, PowerShell; prefer an Administrator shell so firewall rules and interactive Session 1 permissions configure automatically):
     irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
   (If installing from a local checkout instead of a GitHub release, build from source following README.md.)
3. Verify the local relay is running and authenticated without printing my raw token:
   - Check `http://127.0.0.1:8787/auth?t=<token>` returns HTTP 204.
   - Check `GET http://127.0.0.1:8787/api/control-panel` with `Authorization: Bearer <token>` and report `screen.available`, `screen.permissions`, `speech.available`, `speech.engine`, and `capabilities`.
4. Platform setup:
   - macOS:
     a. Confirm `/Applications/FastControl.app` (or `~/Applications/FastControl.app`), `~/.fastcontrol/fastcontrol`, `~/.fastcontrol/parakeet-ane`, `~/.fastcontrol/freefall_bridge.py`, and `~/.fastcontrol/speech/whisper-cli` exist.
     b. If `screen.permissions.screenRecording` or `screen.permissions.accessibility` is false, tell me to open System Settings > Privacy & Security > Screen & System Audio Recording and Accessibility, click `+`, and select FastControl (`/Applications/FastControl.app`), wait for me to toggle both on, restart with `launchctl kickstart -k gui/$(id -u)/com.fastcontrol`, and re-verify both are true.
     c. Ask if I also want Parakeet Ultra ANE (fast Apple Neural Engine dictation) and/or Freefall (voice-driven Mac desktop actions).
        - For Parakeet Ultra ANE: download `Encoder.mlmodelc/**`, `Preprocessor.mlmodelc/**`, `Decoder.mlmodelc/**`, `JointDecisionv3.mlmodelc/**`, `parakeet_v3_vocab.json`, and `config.json` from `FluidInference/parakeet-tdt-0.6b-v3-coreml` into `~/.fastcontrol/models/parakeet-ultra` using `uvx --from huggingface_hub hf download`, then confirm `~/.fastcontrol/fastcontrol -speech-status` reports `parakeet-ane`.
        - For Freefall: clone `https://github.com/walidboulanouar/freefall` into `~/.fastcontrol/freefall`, run `make brain-only` so `~/.fastcontrol/freefall/.venv/bin/python` exists, help me configure `~/.config/freefall/config.toml` with my provider, restart fastcontrol, and confirm `/api/control-panel` reports `capabilities.freefall: true`.
   - Windows:
     a. Confirm inbound Windows Firewall rules allow TCP 8787 and UDP 47910 for `%USERPROFILE%\.fastcontrol\fastcontrol.exe`. Add them if running as Administrator, or give me the two `New-NetFirewallRule` commands.
     b. Confirm the `fastcontrol` Scheduled Task is running in interactive Session 1 (`SessionId > 0`) and `fastcontrol.exe -speech-status` reports `available: true`.
   - Linux:
     a. Confirm `systemctl --user is-active fastcontrol` is active (or check `~/.fastcontrol/relay.log`), check whether `ffmpeg` is installed for compressed voice uploads, and enable `loginctl enable-linger "$USER"` if this machine runs headless.
5. Finish by giving me the Android APK link (`https://github.com/qazi0/fastcontrol/releases/latest`) and running `~/.fastcontrol/fastcontrol -pair` (macOS/Linux) or `& "$env:USERPROFILE\.fastcontrol\fastcontrol.exe" -pair` (Windows) so I can scan the QR code from my phone. Never print the raw token string.
```

## Install On macOS

Requires Apple Silicon and macOS 14.0 (Sonoma) or newer. Install and sign in to Codex, Claude Code, Antigravity, or Grok, then choose either installer:

### Desktop App Installer (DMG)

Download `FastControl_macOS_arm64.dmg` from the [latest GitHub release](https://github.com/qazi0/fastcontrol/releases/latest), drag **FastControl.app** to **Applications**, and open **FastControl** for guided background service setup, macOS permission prompts, and QR phone pairing.

If macOS Gatekeeper blocks the first launch before Apple Developer ID notarization is enabled, open **System Settings > Privacy & Security** and click **Open Anyway** next to FastControl.

### One-Line CLI And Agent Installer

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

The CLI installer downloads and installs `FastControl.app` into `/Applications/FastControl.app` (falling back to `~/Applications/FastControl.app` if `/Applications` is not writable) with zero browser quarantine, symlinks `~/.fastcontrol/fastcontrol`, `parakeet-ane`, and `freefall_bridge.py` into the app bundle, installs Metal `whisper-cli`, verifies the SHA-256 checksum, installs the Whisper Base Q5 model (**59,707,625 bytes / 56.94 MiB**), and registers the `com.fastcontrol` LaunchAgent.

To defer the Whisper download:

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash -s -- --skip-speech
```

For Live Screen streaming and mouse/keyboard control on macOS, grant **Screen & System Audio Recording** and **Accessibility** in **System Settings > Privacy & Security** to **FastControl** (`/Applications/FastControl.app`), then restart the LaunchAgent:

```sh
launchctl kickstart -k "gui/$(id -u)/com.fastcontrol"
```

## Optional Parakeet ANE And Freefall Setup (macOS)

fastcontrol works out of the box with Whisper Base Q5. On Apple Silicon Macs, you can also enable two optional local engines:

### Parakeet Ultra ANE (Apple Neural Engine Dictation)

`parakeet-ane` runs on the Apple Neural Engine with zero GPU contention and automatically takes priority over Whisper when its CoreML model bundle is present. Download only the required CoreML bundles from HuggingFace into `~/.fastcontrol/models/parakeet-ultra`:

```sh
uvx --from huggingface_hub hf download FluidInference/parakeet-tdt-0.6b-v3-coreml \
  --include "Encoder.mlmodelc/**" \
  --include "Preprocessor.mlmodelc/**" \
  --include "Decoder.mlmodelc/**" \
  --include "JointDecisionv3.mlmodelc/**" \
  --include "parakeet_v3_vocab.json" \
  --include "config.json" \
  --local-dir "$HOME/.fastcontrol/models/parakeet-ultra"
```

fastcontrol also reuses an existing `parakeet-ultra` or `parakeet-tdt-0.6b-v3` directory under `~/Library/Application Support/FluidAudio/Models/`. Verify with:

```sh
~/.fastcontrol/fastcontrol -speech-status
```

### Freefall (Voice-Driven Desktop Control)

`freefall_bridge.py` connects Live Screen Voice Call on Android to [Freefall](https://github.com/walidboulanouar/freefall) on macOS. Install Freefall's Python environment into `~/.fastcontrol/freefall`:

```sh
git clone https://github.com/walidboulanouar/freefall "$HOME/.fastcontrol/freefall"
cd "$HOME/.fastcontrol/freefall"
make brain-only
```

Configure your model provider in `~/.config/freefall/config.toml` (see Freefall's README), then restart fastcontrol (`launchctl kickstart -k "gui/$(id -u)/com.fastcontrol"`). fastcontrol automatically checks `$FASTCONTROL_FREEFALL_PYTHON`, `~/.fastcontrol/freefall/.venv/bin/python`, `~/.local/share/freefall/.venv/bin/python`, `~/dev/projects/freefall/.venv/bin/python`, and `freefall` on `PATH`. On hosts without Freefall (including Windows and Linux), the Android and Web UI hide the Voice Call button automatically.

## Install On Windows

Requires 64-bit Windows 10 (19045+) or Windows 11 (x64 or ARM64). Run in PowerShell (using an Administrator PowerShell adds the TCP `8787` and UDP `47910` firewall rules and registers the interactive Session 1 login task with elevated input access so clicks work over Task Manager and admin windows):

```powershell
irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
```

The installer verifies the SHA-256 checksum, installs `fastcontrol.exe`, `speech\whisper-cli.exe`, the Whisper Base Q5 model, and the `fastcontrol` logon Scheduled Task. To skip the speech model download, set `$env:FASTCONTROL_SKIP_SPEECH = '1'` before running it.

The native C17 Windows build links OpenSSL 3, zlib, and SQLite 3 statically with `/MT` (zero non-OS DLLs) and streams your desktop at 60 to 144 FPS using DXGI Desktop Duplication and zero-copy NVIDIA NVENC (with automatic Windows Media Foundation hardware fallback on AMD and Intel GPUs). Windows must stay logged in and unlocked on the active console session (`Session 1`) for DXGI screen capture.

## Install On Linux

Supports ARM64 and x86_64 Linux with glibc 2.35 or newer (Ubuntu 22.04+). Install Codex CLI or Claude Code and sign in, then run:

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

The installer verifies the checksum, sets up Whisper transcription, and starts a `systemd --user` service (falling back to a background process when no user service manager is active). Use `--skip-speech` to defer the 56.94 MiB model download, and install `ffmpeg` for compressed voice uploads.

Manage the service with `systemctl --user restart fastcontrol` or `systemctl --user stop fastcontrol`. For headless servers that must stay online after logout, run `loginctl enable-linger "$USER"`.

## Install The Android App

Download the versioned APK (`fastcontrol_android_v<VERSION>.apk`) from the [latest GitHub release](https://github.com/qazi0/fastcontrol/releases/latest). Android 8 or newer is required.

After the first install, the app checks GitHub releases for updates (also available under **Computers > Check For Updates**).

The installer displays a pairing QR in the terminal. Scan it from **Computers > Add Computer** inside the Android app, then tap the top-bar **Screen** icon on any macOS or Windows host to open Live Screen. To show the QR again:

- **macOS / Linux:** `~/.fastcontrol/fastcontrol -pair` (or open **fastcontrol Pair.command** in `~/Applications` on macOS)
- **Windows:** `& "$env:USERPROFILE\.fastcontrol\fastcontrol.exe" -pair`

The relay listens on TCP port `8787` (HTTPS/WSS, HTTP on loopback) and UDP port `47910` (encrypted Live Screen streaming). Use Tailscale to connect outside your LAN.

## Remote Recovery

If a computer goes offline, open **Computers > Connection** for its status and retry control. On macOS, open **fastcontrol Recovery.command** in `~/Applications` or run `bash "$HOME/.fastcontrol/repair.command"` (`--check` inspects without restarting).

You can also restart an offline Mac remotely through another online Mac over SSH via **Computers > Connection > Restart Via [helper computer]**. On the helper Mac, create `~/.fastcontrol/recovery-peers.json` (`chmod 600`):

```json
[
  {
    "id": "other-mac",
    "name": "Other Mac",
    "urls": ["http://100.64.0.2:8787", "http://192.168.1.20:8787"],
    "user": "youruser",
    "hosts": ["100.64.0.2", "192.168.1.20"],
    "hostKeyAlias": "100.64.0.2"
  }
]
```

Set up key-based SSH and verify the target host key first, then restart the helper relay. The helper runs only the installed recovery script and never accepts shell commands or SSH options from the phone.

## Encrypted Connections

The installer enables TLS for LAN and Tailscale connections (`-tls`). Pairing pins the host's public key, certificate dates, and address; secure pairings never downgrade to HTTP. Keep `~/.fastcontrol/tls/key.pem` private and backed up (replacing it requires pairing devices again; renewal keeps the key). Loopback (`127.0.0.1:8787`) remains HTTP for local tools and SSH tunnels.

Live Screen UDP traffic (`47910`) uses Noise IK authenticated encryption (`X25519` + `Ed25519` + `ChaCha20-Poly1305`) bootstrapped over the authenticated HTTPS pairing session.

## Use From Another Computer

Open the computer's relay address in a browser and pair with its token. If a browser blocks LAN addresses or self-signed certificates, forward loopback over SSH:

```sh
ssh -N -L 127.0.0.1:8789:127.0.0.1:8787 you@other-computer
```

Then open `http://127.0.0.1:8789/` and pair with the target computer's token.

## Usage And Speech

Subscription quotas come from the accounts signed in on the selected computer. Local token counts and estimated API costs come from that computer's logs.

Voice recordings are transcribed locally on the selected host (`16 kHz` mono AAC on macOS, AAC with FFmpeg or WAV on Linux and Windows, up to `128 MiB` per recording) and returned as an editable draft. When a host has no local speech model installed, Android Live Screen dictation falls back to on-device Android speech recognition and injects UTF-8 text into the active window.

## Build From Source

The primary server on macOS, Windows, and Linux is the native **C17 relay** (`include/`, `src/`, `CMakeLists.txt`).

### macOS And Linux

Prerequisites:
- **macOS:** Xcode Command Line Tools, CMake 3.20+, OpenSSL 3 (`brew install cmake openssl@3`), Python 3, Node.js.
- **Linux (Ubuntu/Debian):** `sudo apt-get install build-essential cmake libssl-dev libsqlite3-dev zlib1g-dev python3 nodejs`.

```sh
git clone https://github.com/qazi0/fastcontrol.git
cd fastcontrol
make test
make
./fastcontrol -no-qr
```

Common targets:

```sh
make install          # Install the C17 relay and start it at login (macOS LaunchAgent / Linux systemd)
make uninstall        # Stop and remove the login service
make android          # Build debug Android APK (Java 17 + Android SDK 36)
make android-release  # Build signed release Android APK
make package          # Build self-contained release archive and SHA-256 checksums
make legacy-go        # Build the archived v0.2.35 Go fallback binary in legacy-go/
make legacy-go-test   # Run go vet and go test inside legacy-go/
```

### Windows (Native C17 + DXGI/NVENC)

Prerequisites: Visual Studio 2022 (C++ tools + Windows 10/11 SDK), CMake 3.20+, `clang-cl`, Ninja, Python 3, Git.

```powershell
# 1. Provision static /MT OpenSSL 3, zlib, and SQLite 3 under C:\fc-deps
.\scripts\setup-win-deps.ps1

# 2. Configure and build fastcontrol.exe (from VS2022 x64 Developer Command Prompt / vcvars64)
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl `
  -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DFC_WIN_DEPS_DIR=C:/fc-deps
cmake --build build-rel --target fastcontrol test_core test_session_sync test_screen_win

# 3. Build self-contained Windows release zip (C17 fastcontrol.exe + whisper-cli.exe + SHA-256)
.\scripts\build-windows.ps1 -Architecture amd64
```

Use `.\scripts\sign-windows.ps1 -Path dist\fastcontrol.exe -PfxPath <cert.pfx>` (with `$env:FC_WIN_SIGN_PFX_PASSWORD`) or `-Thumbprint <sha1>` to Authenticode-sign with an RFC 3161 timestamp. Pass `-LegacyGo` to `scripts\build-windows.ps1` if you need the archived Go build from `legacy-go/`.

### Android Signing

Create `android/signing.properties` locally for signed APKs:

```properties
storeFile=/absolute/path/to/release.jks
storePassword=YOUR_PASSWORD
keyAlias=fastcontrol
keyPassword=YOUR_PASSWORD
```

Keep signing keys, tokens, and recordings out of Git.

[Release downloads](https://github.com/qazi0/fastcontrol/releases) include the relay, speech runtime, and Android APK. Third-party licenses live in `licenses/`.
