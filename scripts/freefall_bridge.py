#!/usr/bin/env python3
"""MachDesk <-> Freefall Warm Streaming Bridge & Instant Action Engine.

Eliminates per-command cold-start latency (~2.3s saved) and supports live
mid-sentence streaming voice commands from MachDesk Android:
1. Keeps a lightweight persistent local daemon (`freefall_daemon.sock`, auto-exits
   after 5 min idle -> 0% background CPU/RAM when unused) holding ScreenCaptureKit,
   the macOS CGEvent executor, and the LLM provider warm across clauses.
2. Runs a <30 ms zero-LLM Instant Action Engine first (app launch/focus/minimize/hide,
   browser search/navigation/tabs/scroll, standard shortcuts, and Freefall's own
   `freefall.instant.match()`), falling back seamlessly to the warm Freefall Brain
   for arbitrary visual UI tasks.
3. Queues streamed voice clauses sequentially so "open Chrome" runs while the user
   is still speaking "and search for Blackwell benchmarks", instead of cancelling
   in-flight clauses.
"""

from __future__ import annotations

import argparse
import asyncio
import base64
import ctypes
import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import types
from pathlib import Path
from typing import Any, AsyncIterator, Sequence

SUPPORT_DIR = Path.home() / ".fastcontrol"
STATUS_PATH = SUPPORT_DIR / "freefall_status.json"
PID_PATH = SUPPORT_DIR / "freefall_runner.pid"
DAEMON_PID_PATH = SUPPORT_DIR / "freefall_daemon.pid"
DAEMON_SOCK = SUPPORT_DIR / "freefall_daemon.sock"
EVENTS_SOCK = SUPPORT_DIR / "freefall_events.sock"
LOG_PATH = SUPPORT_DIR / "freefall_last.log"
CONFIG_PATH = Path.home() / ".config" / "freefall" / "config.toml"
CONTROL_SOCK = Path.home() / ".freefall" / "control-8765.sock"
DEFAULT_AGY_MODEL = "gemini-4-hydrogen-low"
DAEMON_IDLE_TIMEOUT_S = 300.0

ALLOWED_PROVIDERS: dict[str, tuple[str, str]] = {
    "chatgpt:": ("local", "Codex"),
    "gemini:gemini-3.5-flash-lite": ("local", "Gemini 3.5 Flash-Lite"),
    "agy:gemini-4-hydrogen-low": ("local", "Antigravity Hydrogen"),
    "agy:gemini-helium-low": ("local", "Antigravity Helium"),
    "openai-compatible:default": ("local", "Splash Local"),
    "mlx-fast:Qwen3-VL-4B-Instruct-4bit": ("local", "Local MLX"),
}

APP_ALIASES: dict[str, str] = {
    "antigravity": "Antigravity",
    "anti gravity": "Antigravity",
    "anti-gravity": "Antigravity",
    "chrome": "Google Chrome",
    "google chrome": "Google Chrome",
    "safari": "Safari",
    "finder": "Finder",
    "terminal": "Terminal",
    "ghostty": "Ghostty",
    "warp": "Warp",
    "slack": "Slack",
    "cursor": "Cursor",
    "claude": "Claude",
    "chatgpt": "ChatGPT",
    "calculator": "Calculator",
    "notes": "Notes",
    "settings": "System Settings",
    "system settings": "System Settings",
    "vscode": "Visual Studio Code",
    "vs code": "Visual Studio Code",
    "vscodium": "VSCodium",
    "figma": "Figma",
    "blender": "Blender",
    "vlc": "VLC",
    "obs": "OBS",
    "diskwhere": "DiskWhere",
    "disk where": "DiskWhere",
    "activity monitor": "Activity Monitor",
    "disk utility": "Disk Utility",
    "mail": "Mail",
    "messages": "Messages",
    "music": "Music",
    "spotify": "Spotify",
    "docker": "Docker",
    "raycast": "Raycast",
    "lm studio": "LM Studio",
    "opencode": "OpenCode",
    "open code": "OpenCode",
}

SITE_SHORTCUTS: dict[str, str] = {
    "youtube": "https://www.youtube.com",
    "github": "https://github.com",
    "gmail": "https://mail.google.com",
    "google": "https://www.google.com",
    "twitter": "https://x.com",
    "x": "https://x.com",
    "reddit": "https://www.reddit.com",
    "linear": "https://linear.app",
    "claude": "https://claude.ai",
    "chatgpt": "https://chatgpt.com",
    "aistudio": "https://aistudio.google.com",
    "ai studio": "https://aistudio.google.com",
}

_POLITE_PREFIX = re.compile(
    r"^(?:(?:no|nope|nah|wait|actually|instead|okay|ok|hey|hi|um|uh|now|so|and|then)\s+)*"
    r"(?:(?:that'?s|let'?s|please|freefall|can you|could you|would you|just)\s+)*",
    re.I,
)
_POLITE_SUFFIX = re.compile(
    r"(?:\s+(?:please|again|now|for me|right now|on my mac|on the mac|on this mac|on my computer|on the computer))+$",
    re.I,
)
_ACK_ONLY_RX = re.compile(
    r"^(?:(?:yeah|yes|yep|yup|ok|okay|alright|all right|cool|great|nice|awesome|perfect|good|"
    r"that'?s it|this is it|this is the one|that'?s the one|got it|thanks|thank you|"
    r"never\s*mind|forget it|nothing|stop it)[\s,!.?]*)+$",
    re.I,
)
_BROWSER_NAMES = frozenset(
    {"google chrome", "chrome", "safari", "arc", "firefox", "brave browser", "brave", "zen", "zen browser", "microsoft edge"}
)
_INCOMPLETE_SEARCH_ENDINGS = frozenset(
    {
        "of", "off", "for", "about", "on", "in", "into", "to", "with", "from", "by", "as",
        "like", "the", "a", "an", "and", "or", "but", "my", "your", "this", "that", "at",
        "is", "are", "was", "were", "be", "vs", "versus", "compared", "between", "under",
        "over", "uh", "um", "no", "not", "mean", "meant", "wait",
    }
)
_LLM_NEEDED_SEARCH_RX = re.compile(
    r"\b(?:i\s+mean|meant|actually|instead|change|replace|never\s*mind|wait|you\s+need\s+to|"
    r"like\s+the|match\s+marks?|coin\s*(?:4|four|for|3|three)|coen|anti\s+gravity|"
    r"their\s+metal|bear\s+metal|and\s+you(?:'ll)?\s+see|in\s+here|in\s+this)\b",
    re.I,
)
VOICE_HISTORY_TTL_S = 120.0
VOICE_HISTORY_MAX = 6


def ensure_gui_path() -> None:
    """GUI .app bundles inherit a minimal PATH; add Homebrew and ~/.local/bin."""
    extra = [
        str(Path.home() / ".local" / "bin"),
        "/opt/homebrew/bin",
        "/usr/local/bin",
    ]
    current = os.environ.get("PATH", "/usr/bin:/bin:/usr/sbin:/sbin").split(":")
    merged = [p for p in extra if p not in current] + current
    os.environ["PATH"] = ":".join(merged)


def _sanitize_user_error(raw: str | None) -> str:
    """Never expose raw Python exception names, kwargs, or stack paths in the UI."""
    low = (raw or "").lower()
    if "permission" in low or "accessibility" in low or "screen recording" in low:
        return "Check Mac permissions"
    if "api key" in low or "missing key" in low or "invalid key" in low or "auth" in low or "401" in low or "402" in low or "403" in low:
        return "Provider auth error. Check logs."
    if "timeout" in low or "timed out" in low:
        return "Request timed out"
    if "network" in low or "connect" in low or "http" in low:
        return "Provider unreachable. Check logs."
    return "Command failed. Check logs."


def emit_live_event(state: str, text: str) -> None:
    """Push a real-time human-readable status event (<1 ms) to LightDesk host -> Android overlay."""
    clean = " ".join((text or "").split())[:220]
    if not clean:
        return
    try:
        if not EVENTS_SOCK.exists():
            return
        payload = f"{state}|{clean}".encode("utf-8", errors="ignore")[:480]
        with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as s:
            s.setblocking(False)
            s.sendto(payload, str(EVENTS_SOCK))
    except OSError:
        pass


def _humanize_brain_log_line(msg: str) -> str | None:
    """Convert raw Freefall brain lines into crisp human-readable live status updates."""
    s = (msg or "").strip()
    if not s:
        return None
    if s.startswith("turn "):
        return "Looking at screen"
    m = re.match(r"^cmd\s+\d+\.\d+\s+(.+)$", s)
    if not m:
        return None
    cmd = m.group(1).strip()
    if cmd.startswith("click ") or cmd.startswith("double "):
        return "Clicking on screen"
    if cmd.startswith("drag "):
        return "Dragging on screen"
    if cmd.startswith("scroll "):
        return "Scrolling"
    if cmd.startswith("press "):
        keys = cmd[6:].strip()
        pretty = "+".join(k.capitalize() for k in keys.split("+"))
        return f"Pressing {pretty}"
    if cmd.startswith("type "):
        return "Typing text"
    if cmd.startswith("open "):
        target = cmd[5:].strip().strip('"\'')
        return f"Opening {target}" if target else "Opening app"
    if cmd.startswith("inspect "):
        return "Inspecting screen area"
    if cmd.startswith("wait "):
        return "Waiting for app"
    if cmd.startswith("say "):
        return cmd[4:].strip().strip('"\'')
    if cmd.startswith("done "):
        summary = cmd[5:].strip().strip('"\'')
        return summary or "Done"
    return None


