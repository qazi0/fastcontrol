#!/usr/bin/env python3
"""Benchmark FastControl relay on a Windows host over real LAN.

Measures binary size, cold start time to first HTTP 204 /auth, idle RSS and
Private Bytes, 30s idle CPU delta with 0 clients, 100x GET /auth latency,
20x GET /pairing and GET /usage latency, and WebSocket connect + initial
threads snapshot latency. Uses Python 3 standard library only and never
prints authentication tokens or secrets.
"""

import argparse
import base64
import hashlib
import http.client
import json
import os
import socket
import ssl
import statistics
import struct
import subprocess
import sys
import time
from typing import Any, Dict, List, Optional, Tuple


def run_win_ps(ssh_target: str, ps_script: str, timeout: int = 120) -> str:
    """Execute a PowerShell script on Windows via SSH using UTF-16LE Base64."""
    full_ps = '$ProgressPreference = "SilentlyContinue"\n' + ps_script
    encoded = base64.b64encode(full_ps.encode("utf-16le")).decode("ascii")
    stdin_data: Optional[str] = None
    if len(encoded) <= 6800:
        remote_cmd = f"powershell -NoProfile -EncodedCommand {encoded}"
    else:
        bootstrap = (
            "$b = [Console]::In.ReadToEnd().Trim();"
            "Invoke-Expression ([Text.Encoding]::Unicode.GetString([Convert]::FromBase64String($b)))"
        )
        boot_enc = base64.b64encode(bootstrap.encode("utf-16le")).decode("ascii")
        remote_cmd = f"powershell -NoProfile -EncodedCommand {boot_enc}"
        stdin_data = encoded + "\n"
    cmd = [
        "ssh",
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=10",
        ssh_target,
        remote_cmd,
    ]
    res = subprocess.run(cmd, input=stdin_data, capture_output=True, text=True, timeout=timeout)
    if res.returncode != 0:
        err_tail = (res.stderr or res.stdout or "").strip()[-800:]
        raise RuntimeError(f"Remote PowerShell failed (rc={res.returncode}): {err_tail}")
    return res.stdout


def percentile(values: List[float], pct: float) -> float:
    if not values:
        return 0.0
    s = sorted(values)
    if len(s) == 1:
        return round(s[0], 3)
    idx = (pct / 100.0) * (len(s) - 1)
    lo = int(idx)
    hi = min(lo + 1, len(s) - 1)
    frac = idx - lo
    return round(s[lo] * (1.0 - frac) + s[hi] * frac, 3)


def summarize_latencies(samples_ms: List[float]) -> Dict[str, Any]:
    if not samples_ms:
        return {"n": 0, "min_ms": None, "p50_ms": None, "p95_ms": None, "max_ms": None, "mean_ms": None}
    return {
        "n": len(samples_ms),
        "min_ms": round(min(samples_ms), 3),
        "p50_ms": percentile(samples_ms, 50.0),
        "p95_ms": percentile(samples_ms, 95.0),
        "max_ms": round(max(samples_ms), 3),
        "mean_ms": round(statistics.mean(samples_ms), 3),
    }


def make_ssl_context() -> ssl.SSLContext:
    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE
    return ctx


def get_remote_binary_size(ssh_target: str, win_exe: str) -> int:
    ps = f'(Get-Item -LiteralPath "{win_exe}").Length'
    out = run_win_ps(ssh_target, ps).strip()
    return int(out.splitlines()[-1].strip())


def read_remote_token(ssh_target: str, token_win_path: str) -> str:
    ps = f'(Get-Content -LiteralPath "{token_win_path}" -Raw).Trim()'
    tok = run_win_ps(ssh_target, ps).strip()
    if len(tok) < 16:
        raise RuntimeError("Remote token file missing or unexpectedly short")
    return tok


