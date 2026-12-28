# fastcontrol

Instant access to your existing Codex, Claude Code, Antigravity, and Grok sessions from Android. fastcontrol connects directly to your computer over Wi-Fi or Tailscale, so you can open a running chat, inspect live Antigravity swarms, follow output, and control sessions immediately.

## Features

- Browse projects and chats across multiple computers. Send messages, stop tasks, answer questions and approve tool requests.
- See desktop groups and child chats. Rename chats or fork them with their conversation history.
- Choose the model, reasoning effort and permission mode for a chat.
- Check subscription usage limits and reset times. View each computer's local token counts and estimated API costs for today and the last 30 days.
- Record voice messages and have your computer transcribe them into an editable draft.
- Attach images, PDFs and other local files to a chat. View chat images full-screen, zoom and download them.
- Play generated audio in chat and download linked files to Android.
- Read Markdown files from the connected computer inside the app.
- Follow Codex and Claude subagent transcripts, Claude workflow workers, background command output, and Antigravity swarms (`Overview`, `Board`, `Members`, `Graph`, colored `@handles`, clickable `#seq` jumps, and live `@member` steering).
- Receive notifications when tasks finish or need your attention.

## Install On A Mac

Requires Apple Silicon and macOS 13.3 or newer. Install Codex, Claude Code, Antigravity, or Grok and sign in, then run:

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

The installer downloads the native C17 relay (statically linked against OpenSSL 3 with no Homebrew runtime dependency), verifies its checksum, and starts it at login. It also sets up speech transcription. The default model is multilingual Whisper Base Q5: **59,707,625 bytes (56.94 MiB)**. If a local Parakeet ANE daemon or supported MacWhisper model is already installed, fastcontrol reuses it automatically (preferring Parakeet v3), supporting long-form 10+ minute voice recordings without artificial timeouts (`128 MiB` cap).

To skip the model download:

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash -s -- --skip-speech
```

You can install the model later from the Android microphone button.

## Install on Linux

Supports ARM64 and x86_64 Linux with glibc 2.35 or newer, including Ubuntu 22.04 and later. Install the Codex CLI or Claude Code and sign in, then run the same installer:

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

The installer verifies the package checksum, installs local Whisper transcription and starts a systemd user service. On systems without a user service manager, it starts the relay in the background. Use `--skip-speech` to defer the 56.94 MiB model download. Install FFmpeg for compressed voice uploads.

Codex chats run through the local app-server, with streaming, follow-up messages, stop controls and approval prompts. An existing shared Codex daemon is reused when available. Claude Code uses its installed CLI. A desktop app is not required.

Manage the service with `systemctl --user restart fastcontrol` or `systemctl --user stop fastcontrol`. For a headless host that must stay online after logout, enable user lingering with `loginctl enable-linger "$USER"`.

## Install on Windows

Requires 64-bit Windows 11 (x64 or ARM64) and a signed-in Codex desktop or native Claude Code installation. Run in PowerShell:

```powershell
irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
```

The installer sets up the relay, a login task and local Whisper transcription. To skip the model download, set `$env:FASTCONTROL_SKIP_SPEECH = '1'` before running it.

The installer selects the native x64 or ARM64 package. Both packages are built and tested on matching Windows runners.

## Install the Android App

Download the [versioned Android APK from the latest release](https://github.com/qazi0/fastcontrol/releases/latest), named `fastcontrol_android_v<VERSION>.apk`. Android 8 or newer is required.

After the first install, the app checks GitHub for updates. You can also choose **Check for updates** in Computers. Download and install from the app, or defer until later. Android asks you to approve installation.

The installer shows a pairing QR in the terminal. Scan it with your phone camera and open fastcontrol. No token typing is needed. To show it again on a Mac or Linux:

```sh
~/.fastcontrol/fastcontrol -pair
```

On a Mac you can also open **fastcontrol Pair.command** from your home Applications folder. On Windows:

```powershell
& "$env:USERPROFILE\.fastcontrol\fastcontrol.exe" -pair
```

The QR includes the computer's address and certificate identity, along with any alternate LAN or Tailscale addresses. The relay uses port 8787. Allow the relay through your firewall when prompted. Use Tailscale to connect outside your LAN.

Repeat the computer installation to add another host. Each computer keeps its own coding sessions and credentials.

If a computer goes offline, open **Computers > Connection** for its status and retry control. On a Mac, open **fastcontrol Recovery.command** in your home Applications folder, or run `bash "$HOME/.fastcontrol/repair.command"`. It reconnects stopped Tailscale and restarts the relay, preserving your pairings. Use `--check` to inspect without restarting. The relay retries listeners automatically when network interfaces become available after login, wake or a connection change. A sleeping or powered-off Mac still needs to be woken.

## Recover another Mac remotely

If one relay goes offline, your phone or browser can use another online computer to restart it over SSH. Open **Computers > Connection > Restart via [helper computer]**. The target Mac must be awake and reachable over LAN or Tailscale. A disconnected phone can reconnect to either online Mac; no desktop agent or model request is needed.

On the helper, configure `~/.fastcontrol/recovery-peers.json` with the Macs it may recover:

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

Use `chmod 600 ~/.fastcontrol/recovery-peers.json`, then restart the helper relay. Set up key-based SSH and verify the target host key first. Every configured route must use that same verified `hostKeyAlias`. The helper races the configured routes and runs only the installed recovery script, once. The phone cannot supply shell commands, hosts or SSH options. Configure both Macs as helpers for recovery in either direction. Recovery skips active voice uploads and never resets pairings or TLS keys.

## Encrypted connections

The installer enables TLS for network connections. Android 0.2.10 or newer pairs with the computer's certificate using the `fastcontrol://pair` link in its relay log. Copy that complete link into Add Computer, or scan the QR shown when starting the relay without `-no-qr`. You do not need a domain or a public certificate.

