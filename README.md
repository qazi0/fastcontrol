# FastControl

Control your Codex, Claude Code, Antigravity, and Grok sessions, stream your Mac or Windows desktop, and control your Android phone from your Mac. Connections run directly over LAN or Tailscale with no cloud relay and 0% idle CPU.

## What You Can Do

- **Manage Coding Agents Across Machines:** Browse projects and chats for Codex, Claude Code, Antigravity, and Grok. Send prompts, stop tasks, answer questions, approve tool calls, follow subagents and swarms, attach images or files, and check subscription limits and local token costs.
- **Stream Mac And Windows Desktops (60 To 120+ FPS):** View your full display (including native Retina) or a single window from Android or another Mac with hardware video encoding, synchronized audio, automatic host speaker muting, clipboard sync, and mouse, touch, or keyboard control.
- **Control Your Android Phone From Mac:** Open your phone in a floating desktop window with Back, Home, Recents, and Screen Off controls, wake and unlock it remotely, and sync clipboards. One-time USB Turbo setup removes screen-cast popups and runs at up to 90 to 120 FPS; Pure App Mode also works without USB.
- **Dictate Locally:** Transcribe voice messages on-device with Parakeet on Apple Neural Engine, Whisper on macOS, Windows, and Linux, or Android speech recognition.
- **Give AI Agents Native Desktop Control:** Let agents take screenshots, read macOS and Windows accessibility trees, run native OS OCR (Apple Vision and Windows OCR), and click or type through `fastcontrol gui` or the built-in `fastcontrol mcp` server.

## Quick Install