def stop_and_unregister_task(ssh_target: str, task_name: str) -> None:
    ps = f"""
$ErrorActionPreference = "Continue"
Stop-ScheduledTask -TaskName "{task_name}" -ErrorAction SilentlyContinue
Unregister-ScheduledTask -TaskName "{task_name}" -Confirm:$false -ErrorAction SilentlyContinue
Get-Process -Name "fastcontrol" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 300
"""
    run_win_ps(ssh_target, ps, timeout=30)


def start_task_and_measure_cold_start(
    ssh_target: str,
    task_name: str,
    win_exe: str,
    exe_args: str,
    host: str,
    port: int,
    use_tls: bool,
    token_win_path: str,
    timeout_sec: float = 20.0,
) -> Dict[str, Any]:
    """Register interactive Session 1 task, start it, and time cold start to first HTTP 204 /auth."""
    scheme = "https" if use_tls else "http"
    url = f"{scheme}://{host}:{port}/auth"
    ps = f"""
$ErrorActionPreference = "Stop"
Stop-ScheduledTask -TaskName "{task_name}" -ErrorAction SilentlyContinue
Unregister-ScheduledTask -TaskName "{task_name}" -Confirm:$false -ErrorAction SilentlyContinue
Get-Process -Name "fastcontrol" -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Milliseconds 400

$workDir = Split-Path -Parent "{win_exe}"
$curUser = [System.Security.Principal.WindowsIdentity]::GetCurrent().Name
$action = New-ScheduledTaskAction -Execute "{win_exe}" -Argument "{exe_args}" -WorkingDirectory $workDir
$principal = New-ScheduledTaskPrincipal -UserId $curUser -LogonType Interactive -RunLevel Limited
$settings = New-ScheduledTaskSettingsSet -AllowStartIfOnBatteries -DontStopIfGoingOnBatteries -ExecutionTimeLimit (New-TimeSpan -Hours 1)
Register-ScheduledTask -TaskName "{task_name}" -Action $action -Principal $principal -Settings $settings -Force | Out-Null

Add-Type @"
using System.Net;
using System.Security.Cryptography.X509Certificates;
public class FcTrustAll : ICertificatePolicy {{
    public bool CheckValidationResult(ServicePoint sp, X509Certificate cert, WebRequest req, int problem) {{ return true; }}
}}
"@
[System.Net.ServicePointManager]::CertificatePolicy = New-Object FcTrustAll
[System.Net.ServicePointManager]::SecurityProtocol = [System.Net.SecurityProtocolType]::Tls12 -bor [System.Net.SecurityProtocolType]::Tls13

$sw = [System.Diagnostics.Stopwatch]::StartNew()
Start-ScheduledTask -TaskName "{task_name}"

$deadline = [DateTime]::UtcNow.AddSeconds({timeout_sec})
$ready = $false
$procStartUtc = $null
$procId = 0
$token = $null
$taskMs = 0.0
$procMs = 0.0

while ([DateTime]::UtcNow -lt $deadline) {{
    if (-not $procId) {{
        $p = Get-Process -Name "fastcontrol" -ErrorAction SilentlyContinue | Select-Object -First 1
        if ($p) {{
            $procId = $p.Id
            try {{ $procStartUtc = $p.StartTime.ToUniversalTime() }} catch {{}}
        }}
    }}
    if (-not $token -and (Test-Path -LiteralPath "{token_win_path}")) {{
        try {{
            $t = (Get-Content -LiteralPath "{token_win_path}" -Raw).Trim()
            if ($t.Length -ge 32) {{ $token = $t }}
        }} catch {{}}
    }}
    if ($token) {{
        try {{
            $req = [System.Net.HttpWebRequest]::Create("{url}")
            $req.Method = "GET"
            $req.Timeout = 1000
            $req.ReadWriteTimeout = 1000
            $req.KeepAlive = $false
            $req.Headers.Add("Authorization", "Bearer " + $token)
            $resp = [System.Net.HttpWebResponse]$req.GetResponse()
            $code = [int]$resp.StatusCode
            $resp.Close()
            if ($code -eq 204) {{
                $nowUtc = [DateTime]::UtcNow
                $taskMs = $sw.Elapsed.TotalMilliseconds
                if ($procStartUtc) {{
                    $procMs = ($nowUtc - $procStartUtc).TotalMilliseconds
                }} else {{
                    $p = Get-Process -Name "fastcontrol" -ErrorAction SilentlyContinue | Select-Object -First 1
                    if ($p) {{
                        $procId = $p.Id
                        $procMs = ($nowUtc - $p.StartTime.ToUniversalTime()).TotalMilliseconds
                    }}
                }}
                $ready = $true
                break
            }}
        }} catch {{}}
    }}
    Start-Sleep -Milliseconds 15
}}

if (-not $ready) {{
    throw "Timed out waiting for HTTP 204 /auth at {url}"
}}

$p = Get-Process -Id $procId -ErrorAction SilentlyContinue
$sessionId = if ($p) {{ $p.SessionId }} else {{ -1 }}
@{{
    pid = $procId
    session_id = $sessionId
    task_to_auth_ms = [Math]::Round($taskMs, 3)
    proc_to_auth_ms = [Math]::Round($procMs, 3)
}} | ConvertTo-Json -Compress
"""
    out = run_win_ps(ssh_target, ps, timeout=int(timeout_sec) + 30).strip()
    return json.loads(out.splitlines()[-1])