def write_status(state: str, task: str, detail: str) -> None:
    SUPPORT_DIR.mkdir(parents=True, exist_ok=True)
    os.chmod(SUPPORT_DIR, 0o700)
    payload = {
        "state": state,
        "task": task[:120],
        "detail": detail[:180],
        "pid": os.getpid(),
        "updated_at": int(time.time()),
    }
    fd, tmp_name = tempfile.mkstemp(dir=str(SUPPORT_DIR), prefix="freefall_status.", suffix=".tmp")
    try:
        os.chmod(tmp_name, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            json.dump(payload, fh)
        os.replace(tmp_name, STATUS_PATH)
    except Exception:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass


def load_gemini_key_into_env() -> bool:
    if os.environ.get("GEMINI_API_KEY") or os.environ.get("GOOGLE_API_KEY"):
        return True
    try:
        res = subprocess.run(
            ["/usr/bin/security", "find-generic-password", "-s", "gemini-api", "-w"],
            capture_output=True,
            text=True,
            timeout=3,
            check=False,
        )
        raw = res.stdout.strip()
        if res.returncode == 0 and raw:
            if raw.startswith("go-keyring-base64:"):
                raw = base64.b64decode(raw.split(":", 1)[1]).decode("utf-8", errors="ignore").strip()
            if len(raw) >= 16:
                os.environ["GEMINI_API_KEY"] = raw
                return True
    except Exception:
        pass
    return False


def resolve_agy_binary() -> str | None:
    candidates = [
        str(Path.home() / ".local" / "bin" / "agy"),
        "/opt/homebrew/bin/agy",
        "/usr/local/bin/agy",
        shutil.which("agy") or "",
    ]
    for path in candidates:
        if path and os.path.isfile(path) and os.access(path, os.X_OK):
            return path
    return None


def register_agy_provider() -> None:
    """Register `agy:<model>` and `antigravity:<model>` in Freefall's provider registry."""
    import freefall.providers as providers_pkg
    from freefall.providers.base import Frame, Message, ProviderError, StreamTiming, ToolSpec

    class AgyCliProvider:
        supports_images = True
        supports_audio_in = False

        def __init__(self, model: str, config: object) -> None:
            self.model = (model or "").strip() or DEFAULT_AGY_MODEL
            self.name = f"agy:{self.model}"
            self.config = config
            self.timing = StreamTiming()
            self._agy_bin = resolve_agy_binary()
            if not self._agy_bin:
                raise ProviderError("Antigravity CLI (agy) not found in ~/.local/bin or PATH")

        def _server_running(self) -> bool:
            try:
                res = subprocess.run(
                    [self._agy_bin, "server", "status"],
                    capture_output=True,
                    text=True,
                    timeout=2,
                    check=False,
                )
                return res.returncode == 0 and "inactive" not in (res.stdout + res.stderr).lower()
            except Exception:
                return False

        async def stream(
            self,
            messages: list[Message],
            *,
            images: Sequence[Frame] = (),
            tools: Sequence[ToolSpec] = (),
            max_tokens: int = 800,
        ) -> AsyncIterator[str]:
            del tools, max_tokens
            self.timing = StreamTiming()
            tmp_dir = tempfile.mkdtemp(prefix="machdesk-ff-agy-")
            os.chmod(tmp_dir, 0o700)
            frame_paths: list[str] = []
            try:
                for idx, frame in enumerate(images):
                    ext = "png" if "png" in (frame.mime or "").lower() else "jpg"
                    fpath = os.path.join(tmp_dir, f"screen_{idx}.{ext}")
                    with open(fpath, "wb") as fh:
                        fh.write(frame.jpeg)
                    os.chmod(fpath, 0o600)
                    frame_paths.append(fpath)

                sections: list[str] = []
                for msg in messages:
                    role = (msg.role or "user").upper()
                    sections.append(f"[{role}]\n{msg.content}")
                if frame_paths:
                    files_str = "\n".join(f"- {p}" for p in frame_paths)
                    sections.append(
                        "[SCREENSHOT FILES]\n"
                        f"{files_str}\n"
                        "If you need visual coordinates not listed in the elements table, inspect the newest screenshot file above."
                    )
                sections.append(
                    "[OUTPUT RULES]\n"
                    "Reply with ONLY raw Freefall command lines (no markdown fences, no commentary, no extra prose). "
                    "Do not run shell commands or modify any files."
                )
                full_prompt = "\n\n".join(sections)

                cmd = [
                    self._agy_bin,
                    "--model",
                    self.model,
                    "--disable-slash-commands",
                    "--output-format",
                    "text",
                    "--print-timeout=75s",
                    "--add-dir",
                    tmp_dir,
                ]
                if self._server_running():
                    cmd.append("--server")
                cmd.append(f"--print={full_prompt}")

                proc = await asyncio.create_subprocess_exec(
                    *cmd,
                    stdin=asyncio.subprocess.DEVNULL,
                    stdout=asyncio.subprocess.PIPE,
                    stderr=asyncio.subprocess.PIPE,
                    cwd=tmp_dir,
                )
                self.timing.mark_headers()
                assert proc.stdout is not None
                emitted_any = False
                while True:
                    line = await proc.stdout.readline()
                    if not line:
                        break
                    text = line.decode("utf-8", errors="replace")
                    stripped = text.strip()
                    if stripped.startswith("```"):
                        continue
                    if stripped:
                        self.timing.mark_token()
                        emitted_any = True
                    yield text

                rc = await proc.wait()
                self.timing.mark_done()
                if rc != 0 and not emitted_any:
                    err_text = ""
                    if proc.stderr is not None:
                        err_text = (await proc.stderr.read()).decode("utf-8", errors="replace").strip()
                    raise ProviderError(f"agy CLI exited {rc}: {err_text[:240]}")
            finally:
                shutil.rmtree(tmp_dir, ignore_errors=True)

    mod = types.ModuleType("freefall.providers.agy_cli")

    def create(model: str, config: object) -> AgyCliProvider:
        return AgyCliProvider(model, config)

    mod.create = create  # type: ignore[attr-defined]
    mod.AgyCliProvider = AgyCliProvider  # type: ignore[attr-defined]
    sys.modules["freefall.providers.agy_cli"] = mod
    providers_pkg.VENDORS["agy"] = "agy_cli"
    providers_pkg.VENDORS["antigravity"] = "agy_cli"


def call_unix_json(sock_path: Path, req: dict, timeout_s: float = 3.0) -> dict | None:
    if not sock_path.exists():
        return None
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(timeout_s)
            sock.connect(str(sock_path))
            sock.sendall((json.dumps(req) + "\n").encode("utf-8"))
            chunks = []
            while True:
                data = sock.recv(4096)
                if not data:
                    break
                chunks.append(data)
                if b"\n" in data:
                    break
            raw = b"".join(chunks).decode("utf-8", errors="replace").strip()
            if not raw:
                return None
            return json.loads(raw.splitlines()[0])
    except (OSError, ValueError):
        return None


def _frontmost_app_name() -> str:
    try:
        from AppKit import NSWorkspace  # type: ignore[import-not-found]

        app = NSWorkspace.sharedWorkspace().frontmostApplication()
        if app is not None:
            return str(app.localizedName() or "")
    except Exception:
        pass
    return ""


def _resolve_app_name(raw_name: str) -> str | None:
    cleaned = re.sub(r"^(?:the|my)\s+", "", raw_name.strip(), flags=re.I)
    cleaned = re.sub(r"\s+(?:app|application|window)$", "", cleaned, flags=re.I).strip(" .!?\"'")
    if not cleaned:
        return None
    low = cleaned.lower()
    if low in APP_ALIASES:
        return APP_ALIASES[low]
    # Check installed /Applications & /System/Applications names directly.
    for root in ("/Applications", "/System/Applications", str(Path.home() / "Applications")):
        if not os.path.isdir(root):
            continue
        for entry in os.listdir(root):
            if not entry.endswith(".app"):
                continue
            stem = entry[:-4]
            if stem.lower() == low or stem.lower().replace(" ", "") == low.replace(" ", ""):
                return stem
    return None


def _run_open_app(app_name: str) -> bool:
    res = subprocess.run(["/usr/bin/open", "-a", app_name], capture_output=True, timeout=3, check=False)
    return res.returncode == 0


def _run_open_url(url: str) -> bool:
    res = subprocess.run(["/usr/bin/open", url], capture_output=True, timeout=3, check=False)
    return res.returncode == 0


def _clean_phrase(raw: str) -> str:
    s = " ".join(raw.strip().split())
    s = _POLITE_PREFIX.sub("", s).strip()
    s = s.rstrip(".!?").strip()
    s = _POLITE_SUFFIX.sub("", s).strip()
    return s


def _has_multi_step_words(phrase: str) -> bool:
    return bool(re.search(r"\b(and then|then|and|after that|also)\b", phrase, re.I))


_QUARTZ_BACKEND: Any = None
_DISPLAY_SERVICES_LIB: Any = None
_LOGIN_FRAMEWORK_LIB: Any = None

_NX_KEYTYPE_BRIGHTNESS_UP = 2
_NX_KEYTYPE_BRIGHTNESS_DOWN = 3
_NX_KEYTYPE_PLAY = 16
_NX_KEYTYPE_NEXT = 17
_NX_KEYTYPE_PREVIOUS = 18


def _get_quartz_backend() -> Any:
    global _QUARTZ_BACKEND
    if _QUARTZ_BACKEND is None:
        from freefall.act.quartz import QuartzBackend  # type: ignore[import-not-found]

        _QUARTZ_BACKEND = QuartzBackend()
    return _QUARTZ_BACKEND


def _post_key_chord(keys: list[str]) -> bool:
    try:
        from freefall.act.events import HeldState, plan_events  # type: ignore[import-not-found]
        from freefall.act.keys import normalize_key  # type: ignore[import-not-found]
        from freefall.commands import Command  # type: ignore[import-not-found]

        norm: list[str] = []
        for k in keys:
            nk = normalize_key(k)
            if nk is None:
                return False
            norm.append(nk)
        if not norm:
            return False
        backend = _get_quartz_backend()
        for ev in plan_events(Command("press", {"keys": norm}, ""), None, HeldState()):
            backend.post(ev)
        return True
    except Exception:
        return False


def _post_text_and_enter(text: str, press_enter: bool = False) -> bool:
    try:
        from freefall.act.events import HeldState, plan_events  # type: ignore[import-not-found]
        from freefall.commands import Command  # type: ignore[import-not-found]

        backend = _get_quartz_backend()
        for ev in plan_events(Command("type", {"text": text}, ""), None, HeldState()):
            backend.post(ev)
        if press_enter:
            time.sleep(0.03)
            return _post_key_chord(["return"])
        return True
    except Exception:
        return False


def _post_scroll_center(dy_px: int) -> bool:
    try:
        from freefall.act.events import OSEvent, SCROLL_PX_PER_LINE  # type: ignore[import-not-found]
        from freefall.capture.displays import pick_display  # type: ignore[import-not-found]

        d = pick_display(0)
        w = getattr(d, "width_pt", getattr(d, "width", 1280.0))
        h = getattr(d, "height_pt", getattr(d, "height", 800.0))
        cx = float(d.x + w / 2.0)
        cy = float(d.y + h / 2.0)
        lines_y = -round(dy_px / SCROLL_PX_PER_LINE) if dy_px else 0
        if dy_px and lines_y == 0:
            lines_y = -1 if dy_px > 0 else 1
        backend = _get_quartz_backend()
        backend.post(OSEvent("mouse_move", cx, cy))
        backend.post(OSEvent("scroll", cx, cy, dx=0, dy=lines_y))
        return True
    except Exception:
        return False


def _post_hid_media_key(key_type: int) -> bool:
    """Post a native macOS HID aux/media key (NSSystemDefined subtype 8) in <5 ms."""
    try:
        import AppKit  # type: ignore[import-not-found]
        import Quartz  # type: ignore[import-not-found]

        for flags, state in ((0xA00, 0xA), (0xB00, 0xB)):
            ev = AppKit.NSEvent.otherEventWithType_location_modifierFlags_timestamp_windowNumber_context_subtype_data1_data2_(
                AppKit.NSEventTypeSystemDefined,
                (0.0, 0.0),
                flags,
                0.0,
                0,
                None,
                8,
                (key_type << 16) | (state << 8),
                -1,
            )
            if ev is None:
                return False
            cgev = ev.CGEvent()
            if cgev is None:
                return False
            Quartz.CGEventPost(Quartz.kCGHIDEventTap, cgev)
        return True
    except Exception:
        return False


def _get_display_services() -> Any:
    global _DISPLAY_SERVICES_LIB
    if _DISPLAY_SERVICES_LIB is None:
        lib = ctypes.CDLL("/System/Library/PrivateFrameworks/DisplayServices.framework/DisplayServices")
        lib.DisplayServicesCanChangeBrightness.argtypes = [ctypes.c_uint32]
        lib.DisplayServicesCanChangeBrightness.restype = ctypes.c_bool
        lib.DisplayServicesGetBrightness.argtypes = [ctypes.c_uint32, ctypes.POINTER(ctypes.c_float)]
        lib.DisplayServicesGetBrightness.restype = ctypes.c_int32
        lib.DisplayServicesSetBrightness.argtypes = [ctypes.c_uint32, ctypes.c_float]
        lib.DisplayServicesSetBrightness.restype = ctypes.c_int32
        _DISPLAY_SERVICES_LIB = lib
    return _DISPLAY_SERVICES_LIB


def _controllable_brightness_displays() -> list[int]:
    """Return active display IDs supporting native DisplayServices brightness control."""
    try:
        import Quartz  # type: ignore[import-not-found]

        ds = _get_display_services()
        display_ids: list[int] = []
        err, displays, count = Quartz.CGGetActiveDisplayList(16, None, None)
        if err == 0 and count:
            display_ids = [int(d) for d in list(displays)[:count]]
        if not display_ids:
            display_ids = [int(Quartz.CGMainDisplayID())]
        return [did for did in display_ids if ds.DisplayServicesCanChangeBrightness(did)]
    except Exception:
        return []


def _set_mac_brightness_abs(pct: int) -> tuple[bool, str]:
    clamped = max(0, min(100, pct))
    displays = _controllable_brightness_displays()
    if not displays:
        return False, ""
    try:
        ds = _get_display_services()
        target = clamped / 100.0
        updated = False
        for did in displays:
            if ds.DisplayServicesSetBrightness(did, target) == 0:
                updated = True
        if updated:
            return True, f"Brightness set to {clamped}%"
    except Exception:
        pass
    return False, ""


def _adjust_mac_brightness_delta(delta_pct: int) -> tuple[bool, str]:
    displays = _controllable_brightness_displays()
    if displays:
        try:
            ds = _get_display_services()
            final_pct: int | None = None
            for did in displays:
                cur = ctypes.c_float(0.0)
                if ds.DisplayServicesGetBrightness(did, ctypes.byref(cur)) != 0:
                    continue
                cur_pct = round(float(cur.value) * 100.0)
                if delta_pct < 0:
                    nxt_pct = max(5, cur_pct + delta_pct) if cur_pct > 5 else cur_pct
                else:
                    nxt_pct = min(100, cur_pct + delta_pct)
                if ds.DisplayServicesSetBrightness(did, nxt_pct / 100.0) == 0:
                    if final_pct is None:
                        final_pct = nxt_pct
            if final_pct is not None:
                return True, f"Brightness set to {final_pct}%"
        except Exception:
            pass

    # Fallback for displays without DisplayServices support: post native HID brightness keys.
    key = _NX_KEYTYPE_BRIGHTNESS_UP if delta_pct > 0 else _NX_KEYTYPE_BRIGHTNESS_DOWN
    steps = max(1, min(4, round(abs(delta_pct) / 6.25)))
    ok = False
    for _ in range(steps):
        if _post_hid_media_key(key):
            ok = True
    if ok:
        return True, ("Increased brightness" if delta_pct > 0 else "Decreased brightness")
    return False, ""


def _try_instant_brightness(low: str) -> tuple[bool, str]:
    """Handle macOS display brightness commands natively in <5 ms with zero Accessibility dependency."""
    if low in ("max brightness", "maximum brightness", "full brightness", "highest brightness", "brightest", "brightness max"):
        return _set_mac_brightness_abs(100)
    if low in ("min brightness", "minimum brightness", "lowest brightness", "dimmest", "brightness min"):
        return _set_mac_brightness_abs(6)
    if low in (
        "brightness up",
        "screen brighter",
        "brighter",
        "brighten screen",
        "brighten the screen",
        "brighten display",
        "brighten the display",
        "turn brightness up",
    ):
        return _adjust_mac_brightness_delta(15)
    if low in (
        "brightness down",
        "screen dimmer",
        "dimmer",
        "dim screen",
        "dim the screen",
        "dim display",
        "dim the display",
        "turn brightness down",
    ):
        return _adjust_mac_brightness_delta(-15)
    m = re.fullmatch(
        r"(?:set|put|make|change)?\s*(?:the\s+)?(?:mac\s+|screen\s+|display\s+)?brightness\s+(?:to\s+|at\s+)?(\d{1,3})\s*%?",
        low,
    )
    if m:
        return _set_mac_brightness_abs(int(m.group(1)))
    m = re.fullmatch(
        r"(?:raise|increase|turn\s+up|boost)\s+(?:the\s+)?(?:mac\s+|screen\s+|display\s+)?brightness(?:\s+by\s+(\d{1,3})\s*%?)?",
        low,
    )
    if m:
        delta = int(m.group(1)) if m.group(1) else 15
        return _adjust_mac_brightness_delta(delta)
    m = re.fullmatch(
        r"(?:lower|decrease|reduce|turn\s+down|drop|dim)\s+(?:the\s+)?(?:mac\s+|screen\s+|display\s+)?brightness(?:\s+by\s+(\d{1,3})\s*%?)?",
        low,
    )
    if m:
        delta = -int(m.group(1)) if m.group(1) else -15
        return _adjust_mac_brightness_delta(delta)
    return False, ""


def _set_mac_dark_mode(mode: bool | None) -> tuple[bool, str]:
    """Set or toggle macOS appearance via System Events appearance preferences."""
    if mode is None:
        script = (
            'tell application "System Events" to tell appearance preferences\n'
            "set dark mode to not dark mode\n"
            "return dark mode\n"
            "end tell"
        )
    else:
        flag = "true" if mode else "false"
        script = f'tell application "System Events" to tell appearance preferences to set dark mode to {flag}'
    try:
        res = subprocess.run(
            ["/usr/bin/osascript", "-e", script],
            capture_output=True,
            text=True,
            timeout=2,
            check=False,
        )
    except Exception:
        return False, ""
    if res.returncode != 0:
        return False, ""
    if mode is None:
        out = res.stdout.strip().lower()
        if out == "true":
            return True, "Switched to Dark Mode"
        if out == "false":
            return True, "Switched to Light Mode"
        return True, "Toggled Dark Mode"
    return True, ("Switched to Dark Mode" if mode else "Switched to Light Mode")


def _try_instant_appearance(low: str) -> tuple[bool, str]:
    """Handle macOS Dark Mode / Light Mode switching cleanly."""
    if re.fullmatch(r"toggle\s+(?:the\s+)?(?:dark\s+mode|light\s+mode|appearance|theme)|switch\s+(?:the\s+)?(?:appearance|theme)", low):
        return _set_mac_dark_mode(None)
    if re.fullmatch(
        r"(?:(?:switch\s+to|enable|turn\s+on|set|use|activate)\s+)?(?:the\s+)?dark\s+(?:mode|theme|appearance)"
        r"|(?:disable|turn\s+off)\s+(?:the\s+)?light\s+(?:mode|theme|appearance)",
        low,
    ):
        return _set_mac_dark_mode(True)
    if re.fullmatch(
        r"(?:(?:switch\s+to|enable|turn\s+on|set|use|activate)\s+)?(?:the\s+)?light\s+(?:mode|theme|appearance)"
        r"|(?:disable|turn\s+off)\s+(?:the\s+)?dark\s+(?:mode|theme|appearance)",
        low,
    ):
        return _set_mac_dark_mode(False)
    return False, ""


def _try_instant_media(low: str) -> tuple[bool, str]:
    """Handle global macOS media playback controls via native HID media keys (<5 ms)."""
    if low in (
        "next track",
        "next song",
        "skip track",
        "skip song",
        "skip this track",
        "skip this song",
        "skip to next track",
        "skip to next song",
        "play next track",
        "play next song",
    ):
        if _post_hid_media_key(_NX_KEYTYPE_NEXT):
            return True, "Skipped to next track"
    if low in (
        "previous track",
        "previous song",
        "prev track",
        "prev song",
        "last track",
        "last song",
        "go back a track",
        "go back a song",
        "play previous track",
        "play previous song",
    ):
        if _post_hid_media_key(_NX_KEYTYPE_PREVIOUS):
            return True, "Previous track"
    if low in (
        "play",
        "pause",
        "play pause",
        "play/pause",
        "toggle playback",
        "toggle play pause",
        "pause music",
        "play music",
        "resume music",
        "pause playback",
        "resume playback",
        "pause media",
        "play media",
        "resume media",
        "pause song",
        "pause track",
        "resume song",
        "resume track",
        "pause video",
        "resume video",
    ):
        if _post_hid_media_key(_NX_KEYTYPE_PLAY):
            return True, "Toggled play/pause"
    return False, ""


def _take_mac_screenshot(save_to_desktop: bool) -> tuple[bool, str]:
    """Capture screen silently via /usr/sbin/screencapture (clipboard or Desktop PNG)."""
    try:
        if save_to_desktop:
            desktop = Path.home() / "Desktop"
            desktop.mkdir(parents=True, exist_ok=True)
            stamp = time.strftime("%Y%m%d_%H%M%S")
            out_path = desktop / f"Screenshot_{stamp}.png"
            idx = 1
            while out_path.exists():
                out_path = desktop / f"Screenshot_{stamp}_{idx}.png"
                idx += 1
            res = subprocess.run(
                ["/usr/sbin/screencapture", "-x", str(out_path)],
                capture_output=True,
                timeout=2,
                check=False,
            )
            if res.returncode == 0 and out_path.is_file():
                return True, f"Saved screenshot to Desktop/{out_path.name}"
            return False, ""

        res = subprocess.run(
            ["/usr/sbin/screencapture", "-x", "-c"],
            capture_output=True,
            timeout=2,
            check=False,
        )
        if res.returncode == 0:
            return True, "Copied screenshot to clipboard"
    except Exception:
        pass
    return False, ""


def _try_instant_screenshot(low: str) -> tuple[bool, str]:
    """Handle silent macOS screenshot to clipboard or Desktop file."""
    if low in (
        "screenshot",
        "take screenshot",
        "take a screenshot",
        "capture screen",
        "capture the screen",
        "screen capture",
        "grab screenshot",
        "grab a screenshot",
        "screenshot to clipboard",
        "take screenshot to clipboard",
        "take a screenshot to clipboard",
        "copy screenshot",
        "copy a screenshot",
        "copy screenshot to clipboard",
        "copy screen",
    ):
        return _take_mac_screenshot(save_to_desktop=False)
    if low in (
        "save screenshot",
        "save a screenshot",
        "save screen capture",
        "save screenshot to desktop",
        "save a screenshot to desktop",
        "screenshot to desktop",
        "take screenshot to desktop",
        "take a screenshot to desktop",
        "screenshot to file",
        "save screenshot to file",
    ):
        return _take_mac_screenshot(save_to_desktop=True)
    return False, ""


def _sleep_mac_display() -> tuple[bool, str]:
    try:
        res = subprocess.run(
            ["/usr/bin/pmset", "displaysleepnow"],
            capture_output=True,
            timeout=2,
            check=False,
        )
        if res.returncode == 0:
            return True, "Put display to sleep"
    except Exception:
        pass
    return False, ""


def _lock_mac_screen() -> tuple[bool, str]:
    """Lock macOS screen immediately via native login.framework (with shortcut/pmset fallback)."""
    global _LOGIN_FRAMEWORK_LIB
    try:
        if _LOGIN_FRAMEWORK_LIB is None:
            lib = ctypes.CDLL("/System/Library/PrivateFrameworks/login.framework/Versions/Current/login")
            lib.SACLockScreenImmediate.argtypes = []
            lib.SACLockScreenImmediate.restype = None
            _LOGIN_FRAMEWORK_LIB = lib
        _LOGIN_FRAMEWORK_LIB.SACLockScreenImmediate()
        return True, "Locked screen"
    except Exception:
        pass
    if _post_key_chord(["control", "cmd", "q"]):
        return True, "Locked screen"
    ok, _ = _sleep_mac_display()
    if ok:
        return True, "Locked screen"
    return False, ""


def _try_instant_power(low: str) -> tuple[bool, str]:
    """Handle explicit display sleep and screen lock commands safely."""
    if low in (
        "sleep display",
        "sleep the display",
        "display sleep",
        "sleep screen",
        "sleep the screen",
        "turn off screen",
        "turn off the screen",
        "turn off display",
        "turn off the display",
        "screen off",
    ):
        return _sleep_mac_display()
    if low in (
        "lock screen",
        "lock the screen",
        "lock my screen",
        "lock my mac",
        "lock mac",
        "lock the mac",
        "lock computer",
        "lock my computer",
        "lock the computer",
    ):
        return _lock_mac_screen()
    return False, ""


def _cocoa_rect_to_ax(primary_h: float, x: float, y: float, w: float, h: float) -> tuple[float, float, float, float]:
    """Convert Cocoa bottom-left screen coordinates to Quartz/AX top-left coordinates."""
    return (float(x), float(primary_h - (y + h)), float(w), float(h))


def _compute_snap_rect(
    vis_x: float,
    vis_y: float,
    vis_w: float,
    vis_h: float,
    mode: str,
    cur_w: float | None = None,
    cur_h: float | None = None,
) -> tuple[float, float, float, float]:
    """Compute target AX window frame (x, y, w, h) within a display's visible frame."""
    if mode == "maximize":
        return (vis_x, vis_y, vis_w, vis_h)
    if mode == "left":
        left_w = float(int(vis_w // 2))
        return (vis_x, vis_y, left_w, vis_h)
    if mode == "right":
        left_w = float(int(vis_w // 2))
        return (vis_x + left_w, vis_y, vis_w - left_w, vis_h)
    if mode == "center":
        if cur_w is not None and cur_h is not None and cur_w > 50 and cur_h > 50:
            if cur_w >= vis_w * 0.95 and cur_h >= vis_h * 0.95:
                tw = float(round(vis_w * 0.75))
                th = float(round(vis_h * 0.80))
            else:
                tw = min(float(cur_w), vis_w)
                th = min(float(cur_h), vis_h)
        else:
            tw = float(round(vis_w * 0.70))
            th = float(round(vis_h * 0.78))
        tx = vis_x + float(round((vis_w - tw) / 2.0))
        ty = vis_y + float(round((vis_h - th) / 2.0))
        return (tx, ty, tw, th)
    raise ValueError(f"Unsupported snap mode: {mode}")


def _snap_frontmost_window(mode: str) -> tuple[bool, str]:
    """Snap/resize the frontmost macOS window via AXUIElement + NSScreen.visibleFrame (<15 ms)."""
    try:
        import AppKit  # type: ignore[import-not-found]
        import ApplicationServices as AS  # type: ignore[import-not-found]
        import Quartz  # type: ignore[import-not-found]

        if not AS.AXIsProcessTrusted():
            return False, ""
        front = AppKit.NSWorkspace.sharedWorkspace().frontmostApplication()
        if front is None:
            return False, ""
        app_ref = AS.AXUIElementCreateApplication(int(front.processIdentifier()))
        win = None
        for attr in ("AXFocusedWindow", "AXMainWindow"):
            err, val = AS.AXUIElementCopyAttributeValue(app_ref, attr, None)
            if err == 0 and val is not None:
                win = val
                break
        if win is None:
            err, wins = AS.AXUIElementCopyAttributeValue(app_ref, "AXWindows", None)
            if err == 0 and wins and len(wins) > 0:
                win = wins[0]
        if win is None:
            return False, ""

        cur_x: float | None = None
        cur_y: float | None = None
        cur_w: float | None = None
        cur_h: float | None = None
        err_p, pos_ref = AS.AXUIElementCopyAttributeValue(win, "AXPosition", None)
        if err_p == 0 and pos_ref is not None:
            ok_p, pt = AS.AXValueGetValue(pos_ref, AS.kAXValueCGPointType, None)
            if ok_p:
                cur_x, cur_y = float(pt.x), float(pt.y)
        err_s, size_ref = AS.AXUIElementCopyAttributeValue(win, "AXSize", None)
        if err_s == 0 and size_ref is not None:
            ok_s, sz = AS.AXValueGetValue(size_ref, AS.kAXValueCGSizeType, None)
            if ok_s:
                cur_w, cur_h = float(sz.width), float(sz.height)

        screens = list(AppKit.NSScreen.screens() or [])
        if not screens:
            return False, ""
        primary_h = float(screens[0].frame().size.height)
        target_screen = AppKit.NSScreen.mainScreen() or screens[0]
        if cur_x is not None and cur_y is not None and cur_w is not None and cur_h is not None:
            cx = cur_x + cur_w / 2.0
            cy = cur_y + cur_h / 2.0
            for scr in screens:
                sf = scr.frame()
                sx, sy, sw, sh = _cocoa_rect_to_ax(primary_h, sf.origin.x, sf.origin.y, sf.size.width, sf.size.height)
                if sx <= cx <= sx + sw and sy <= cy <= sy + sh:
                    target_screen = scr
                    break

        vf = target_screen.visibleFrame()
        vx, vy, vw, vh = _cocoa_rect_to_ax(primary_h, vf.origin.x, vf.origin.y, vf.size.width, vf.size.height)
        tx, ty, tw, th = _compute_snap_rect(vx, vy, vw, vh, mode, cur_w=cur_w, cur_h=cur_h)

        pos_val = AS.AXValueCreate(AS.kAXValueCGPointType, Quartz.CGPoint(tx, ty))
        size_val = AS.AXValueCreate(AS.kAXValueCGSizeType, Quartz.CGSize(tw, th))
        e1 = AS.AXUIElementSetAttributeValue(win, "AXPosition", pos_val)
        e2 = AS.AXUIElementSetAttributeValue(win, "AXSize", size_val)
        e3 = AS.AXUIElementSetAttributeValue(win, "AXPosition", pos_val)
        if e1 == 0 or e2 == 0 or e3 == 0:
            labels = {
                "maximize": "Maximized window",
                "left": "Snapped window left",
                "right": "Snapped window right",
                "center": "Centered window",
            }
            return True, labels[mode]
    except Exception:
        pass
    return False, ""


def _try_instant_window_snap(low: str) -> tuple[bool, str]:
    """Handle fast native window snapping and centering commands."""
    if low in (
        "maximize",
        "maximize window",
        "maximize the window",
        "maximize this window",
        "fill screen",
        "fill window",
        "expand window",
    ):
        return _snap_frontmost_window("maximize")
    if low in (
        "snap left",
        "tile left",
        "move window left",
        "snap window left",
        "tile window left",
        "left half",
        "window left",
        "snap to left",
        "tile to left",
        "snap left half",
        "tile left half",
        "snap to left half",
        "move to left half",
        "move window to left",
        "move window to the left",
        "move window to left half",
    ):
        return _snap_frontmost_window("left")
    if low in (
        "snap right",
        "tile right",
        "move window right",
        "snap window right",
        "tile window right",
        "right half",
        "window right",
        "snap to right",
        "tile to right",
        "snap right half",
        "tile right half",
        "snap to right half",
        "move to right half",
        "move window to right",
        "move window to the right",
        "move window to right half",
    ):
        return _snap_frontmost_window("right")
    if low in ("center window", "center the window", "center this window", "center active window"):
        return _snap_frontmost_window("center")
    return False, ""


def _find_control_center_clock_ax() -> Any:
    """Locate the ControlCenter Clock menu bar extra via Accessibility (<5 ms when trusted)."""
    try:
        import AppKit  # type: ignore[import-not-found]
        import ApplicationServices as AS  # type: ignore[import-not-found]

        if not AS.AXIsProcessTrusted():
            return None
        cc_pid = None
        for app in AppKit.NSWorkspace.sharedWorkspace().runningApplications():
            if str(app.bundleIdentifier() or "") == "com.apple.controlcenter":
                cc_pid = int(app.processIdentifier())
                break
        if cc_pid is None:
            return None
        app_ref = AS.AXUIElementCreateApplication(cc_pid)
        err, extras = AS.AXUIElementCopyAttributeValue(app_ref, "AXExtrasMenuBar", None)
        if err != 0 or extras is None:
            err, extras = AS.AXUIElementCopyAttributeValue(app_ref, "AXMenuBar", None)
        if err != 0 or extras is None:
            return None
        err, children = AS.AXUIElementCopyAttributeValue(extras, "AXChildren", None)
        if err != 0 or not children:
            return None
        for item in children:
            for attr in ("AXIdentifier", "AXDescription", "AXTitle"):
                e, val = AS.AXUIElementCopyAttributeValue(item, attr, None)
                if e == 0 and isinstance(val, str):
                    vlow = val.lower()
                    if "clock" in vlow or "com.apple.menuextra.clock" in vlow:
                        return item
    except Exception:
        pass
    return None


def _toggle_notification_center() -> tuple[bool, str]:
    """Open or close macOS Notification Center via AX Clock press or Globe+N shortcut."""
    try:
        import ApplicationServices as AS  # type: ignore[import-not-found]

        clock_item = _find_control_center_clock_ax()
        if clock_item is not None and AS.AXUIElementPerformAction(clock_item, "AXPress") == 0:
            return True, "Toggled Notification Center"
    except Exception:
        pass
    if _post_key_chord(["fn", "n"]):
        return True, "Toggled Notification Center"
    return False, ""


def _toggle_do_not_disturb() -> tuple[bool, str]:
    """Toggle Do Not Disturb via Option-click on ControlCenter Clock menu extra when AX trusted."""
    try:
        import ApplicationServices as AS  # type: ignore[import-not-found]
        import Quartz  # type: ignore[import-not-found]

        clock_item = _find_control_center_clock_ax()
        if clock_item is None:
            return False, ""
        ep, pos_ref = AS.AXUIElementCopyAttributeValue(clock_item, "AXPosition", None)
        es, size_ref = AS.AXUIElementCopyAttributeValue(clock_item, "AXSize", None)
        if ep != 0 or es != 0 or pos_ref is None or size_ref is None:
            return False, ""
        ok_p, pt = AS.AXValueGetValue(pos_ref, AS.kAXValueCGPointType, None)
        ok_s, sz = AS.AXValueGetValue(size_ref, AS.kAXValueCGSizeType, None)
        if not ok_p or not ok_s:
            return False, ""
        cx = float(pt.x) + float(sz.width) / 2.0
        cy = float(pt.y) + float(sz.height) / 2.0
        orig = Quartz.CGEventGetLocation(Quartz.CGEventCreate(None))
        src = Quartz.CGEventSourceCreate(Quartz.kCGEventSourceStateHIDSystemState)
        for etype in (Quartz.kCGEventLeftMouseDown, Quartz.kCGEventLeftMouseUp):
            ev = Quartz.CGEventCreateMouseEvent(src, etype, (cx, cy), Quartz.kCGMouseButtonLeft)
            Quartz.CGEventSetFlags(ev, Quartz.kCGEventFlagMaskAlternate)
            Quartz.CGEventPost(Quartz.kCGHIDEventTap, ev)
        restore = Quartz.CGEventCreateMouseEvent(src, Quartz.kCGEventMouseMoved, (orig.x, orig.y), Quartz.kCGMouseButtonLeft)
        Quartz.CGEventPost(Quartz.kCGHIDEventTap, restore)
        return True, "Toggled Do Not Disturb"
    except Exception:
        return False, ""


def _try_instant_system_ui(low: str) -> tuple[bool, str]:
    """Handle safe non-destructive macOS UI triggers (Notifications, DND, Desktop, Spotlight, Windows)."""
    if low in (
        "open notifications",
        "notification center",
        "open notification center",
        "show notifications",
        "show notification center",
        "toggle notifications",
        "toggle notification center",
        "close notifications",
        "close notification center",
        "hide notifications",
        "notifications",
    ):
        return _toggle_notification_center()
    if low in ("do not disturb", "toggle do not disturb", "dnd", "toggle dnd"):
        return _toggle_do_not_disturb()
    if low in ("show desktop", "hide all windows", "reveal desktop", "go to desktop"):
        if _post_key_chord(["cmd", "f3"]):
            return True, "Toggled Show Desktop"
        return False, ""
    if low in ("spotlight", "open spotlight", "show spotlight", "spotlight search"):
        if _post_key_chord(["cmd", "space"]):
            return True, "Opened Spotlight"
        return False, ""
    if low in ("switch window", "next window", "cycle window", "cycle windows", "other window"):
        if _post_key_chord(["cmd", "`"]):
            return True, "Switched window"
        return False, ""
    if low in ("previous window", "prev window"):
        if _post_key_chord(["cmd", "shift", "`"]):
            return True, "Previous window"
        return False, ""
    if low in (
        "command k",
        "press command k",
        "hit command k",
        "cmd k",
        "press cmd k",
        "comment k",
        "press comment k",
        "flashlight comment k",
        "command kay",
        "press command kay",
        "open switcher",
        "quick switcher",
        "open quick switcher",
        "command palette",
        "open command palette",
    ):
        if _post_key_chord(["cmd", "k"]):
            return True, "Pressed Cmd+K"
        return False, ""
    m_cmd = re.fullmatch(r"(?:press|hit)\s+(?:command|cmd)\s+([a-z0-9\[\],/])", low)
    if m_cmd:
        key = m_cmd.group(1)
        if key != "q" and _post_key_chord(["cmd", key]):
            return True, f"Pressed Cmd+{key.upper()}"
        return False, ""
    m_close = re.fullmatch(
        r"close(?:\s+(?:this|the|current|active))?\s+(?:(window|tab)(?:\s+(?:of|in)\s+(.+))?|(.+?)\s+(window|tab))",
        low,
    )
    if m_close:
        kind = m_close.group(1) or m_close.group(4) or "window"
        raw_target = (m_close.group(2) or m_close.group(3) or "").strip()
        if raw_target:
            app_name = _resolve_app_name(raw_target)
            if not app_name:
                return False, ""
            _run_open_app(app_name)
            time.sleep(0.08)
            if _post_key_chord(["cmd", "w"]):
                return True, f"Closed {app_name} {kind}"
            return False, ""
        if _post_key_chord(["cmd", "w"]):
            return True, f"Closed {kind}"
        return False, ""
    return False, ""


def _is_safe_instant_search(query: str) -> bool:
    """Only run zero-LLM instant search on clean, complete, non-correction queries.

    Incomplete trailing thoughts ("benchmarks of", "benchmarks off"), self-corrections
    ("no I mean ..."), and tech ASR homophones ("coin 4", "match marks") are routed
    to the warm Freefall Brain so the LLM repairs ASR and edits the search bar cleanly.
    """
    q = query.strip(" .!?\"'")
    if len(q) < 2 or len(q) > 200:
        return False
    if _LLM_NEEDED_SEARCH_RX.search(q):
        return False
    words = re.findall(r"[a-z0-9']+", q.lower())
    if not words:
        return False
    if words[-1] in _INCOMPLETE_SEARCH_ENDINGS:
        return False
    return True


def _set_mac_volume_abs(pct: int) -> tuple[bool, str]:
    clamped = max(0, min(100, pct))
    res = subprocess.run(
        ["/usr/bin/osascript", "-e", f"set volume output volume {clamped} without output muted"],
        capture_output=True,
        timeout=2,
        check=False,
    )
    return (res.returncode == 0), f"Volume set to {clamped}%"


def _adjust_mac_volume_delta(delta: int) -> tuple[bool, str]:
    script = (
        "set cur to output volume of (get volume settings)\n"
        f"set nxt to cur + ({delta})\n"
        "if nxt < 0 then set nxt to 0\n"
        "if nxt > 100 then set nxt to 100\n"
        "set volume output volume nxt without output muted\n"
        "return nxt"
    )
    res = subprocess.run(["/usr/bin/osascript", "-e", script], capture_output=True, text=True, timeout=2, check=False)
    if res.returncode == 0:
        val = res.stdout.strip() or "?"
        return True, f"Volume set to {val}%"
    return False, ""


def _set_mac_mute(muted: bool) -> tuple[bool, str]:
    flag = "true" if muted else "false"
    res = subprocess.run(
        ["/usr/bin/osascript", "-e", f"set volume output muted {flag}"],
        capture_output=True,
        timeout=2,
        check=False,
    )
    return (res.returncode == 0), ("Muted audio" if muted else "Unmuted audio")


def _try_instant_volume(low: str) -> tuple[bool, str]:
    """Handle macOS volume commands natively in ~35 ms instead of multi-turn UI clicking."""
    if low in ("mute", "mute audio", "mute volume", "mute sound", "mute mac"):
        return _set_mac_mute(True)
    if low in ("unmute", "unmute audio", "unmute volume", "unmute sound"):
        return _set_mac_mute(False)
    m = re.fullmatch(
        r"(?:set|put|make|change)?\s*(?:the\s+)?(?:mac\s+)?(?:volume|sound|audio)\s+(?:to\s+|at\s+)?(\d{1,3})\s*%?",
        low,
    )
    if m:
        return _set_mac_volume_abs(int(m.group(1)))
    m = re.fullmatch(
        r"(?:lower|decrease|reduce|turn\s+down|drop)\s+(?:the\s+)?(?:mac\s+)?(?:volume|sound|audio)(?:\s+by\s+(\d{1,3})\s*%?)?",
        low,
    )
    if m:
        delta = -int(m.group(1)) if m.group(1) else -15
        return _adjust_mac_volume_delta(delta)
    m = re.fullmatch(
        r"(?:raise|increase|turn\s+up|boost)\s+(?:the\s+)?(?:mac\s+)?(?:volume|sound|audio)(?:\s+by\s+(\d{1,3})\s*%?)?",
        low,
    )
    if m:
        delta = int(m.group(1)) if m.group(1) else 15
        return _adjust_mac_volume_delta(delta)
    if low in ("volume up", "louder", "sound up"):
        return _adjust_mac_volume_delta(15)
    if low in ("volume down", "quieter", "softer", "sound down"):
        return _adjust_mac_volume_delta(-15)
    return False, ""


def try_instant_action(raw_task: str) -> tuple[bool, str]:
    """Execute common Mac/browser commands locally in <40 ms with zero LLM calls."""
    if _ACK_ONLY_RX.fullmatch((raw_task or "").strip()):
        return True, "Done"
    phrase = _clean_phrase(raw_task)
    if not phrase:
        return False, ""
    low = phrase.lower()
    if _ACK_ONLY_RX.fullmatch(low):
        return True, "Done"

    # Keep multi-clause compound phrases out of instant match except clean "search for ..." / "type ...".
    is_search = bool(re.match(r"^(?:search(?:\s+for)?|google|look\s+up)\s+(.+)$", phrase, re.I))
    is_type = bool(re.match(r"^type\s+(.+)$", phrase, re.I))
    if not is_search and not is_type and _has_multi_step_words(phrase):
        return False, ""

    # 0. Native macOS OS instant controls (volume, brightness, appearance, media, screenshots, power, window snap, system UI)
    for handler in (
        _try_instant_volume,
        _try_instant_brightness,
        _try_instant_appearance,
        _try_instant_media,
        _try_instant_screenshot,
        _try_instant_power,
        _try_instant_window_snap,
        _try_instant_system_ui,
    ):
        ok, desc = handler(low)
        if ok:
            return True, desc

    # 1. Minimize / Hide / Focus / Open App (<35 ms!)
    m = re.fullmatch(r"minimize(?:\s+(?:the\s+)?(.+?))?(?:\s+window)?", phrase, re.I)
    if m:
        target = (m.group(1) or "").strip()
        if target and target.lower() not in ("this", "it", "window", "current", "the window"):
            app_name = _resolve_app_name(target)
            if not app_name:
                return False, ""
            _run_open_app(app_name)
            time.sleep(0.08)
        if _post_key_chord(["cmd", "m"]):
            return True, f"Minimized {target or 'window'}"

    m = re.fullmatch(r"hide(?:\s+(?:the\s+)?(.+))?", phrase, re.I)
    if m:
        target = (m.group(1) or "").strip()
        if target and target.lower() not in ("this", "it", "window", "app"):
            app_name = _resolve_app_name(target)
            if not app_name:
                return False, ""
            _run_open_app(app_name)
            time.sleep(0.08)
        if _post_key_chord(["cmd", "h"]):
            return True, f"Hid {target or 'app'}"

    m = re.fullmatch(r"(?:open|launch|switch\s+to|focus|show|bring\s+up|go\s+to)\s+(.+)", phrase, re.I)
    if m:
        target = m.group(1).strip()
        # Direct URL or known site shortcut
        tlow = target.lower()
        if tlow in SITE_SHORTCUTS and phrase.lower().startswith(("go to", "open")):
            if _run_open_url(SITE_SHORTCUTS[tlow]):
                return True, f"Opened {target}"
        if re.fullmatch(r"(?:https?://)?[a-z0-9-]+(?:\.[a-z0-9-]+)+(?:/\S*)?", tlow):
            url = target if tlow.startswith(("http://", "https://")) else f"https://{target}"
            if _run_open_url(url):
                return True, f"Opened {target}"
        app_name = _resolve_app_name(target)
        if app_name and _run_open_app(app_name):
            return True, f"Opened {app_name}"

    # 2. Instant web search ONLY when a browser is frontmost OR the user explicitly asked to search Google/the web.
    # Never hijack in-app "search for ..." inside Antigravity/Cursor/Slack/Finder by opening Chrome!
    m = re.fullmatch(
        r"(?:(google|search\s+google(?:\s+for)?|search\s+(?:the\s+)?web(?:\s+for)?|search\s+online(?:\s+for)?)|search(?:\s+for)?|look\s+up)\s+(.+)",
        phrase,
        re.I,
    )
    if m:
        explicit_web = bool(m.group(1))
        query = m.group(2).strip(" .!?\"'")
        if not _is_safe_instant_search(query):
            return False, ""
        front = _frontmost_app_name().lower()
        if any(b in front for b in _BROWSER_NAMES):
            if _post_key_chord(["cmd", "l"]):
                time.sleep(0.06)
                if _post_text_and_enter(query, press_enter=True):
                    return True, f"Searched: {query}"
        elif explicit_web:
            from urllib.parse import quote_plus

            if _run_open_url(f"https://www.google.com/search?q={quote_plus(query)}"):
                return True, f"Searched Google: {query}"

    # 3. Direct typing
    m = re.fullmatch(r"type\s+(.+)", phrase, re.I)
    if m:
        txt = m.group(1).strip()
        if len(txt) >= 2 and txt[0] == txt[-1] and txt[0] in "\"'":
            txt = txt[1:-1]
        if txt and len(txt) <= 300 and _post_text_and_enter(txt, press_enter=False):
            return True, f"Typed {len(txt)} chars"

    # 4. Instant scrolling
    m = re.fullmatch(
        r"(?:scroll|go)\s+(up|down)(?:\s+(?:a\s+lot|more|a\s+page|page|half\s+a\s+page|(\d{1,2})))?",
        low,
    )
    if m:
        direction = m.group(1)
        mag = 420
        if "page" in low:
            mag = 760
        elif "a lot" in low:
            mag = 680
        elif m.group(2):
            mag = min(int(m.group(2)), 15) * 120
        dy = mag if direction == "down" else -mag
        if _post_scroll_center(dy):
            return True, f"Scrolled {direction}"

    if low in ("page down", "next page"):
        if _post_scroll_center(760):
            return True, "Scrolled page down"
    if low in ("page up", "previous page"):
        if _post_scroll_center(-760):
            return True, "Scrolled page up"

    # 5. Instant Mac & Browser shortcuts
    front = _frontmost_app_name().lower()
    in_browser = any(b in front for b in _BROWSER_NAMES)
    chord_map: dict[str, tuple[list[str], str, bool]] = {
        "new tab": (["cmd", "t"], "Opened new tab", True),
        "open new tab": (["cmd", "t"], "Opened new tab", True),
        "close tab": (["cmd", "w"], "Closed tab", True),
        "reopen tab": (["cmd", "shift", "t"], "Reopened tab", True),
        "reopen closed tab": (["cmd", "shift", "t"], "Reopened tab", True),
        "next tab": (["control", "tab"], "Next tab", False),
        "previous tab": (["control", "shift", "tab"], "Previous tab", False),
        "fullscreen": (["control", "cmd", "f"], "Toggled fullscreen", False),
        "full screen": (["control", "cmd", "f"], "Toggled fullscreen", False),
        "go back": (["cmd", "["], "Went back", True),
        "back": (["cmd", "["], "Went back", True),
        "go forward": (["cmd", "]"], "Went forward", True),
        "reload": (["cmd", "r"], "Reloaded page", True),
        "refresh": (["cmd", "r"], "Refreshed page", True),
        "refresh page": (["cmd", "r"], "Refreshed page", True),
        "reload page": (["cmd", "r"], "Reloaded page", True),
        "zoom in": (["cmd", "="], "Zoomed in", False),
        "zoom out": (["cmd", "-"], "Zoomed out", False),
        "undo": (["cmd", "z"], "Undid action", False),
        "redo": (["cmd", "shift", "z"], "Redid action", False),
        "copy": (["cmd", "c"], "Copied", False),
        "paste": (["cmd", "v"], "Pasted", False),
        "select all": (["cmd", "a"], "Selected all", False),
        "save": (["cmd", "s"], "Saved", False),
        "enter": (["return"], "Pressed Return", False),
        "press enter": (["return"], "Pressed Return", False),
        "hit enter": (["return"], "Pressed Return", False),
        "return": (["return"], "Pressed Return", False),
        "escape": (["escape"], "Pressed Escape", False),
        "press escape": (["escape"], "Pressed Escape", False),
        "switch app": (["cmd", "tab"], "Switched app", False),
        "next space": (["control", "right"], "Next Space", False),
        "previous space": (["control", "left"], "Previous Space", False),
        "mission control": (["control", "up"], "Mission Control", False),
    }
    if low in chord_map:
        keys, desc, browser_only = chord_map[low]
        if (not browser_only) or in_browser:
            if _post_key_chord(keys):
                return True, desc

    return False, ""


class WarmFreefallDaemon:
    """Persistent low-overhead local daemon keeping capture + provider warm across streamed clauses."""

    def __init__(self) -> None:
        self.queue: asyncio.Queue[tuple[str, bool, asyncio.Future[dict] | None]] = asyncio.Queue()
        self.active_task: asyncio.Task[None] | None = None
        self.last_activity = time.monotonic()
        self.stop_event = asyncio.Event()
        self.capturer: Any = None
        self.ring: Any = None
        self.clock: Any = None
        self.provider: Any = None
        self.provider_spec: str = ""
        self.decider: Any = None
        self.decider_spec: str = ""
        self.cfg: Any = None
        self.log_fh: Any = None
        self.recent_history: list[tuple[float, str, str]] = []

    def _log(self, line: str) -> None:
        if self.log_fh is not None:
            try:
                ts = time.strftime("%H:%M:%S")
                self.log_fh.write(f"[{ts}] {line}\n")
            except Exception:
                pass

    def _prune_history(self) -> None:
        cutoff = time.monotonic() - VOICE_HISTORY_TTL_S
        self.recent_history = [item for item in self.recent_history if item[0] >= cutoff][-VOICE_HISTORY_MAX:]

    def _record_history(self, utterance: str, outcome: str) -> None:
        self._prune_history()
        self.recent_history.append((time.monotonic(), utterance[:200], outcome[:160]))
        if len(self.recent_history) > VOICE_HISTORY_MAX:
            self.recent_history = self.recent_history[-VOICE_HISTORY_MAX:]

    def _ensure_warm_pipeline(self) -> None:
        from freefall.capture.backends import make_backend
        from freefall.capture.capturer import Capturer
        from freefall.capture.displays import pick_display
        from freefall.capture.gate import ChangeGate
        from freefall.capture.ring import FrameRing
        from freefall.clock import SessionClock
        from freefall.config import load_config
        from freefall.decide import get_decider
        from freefall.providers import get_provider

        load_gemini_key_into_env()
        register_agy_provider()

        cfg = load_config()
        cfg.dry_run = False
        cfg.runs_dir = str(SUPPORT_DIR / "runs")
        # Speed optimization: 1024px @ quality 65 cuts screenshot payload ~3x for faster vision prefill.
        cfg.max_edge = min(getattr(cfg, "max_edge", 1280), 1024)
        cfg.jpeg_quality = min(getattr(cfg, "jpeg_quality", 80), 65)
        if cfg.provider.startswith("openai-compatible:"):
            base_urls = getattr(cfg, "base_urls", None)
            if isinstance(base_urls, dict) and not base_urls.get("openai-compatible"):
                base_urls["openai-compatible"] = os.environ.get("SPLASH_BASE_URL", "http://127.0.0.1:8000/v1")
        self.cfg = cfg

        if self.capturer is None:
            self.clock = SessionClock()
            self.ring = FrameRing(cfg.ring_size)
            self.capturer = Capturer(
                make_backend("auto", cfg.exclude_bundle_ids),
                pick_display(cfg.display),
                self.clock,
                self.ring,
                fps=cfg.fps,
                max_edge=cfg.max_edge,
                jpeg_quality=cfg.jpeg_quality,
                gate=ChangeGate(cfg.change_threshold, cfg.heartbeat_s),
            ).start()
            self._log("Warm ScreenCaptureKit capturer started")

        if self.provider is None or self.provider_spec != cfg.provider:
            self.provider = get_provider(cfg.provider, cfg)
            self.provider_spec = cfg.provider
            self._log(f"Warm provider ready: {cfg.provider}")

        if self.decider is None or self.decider_spec != cfg.decider:
            self.decider = get_decider(cfg.decider, cfg)
            self.decider_spec = cfg.decider

    async def _run_brain_task(self, task_text: str, *, dry_run: bool = False) -> dict[str, Any]:
        from freefall.act.ax import element_chain
        from freefall.act.backend import make_input_backend
        from freefall.act.executor import Executor
        from freefall.act.focus import make_front_app
        from freefall.brain import Brain, BrainConfig, Printer
        from freefall.capture.displays import cursor_position
        from freefall.safety import KillSwitch, SafetyGate
        from freefall.tasks import TaskStore
        from freefall.telemetry import Telemetry

        self._ensure_warm_pipeline()
        cfg = self.cfg
        live = not dry_run
        tele = Telemetry(cfg.runs_dir, self.clock)
        killswitch = KillSwitch()
        exec_backend = make_input_backend(live)
        executor = Executor(exec_backend, self.clock, killswitch, live=live)
        async def _voice_scoped_confirm(cmd: Any, verdict: Any) -> bool:
            """Allow cmd+w ONLY when the user explicitly asked to close a window or tab."""
            del verdict
            if getattr(cmd, "verb", "") == "press":
                keys = {str(k).lower() for k in (getattr(cmd, "args", {}) or {}).get("keys", [])}
                if keys == {"cmd", "w"} and re.search(r"\bclose\b", task_text, re.I):
                    return True
            return False

        gate = SafetyGate(
            self.decider,
            threshold=cfg.risk_threshold,
            timeout_s=cfg.risk_timeout_s,
            mode=cfg.risk_check,
            confirm=_voice_scoped_confirm,
            live=live,
            confirmations=False,
            fast_path=cfg.risk_fast_path,
        )
        tasks = TaskStore(Path(cfg.data_dir) / "tasks.sqlite", session=tele.session_id)
        base_printer = Printer(self.clock, out=self.log_fh or sys.stderr)

        class _StreamingPrinter:
            def __call__(self, msg: str) -> None:
                base_printer(msg)
                human = _humanize_brain_log_line(msg)
                if human:
                    emit_live_event("running", human)

            def raw(self, msg: str) -> None:
                base_printer.raw(msg)

        brain = Brain(
            provider=self.provider,
            decider=self.decider,
            ring=self.ring,
            executor=executor,
            gate=gate,
            clock=self.clock,
            telemetry=tele,
            tasks=tasks,
            killswitch=killswitch,
            printer=_StreamingPrinter(),
            cursor=cursor_position,
            ax_chain=element_chain,
            front_app=make_front_app() if live else None,
            config=BrainConfig(
                max_turns=min(cfg.turns_for("drive" if live else "dry-run"), 6),
                max_seconds=min(cfg.max_seconds, 45.0),
                max_tokens=min(cfg.max_tokens, 300),
                frames_per_turn=1,
                app_response_timeout_s=0.45,
                coordinate_space=cfg.coordinate_space,
                language=cfg.stt_language,
                dry_run=dry_run,
                verify_done=False,
                early_done_threshold=None,
                show_events=False,
                draw=False,
            ),
        )

        # Feed rolling voice-call memory and ASR homophone correction guidance into Brain context.
        self._prune_history()
        if self.recent_history:
            brain.transcript.extend(u for _, u, _ in self.recent_history[-4:])
            recent_outcomes = "; ".join(f'"{u}" -> {o}' for _, u, o in self.recent_history[-4:])
            brain.hints.append(f"Recent voice call turns (oldest to newest): {recent_outcomes}")
        brain.transcript.append(task_text)
        brain.hints.append(
            "Live voice call transcript: fix obvious speech-to-text homophones before typing "
            "(for example 'coin 4'/'coin for'/'coin four'/'coen 4' means 'Qwen 4', "
            "'match marks' means 'benchmarks', 'anti gravity' means 'Antigravity', "
            "'black well' means 'Blackwell', 'bear metal'/'their metal' means 'bare metal', "
            "'comment k'/'command kay' means press cmd+k)."
        )
        brain.hints.append(
            "App navigation rules: NEVER click or type into a chat/message composer box "
            "(such as Antigravity 'Ask anything...', Slack message box, or Claude/Codex input) "
            "when the user asks to switch sessions, find a chat, open a file, or press a shortcut. "
            "In Antigravity, Cursor, VS Code, or Slack, if the requested session or conversation "
            "is not visible in the sidebar, press cmd+k to open the quick switcher and type the "
            "session name there (or scroll the left sidebar) instead of opening Spotlight or a browser."
        )
        brain.hints.append(
            "Voice continuation rules: if the user is correcting, refining, or completing a previous "
            "search or input visible on screen (or in recent turns), replace the existing search bar "
            "or address bar text (press cmd+l in a browser or select all with cmd+a) with the full "
            "corrected query and press return. If the utterance ends mid-thought on a dangling word "
            "like 'benchmarks of', focus the search bar and type what was said without pressing return "
            "so the user can finish speaking."
        )

        try:
            await self.ring.wait_first(timeout=5.0)
            res = await brain.run(task_text)
        finally:
            tele.close()
            try:
                close_fn = getattr(tasks, "close", None)
                if callable(close_fn):
                    close_fn()
                else:
                    conn = getattr(tasks, "_conn", None) or getattr(tasks, "conn", None)
                    if conn is not None:
                        conn.close()
            except Exception:
                pass

        summary = res.summary or res.error or res.status
        return {
            "status": res.status,
            "summary": str(summary),
            "error": res.error,
            "turns": res.turns,
            "commands": res.commands,
            "confirmed": list(brain.confirmed),
        }

    async def _execute_one(self, task_text: str, *, dry_run: bool = False) -> dict[str, Any]:
        t0 = time.monotonic()
        write_status("running", task_text, "Acting")
        emit_live_event("running", f"Heard: {task_text[:90]}")
        self._log(f"TASK (dry_run={dry_run}): {task_text}")
        try:
            # 1. Try <40 ms zero-LLM instant engine first (live mode only)!
            if not dry_run:
                matched, summary = await asyncio.to_thread(try_instant_action, task_text)
                if matched:
                    elapsed_ms = int((time.monotonic() - t0) * 1000.0)
                    self._record_history(task_text, summary)
                    self._log(f"INSTANT ({elapsed_ms} ms): {summary}")
                    write_status("finished", task_text, f"{summary} ({elapsed_ms} ms)")
                    emit_live_event("done", f"{summary} ({elapsed_ms} ms)")
                    return {
                        "ok": True,
                        "mode": "instant",
                        "elapsed_ms": elapsed_ms,
                        "summary": summary,
                    }

            # 2. Otherwise run on warm persistent Freefall Brain!
            provider_label = ALLOWED_PROVIDERS.get(self.provider_spec, ("local", "Planner"))[1]
            write_status("running", task_text, f"Planning ({provider_label})")
            emit_live_event("running", f"Planning ({provider_label})")
            brain_res = await self._run_brain_task(task_text, dry_run=dry_run)
            elapsed = time.monotonic() - t0
            summary = brain_res["summary"]
            self._record_history(task_text, summary)
            self._log(
                f"BRAIN ({elapsed:.1f}s, status={brain_res['status']}, "
                f"cmds={brain_res['commands']}): {summary}"
            )
            if brain_res["status"] == "error":
                safe = _sanitize_user_error(summary)
                write_status("error", task_text, safe)
                emit_live_event("error", safe)
            else:
                write_status("finished", task_text, f"{summary[:80]} ({elapsed:.1f}s)")
                emit_live_event("done", f"{summary[:110]} ({elapsed:.1f}s)")
            return {
                "ok": brain_res["status"] != "error",
                "mode": "brain",
                "elapsed_ms": int(elapsed * 1000.0),
                **brain_res,
            }
        except asyncio.CancelledError:
            self._log(f"CANCELLED: {task_text}")
            write_status("idle", task_text, "Stopped")
            emit_live_event("idle", "Stopped")
            raise
        except Exception as exc:
            import traceback

            if self.log_fh is not None:
                traceback.print_exc(file=self.log_fh)
            msg = f"{type(exc).__name__}: {str(exc)[:110]}"
            self._log(f"ERROR: {msg}")
            safe = _sanitize_user_error(msg)
            write_status("error", task_text, safe)
            emit_live_event("error", safe)
            return {"ok": False, "mode": "error", "error": msg}

    async def worker_loop(self) -> None:
        while not self.stop_event.is_set():
            try:
                task_text, dry_run, fut = await asyncio.wait_for(self.queue.get(), timeout=2.0)
            except asyncio.TimeoutError:
                if time.monotonic() - self.last_activity > DAEMON_IDLE_TIMEOUT_S:
                    self._log("Idle timeout reached; shutting down warm daemon")
                    self.stop_event.set()
                    break
                continue
            self.last_activity = time.monotonic()

            async def _run_and_resolve(t: str = task_text, dr: bool = dry_run, f: asyncio.Future[dict] | None = fut) -> None:
                try:
                    result = await self._execute_one(t, dry_run=dr)
                    if f is not None and not f.done():
                        f.set_result(result)
                except asyncio.CancelledError:
                    if f is not None and not f.done():
                        f.set_result({"ok": False, "mode": "cancelled", "error": "Stopped"})
                    raise
                except Exception as exc:
                    if f is not None and not f.done():
                        f.set_result({"ok": False, "mode": "error", "error": str(exc)})

            self.active_task = asyncio.create_task(_run_and_resolve())
            try:
                await self.active_task
            except asyncio.CancelledError:
                pass
            finally:
                self.active_task = None
                self.last_activity = time.monotonic()

    def cancel_all(self) -> None:
        while not self.queue.empty():
            try:
                _, _, fut = self.queue.get_nowait()
                if fut is not None and not fut.done():
                    fut.set_result({"ok": False, "mode": "cancelled", "error": "Stopped"})
            except asyncio.QueueEmpty:
                break
        if self.active_task is not None and not self.active_task.done():
            self.active_task.cancel()

    async def handle_client(
        self, reader: asyncio.StreamReader, writer: asyncio.StreamWriter
    ) -> None:
        try:
            raw = await asyncio.wait_for(reader.readline(), timeout=3.0)
            req = json.loads(raw.decode("utf-8", errors="replace"))
            op = req.get("op")
            self.last_activity = time.monotonic()
            if op == "enqueue":
                task = " ".join(str(req.get("task", "")).strip().split())
                dry_run = bool(req.get("dry_run", False))
                if task:
                    # If user explicitly interrupts/corrects while a stale slow plan is running,
                    # preempt the stale task immediately so commands never pile up behind it.
                    if re.match(r"^(?:no|wait|actually|never\s*mind|forget\s+that|instead)\b", task, re.I):
                        self.cancel_all()
                    await self.queue.put((task, dry_run, None))
                resp = {"ok": True, "queued": self.queue.qsize()}
            elif op == "run_sync":
                task = " ".join(str(req.get("task", "")).strip().split())
                dry_run = bool(req.get("dry_run", False))
                if not task:
                    resp = {"ok": False, "error": "empty task"}
                else:
                    fut: asyncio.Future[dict] = asyncio.get_running_loop().create_future()
                    await self.queue.put((task, dry_run, fut))
                    resp = await asyncio.wait_for(fut, timeout=60.0)
            elif op == "stop":
                self.cancel_all()
                write_status("idle", "", "Stopped")
                resp = {"ok": True}
            elif op == "reload":
                self.provider = None
                self.provider_spec = ""
                self.decider = None
                self.decider_spec = ""
                resp = {"ok": True}
            elif op == "ping":
                resp = {"ok": True, "pid": os.getpid()}
            else:
                resp = {"ok": False, "error": "unknown op"}
            writer.write((json.dumps(resp) + "\n").encode("utf-8"))
            await writer.drain()
        except Exception as exc:
            try:
                writer.write((json.dumps({"ok": False, "error": str(exc)}) + "\n").encode("utf-8"))
                await writer.drain()
            except Exception:
                pass
        finally:
            writer.close()
            try:
                await writer.wait_closed()
            except Exception:
                pass

    async def run(self) -> int:
        import fcntl

        ensure_gui_path()
        SUPPORT_DIR.mkdir(parents=True, exist_ok=True)
        os.chmod(SUPPORT_DIR, 0o700)
        runs_dir = SUPPORT_DIR / "runs"
        runs_dir.mkdir(parents=True, exist_ok=True)
        os.chmod(runs_dir, 0o700)
        os.chdir(SUPPORT_DIR)
        os.environ["FREEFALL_RUNS_DIR"] = str(runs_dir)

        lock_path = SUPPORT_DIR / "freefall_daemon.lock"
        lock_fd = os.open(str(lock_path), os.O_CREAT | os.O_RDWR | os.O_CLOEXEC, 0o600)
        try:
            fcntl.flock(lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            os.close(lock_fd)
            return 0

        self.log_fh = open(LOG_PATH, "a", encoding="utf-8", buffering=1)
        os.chmod(LOG_PATH, 0o600)

        try:
            if DAEMON_SOCK.exists():
                try:
                    DAEMON_SOCK.unlink()
                except OSError:
                    pass

            DAEMON_PID_PATH.write_text(str(os.getpid()), encoding="utf-8")
            os.chmod(DAEMON_PID_PATH, 0o600)

            server = await asyncio.start_unix_server(self.handle_client, path=str(DAEMON_SOCK))
            os.chmod(DAEMON_SOCK, 0o600)
            self._log(f"Warm Freefall daemon listening on {DAEMON_SOCK} (pid={os.getpid()})")

            loop = asyncio.get_running_loop()
            for sig in (signal.SIGTERM, signal.SIGINT):
                try:
                    loop.add_signal_handler(sig, self.stop_event.set)
                except NotImplementedError:
                    pass

            worker = asyncio.create_task(self.worker_loop())
            await self.stop_event.wait()
            self.cancel_all()
            worker.cancel()
            try:
                await worker
            except asyncio.CancelledError:
                pass
            server.close()
            await server.wait_closed()

            if self.capturer is not None:
                try:
                    self.capturer.stop()
                except Exception:
                    pass
                self.capturer = None
            try:
                from freefall.providers._http import aclose_all

                await aclose_all()
            except Exception:
                pass
            try:
                DAEMON_SOCK.unlink(missing_ok=True)
                if DAEMON_PID_PATH.is_file() and DAEMON_PID_PATH.read_text(encoding="utf-8").strip() == str(os.getpid()):
                    DAEMON_PID_PATH.unlink(missing_ok=True)
            except Exception:
                pass
            return 0
        finally:
            if self.log_fh is not None:
                self.log_fh.close()
                self.log_fh = None
            try:
                fcntl.flock(lock_fd, fcntl.LOCK_UN)
            except Exception:
                pass
            os.close(lock_fd)


def ensure_daemon_running() -> bool:
    if call_unix_json(DAEMON_SOCK, {"op": "ping"}, timeout_s=0.4):
        return True
    SUPPORT_DIR.mkdir(parents=True, exist_ok=True)
    os.chmod(SUPPORT_DIR, 0o700)
    cmd = [sys.executable, os.path.abspath(__file__), "--daemon"]
    subprocess.Popen(
        cmd,
        stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        start_new_session=True,
        cwd=str(SUPPORT_DIR),
    )
    deadline = time.monotonic() + 2.5
    while time.monotonic() < deadline:
        if call_unix_json(DAEMON_SOCK, {"op": "ping"}, timeout_s=0.3):
            return True
        time.sleep(0.05)
    return False


def stop_existing_runner() -> None:
    call_unix_json(DAEMON_SOCK, {"op": "stop"}, timeout_s=1.0)
    call_unix_json(CONTROL_SOCK, {"op": "stop"}, timeout_s=1.0)
    try:
        if PID_PATH.is_file():
            old_pid = int(PID_PATH.read_text(encoding="utf-8").strip())
            if old_pid > 1 and old_pid != os.getpid():
                try:
                    os.kill(old_pid, signal.SIGTERM)
                except ProcessLookupError:
                    pass
            PID_PATH.unlink(missing_ok=True)
    except Exception:
        pass


def set_provider(provider_spec: str) -> int:
    spec = provider_spec.strip()
    entry = ALLOWED_PROVIDERS.get(spec)
    if entry is None:
        write_status("error", "", f"Unsupported provider: {spec[:64]}")
        return 2
    decider, label = entry
    CONFIG_PATH.parent.mkdir(parents=True, exist_ok=True)
    os.chmod(CONFIG_PATH.parent, 0o700)
    content = (
        f'provider = "{spec}"\n'
        f'decider = "{decider}"\n'
        "confirmations = true\n"
    )
    fd, tmp_name = tempfile.mkstemp(dir=str(CONFIG_PATH.parent), prefix="config.", suffix=".tmp")
    try:
        os.chmod(tmp_name, 0o600)
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            fh.write(content)
        os.replace(tmp_name, CONFIG_PATH)
    except Exception as exc:
        try:
            os.unlink(tmp_name)
        except OSError:
            pass
        write_status("error", "", _sanitize_user_error(str(exc)))
        return 1
    call_unix_json(DAEMON_SOCK, {"op": "reload"}, timeout_s=0.5)
    write_status("idle", "", f"Ready ({label})")
    return 0


def run_task(task: str, dry_run: bool) -> int:
    clean_task = " ".join(task.strip().split())
    if not clean_task:
        return 0

    ensure_gui_path()

    # Live path: dispatch straight to warm local daemon (1 ms IPC, sequential queue for streamed clauses!).
    if not dry_run:
        resp = call_unix_json(CONTROL_SOCK, {"op": "run_task", "text": clean_task, "mode": "background"}, timeout_s=1.0)
        if resp and "value" in resp:
            val = resp["value"]
            tid = val.get("task_id") if isinstance(val, dict) else None
            detail = f"Running via Freefall app (task {tid})" if tid else "Running via Freefall app"
            write_status("running", clean_task, detail)
            return 0

        if ensure_daemon_running():
            res = call_unix_json(DAEMON_SOCK, {"op": "enqueue", "task": clean_task}, timeout_s=1.5)
            if res and res.get("ok"):
                return 0

    # Dry-run or fallback direct CLI run.
    load_gemini_key_into_env()
    register_agy_provider()
    SUPPORT_DIR.mkdir(parents=True, exist_ok=True)
    os.chmod(SUPPORT_DIR, 0o700)
    runs_dir = SUPPORT_DIR / "runs"
    runs_dir.mkdir(parents=True, exist_ok=True)
    os.chmod(runs_dir, 0o700)
    os.chdir(SUPPORT_DIR)
    os.environ["FREEFALL_RUNS_DIR"] = str(runs_dir)

    from freefall.cli import main as freefall_main

    argv = ["run", "--text", clean_task]
    if dry_run:
        argv.append("--dry-run")
    else:
        argv.extend(["--live", "--yes-live", "--no-confirm", "--no-tap"])
    return int(freefall_main(argv) or 0)


def main() -> int:
    parser = argparse.ArgumentParser(description="FastControl Freefall Warm Bridge")
    parser.add_argument("--daemon", action="store_true", help="Run persistent warm Freefall daemon")
    parser.add_argument("--task", type=str, default="", help="Natural language command or streamed clause")
    parser.add_argument("--stop", action="store_true", help="Stop active and queued Freefall tasks")
    parser.add_argument("--set-provider", type=str, default="", help="Update ~/.config/freefall/config.toml provider")
    parser.add_argument("--dry-run", action="store_true", help="Plan without posting OS input")
    args = parser.parse_args()

    if args.daemon:
        return asyncio.run(WarmFreefallDaemon().run())

    if args.stop:
        stop_existing_runner()
        write_status("idle", "", "Stopped by user")
        return 0

    if args.set_provider:
        return set_provider(args.set_provider)

    if args.task:
        return run_task(args.task, dry_run=args.dry_run)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
