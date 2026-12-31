# FastControl Installation Guide

Detailed install, verification, permission, and add-on steps for humans and AI coding agents.

## Install Commands

- **macOS (Apple Silicon, macOS 14+):**
  - Desktop App: download `FastControl_macOS_arm64.dmg` from https://github.com/qazi0/fastcontrol/releases/latest, drag `FastControl.app` to `/Applications`, and open it. If Gatekeeper prompts on first launch, open **System Settings > Privacy & Security** and click **Open Anyway**.
  - CLI Installer:
    ```sh
    curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
    ```
    Pass `-s -- --skip-speech` to defer the Whisper model download.
- **Windows (Windows 10/11 64-Bit, Administrator PowerShell):**
  ```powershell
  irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
  ```
  Set `$env:FASTCONTROL_SKIP_SPEECH = '1'` first to skip Whisper. Administrator PowerShell adds firewall rules for TCP `8787` and UDP `47910` and registers the Session 1 login task so clicks work over admin windows.
- **Linux (ARM64 / x86_64, glibc 2.35+):**
  ```sh
  curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
  ```
  Service control: `systemctl --user restart fastcontrol` or `stop`. For headless servers: `loginctl enable-linger "$USER"`. Install `ffmpeg` for compressed voice uploads.

## Verification Checklist (For AI Agents)

1. Never print the user's raw auth token.
2. Verify `http://127.0.0.1:8787/auth?t=<token>` returns HTTP `204`.
3. Query `GET http://127.0.0.1:8787/api/control-panel` with `Authorization: Bearer <token>` and report `screen.available`, `screen.permissions`, `speech.available`, `speech.engine`, and `capabilities`.
4. **macOS Permissions:**
   - Confirm `/Applications/FastControl.app` (or `~/Applications/FastControl.app`) and `~/.fastcontrol/fastcontrol` exist.
   - If `screenRecording` or `accessibility` is `false`, instruct the user to enable **FastControl** (`/Applications/FastControl.app`) under **System Settings > Privacy & Security > Screen & System Audio Recording** and **Accessibility**, then run:
     ```sh
     launchctl kickstart -k "gui/$(id -u)/com.fastcontrol"
     ```
     and re-verify both permissions are `true`.
5. **Windows Checks:**
   - Confirm inbound Windows Firewall rules allow TCP `8787` and UDP `47910` for `%USERPROFILE%\.fastcontrol\fastcontrol.exe`.
   - Confirm the `fastcontrol` Scheduled Task runs in interactive Session 1 (`SessionId > 0`) and `fastcontrol.exe -speech-status` reports `available: true`.
   - Windows must stay logged in and unlocked for DXGI screen capture.
6. **Pairing:**
   - Share the Android APK release link: https://github.com/qazi0/fastcontrol/releases/latest
   - Run `~/.fastcontrol/fastcontrol -pair` (macOS/Linux) or `& "$env:USERPROFILE\.fastcontrol\fastcontrol.exe" -pair` (Windows) to display the QR code.

## Android Setup And Mac-To-Android Control

1. Install `fastcontrol_android_v<VERSION>.apk` (Android 8+) from https://github.com/qazi0/fastcontrol/releases/latest. Updates can be checked in-app under **Computers > Check For Updates**.
2. Pair with your computer: **Computers > Add Computer** and scan the terminal QR code.
3. **Control Android From Mac:**
   - Enable **Settings > Host Mode > Allow Control From Mac** on the phone and scan its QR code in the Mac app.
   - For zero-popup Turbo Mode (90 to 120 FPS, remote wake/unlock, Screen Off, and Samsung One UI freeze immunity), connect the phone over USB once with USB Debugging enabled and run:
     ```sh
     ./scripts/setup-android-host.sh
     ```
   - To disable Host Mode at any time, tap **Stop** on the persistent FastControl notification or toggle Host Mode off in Settings.

## Optional macOS Add-Ons

### Parakeet Apple Neural Engine Dictation

Runs locally on Apple Neural Engine with zero GPU contention and takes priority over Whisper when present:

```sh
uvx --from huggingface_hub hf download FluidInference/parakeet-tdt-0.6b-v3-coreml \
  --include "Encoder.mlmodelc/**" --include "Preprocessor.mlmodelc/**" \
  --include "Decoder.mlmodelc/**" --include "JointDecisionv3.mlmodelc/**" \
  --include "parakeet_v3_vocab.json" --include "config.json" \
  --local-dir "$HOME/.fastcontrol/models/parakeet-ultra"
~/.fastcontrol/fastcontrol -speech-status
```

### Freefall Voice Desktop Actions

Connects Live Screen Voice Call on Android to [Freefall](https://github.com/walidboulanouar/freefall) on macOS:

```sh
git clone https://github.com/walidboulanouar/freefall "$HOME/.fastcontrol/freefall"
cd "$HOME/.fastcontrol/freefall" && make brain-only
```

Configure `~/.config/freefall/config.toml` and restart with `launchctl kickstart -k "gui/$(id -u)/com.fastcontrol"`.

## Networking, Security, And Remote Recovery

- **Ports:** TCP `8787` (HTTPS/WSS with TLS public-key pinning on LAN/Tailscale; HTTP on `127.0.0.1`) and UDP `47910` (Noise IK `X25519` + `Ed25519` + `ChaCha20-Poly1305`).
- **TLS Key Backup:** Keep `~/.fastcontrol/tls/key.pem` private and backed up; replacing it requires re-pairing devices.
- **Outside Your LAN:** Install Tailscale on both devices (no cloud relay server).
- **Browser Over SSH Tunnel:**
  ```sh
  ssh -N -L 127.0.0.1:8789:127.0.0.1:8787 you@other-computer
  ```
  Then open `http://127.0.0.1:8789/`.
- **Local Mac Recovery:** Run `bash "$HOME/.fastcontrol/repair.command"` (`--check` inspects without restarting).
- **Remote Mac Recovery Over SSH:** Create `~/.fastcontrol/recovery-peers.json` (`chmod 600`) on a helper Mac with key-based SSH access:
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
  Restart the helper relay, then use **Computers > Connection > Restart Via [helper]**.

## Build From Source

### macOS And Linux

- macOS prerequisites: Xcode Command Line Tools, CMake 3.20+, OpenSSL 3 (`brew install cmake openssl@3`), Python 3, Node.js.
- Linux prerequisites (Ubuntu/Debian): `sudo apt-get install build-essential cmake libssl-dev libsqlite3-dev zlib1g-dev python3 nodejs`.

```sh
git clone https://github.com/qazi0/fastcontrol.git
cd fastcontrol
make test && make
./fastcontrol -no-qr
```

Targets: `make install`, `make uninstall`, `make android`, `make android-release`, `make package`.

### Windows

Prerequisites: Visual Studio 2022 (C++ tools + Windows 10/11 SDK), CMake 3.20+, `clang-cl`, Ninja, Python 3, Git.

```powershell
.\scripts\setup-win-deps.ps1
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl `
  -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DFC_WIN_DEPS_DIR=C:/fc-deps
cmake --build build-rel --target fastcontrol test_core test_session_sync test_screen_win
.\scripts\build-windows.ps1 -Architecture amd64
```

### Android Release Signing

Create `android/signing.properties` locally (never commit):

```properties
storeFile=/absolute/path/to/release.jks
storePassword=YOUR_PASSWORD
keyAlias=fastcontrol
keyPassword=YOUR_PASSWORD
```