def sample_remote_process(ssh_target: str) -> Dict[str, Any]:
    ps = """
$p = Get-Process -Name "fastcontrol" -ErrorAction Stop | Select-Object -First 1
@{
    pid = $p.Id
    session_id = $p.SessionId
    working_set_bytes = $p.WorkingSet64
    working_set_mb = [Math]::Round($p.WorkingSet64 / 1048576.0, 3)
    private_bytes = $p.PrivateMemorySize64
    private_bytes_mb = [Math]::Round($p.PrivateMemorySize64 / 1048576.0, 3)
    handle_count = $p.HandleCount
    thread_count = $p.Threads.Count
    cpu_total_s = [Math]::Round($p.TotalProcessorTime.TotalSeconds, 6)
    logical_processors = [Environment]::ProcessorCount
} | ConvertTo-Json -Compress
"""
    out = run_win_ps(ssh_target, ps, timeout=20).strip()
    return json.loads(out.splitlines()[-1])


def measure_remote_idle_cpu(ssh_target: str, duration_s: float) -> Dict[str, Any]:
    ps = f"""
$p0 = Get-Process -Name "fastcontrol" -ErrorAction Stop | Select-Object -First 1
$pidVal = $p0.Id
$cpu0 = $p0.TotalProcessorTime.TotalSeconds
$ws0 = $p0.WorkingSet64
$priv0 = $p0.PrivateMemorySize64
$h0 = $p0.HandleCount
$t0 = $p0.Threads.Count

$sw = [System.Diagnostics.Stopwatch]::StartNew()
Start-Sleep -Milliseconds {int(duration_s * 1000)}
$p1 = Get-Process -Id $pidVal -ErrorAction Stop
$elapsed = $sw.Elapsed.TotalSeconds
$cpu1 = $p1.TotalProcessorTime.TotalSeconds

$dcpu = [Math]::Max(0.0, $cpu1 - $cpu0)
$cores = [Environment]::ProcessorCount
$pctSingleCore = 100.0 * $dcpu / $elapsed
$pctMachine = 100.0 * $dcpu / ($elapsed * $cores)

@{{
    pid = $pidVal
    session_id = $p1.SessionId
    duration_s = [Math]::Round($elapsed, 3)
    logical_processors = $cores
    cpu_delta_s = [Math]::Round($dcpu, 6)
    idle_cpu_pct_single_core = [Math]::Round($pctSingleCore, 4)
    idle_cpu_pct_machine = [Math]::Round($pctMachine, 4)
    start_working_set_mb = [Math]::Round($ws0 / 1048576.0, 3)
    start_private_bytes_mb = [Math]::Round($priv0 / 1048576.0, 3)
    end_working_set_mb = [Math]::Round($p1.WorkingSet64 / 1048576.0, 3)
    end_private_bytes_mb = [Math]::Round($p1.PrivateMemorySize64 / 1048576.0, 3)
    start_handles = $h0
    end_handles = $p1.HandleCount
    start_threads = $t0
    end_threads = $p1.Threads.Count
}} | ConvertTo-Json -Compress
"""
    out = run_win_ps(ssh_target, ps, timeout=int(duration_s) + 30).strip()
    return json.loads(out.splitlines()[-1])


