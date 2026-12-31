# FastControl

Bare-metal C17 remote desktop and mobile control across macOS, Windows, and Android (60 to 120+ FPS, native resolution, hardware video, 0% idle CPU), plus cross-machine control for Codex, Claude Code, Antigravity, Grok, and Freefall integration for voice-driven computer use. Direct LAN or Tailscale, no cloud relay.

## Install

### With An AI Agent

Paste into Claude Code, Codex, Antigravity, or Cursor:

```text
Follow https://raw.githubusercontent.com/qazi0/fastcontrol/main/docs/INSTALL.md to install, configure permissions, and verify FastControl on this machine, then show me the pairing QR.
```

### macOS (Apple Silicon, macOS 14+)

- **App (.dmg):** Download `FastControl_macOS_arm64.dmg` from [Releases](https://github.com/qazi0/fastcontrol/releases/latest), drag `FastControl.app` to Applications, and open it.
- **CLI:**
  ```sh
  curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
  ```

### Windows (10/11 64-Bit)

Run in Administrator PowerShell:

```powershell
irm https://github.com/qazi0/fastcontrol/releases/latest/download/install.ps1 | iex
```

### Linux (ARM64 / x86_64)

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

### Android (8+)

- Install `fastcontrol_android_v<VERSION>.apk` from [Releases](https://github.com/qazi0/fastcontrol/releases/latest) and scan your computer's QR under **Computers > Add Computer**.
- For Mac-to-Android control without screen-cast popups (90 to 120 FPS), enable **Settings > Host Mode** and run `./scripts/setup-android-host.sh` once over USB.

Permissions, Parakeet ANE, Freefall, SSH tunnels, and remote recovery are in [docs/INSTALL.md](docs/INSTALL.md).

## Features

- **Cross-Platform Desktop Streaming:** Stream full macOS (native Retina) or Windows screens or single windows at 60 to 120+ FPS from Android or Mac with hardware encoding, synchronized audio, automatic host speaker muting, mouse/touch/keyboard input, and clipboard sync.
- **Android Control From Mac:** Floating phone window on Mac with Back, Home, Recents, and Screen Off controls, remote wake and unlock, clipboard sync, and 90 to 120 FPS Turbo Mode (or Pure App Mode without USB).
- **Coding Agents Across Machines:** Browse projects, send prompts, stop runs, approve tool calls, follow subagents and swarms, attach files, and track subscription limits and costs for Codex, Claude Code, Antigravity, and Grok.
- **Desktop Automation & Freefall Computer Use:** Screenshots, accessibility trees, Apple Vision / Windows OCR, and click/type actions via `fastcontrol gui` and `fastcontrol mcp` (with password redaction), plus optional [Freefall](https://github.com/walidboulanouar/freefall) integration on macOS for voice-driven desktop tasks.
- **Local Voice Dictation:** On-device transcription via Parakeet on Apple Neural Engine, Whisper, or Android speech.
- **Direct & Encrypted:** Automatic LAN discovery (mDNS) or Tailscale, TLS public-key pinning on TCP `8787`, and Noise IK encryption on UDP `47910`.

## MCP And CLI Automation

- **Claude Code:** `claude mcp add fastcontrol -- fastcontrol mcp`
- **Codex (`~/.codex/config.toml`):**
  ```toml
  [mcp_servers.fastcontrol]
  command = "fastcontrol"
  args = ["mcp"]
  ```
- **Antigravity (`mcp_config.json`):**
  ```json
  { "mcpServers": { "fastcontrol": { "command": "fastcontrol", "args": ["mcp"] } } }
  ```
- **CLI:**
  ```sh
  fastcontrol gui targets
  fastcontrol gui observe --target <host> --som --grid --ocr-fallback --out frame.jpg
  fastcontrol gui click --target <host> --text "Save" --return-ax
  ```

## Build From Source

```sh
git clone https://github.com/qazi0/fastcontrol.git
cd fastcontrol
make test && make
./fastcontrol -no-qr
```

Windows build and Android signing instructions are in [docs/INSTALL.md](docs/INSTALL.md). Sharing a Linux desktop needs a few extra packages, listed in [docs/LINUX.md](docs/LINUX.md#screen-sharing). Third-party licenses live in `licenses/`.