Download prebuilt installers and APKs from the [latest GitHub release](https://github.com/qazi0/fastcontrol/releases/latest).

### macOS (Apple Silicon, macOS 14+)

**Desktop App (Recommended):** Download `FastControl_macOS_arm64.dmg`, drag `FastControl.app` to Applications, and launch it. First launch sets up the background service, guides you through Screen Recording and Accessibility permissions, and shows a pairing QR code. If Gatekeeper blocks first launch, open **System Settings > Privacy & Security** and click **Open Anyway**.

**CLI Installer:**

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

Pass `--skip-speech` (`| bash -s -- --skip-speech`) to skip the local Whisper download. After granting **Screen & System Audio Recording** and **Accessibility** to `/Applications/FastControl.app`, restart the service:

```sh
launchctl kickstart -k "gui/$(id -u)/com.fastcontrol"
```

### Windows (Windows 10/11 64-Bit)

Run in an Administrator PowerShell (adds TCP `8787` and UDP `47910` firewall rules and registers the interactive login task so clicks work over admin windows):

```powershell
irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
```

Set `$env:FASTCONTROL_SKIP_SPEECH = '1'` first to skip the Whisper download. Keep Windows logged in and unlocked for DXGI screen streaming.

### Linux (ARM64 / x86_64, glibc 2.35+)

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

Manage the user service with `systemctl --user restart fastcontrol` (or `stop`). On headless machines, run `loginctl enable-linger "$USER"` and install `ffmpeg` for compressed voice uploads.

### Android (Android 8+)

1. Install `fastcontrol_android_v<VERSION>.apk` from the [latest GitHub release](https://github.com/qazi0/fastcontrol/releases/latest). Future updates can be checked inside the app under **Computers > Check For Updates**.
2. Open **Computers > Add Computer** and scan the QR code shown by your computer (run `~/.fastcontrol/fastcontrol -pair` on macOS/Linux or `& "$env:USERPROFILE\.fastcontrol\fastcontrol.exe" -pair` on Windows to display it again).
3. **To control this phone from your Mac:** enable **Settings > Host Mode > Allow Control From Mac** and scan the phone's QR code in the Mac app. For zero-popup Turbo Mode (90 to 120 FPS, remote wake/unlock, and Screen Off), connect USB once and run:

```sh
./scripts/setup-android-host.sh
```

To turn Host Mode off and stop all host activity, tap **Stop** on the persistent FastControl notification or toggle Host Mode off in Settings.

### Install With An AI Agent

Paste this prompt into Claude Code, Codex, Antigravity, or Cursor on the machine you want to set up:

```text
Install and verify FastControl on this machine:

1. Run the official installer for my OS:
   - macOS / Linux: curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
   - Windows (PowerShell): irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
2. Verify `GET http://127.0.0.1:8787/api/control-panel` with Bearer auth (never print my raw token) and check `screen.available`, `screen.permissions`, and `speech.available`.
3. On macOS, if Screen Recording or Accessibility is false, guide me to enable `/Applications/FastControl.app` in System Settings > Privacy & Security, then restart with `launchctl kickstart -k gui/$(id -u)/com.fastcontrol` and re-verify.
4. On Windows, confirm firewall rules for TCP 8787 and UDP 47910 and that the scheduled task runs in Session 1.
5. Give me the latest Android APK link (https://github.com/qazi0/fastcontrol/releases/latest) and run `fastcontrol -pair` so I can scan the QR code.
```

## Desktop Automation For AI Agents (CLI And MCP)

The desktop server includes a dormant automation plane (`0%` idle CPU) backed by macOS Accessibility + Apple Vision OCR and Windows UI Automation + Windows OCR, with automatic password redaction.

**CLI Examples:**

```sh
fastcontrol gui targets
fastcontrol gui observe --target <host> --som --grid --cursor --ocr-fallback --out frame.jpg
fastcontrol gui ocr --target <host> --accurate
fastcontrol gui click --target <host> --text "Save" --settle 150 --return-ax
fastcontrol gui wait --target <host> --ocr-appear "Done" --timeout 5000
```

**Register The MCP Server (`fastcontrol mcp`, 9 Tools):**

- **Claude Code:** `claude mcp add fastcontrol -- fastcontrol mcp`
- **Codex (`~/.codex/config.toml`):**

```toml
[mcp_servers.fastcontrol]
command = "fastcontrol"
args = ["mcp"]
```

- **Antigravity (`mcp_config.json`):**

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

## Optional Add-Ons (macOS)

- **Parakeet Apple Neural Engine Dictation:** Faster than Whisper on Apple Silicon with no GPU contention. Download the CoreML bundle and verify with `~/.fastcontrol/fastcontrol -speech-status`:

```sh
uvx --from huggingface_hub hf download FluidInference/parakeet-tdt-0.6b-v3-coreml \
  --include "Encoder.mlmodelc/**" --include "Preprocessor.mlmodelc/**" \
  --include "Decoder.mlmodelc/**" --include "JointDecisionv3.mlmodelc/**" \
  --include "parakeet_v3_vocab.json" --include "config.json" \
  --local-dir "$HOME/.fastcontrol/models/parakeet-ultra"
```

- **Freefall Voice Actions:** Connects Live Screen Voice Call on Android to [Freefall](https://github.com/walidboulanouar/freefall) on macOS:

```sh
git clone https://github.com/walidboulanouar/freefall "$HOME/.fastcontrol/freefall"
cd "$HOME/.fastcontrol/freefall" && make brain-only
```

Configure `~/.config/freefall/config.toml`, then restart FastControl.

## Networking, Security, And Recovery

- **Direct Connections:** Devices auto-discover on the same Wi-Fi/LAN via mDNS. Outside your LAN, install Tailscale on both devices (no cloud relay server).
- **Encryption:** Control traffic on TCP `8787` uses TLS with public-key pinning (loopback `127.0.0.1:8787` stays HTTP for local tools and SSH tunnels). Live Screen UDP traffic on port `47910` uses Noise IK (`X25519` + `Ed25519` + `ChaCha20-Poly1305`). Keep `~/.fastcontrol/tls/key.pem` backed up so you do not have to re-pair.
- **Browser Access Over SSH:** If a browser blocks LAN self-signed certificates, run `ssh -N -L 127.0.0.1:8789:127.0.0.1:8787 you@other-computer` and open `http://127.0.0.1:8789/`.
- **Remote Mac Recovery:** Run `bash "$HOME/.fastcontrol/repair.command"` locally, or configure `~/.fastcontrol/recovery-peers.json` (`chmod 600`) on a helper Mac to restart an offline Mac over key-based SSH from **Computers > Connection**.

## Build From Source

### macOS And Linux

Install CMake 3.20+, OpenSSL 3, SQLite 3, zlib, Python 3, and Node.js (`brew install cmake openssl@3` on macOS; `sudo apt-get install build-essential cmake libssl-dev libsqlite3-dev zlib1g-dev python3 nodejs` on Ubuntu/Debian), then run:

```sh
git clone https://github.com/qazi0/fastcontrol.git
cd fastcontrol
make test && make
./fastcontrol -no-qr
```

Useful targets: `make install`, `make uninstall`, `make android`, `make android-release`, `make package`.

### Windows

Requires Visual Studio 2022 (C++ tools + Windows SDK), CMake 3.20+, `clang-cl`, Ninja, Python 3, and Git:

```powershell
.\scripts\setup-win-deps.ps1
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl `
  -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DFC_WIN_DEPS_DIR=C:/fc-deps
cmake --build build-rel --target fastcontrol test_core test_session_sync test_screen_win
.\scripts\build-windows.ps1 -Architecture amd64
```

### Android Release Signing

Create `android/signing.properties` locally (kept out of Git):

```properties
storeFile=/absolute/path/to/release.jks
storePassword=YOUR_PASSWORD
keyAlias=fastcontrol
keyPassword=YOUR_PASSWORD
```

Third-party licenses live in `licenses/`.