def bench_http_endpoint(
    host: str,
    port: int,
    use_tls: bool,
    token: str,
    path: str,
    iters: int,
    expected_status: int,
    warmup: int = 3,
) -> Dict[str, Any]:
    """Measure keep-alive HTTP/HTTPS request latency from Work Mac over LAN."""
    headers = {"Authorization": f"Bearer {token}", "Connection": "keep-alive"}
    ctx = make_ssl_context() if use_tls else None

    def open_conn() -> http.client.HTTPConnection:
        if use_tls:
            return http.client.HTTPSConnection(host, port, timeout=15, context=ctx)
        return http.client.HTTPConnection(host, port, timeout=15)

    conn = open_conn()
    last_body_len = 0
    try:
        for _ in range(warmup):
            conn.request("GET", path, headers=headers)
            resp = conn.getresponse()
            _ = resp.read()
            if resp.status != expected_status:
                raise RuntimeError(f"Warmup {path} returned HTTP {resp.status}, expected {expected_status}")

        samples_ms: List[float] = []
        for _ in range(iters):
            t0 = time.perf_counter()
            try:
                conn.request("GET", path, headers=headers)
                resp = conn.getresponse()
                body = resp.read()
            except (http.client.RemoteDisconnected, BrokenPipeError, ConnectionResetError):
                conn.close()
                conn = open_conn()
                t0 = time.perf_counter()
                conn.request("GET", path, headers=headers)
                resp = conn.getresponse()
                body = resp.read()
            dt_ms = (time.perf_counter() - t0) * 1000.0
            if resp.status != expected_status:
                raise RuntimeError(f"GET {path} returned HTTP {resp.status}, expected {expected_status}")
            last_body_len = len(body)
            samples_ms.append(dt_ms)
    finally:
        conn.close()

    stats = summarize_latencies(samples_ms)
    stats["path"] = path
    stats["expected_status"] = expected_status
    stats["keepalive"] = True
    stats["tls"] = use_tls
    stats["last_body_bytes"] = last_body_len
    return stats


def _recv_exact(sock: socket.socket, n: int) -> bytes:
    chunks = []
    got = 0
    while got < n:
        part = sock.recv(n - got)
        if not part:
            raise EOFError("Socket closed while reading WebSocket frame")
        chunks.append(part)
        got += len(part)
    return b"".join(chunks)


def _ws_send_frame(sock: socket.socket, opcode: int, payload: bytes) -> None:
    mask = os.urandom(4)
    length = len(payload)
    header = bytearray()
    header.append(0x80 | (opcode & 0x0F))
    if length < 126:
        header.append(0x80 | length)
    elif length < 65536:
        header.append(0x80 | 126)
        header.extend(struct.pack("!H", length))
    else:
        header.append(0x80 | 127)
        header.extend(struct.pack("!Q", length))
    header.extend(mask)
    masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
    sock.sendall(bytes(header) + masked)


def _ws_recv_frame(sock: socket.socket) -> Tuple[int, bytes]:
    while True:
        hdr = _recv_exact(sock, 2)
        b0, b1 = hdr[0], hdr[1]
        opcode = b0 & 0x0F
        masked = (b1 & 0x80) != 0
        length = b1 & 0x7F
        if length == 126:
            length = struct.unpack("!H", _recv_exact(sock, 2))[0]
        elif length == 127:
            length = struct.unpack("!Q", _recv_exact(sock, 8))[0]
        mask_key = _recv_exact(sock, 4) if masked else b""
        payload = _recv_exact(sock, length) if length > 0 else b""
        if masked:
            payload = bytes(b ^ mask_key[i & 3] for i, b in enumerate(payload))
        if opcode == 0x9:  # Ping -> Pong
            _ws_send_frame(sock, 0xA, payload)
            continue
        if opcode == 0xA:  # Pong -> ignore
            continue
        return opcode, payload