The same pairing works over LAN and Tailscale. Connections verify the paired public key, certificate dates and the target address. A secure pairing never falls back to HTTP. Keep `~/.fastcontrol/tls/key.pem` private and backed up; replacing it requires pairing devices again. Certificate renewal retains the key.

After updating an older installation, install the new APK and pair again with the secure link. For manual relay startup, add `-tls`. Loopback remains HTTP for local tools and SSH tunnels. Browsers use their system certificate trust; use an SSH tunnel if you do not want to install the relay's certificate on that computer.

## Use From Another Computer

Open the target computer's relay address in a browser and pair with its token. The same interface controls its Codex, Claude Code, Antigravity, and Grok sessions. Add other hosts through Computers.

If your browser blocks LAN addresses, forward the relay through SSH:

```sh
ssh -N -L 127.0.0.1:8789:127.0.0.1:8787 you@other-mac
```

Open `http://127.0.0.1:8789/` and pair with the target computer's token. Commands and sessions run on that computer.

## Usage and Speech

Subscription limits come from the account signed in on the selected computer. Computers sharing an account share its quota. Token and cost totals come from that computer's local logs. Dollar amounts estimate the API value of those tokens, including cached usage; they are separate from subscription charges. Unpriced models are identified rather than assigned a guessed cost.

Audio is sent to the computer selected for the chat, transcribed locally and returned as a draft. No speech model runs on the phone. Mac uploads use 16 kHz mono AAC at 32 kbps. Linux and Windows support AAC when FFmpeg is installed and use WAV otherwise. Android recording continues while you switch apps. Return to stop recording, or use the recording notification to transcribe or cancel. Recordings continue until you stop them. Failed transcriptions can be retried using the saved recording. Audio is removed after successful transcription or when you discard it.

## Build From Source

The default primary server on macOS and Linux is the native **C17 relay** (`include/`, `src/`, `CMakeLists.txt`).

Prerequisites:
- **macOS:** Xcode Command Line Tools, CMake 3.20+, OpenSSL 3 (`brew install cmake openssl@3`), Python 3, and Node.js (for web UI tests).
- **Linux (Ubuntu/Debian):** `sudo apt-get install build-essential cmake libssl-dev libsqlite3-dev zlib1g-dev python3 nodejs`.

```sh
git clone https://github.com/qazi0/fastcontrol.git
cd fastcontrol
make test
make
./fastcontrol -no-qr
```

Common commands:

```sh
make install          # Install the C17 relay and start it at login (macOS LaunchAgent / Linux systemd)
make uninstall        # Stop and remove the login service
make android          # Build debug Android APK
make android-release  # Build signed release Android APK
make package          # Build self-contained release archive and SHA-256 checksums
make legacy-go        # Build the archived v0.2.35 Go fallback binary in legacy-go/
make legacy-go-test   # Run go vet and go test inside legacy-go/
```

The v0.2.35 Go implementation is preserved in-tree under `legacy-go/` as a fallback and continues to build the native Windows packages (`scripts/build-windows.ps1`). Android builds use Java 17 and Android SDK 36. The Makefile builds Gradle offline; populate the dependency cache with a normal Gradle build on a new machine. Linux packaging uses `scripts/package-linux.sh`, GCC, and CMake. Windows packaging uses `scripts/build-windows.ps1`, Go, CMake, and Visual Studio with Clang and the C++ tools for the target architecture.

Create `android/signing.properties` locally for signed APKs:

```properties
storeFile=/absolute/path/to/release.jks
storePassword=YOUR_PASSWORD
keyAlias=fastcontrol
keyPassword=YOUR_PASSWORD
```

Keep the signing key, tokens and recordings out of Git. A pairing token grants control of the sessions available through its relay.

On Mac and Windows, the Codex adapter uses the desktop app's local IPC protocol, which can change with app updates. Linux uses the CLI app-server protocol. Claude Code uses native transcripts and the installed CLI. External Claude and Grok sessions open for viewing. Neither CLI accepts prompts from another process while it runs in a terminal, so sending from fastcontrol closes only that session's terminal process and resumes the same chat there. Codex uses live delivery when the desktop app owns the thread. Archive preserves the native transcript.

[Release downloads](https://github.com/qazi0/fastcontrol/releases) include the relay, speech runtime and Android APK. Dependency licences are in `licenses/`. Ubuntu fonts, whisper.cpp, Whisper and the provider marks retain their respective licences and trademarks.
