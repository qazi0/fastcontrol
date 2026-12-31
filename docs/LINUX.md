# Linux Relay

fastcontrol supports Linux ARM64 and x86_64. Release packages are built on Ubuntu 22.04 and need glibc 2.35 or newer. Alpine and other musl systems need a source build and a compatible whisper.cpp runtime.

## Installation

Install and sign in to the Codex CLI or Claude Code first. Then run:

```sh
curl -fsSL https://github.com/qazi0/fastcontrol/releases/latest/download/install.sh | bash
```

Add `bash -s -- --skip-speech` in place of `bash` to defer the model download. The default model is multilingual Whisper Base Q5, 59,707,625 bytes (56.94 MiB). FFmpeg enables compressed voice uploads. WAV works without it.

The installer uses a systemd user service when the user manager is available. Otherwise it starts the relay in the background and records its PID in `~/.fastcontrol/relay.pid`. Pairing links are in `~/.fastcontrol/relay.log`.

```sh
systemctl --user status fastcontrol
systemctl --user restart fastcontrol
systemctl --user stop fastcontrol
```

On a headless machine, `loginctl enable-linger "$USER"` keeps the user manager running after logout. This command may need administrator access. Open TCP port 8787 on the intended LAN or Tailscale interface if the host firewall blocks it.

## Codex Connections

Linux uses the Codex app-server protocol. An existing `~/.codex/app-server-control/app-server-control.sock` is reused. If that socket is absent, the relay starts a private app-server over stdio. It does not start, stop or reconfigure an existing user daemon.

`CODEX_HOME` selects a custom Codex home. Chats are created in the folder selected in Android. New chats, follow-up messages, streaming, model and effort changes, approvals, questions and interruption use the local protocol. Stored chats can be viewed before resuming them. A session held by another Codex process remains subject to Codex's ownership rules.

On Mac and Windows, fastcontrol continues to use desktop IPC for desktop-owned chats. The installed Mac desktop bundle contains `CODEX_APP_SERVER_USE_LOCAL_DAEMON=1`, but that path also checks CLI overrides, plugin configuration and daemon compatibility. Enabling the variable alone does not expose the desktop's current private app-server.

## Screen Sharing

A Wayland desktop with xdg-desktop-portal can be viewed and controlled from the Mac, Windows and Android apps. Frames come from PipeWire, as DMA-BUF where the driver allows it, and are encoded as HEVC or H.264 through VAAPI. Nothing is captured or encoded while no viewer is connected.

It is built when these packages are present. Without them the build still succeeds, and CMake names the ones it did not find. The published release packages are built without them.

```sh
sudo apt-get install libpipewire-0.3-dev libva-dev libdrm-dev libdbus-1-dev
```

A build directory made before screen sharing existed keeps it off: delete the directory, or configure it again with `-DENABLE_SCREEN_HOST=ON`. `-DENABLE_SCREEN_HOST=OFF` leaves it out. The machine that runs the relay needs PipeWire, the VAAPI driver for its GPU (`intel-media-va-driver` or `mesa-va-drivers`) and UDP port 47910 open to the viewer. `vainfo` must list `VAEntrypointEncSlice` or `VAEntrypointEncSliceLP` for H.264 or HEVC.

### Permission

The first viewer opens a dialog on the machine itself. On GNOME, turn on **Allow Remote Interaction**, which is off by default, choose the monitor, leave **Remember This Selection** checked and press **Share**. Later connections start without asking. The answer is kept in `~/.fastcontrol/screen_portal_token`; delete that file to be asked again. If the request is refused, or sharing is stopped from the top bar, the relay waits for the next viewer to connect. Changing the monitors can make the portal ask again.

A GNOME machine that nobody sits at can use GNOME's own interface, which never asks and always shares the primary monitor. Any program that runs as the user can already do the same.

```ini
# systemctl --user edit fastcontrol
[Service]
Environment=FASTCONTROL_SCREEN_BACKEND=mutter
```

### Limits

- The user must be logged in to the desktop. A locked GNOME screen ends the session and refuses new ones until it is unlocked. A screen that is only blank is woken when a viewer connects.
- The monitor is streamed at its own size unless the viewer asks for a smaller one, up to the largest picture the GPU can encode. `vainfo -a` lists that as `VAConfigAttribMaxPictureWidth` and `VAConfigAttribMaxPictureHeight`; a larger monitor is scaled down.
- Computer sound is not sent. Wayland gives other programs no window list, so choosing or cropping to one window is not available.
- The keyboard maps by position. On a Mac viewer, Control is Ctrl and Command is the Super key.
- Text outside ASCII is typed by pasting it, which replaces the clipboard.
- The clipboard is shared only while a viewer is connected.
- `FASTCONTROL_SCREEN_DMABUF=0` makes the relay copy frames through shared memory, for drivers that cannot share DMA-BUFs. With GNOME 50 and more than one monitor, this gives no picture to a viewer that draws its own cursor.

## Verification

Native ARM64 and x86_64 CI runs Go tests, the race detector, packaging, installed relay checks and speech-model setup. Linux packages include the relay, whisper.cpp runtime, service unit and dependency licences. The package check executes both binaries and checks speech-library dependencies before archiving.

A separate local ARM64 Linux test used Codex 0.162.1 to create and continue a chat in a selected directory, reopen stored history and connect through a shared Unix socket. Claude Code 2.1.291 completed a new chat using Haiku 5.5 at Low effort. These tests used isolated session directories.