def ws_single_trial(host: str, port: int, use_tls: bool, token: str, timeout_s: float = 10.0) -> Dict[str, Any]:
    """Connect to /ws over TLS/TCP, read hello + initial threads snapshot, and query claude/codex threads."""
    t_start = time.perf_counter()
    raw_sock = socket.create_connection((host, port), timeout=timeout_s)
    raw_sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    if use_tls:
        ctx = make_ssl_context()
        sock: socket.socket = ctx.wrap_socket(raw_sock, server_hostname=host)
    else:
        sock = raw_sock
    sock.settimeout(timeout_s)

    try:
        ws_key = base64.b64encode(os.urandom(16)).decode("ascii")
        req = (
            f"GET /ws HTTP/1.1\r\n"
            f"Host: {host}:{port}\r\n"
            f"Upgrade: websocket\r\n"
            f"Connection: Upgrade\r\n"
            f"Sec-WebSocket-Key: {ws_key}\r\n"
            f"Sec-WebSocket-Version: 13\r\n"
            f"Authorization: Bearer {token}\r\n"
            f"\r\n"
        ).encode("ascii")
        sock.sendall(req)

        # Read HTTP 101 response headers
        buf = bytearray()
        while b"\r\n\r\n" not in buf:
            chunk = sock.recv(4096)
            if not chunk:
                raise EOFError("Connection closed during WebSocket handshake")
            buf.extend(chunk)
        sep = buf.index(b"\r\n\r\n")
        head_text = buf[:sep].decode("iso-8859-1")
        extra = bytes(buf[sep + 4 :])
        first_line = head_text.splitlines()[0] if head_text else ""
        if "101" not in first_line:
            raise RuntimeError(f"WebSocket upgrade failed: {first_line}")

        expected_accept = base64.b64encode(
            hashlib.sha1((ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode("ascii")).digest()
        ).decode("ascii")
        if expected_accept not in head_text:
            raise RuntimeError("WebSocket Sec-WebSocket-Accept validation failed")

        ws_connect_ms = (time.perf_counter() - t_start) * 1000.0

        # Small buffered socket wrapper in case initial frames arrived with 101 response
        class BufferedSock:
            def __init__(self, s: socket.socket, pre: bytes) -> None:
                self.s = s
                self.pre = bytearray(pre)

            def recv(self, n: int) -> bytes:
                if self.pre:
                    out = bytes(self.pre[:n])
                    del self.pre[:n]
                    return out
                return self.s.recv(n)

            def sendall(self, data: bytes) -> None:
                self.s.sendall(data)

            def settimeout(self, t: float) -> None:
                self.s.settimeout(t)

        bsock = BufferedSock(sock, extra)

        hello_ms: Optional[float] = None
        initial_threads_ms: Optional[float] = None
        initial_threads_provider: Optional[str] = None
        initial_threads_count: Optional[int] = None
        providers: Dict[str, Any] = {}
        platform_str: Optional[str] = None

        deadline = time.perf_counter() + timeout_s
        while time.perf_counter() < deadline:
            remaining = max(0.05, deadline - time.perf_counter())
            bsock.settimeout(min(remaining, 2.5 if hello_ms is not None else remaining))
            try:
                opcode, payload = _ws_recv_frame(bsock)  # type: ignore[arg-type]
            except socket.timeout:
                if hello_ms is not None:
                    break
                raise
            if opcode == 0x8:
                break
            if opcode != 0x1:
                continue
            msg = json.loads(payload.decode("utf-8"))
            mtype = msg.get("t")
            if mtype == "hello" and hello_ms is None:
                hello_ms = (time.perf_counter() - t_start) * 1000.0
                providers = msg.get("providers") or {}
                platform_str = msg.get("platform")
            elif mtype == "threads" and initial_threads_ms is None:
                initial_threads_ms = (time.perf_counter() - t_start) * 1000.0
                initial_threads_provider = msg.get("provider") or "codex"
                tlist = msg.get("threads")
                initial_threads_count = len(tlist) if isinstance(tlist, list) else 0
                break

        # If server did not auto-push a threads frame within 2.5s, request default threads explicitly
        if initial_threads_ms is None:
            t_req = time.perf_counter()
            req_provider = "claude" if (providers.get("claude") and not providers.get("codex")) else "codex"
            _ws_send_frame(
                bsock,  # type: ignore[arg-type]
                0x1,
                json.dumps({"op": "threads", "provider": req_provider}).encode("utf-8"),
            )
            bsock.settimeout(5.0)
            while True:
                opcode, payload = _ws_recv_frame(bsock)  # type: ignore[arg-type]
                if opcode != 0x1:
                    if opcode == 0x8:
                        break
                    continue
                msg = json.loads(payload.decode("utf-8"))
                if msg.get("t") == "threads":
                    initial_threads_ms = (time.perf_counter() - t_start) * 1000.0
                    initial_threads_provider = msg.get("provider") or req_provider
                    tlist = msg.get("threads")
                    initial_threads_count = len(tlist) if isinstance(tlist, list) else 0
                    break

        # Explicit provider thread list RPC latency checks (claude and codex when available)
        provider_rpc_ms: Dict[str, Optional[float]] = {}
        provider_counts: Dict[str, int] = {}
        for prov in ("codex", "claude"):
            if not providers.get(prov):
                continue
            t_p0 = time.perf_counter()
            _ws_send_frame(
                bsock,  # type: ignore[arg-type]
                0x1,
                json.dumps({"op": "threads", "provider": prov}).encode("utf-8"),
            )
            bsock.settimeout(5.0)
            got_prov = False
            p_deadline = time.perf_counter() + 5.0
            while time.perf_counter() < p_deadline:
                try:
                    opcode, payload = _ws_recv_frame(bsock)  # type: ignore[arg-type]
                except socket.timeout:
                    break
                if opcode == 0x8:
                    break
                if opcode != 0x1:
                    continue
                msg = json.loads(payload.decode("utf-8"))
                if msg.get("t") == "threads":
                    mprov = msg.get("provider") or "codex"
                    if mprov == prov:
                        provider_rpc_ms[prov] = round((time.perf_counter() - t_p0) * 1000.0, 3)
                        tlist = msg.get("threads")
                        provider_counts[prov] = len(tlist) if isinstance(tlist, list) else 0
                        got_prov = True
                        break
            if not got_prov:
                provider_rpc_ms[prov] = None

        try:
            _ws_send_frame(bsock, 0x8, b"")  # type: ignore[arg-type]
        except Exception:
            pass

        return {
            "ws_connect_ms": round(ws_connect_ms, 3),
            "ws_hello_ms": round(hello_ms, 3) if hello_ms is not None else None,
            "ws_initial_threads_ms": round(initial_threads_ms, 3) if initial_threads_ms is not None else None,
            "initial_threads_provider": initial_threads_provider,
            "initial_threads_count": initial_threads_count,
            "providers": providers,
            "platform": platform_str,
            "provider_rpc_ms": provider_rpc_ms,
            "provider_counts": provider_counts,
        }
    finally:
        sock.close()


def bench_websocket(host: str, port: int, use_tls: bool, token: str, trials: int = 5) -> Dict[str, Any]:
    results = []
    for _ in range(trials):
        results.append(ws_single_trial(host, port, use_tls, token))
    connect_vals = [r["ws_connect_ms"] for r in results if r["ws_connect_ms"] is not None]
    hello_vals = [r["ws_hello_ms"] for r in results if r["ws_hello_ms"] is not None]
    threads_vals = [r["ws_initial_threads_ms"] for r in results if r["ws_initial_threads_ms"] is not None]

    prov_summaries: Dict[str, Any] = {}
    for prov in ("codex", "claude"):
        pvals = [r["provider_rpc_ms"][prov] for r in results if prov in r["provider_rpc_ms"] and r["provider_rpc_ms"][prov] is not None]
        if pvals:
            prov_summaries[prov] = summarize_latencies(pvals)
            prov_summaries[prov]["threads_count"] = results[-1]["provider_counts"].get(prov, 0)

    return {
        "trials": trials,
        "connect_ms": summarize_latencies(connect_vals),
        "hello_ms": summarize_latencies(hello_vals),
        "initial_threads_ms": summarize_latencies(threads_vals),
        "first_trial": results[0] if results else None,
        "provider_threads_rpc_ms": prov_summaries,
        "providers": results[0]["providers"] if results else {},
        "platform": results[0]["platform"] if results else None,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="Benchmark FastControl Windows relay over real LAN.")
    parser.add_argument("--ssh", default="blakberrisigma@192.168.1.26", help="Windows host SSH target")
    parser.add_argument("--host", default="192.168.1.26", help="Windows host LAN IP")
    parser.add_argument("--port", type=int, default=8787, help="Relay HTTP/TLS port")
    parser.add_argument("--tls", dest="use_tls", action="store_true", default=True, help="Use HTTPS/WSS (default)")
    parser.add_argument("--no-tls", dest="use_tls", action="store_false", help="Use plain HTTP/WS")
    parser.add_argument("--exe", required=True, help="Windows path to fastcontrol.exe")
    parser.add_argument("--exe-args", default=None, help="Override CLI args (default: '-no-qr -tls' or '-no-qr')")
    parser.add_argument("--token-win-path", default=r"C:\Users\blakberrisigma\.fastcontrol\token", help="Remote token path")
    parser.add_argument("--token-file", default=None, help="Optional local token file on Work Mac")
    parser.add_argument("--task-name", default="FastControlBench", help="Windows Scheduled Task name")
    parser.add_argument("--manage-task", dest="manage_task", action="store_true", default=True, help="Launch and stop via Scheduled Task (default)")
    parser.add_argument("--no-manage-task", dest="manage_task", action="store_false", help="Benchmark an already-running process")
    parser.add_argument("--keep-running", action="store_true", help="Do not stop/unregister the Scheduled Task after benchmarking")
    parser.add_argument("--label", default="fastcontrol-win", help="Benchmark label recorded in JSON")
    parser.add_argument("--auth-iters", type=int, default=100, help="Iterations for GET /auth")
    parser.add_argument("--endpoint-iters", type=int, default=20, help="Iterations for GET /pairing and GET /usage")
    parser.add_argument("--ws-trials", type=int, default=5, help="WebSocket connect + initial threads trials")
    parser.add_argument("--idle-seconds", type=float, default=30.0, help="Idle CPU measurement window in seconds")
    parser.add_argument("--out", required=True, help="Output JSON file path")
    args = parser.parse_args()

    exe_args = args.exe_args
    if exe_args is None:
        exe_args = "-no-qr -tls" if args.use_tls else "-no-qr"

    binary_size = get_remote_binary_size(args.ssh, args.exe)
    cold_start: Optional[Dict[str, Any]] = None
    started_task = False

    try:
        if args.manage_task:
            cold_start = start_task_and_measure_cold_start(
                ssh_target=args.ssh,
                task_name=args.task_name,
                win_exe=args.exe,
                exe_args=exe_args,
                host=args.host,
                port=args.port,
                use_tls=args.use_tls,
                token_win_path=args.token_win_path,
            )
            started_task = True
            # Settle briefly with 0 clients before idle RSS and 30s idle CPU measurement
            time.sleep(3.0)

        if args.token_file:
            with open(args.token_file, "r", encoding="utf-8") as fh:
                token = fh.read().strip()
        else:
            token = read_remote_token(args.ssh, args.token_win_path)

        idle_snapshot_before = sample_remote_process(args.ssh)
        idle_cpu_30s = measure_remote_idle_cpu(args.ssh, args.idle_seconds)

        http_auth = bench_http_endpoint(args.host, args.port, args.use_tls, token, "/auth", args.auth_iters, 204)
        http_pairing = bench_http_endpoint(args.host, args.port, args.use_tls, token, "/pairing", args.endpoint_iters, 200)
        http_usage = bench_http_endpoint(args.host, args.port, args.use_tls, token, "/usage", args.endpoint_iters, 200)

        ws_bench = bench_websocket(args.host, args.port, args.use_tls, token, trials=args.ws_trials)

        time.sleep(2.0)
        post_bench_snapshot = sample_remote_process(args.ssh)

        report = {
            "label": args.label,
            "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "target": {
                "ssh": args.ssh,
                "host": args.host,
                "port": args.port,
                "tls": args.use_tls,
                "exe": args.exe,
                "exe_args": exe_args,
            },
            "binary_size_bytes": binary_size,
            "binary_size_mb": round(binary_size / 1048576.0, 3),
            "cold_start": cold_start,
            "idle_before_bench": idle_snapshot_before,
            "idle_cpu_window": idle_cpu_30s,
            "http_auth": http_auth,
            "http_pairing": http_pairing,
            "http_usage": http_usage,
            "websocket": ws_bench,
            "post_bench_process": post_bench_snapshot,
        }

        os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
        with open(args.out, "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2)
            fh.write("\n")

        print(f"Benchmark complete ({args.label}) -> {args.out}")
        print(f"  Binary size:       {binary_size} bytes ({report['binary_size_mb']} MiB)")
        if cold_start:
            print(
                f"  Cold start:        proc_to_auth={cold_start['proc_to_auth_ms']} ms, "
                f"task_to_auth={cold_start['task_to_auth_ms']} ms (session {cold_start['session_id']})"
            )
        print(
            f"  Idle memory:       WS={idle_cpu_30s['end_working_set_mb']} MiB, "
            f"Private={idle_cpu_30s['end_private_bytes_mb']} MiB, "
            f"Handles={idle_cpu_30s['end_handles']}, Threads={idle_cpu_30s['end_threads']}"
        )
        print(
            f"  Idle CPU ({idle_cpu_30s['duration_s']}s):   delta={idle_cpu_30s['cpu_delta_s']}s, "
            f"1-core={idle_cpu_30s['idle_cpu_pct_single_core']}%, "
            f"machine={idle_cpu_30s['idle_cpu_pct_machine']}%"
        )
        print(
            f"  GET /auth (x{http_auth['n']}):  p50={http_auth['p50_ms']} ms, "
            f"p95={http_auth['p95_ms']} ms, max={http_auth['max_ms']} ms"
        )
        print(
            f"  GET /pairing (x{http_pairing['n']}): p50={http_pairing['p50_ms']} ms, "
            f"p95={http_pairing['p95_ms']} ms, max={http_pairing['max_ms']} ms"
        )
        print(
            f"  GET /usage (x{http_usage['n']}):   p50={http_usage['p50_ms']} ms, "
            f"p95={http_usage['p95_ms']} ms, max={http_usage['max_ms']} ms"
        )
        print(
            f"  WS connect+threads (x{ws_bench['trials']}): connect p50={ws_bench['connect_ms']['p50_ms']} ms, "
            f"hello p50={ws_bench['hello_ms']['p50_ms']} ms, "
            f"initial_threads p50={ws_bench['initial_threads_ms']['p50_ms']} ms"
        )
        return 0
    finally:
        if started_task and not args.keep_running:
            try:
                stop_and_unregister_task(args.ssh, args.task_name)
            except Exception as exc:
                print(f"Warning: failed to clean up task {args.task_name}: {exc}", file=sys.stderr)


if __name__ == "__main__":
    raise SystemExit(main())
