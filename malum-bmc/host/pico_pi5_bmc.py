#!/usr/bin/env python3
"""Host-side autonomous validation CLI and library for malum-pico-bmc (Pico WH -> Pi 5).

Supports persistent config (~/.malum-bmc.json), USB CDC JSON-RPC, and Wi-Fi HTTP REST.

Examples:
  python pico_pi5_bmc.py --usb COM5 status
  python pico_pi5_bmc.py --usb COM5 state
  python pico_pi5_bmc.py --usb COM5 power cycle
  python pico_pi5_bmc.py --usb COM5 uart tail --follow
  python pico_pi5_bmc.py --usb COM5 uart wait "root#" --wait-timeout 30
  python pico_pi5_bmc.py --usb COM5 uart send "uname -a\n"
  python pico_pi5_bmc.py --usb COM5 --timeout 60 boot-test --wait "MALUM-"
  python pico_pi5_bmc.py --usb COM5 morse "OK"
"""

import argparse
import base64
import getpass
import hashlib
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import time
import urllib.request
from datetime import datetime, timezone
from pathlib import Path

DEFAULT_CONFIG_PATH = Path.home() / ".malum-bmc.json"
CONFIG_KEYS = (
    "usb", "http", "token", "timeout", "pi_ip", "pi_mac", "iface",
    "tftp_ips", "tftp_root", "tftp_kernel", "boot_wait", "tcp_ports",
)

UART_READ_DEFAULT_MAX_BYTES = 2048
UART_READ_RECOVERY_CHUNK_BYTES = 1024
UART_READ_MIN_BYTES = 64
UART_READ_MAX_RETRIES = 8
UART_READ_STEPUP_STREAK = 16


def is_memory_error_response(resp):
    """Return True if an RPC response dict represents a Pico MicroPython MemoryError."""
    if not isinstance(resp, dict) or resp.get("ok"):
        return False
    err = str(resp.get("error", ""))
    return "MemoryError" in err or "memory allocation failed" in err.lower()


def uart_backlog(resp):
    """True while the BMC holds log that this reply did not include: read on at once, or the ring overwrites it."""
    return int(resp.get("total") or 0) > int(resp.get("next") or 0)


def uart_read_resilient(
    client,
    since,
    max_bytes=UART_READ_DEFAULT_MAX_BYTES,
    min_bytes=UART_READ_MIN_BYTES,
    max_attempts=None,
    chunk_state=None,
):
    """Read-only UART poll with bounded adaptive chunk halving on MicroPython MemoryError.

    Never retries mutating or power commands; strictly limited to idempotent uart_read.
    """
    req_max = max(1, min(8192, int(max_bytes)))
    floor = max(1, min(req_max, int(min_bytes)))
    state = chunk_state
    if state is None and isinstance(client, BMCClient):
        state = client._uart_chunk_state

    chunk = req_max
    if isinstance(state, dict):
        saved = state.get("chunk_bytes")
        if isinstance(saved, int) and saved >= floor:
            chunk = min(req_max, saved)

    limit = UART_READ_MAX_RETRIES if max_attempts is None else max(1, int(max_attempts))
    attempts = 0
    mem_retries = 0
    last_resp = {"ok": False, "error": "uart_read_not_attempted"}

    while attempts < limit:
        attempts += 1
        resp = client.rpc({"cmd": "uart_read", "since": int(since), "max_bytes": int(chunk)})
        last_resp = resp if isinstance(resp, dict) else {"ok": False, "error": "invalid_rpc_response"}
        if last_resp.get("ok"):
            if isinstance(state, dict):
                data_len = len(last_resp.get("data", "") or "")
                if state.get("chunk_bytes") is not None and state["chunk_bytes"] < req_max:
                    if data_len >= chunk:
                        state["clean_streak"] = int(state.get("clean_streak", 0)) + 1
                        if state["clean_streak"] >= UART_READ_STEPUP_STREAK:
                            state["chunk_bytes"] = min(req_max, chunk * 2)
                            state["clean_streak"] = 0
                else:
                    state["clean_streak"] = 0
                state["memory_error_retries"] = int(state.get("memory_error_retries", 0)) + mem_retries
            return last_resp

        if not is_memory_error_response(last_resp):
            return last_resp

        if chunk <= floor:
            if isinstance(state, dict):
                state["chunk_bytes"] = floor
                state["clean_streak"] = 0
                state["memory_error_retries"] = int(state.get("memory_error_retries", 0)) + mem_retries
            return last_resp

        chunk = max(floor, chunk // 2)
        mem_retries += 1
        if isinstance(state, dict):
            state["chunk_bytes"] = chunk
            state["clean_streak"] = 0

    if isinstance(state, dict):
        state["memory_error_retries"] = int(state.get("memory_error_retries", 0)) + mem_retries
    return last_resp


def recover_uart_ring(
    client,
    since_offset,
    max_bytes=UART_READ_RECOVERY_CHUNK_BYTES,
    min_bytes=UART_READ_MIN_BYTES,
    target_offset=None,
    max_chunks=512,
    max_total_bytes=65536,
):
    """Recover retained UART ring bytes from an exact marker using adaptive smaller chunks.

    Proves monotonic offset continuity and zero data loss; fails explicitly on RPC errors
    so callers never mistake an unreadable ring for a clean halt.
    """
    start_offset = int(since_offset)
    explicit_target = target_offset is not None
    target = int(target_offset) if explicit_target else None
    chunk_state = {"chunk_bytes": min(int(max_bytes), 4096), "clean_streak": 0, "memory_error_retries": 0}

    if target is None:
        st = client.rpc({"cmd": "status"})
        if not isinstance(st, dict) or not st.get("ok") or "uart_rx_total" not in st:
            return {
                "ok": False,
                "complete": False,
                "rpc_failed": True,
                "offset_mismatch": False,
                "error": (st.get("error") if isinstance(st, dict) else "status_failed") or "status_failed",
                "start_offset": start_offset,
                "end_offset": start_offset,
                "target_offset": None,
                "bytes_recovered": 0,
                "dropped_bytes": 0,
                "data_loss_proven_zero": False,
                "chunks_read": 0,
                "memory_error_retries": 0,
                "effective_chunk_bytes": chunk_state["chunk_bytes"],
                "panic_count": 0,
                "data": "",
            }
        target = int(st["uart_rx_total"])

    if start_offset > target:
        return {
            "ok": False,
            "complete": False,
            "rpc_failed": False,
            "offset_mismatch": True,
            "error": f"offset_regression:start_offset={start_offset}>target={target}",
            "start_offset": start_offset,
            "end_offset": start_offset,
            "target_offset": target,
            "bytes_recovered": 0,
            "dropped_bytes": 0,
            "data_loss_proven_zero": False,
            "chunks_read": 0,
            "memory_error_retries": 0,
            "effective_chunk_bytes": chunk_state["chunk_bytes"],
            "panic_count": 0,
            "data": "",
        }

    cursor = start_offset
    parts = []
    total_bytes = 0
    total_dropped = 0
    chunks_read = 0
    last_panic_count = 0
    rpc_failed = False
    offset_mismatch = False
    last_error = None

    while chunks_read < max_chunks and total_bytes < max_total_bytes:
        if cursor >= target:
            break
        remaining = max(1, min(int(max_bytes), target - cursor, max_total_bytes - total_bytes))
        r = uart_read_resilient(
            client,
            cursor,
            max_bytes=remaining,
            min_bytes=min_bytes,
            chunk_state=chunk_state,
        )
        if not isinstance(r, dict) or not r.get("ok"):
            rpc_failed = True
            last_error = (r.get("error") if isinstance(r, dict) else "invalid_rpc_response") or "uart_read_failed"
            break

        chunks_read += 1
        dropped = int(r.get("dropped", 0) or 0)
        nxt = int(r.get("next", cursor))
        reported_total = int(r.get("total", target))
        if (not explicit_target) and reported_total > target:
            target = reported_total
        last_panic_count = int(r.get("panic_count", last_panic_count) or last_panic_count)
        data = r.get("data", "") or ""

        expected_advance = dropped + len(data)
        actual_advance = nxt - cursor
        if dropped < 0 or nxt < cursor or actual_advance != expected_advance:
            offset_mismatch = True
            last_error = f"offset_mismatch:cursor={cursor},dropped={dropped},len={len(data)},next={nxt}"
            break

        total_dropped += dropped
        if data:
            parts.append(data)
            total_bytes += len(data)
        cursor = nxt

        if not data and cursor >= reported_total:
            break
        if not data and dropped == 0:
            rpc_failed = True
            last_error = "stalled_zero_byte_read_before_target"
            break

    if (not rpc_failed) and (not offset_mismatch) and cursor < target:
        if chunks_read >= max_chunks:
            last_error = f"max_chunks_exceeded:{chunks_read}"
        elif total_bytes >= max_total_bytes:
            last_error = f"max_total_bytes_exceeded:{total_bytes}"
        else:
            last_error = "incomplete_recovery"

    complete = (not rpc_failed) and (not offset_mismatch) and (cursor >= target)
    data_loss_proven_zero = (
        complete
        and total_dropped == 0
        and total_bytes == (cursor - start_offset)
        and cursor >= target
    )
    return {
        "ok": complete,
        "complete": complete,
        "rpc_failed": rpc_failed,
        "offset_mismatch": offset_mismatch,
        "error": last_error,
        "start_offset": start_offset,
        "end_offset": cursor,
        "target_offset": target,
        "bytes_recovered": total_bytes,
        "dropped_bytes": total_dropped,
        "data_loss_proven_zero": data_loss_proven_zero,
        "chunks_read": chunks_read,
        "memory_error_retries": int(chunk_state.get("memory_error_retries", 0)),
        "effective_chunk_bytes": chunk_state.get("chunk_bytes"),
        "panic_count": last_panic_count,
        "data": "".join(parts),
    }


def assess_halt_from_uart_recovery(recovery, heartbeat_state=None, network_alive=None):
    """Fail-safe halt verdict from UART ring recovery.

    Prevents fake halts on RPC failure and blocks ambiguous power/wake on zero or partial unread data.
    """
    if not isinstance(recovery, dict) or recovery.get("rpc_failed") or not recovery.get("ok") or not recovery.get("complete"):
        return {
            "halt_verified": False,
            "safe_to_wake": False,
            "action": "hold_rpc_failure",
            "reason": f"uart_recovery_incomplete:{(recovery or {}).get('error', 'unknown')}",
        }
    if network_alive is True or heartbeat_state == "active":
        return {
            "halt_verified": False,
            "safe_to_wake": False,
            "action": "preserve_running",
            "reason": "host_still_running",
        }
    text = recovery.get("data", "") or ""
    has_nvme = "[PI5-NVME] shutdown notification complete" in text
    has_psci = "PSCI SYSTEM_OFF" in text
    if recovery.get("bytes_recovered", 0) <= 0:
        return {
            "halt_verified": False,
            "safe_to_wake": False,
            "action": "hold_insufficient_proof",
            "reason": "zero_uart_bytes_recovered",
        }
    if not (has_nvme and has_psci):
        reason = "partial_or_dropped_uart_without_shutdown_proof" if recovery.get("dropped_bytes", 0) > 0 else "missing_nvme_or_psci_shutdown_markers"
        return {
            "halt_verified": False,
            "safe_to_wake": False,
            "action": "hold_insufficient_proof",
            "reason": reason,
        }
    return {
        "halt_verified": True,
        "safe_to_wake": True,
        "action": "wake_press_250ms",
        "reason": "verified_nvme_and_psci_shutdown",
    }


def resolve_config_path(explicit=None):
    if explicit:
        return Path(explicit).expanduser()
    env_path = os.environ.get("MALUM_BMC_CONFIG")
    if env_path is not None:
        return Path(env_path).expanduser() if env_path else None
    return DEFAULT_CONFIG_PATH


def load_config(path=None):
    cfg_path = resolve_config_path(path)
    if cfg_path is None or not cfg_path.is_file():
        return {}, cfg_path
    data = json.loads(cfg_path.read_text(encoding="utf-8"))
    if not isinstance(data, dict):
        raise ValueError(f"config must be a JSON object: {cfg_path}")
    return {k: v for k, v in data.items() if k in CONFIG_KEYS}, cfg_path


def save_config(cfg, path=None):
    cfg_path = resolve_config_path(path) or DEFAULT_CONFIG_PATH
    cfg_path.parent.mkdir(parents=True, exist_ok=True)
    clean = {k: v for k, v in cfg.items() if k in CONFIG_KEYS and v is not None}
    tmp = cfg_path.with_suffix(cfg_path.suffix + ".tmp")
    tmp.write_text(json.dumps(clean, indent=2) + "\n", encoding="utf-8")
    os.replace(tmp, cfg_path)
    return cfg_path


def sha256_file(path):
    h = hashlib.sha256()
    with Path(path).open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def stage_file_verified(src, dst):
    src_p, dst_p = Path(src), Path(dst)
    expected = sha256_file(src_p)
    dst_p.parent.mkdir(parents=True, exist_ok=True)
    tmp = dst_p.with_name(f".{dst_p.name}.tmp.{os.getpid()}")
    try:
        shutil.copy2(src_p, tmp)
        if sha256_file(tmp) != expected:
            raise OSError(f"staged temp SHA-256 mismatch for {dst_p}")
        os.replace(tmp, dst_p)
    except Exception:
        tmp.unlink(missing_ok=True)
        raise
    actual = sha256_file(dst_p)
    if actual != expected:
        raise OSError(f"staged destination SHA-256 mismatch for {dst_p}")
    return {"src": str(src_p), "dst": str(dst_p), "bytes": dst_p.stat().st_size, "sha256": actual}


class BMCClient:
    def __init__(self, usb_port=None, http_url=None, token=None, timeout=15.0):
        self.usb_port = usb_port
        self.http_url = http_url.rstrip("/") if http_url else None
        self.token = token
        self.timeout = timeout
        self._ser = None
        self._seq = 0
        self._rx = bytearray()
        self._uart_chunk_state = {"chunk_bytes": None, "clean_streak": 0, "memory_error_retries": 0}
        if self.usb_port:
            import serial  # pip install pyserial
            self._ser = serial.Serial(self.usb_port, 115200, timeout=min(1.0, float(timeout)))
            self._ser.reset_input_buffer()

    def close(self):
        if self._ser is not None:
            self._ser.close()
            self._ser = None

    def _read_line(self, deadline):
        """Next line from the BMC, or b"" at the deadline. Serial.readline() reads one byte per call."""
        while True:
            end = self._rx.find(b"\n") + 1
            if end:
                line = bytes(self._rx[:end])
                del self._rx[:end]
                return line
            if time.monotonic() >= deadline:
                return b""
            self._rx += self._ser.read(max(1, self._ser.in_waiting))

    def rpc(self, payload):
        self._seq += 1
        req_id = self._seq
        wire = dict(payload)
        wire.setdefault("id", req_id)

        if self._ser is not None:
            line = (json.dumps(wire) + "\n").encode("utf-8")
            self._ser.write(line)
            self._ser.flush()
            deadline = time.monotonic() + self.timeout
            while time.monotonic() < deadline:
                raw = self._read_line(deadline)
                if not raw:
                    continue
                text = raw.decode("utf-8", errors="ignore").strip()
                if not (text.startswith("{") and text.endswith("}")):
                    continue
                try:
                    msg = json.loads(text)
                except ValueError:
                    continue
                if not isinstance(msg, dict):
                    continue
                if "id" in msg and msg["id"] != wire["id"]:
                    continue  # Discard stale reply from an earlier timed-out RPC.
                return msg
            raise TimeoutError(f"Timed out waiting for USB JSON-RPC response to {payload.get('cmd')}")

        if self.http_url:
            data = json.dumps(wire).encode("utf-8")
            headers = {"Content-Type": "application/json"}
            if self.token:
                headers["X-API-Token"] = self.token
            req = urllib.request.Request(f"{self.http_url}/rpc", data=data, headers=headers, method="POST")
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                return json.loads(resp.read().decode("utf-8"))

        raise ValueError("Specify --usb PORT, --http URL, or set them in ~/.malum-bmc.json")

    def uart_read_resilient(self, since, max_bytes=UART_READ_DEFAULT_MAX_BYTES, min_bytes=UART_READ_MIN_BYTES, max_attempts=None):
        return uart_read_resilient(
            self,
            since,
            max_bytes=max_bytes,
            min_bytes=min_bytes,
            max_attempts=max_attempts,
            chunk_state=self._uart_chunk_state,
        )


def _probe_host_sockets_and_iface(iface=None):
    if sys.platform == "win32":
        ps = (
            "$o=@{};"
            "$u=Get-NetUDPEndpoint -LocalPort 67,69 -ErrorAction SilentlyContinue |"
            " Select-Object LocalAddress,LocalPort,OwningProcess;"
            "$o.udp=if($u){@($u)}else{@()};"
        )
        if iface:
            safe = iface.replace("'", "''")
            ps += (
                f"$a=Get-NetAdapter -Name '{safe}' -ErrorAction SilentlyContinue |"
                " Select-Object Name,Status,LinkSpeed;"
                "$o.iface=$a;"
            )
        ps += "$o | ConvertTo-Json -Depth 4 -Compress"
        try:
            proc = subprocess.run(
                ["powershell", "-NoProfile", "-Command", ps],
                capture_output=True, text=True, timeout=6, check=False,
            )
            if proc.returncode == 0 and proc.stdout.strip():
                raw = json.loads(proc.stdout)
                udp = raw.get("udp") or []
                if isinstance(udp, dict):
                    udp = [udp]
                listeners = [
                    {"ip": u.get("LocalAddress"), "port": int(u.get("LocalPort")), "pid": u.get("OwningProcess")}
                    for u in udp if isinstance(u, dict) and u.get("LocalPort") is not None
                ]
                ia = raw.get("iface")
                if_info = None
                if isinstance(ia, dict) and ia.get("Name"):
                    if_info = {
                        "name": ia["Name"],
                        "up": str(ia.get("Status", "")).lower() == "up",
                        "status": ia.get("Status"),
                        "speed": ia.get("LinkSpeed"),
                    }
                return listeners, if_info
        except (OSError, ValueError, subprocess.SubprocessError):
            return [], None

    # Linux / POSIX fallback via /proc/net/udp and /sys/class/net
    listeners = []
    proc_udp = Path("/proc/net/udp")
    if proc_udp.is_file():
        for line in proc_udp.read_text(encoding="utf-8", errors="ignore").splitlines()[1:]:
            parts = line.split()
            if len(parts) < 2 or ":" not in parts[1]:
                continue
            ip_hex, port_hex = parts[1].split(":", 1)
            port = int(port_hex, 16)
            if port not in (67, 69) or len(ip_hex) != 8:
                continue
            ip = socket.inet_ntoa(struct.pack("=I", int(ip_hex, 16)))
            listeners.append({"ip": ip, "port": port})
    if_info = None
    if iface and "/" not in iface and "\\" not in iface:
        sys_if = Path("/sys/class/net") / iface
        if sys_if.is_dir():
            st = (sys_if / "operstate").read_text(encoding="utf-8", errors="ignore").strip()
            spd = None
            spd_p = sys_if / "speed"
            if spd_p.is_file():
                try:
                    spd = f"{spd_p.read_text(encoding='utf-8').strip()} Mbps"
                except OSError:
                    pass
            if_info = {"name": iface, "up": st == "up", "status": st, "speed": spd}
    return listeners, if_info


def _parse_tftp_config(tftp_root):
    if not tftp_root:
        return None
    root = Path(tftp_root)
    info = {"root": str(root), "exists": root.is_dir(), "kernel": None, "kernel_sha256": None, "config_sha256": None}
    cfg_file = root / "config.txt"
    if cfg_file.is_file():
        info["config_sha256"] = sha256_file(cfg_file)
        for line in cfg_file.read_text(encoding="utf-8", errors="ignore").splitlines():
            s = line.strip()
            if not s or s.startswith("#"):
                continue
            if s.lower().startswith("kernel="):
                info["kernel"] = s.split("=", 1)[1].strip()
        kname = info["kernel"] or "kernel_2712.img"
        kpath = root / kname
        if kpath.is_file():
            info["kernel_file"] = kname
            info["kernel_bytes"] = kpath.stat().st_size
            info["kernel_sha256"] = sha256_file(kpath)
    return info


def probe_netboot(cfg):
    tftp_ips = list(cfg.get("tftp_ips") or [])
    iface = cfg.get("iface")
    listeners, if_info = _probe_host_sockets_and_iface(iface)
    dhcp_binds = [entry["ip"] for entry in listeners if entry["port"] == 67]
    tftp_binds = [entry["ip"] for entry in listeners if entry["port"] == 69]
    wildcard_tftp = "0.0.0.0" in tftp_binds
    missing_tftp = [ip for ip in tftp_ips if not wildcard_tftp and ip not in tftp_binds]
    tftp_dir = _parse_tftp_config(cfg.get("tftp_root"))
    issues = []
    if iface and (not if_info or not if_info.get("up")):
        issues.append(f"interface_down:{iface}")
    if tftp_ips or cfg.get("tftp_root"):
        if not dhcp_binds:
            issues.append("dhcp_udp67_not_listening")
        if missing_tftp:
            issues.append("tftp_udp69_missing:" + ",".join(missing_tftp))
        elif not tftp_binds:
            issues.append("tftp_udp69_not_listening")
    if tftp_dir is not None and not tftp_dir["exists"]:
        issues.append(f"tftp_root_missing:{tftp_dir['root']}")
    return {
        "ok": not issues,
        "iface": if_info,
        "dhcp_listening": bool(dhcp_binds),
        "dhcp_binds": dhcp_binds,
        "tftp_listening": bool(tftp_binds),
        "tftp_binds": tftp_binds,
        "required_tftp_ips": tftp_ips,
        "missing_tftp_ips": missing_tftp,
        "tftp_dir": tftp_dir,
        "issues": issues,
    }


def probe_network(pi_ip, tcp_ports=None):
    if not pi_ip:
        return {"configured": False, "ping_ok": None, "rtt_ms": None, "tcp": {}}
    if sys.platform == "win32":
        cmd = ["ping", "-n", "1", "-w", "800", pi_ip]
    elif sys.platform == "darwin":
        cmd = ["ping", "-c", "1", "-W", "1000", pi_ip]
    else:
        cmd = ["ping", "-c", "1", "-W", "1", pi_ip]
    ping_ok = False
    rtt_ms = None
    try:
        proc = subprocess.run(cmd, capture_output=True, text=True, timeout=3, check=False)
        ping_ok = proc.returncode == 0 and (sys.platform != "win32" or "TTL=" in proc.stdout.upper())
        m = re.search(r"time[=<]\s*([0-9.]+)\s*ms", proc.stdout, re.I)
        if m:
            rtt_ms = float(m.group(1))
    except (OSError, subprocess.SubprocessError):
        pass
    tcp = {}
    for port in tcp_ports or []:
        try:
            with socket.create_connection((pi_ip, int(port)), timeout=0.4):
                tcp[str(port)] = True
        except OSError:
            tcp[str(port)] = False
    return {"configured": True, "pi_ip": pi_ip, "ping_ok": ping_ok, "rtt_ms": rtt_ms, "tcp": tcp}


def infer_stage(pico, netboot, uart, diag, network):
    issues = list(netboot.get("issues") or [])
    if not pico.get("reachable"):
        issues.append(f"pico_unreachable:{pico.get('error', 'unknown')}")
    if uart.get("panic_count", 0) > 0:
        return "panicked", not netboot.get("issues"), issues
    if network.get("ping_ok"):
        return "reachable", not netboot.get("issues"), issues
    if diag.get("heartbeat") == "active":
        return "os_heartbeat_no_ping", not netboot.get("issues"), issues
    age = uart.get("rx_age_ms")
    if age is not None and age < 10000:
        return "booting_uart", not netboot.get("issues"), issues
    if netboot.get("iface") and not netboot["iface"].get("up"):
        return "no_carrier", False, issues
    if any(i.startswith(("dhcp_", "tftp_")) for i in issues):
        return "host_netboot_down", False, issues
    if netboot.get("iface") and netboot["iface"].get("up"):
        return "pxe_waiting", True, issues
    return "unknown", not issues, issues


def cmd_state(client, cfg, include_tail=True, pico_error=None):
    pico = {"reachable": False}
    uart = {"rx_total": None, "rx_age_ms": None, "panic_count": 0, "last_lines": []}
    diag = {"enabled": False}
    if client is not None:
        try:
            st = client.rpc({"cmd": "status"})
            pico = {
                "reachable": bool(st.get("ok")),
                "device": st.get("device"),
                "uptime_ms": st.get("uptime_ms"),
                "pi_power_on": st.get("pi_power_on"),
                "power_evidence": st.get("power_evidence"),
                "power_busy": st.get("power_busy", False),
                "last_power_action": st.get("last_power_action"),
            }
            uart["rx_total"] = st.get("uart_rx_total")
            uart["rx_age_ms"] = st.get("uart_rx_age_ms")
            uart["panic_count"] = st.get("panic_count", 0)
            uart["last_panic_offset"] = st.get("last_panic_offset", -1)
            if isinstance(st.get("diagnostics"), dict):
                diag = st["diagnostics"]
            if include_tail and uart["rx_total"]:
                tail = uart_read_resilient(client, max(0, uart["rx_total"] - 1024), max_bytes=1024)
                if tail.get("ok"):
                    lines = [ln.strip() for ln in tail.get("data", "").splitlines() if ln.strip()]
                    uart["last_lines"] = lines[-3:]
                else:
                    uart["tail_error"] = tail.get("error", "uart_read_failed")
        except Exception as exc:
            pico = {"reachable": False, "error": str(exc)}
    else:
        pico = {"reachable": False, "error": pico_error or "no_transport_configured"}

    netboot = probe_netboot(cfg)
    network = probe_network(cfg.get("pi_ip"), cfg.get("tcp_ports"))
    stage, ready_for_boot, issues = infer_stage(pico, netboot, uart, diag, network)
    return {
        "ok": pico.get("reachable", False) and not any(i.startswith(("dhcp_", "tftp_")) for i in issues),
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "stage": stage,
        "ready_for_boot": ready_for_boot,
        "issues": issues,
        "pico": pico,
        "netboot": netboot,
        "uart": uart,
        "diag": diag,
        "network": network,
    }


def _stamp_lines(text, elapsed_s):
    prefix = f"[{elapsed_s:7.3f}s] "
    out = []
    for chunk in text.splitlines(keepends=True):
        out.append(prefix + chunk)
    return "".join(out)


def cmd_boot_test(client, args, cfg=None):
    cfg = cfg or {}
    preflight = None
    if getattr(args, "preflight", False) and not getattr(args, "force", False):
        preflight = probe_netboot(cfg)
        blocking = [i for i in preflight["issues"] if i.startswith(("dhcp_", "tftp_"))]
        if blocking:
            return {
                "ok": False,
                "exit_code": 2,
                "error": "netboot_preflight_failed",
                "issues": blocking,
                "netboot": preflight,
            }

    staged = None
    tftp_src = args.tftp_src or getattr(args, "kernel", None)
    tftp_dst = args.tftp_dst
    if tftp_src and not tftp_dst and cfg.get("tftp_root"):
        kname = cfg.get("tftp_kernel") or "kernel_2712.img"
        tftp_dst = str(Path(cfg["tftp_root"]) / kname)
    if tftp_src and not tftp_dst:
        return {
            "ok": False,
            "exit_code": 2,
            "error": "tftp_destination_missing",
            "tftp_src": str(tftp_src),
        }
    if tftp_src and tftp_dst:
        staged = stage_file_verified(tftp_src, tftp_dst)

    t0 = time.monotonic()
    st = client.rpc({"cmd": "status"})
    if not st.get("ok"):
        return {"ok": False, "exit_code": 1, "error": "status_failed", "status": st}
    start_offset = st["uart_rx_total"]
    start_panics = st.get("panic_count", 0)
    use_async_power = "power_job" in st

    stage_timings_ms = {}
    power_job_id = None
    if use_async_power:
        cycle_res = client.rpc({"cmd": "power_start", "action": "cycle"})
        if not cycle_res.get("ok"):
            return {"ok": False, "exit_code": 1, "error": "power_start_failed", "cycle": cycle_res}
        power_job_id = cycle_res.get("job_id")
        if type(power_job_id) is not int:
            return {"ok": False, "exit_code": 1, "error": "missing_power_job_id", "cycle": cycle_res}
    else:
        cycle_res = client.rpc({"cmd": "power_cycle"})
        if not cycle_res.get("ok"):
            return {"ok": False, "exit_code": 1, "error": "power_cycle_failed", "cycle": cycle_res}
        stage_timings_ms["cycle_done_ms"] = int((time.monotonic() - t0) * 1000)
        # Do not accept old OS UART activity captured before the completed cycle.
        fresh = client.rpc({"cmd": "status"})
        if not fresh.get("ok") or fresh["uart_rx_total"] < start_offset:
            return {"ok": False, "exit_code": 1, "error": "uart_epoch_changed", "cycle": cycle_res}
        start_offset = fresh["uart_rx_total"]
        start_panics = fresh.get("panic_count", start_panics)

    log_chunks = []
    total_bytes = 0
    total_dropped = 0
    uart_read_errors = 0
    uart_chunk_state = {"chunk_bytes": UART_READ_DEFAULT_MAX_BYTES, "clean_streak": 0, "memory_error_retries": 0}
    cursor = start_offset
    deadline = time.monotonic() + args.timeout
    matched = False
    panic_detected = False
    poll_interval = getattr(args, "poll_interval", 0.25)
    timestamps = getattr(args, "timestamps", False)
    panic_markers = ("panic(", "Debugger called:", "Kernel panic", "Synchronous Exception")
    shutdown_markers = ("[MALUM-PWRBTN]",)
    ignore_shutdown_markers = bool(args.wait and "PWRBTN" not in args.wait)
    carry_len = max(
        [len(m) for m in panic_markers]
        + [len(m) for m in shutdown_markers]
        + ([len(args.wait)] if args.wait else [0])
    ) - 1
    carry_len = max(carry_len, 0)
    tail_window = ""

    while time.monotonic() < deadline:
        if power_job_id is not None and "cycle_done_ms" not in stage_timings_ms:
            ps = client.rpc({"cmd": "power_status", "job_id": power_job_id})
            ps_done = ps.get("state") == "complete" or (
                ps.get("state") is None and ps.get("busy") is False
            )
            if ps_done:
                cycle_res = ps
                stage_timings_ms["cycle_done_ms"] = int((time.monotonic() - t0) * 1000)
                if not ps.get("ok"):
                    return {"ok": False, "exit_code": 1, "error": "power_cycle_failed", "cycle": ps}
                # Fence the UART cursor after the wake tap. Old OS output can
                # match the boot marker while the asynchronous hard-off runs.
                fresh = client.rpc({"cmd": "status"})
                if not fresh.get("ok") or fresh["uart_rx_total"] < cursor:
                    return {"ok": False, "exit_code": 1, "error": "uart_epoch_changed", "cycle": ps}
                cursor = fresh["uart_rx_total"]
                start_panics = fresh.get("panic_count", start_panics)
                tail_window = ""
            else:
                if not ps.get("ok"):
                    return {"ok": False, "exit_code": 1, "error": "power_status_failed", "cycle": ps}
                time.sleep(max(0.05, poll_interval))
                continue

        r = uart_read_resilient(
            client,
            cursor,
            max_bytes=UART_READ_DEFAULT_MAX_BYTES,
            min_bytes=UART_READ_MIN_BYTES,
            chunk_state=uart_chunk_state,
        )
        if not r.get("ok"):
            uart_read_errors += 1
            if poll_interval > 0:
                time.sleep(min(0.1, poll_interval))
            continue
        cursor = r.get("next", cursor)
        total_dropped += int(r.get("dropped", 0) or 0)
        data = r.get("data", "")
        if data:
            elapsed = time.monotonic() - t0
            if "first_uart_ms" not in stage_timings_ms:
                stage_timings_ms["first_uart_ms"] = int(elapsed * 1000)
            formatted = _stamp_lines(data, elapsed) if timestamps else data
            log_chunks.append(formatted)
            total_bytes += len(data)
            if not args.quiet:
                sys.stdout.write(formatted)
                sys.stdout.flush()
            scan_buf = tail_window + data
            if any(m in scan_buf for m in panic_markers):
                if not panic_detected:
                    stage_timings_ms["panic_ms"] = int(elapsed * 1000)
                panic_detected = True
            if args.wait:
                wait_scan_buf = scan_buf
                if ignore_shutdown_markers:
                    for sm in shutdown_markers:
                        wait_scan_buf = wait_scan_buf.replace(sm, "")
                if args.wait in wait_scan_buf:
                    if not matched:
                        stage_timings_ms["matched_ms"] = int(elapsed * 1000)
                    matched = True
            tail_window = scan_buf[-carry_len:] if carry_len > 0 else ""
        if r.get("panic_count", 0) > start_panics:
            if not panic_detected:
                stage_timings_ms["panic_ms"] = int((time.monotonic() - t0) * 1000)
            panic_detected = True
        if panic_detected and args.stop_on_panic:
            break
        if matched:
            break
        if poll_interval > 0 and not uart_backlog(r):
            time.sleep(poll_interval)

    if args.log_out:
        Path(args.log_out).write_text("".join(log_chunks), encoding="utf-8")

    net_probe = None
    cycle_done = "cycle_done_ms" in stage_timings_ms
    ping_required = bool(getattr(args, "check_ping", False))
    uart_ok = matched or not args.wait
    ping_timeout = getattr(args, "ping_timeout", 25.0)
    if ping_timeout is None:
        ping_timeout = 25.0
    ping_interval = getattr(args, "ping_interval", 1.0)
    if ping_interval is None:
        ping_interval = 1.0
    if ping_required and cfg.get("pi_ip") and cycle_done and uart_ok and not panic_detected:
        ping_deadline = min(deadline, time.monotonic() + max(0.0, float(ping_timeout)))
        while time.monotonic() < ping_deadline:
            net_probe = probe_network(cfg["pi_ip"], cfg.get("tcp_ports"))
            if net_probe.get("ping_ok"):
                stage_timings_ms["ping_ok_ms"] = int((time.monotonic() - t0) * 1000)
                break
            if time.monotonic() >= ping_deadline:
                break
            time.sleep(max(0.0, float(ping_interval)))

    ping_ok = bool(net_probe and net_probe.get("ping_ok")) if ping_required else None
    ping_satisfied = (not ping_required) or bool(ping_ok)
    ok = cycle_done and not panic_detected and uart_ok and ping_satisfied
    timed_out = not panic_detected and (not cycle_done or not uart_ok or not ping_satisfied)
    exit_code = 0 if ok else (3 if timed_out else 1)

    result = {
        "ok": ok,
        "exit_code": exit_code,
        "timestamp_utc": datetime.now(timezone.utc).isoformat(),
        "cycle": cycle_res,
        "staged": staged,
        "preflight": preflight,
        "matched": matched,
        "uart_matched": matched,
        "ping_ok": ping_ok,
        "timed_out": timed_out,
        "wait_pattern": args.wait,
        "panic_detected": panic_detected,
        "bytes_captured": total_bytes,
        "uart_dropped_bytes": total_dropped,
        "uart_read_errors": uart_read_errors,
        "uart_memory_error_retries": int(uart_chunk_state.get("memory_error_retries", 0)),
        "stage_timings_ms": stage_timings_ms,
        "network": net_probe,
        "log_out": args.log_out,
    }
    evidence_out = getattr(args, "evidence_out", None)
    if evidence_out:
        Path(evidence_out).write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    return result


def format_watch_line(st):
    """Format one compact live status line: state, temp, clock, watts, last event."""
    state = st.get("pi_state") or "unknown"
    link = st.get("link") or {}
    nums = link.get("numbers") or {}
    temp = f"{nums['temp_c']:.1f}C" if nums.get("temp_c") is not None else "--C"
    clk = f"{nums['cpu_mhz']}MHz" if nums.get("cpu_mhz") is not None else "--MHz"
    watts = f"{nums['power_mw'] / 1000.0:.2f}W" if nums.get("power_mw") is not None else "--W"
    ev = st.get("last_event") or link.get("last_event") or st.get("power_evidence") or "-"
    return f"state={state:<9} temp={temp:<7} clock={clk:<8} power={watts:<7} event={ev}"


def format_timeline_text(starts):
    if not starts:
        return "No start-up timelines recorded."
    lines = []
    for s in starts:
        stages = ", ".join(
            f"s{st['stage']}={st['pi_ms']}ms(pico:{st['pico_ms']}ms)"
            for st in (s.get("stages") or [])
        ) or "none"
        lines.append(
            f"Start #{s.get('id')}: tap={s.get('power_tap_ms')}ms "
            f"serial={s.get('first_serial_ms')}ms hb={s.get('first_heartbeat_ms')}ms "
            f"stages=[{stages}]"
        )
    return "\n".join(lines)


def cmd_blackbox_read(client, rec_id=None, max_bytes=1024):
    """Stream a full black box record in bounded chunks so the Pico never OOMs."""
    offset = 0
    chunks = []
    record_meta = None
    while True:
        req = {"cmd": "blackbox_read", "offset": offset, "max_bytes": max_bytes}
        if rec_id is not None:
            req["id"] = int(rec_id)
        r = client.rpc(req)
        if not r.get("ok"):
            return r
        record_meta = r.get("record")
        piece = r.get("serial_chunk", "")
        if piece:
            chunks.append(piece)
        nxt = int(r.get("next", offset))
        if r.get("eof") or nxt <= offset:
            break
        offset = nxt
    data = "".join(chunks)
    if record_meta and record_meta.get("panic_bytes"):
        serial = int(record_meta.get("serial_bytes", 0))
        record_meta["panic_text"] = data[serial:].encode("latin1").decode("utf-8", "replace")
        data = data[:serial]
    return {"ok": True, "record": record_meta, "serial_log": data}


def cmd_wifi_set(client, ssid=None, password=None, wol_macs=None, rotate_token=False,
                 input_fn=input, getpass_fn=getpass.getpass):
    """Configure Wi-Fi on the Pico over USB without logging or echoing the password."""
    if not getattr(client, "usb_port", None) and getattr(client, "_ser", None) is None:
        if not getattr(client, "_allow_local_test", False):
            return {"ok": False, "error": "wifi_set_requires_usb"}
    if ssid is None:
        ssid = input_fn("Wi-Fi SSID: ").strip()
    if password is None:
        password = getpass_fn("Wi-Fi password: ")
    req = {"cmd": "wifi_set", "ssid": ssid, "password": password, "rotate_token": bool(rotate_token)}
    if wol_macs is not None:
        req["wol_macs"] = list(wol_macs)
    return client.rpc(req)


def cmd_update_firmware(client, fw_dir=None, compile_mpy=True, confirm=True, wait_boot_s=15.0,
                        reconnect_fn=None, chunk_bytes=768):
    """Build .mpy bundle, stage into inactive A/B slot over USB, reboot, and confirm."""
    from install_pico import build_firmware_bundle

    bundle = build_firmware_bundle(fw_dir=fw_dir, compile_mpy=compile_mpy)
    beg = client.rpc({"cmd": "update_begin"})
    if not beg.get("ok"):
        return {"ok": False, "stage": "begin", "error": beg.get("error"), "detail": beg}

    hashes = {}
    for fname, info in bundle["slot_files"].items():
        raw = Path(info["path"]).read_bytes()
        hashes[fname] = info["sha256"]
        offset = 0
        first = True
        while offset < len(raw) or first:
            piece = raw[offset:offset + chunk_bytes]
            b64 = base64.b64encode(piece).decode("ascii")
            wr = client.rpc({
                "cmd": "update_write",
                "filename": fname,
                "data_b64": b64,
                "append": not first,
            })
            if not wr.get("ok"):
                return {"ok": False, "stage": "write", "filename": fname, "error": wr.get("error"), "detail": wr}
            offset += len(piece)
            first = False

    com = client.rpc({"cmd": "update_commit", "hashes": hashes, "reset": True})
    if not com.get("ok"):
        return {"ok": False, "stage": "commit", "error": com.get("error"), "detail": com}

    confirmed_resp = None
    if confirm:
        if reconnect_fn is not None:
            client = reconnect_fn(wait_boot_s)
        elif client.usb_port:
            port, timeout = client.usb_port, client.timeout
            client.close()
            deadline = time.monotonic() + max(1.0, float(wait_boot_s))
            reconnected = None
            while time.monotonic() < deadline:
                time.sleep(0.5)
                try:
                    cand = BMCClient(usb_port=port, timeout=min(5.0, timeout))
                    st = cand.rpc({"cmd": "status"})
                    if st.get("ok"):
                        reconnected = cand
                        break
                    cand.close()
                except Exception:
                    pass
            if reconnected is None:
                return {"ok": False, "stage": "reconnect", "error": "pico_did_not_return_after_reset"}
            client = reconnected
        confirmed_resp = client.rpc({"cmd": "update_confirm"})
        if not confirmed_resp.get("ok"):
            return {"ok": False, "stage": "confirm", "error": confirmed_resp.get("error"), "detail": confirmed_resp}

    return {
        "ok": True,
        "target_slot": beg.get("target_slot"),
        "files": list(hashes.keys()),
        "compiled": bool(compile_mpy),
        "commit": com,
        "confirm": confirmed_resp,
    }


def build_parser():
    from diagnostics import add_parser

    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--config", help="Path to persistent JSON config (default ~/.malum-bmc.json)")
    p.add_argument("--usb", help="Pico WH USB serial port (e.g. COM6 or /dev/ttyACM0)")
    p.add_argument("--http", help="Pico WH HTTP base URL (e.g. http://192.168.1.50)")
    p.add_argument("--token", help="Optional X-API-Token header for HTTP mode")
    p.add_argument("--timeout", type=float, default=None)
    sub = p.add_subparsers(dest="action", required=True)

    sub.add_parser("status", help="Raw Pico BMC status JSON")
    sub.add_parser("ping", help="Ping Pico BMC")

    p_st = sub.add_parser("state", aliases=["doctor"], help="Unified 6-layer hardware/netboot/UART/diag/net state JSON")
    p_st.add_argument("--no-tail", action="store_true", help="Skip reading recent UART tail lines")

    p_cfg = sub.add_parser("config", help="View or save persistent ~/.malum-bmc.json settings")
    csub = p_cfg.add_subparsers(dest="cfg_op", required=True)
    csub.add_parser("show")
    cset = csub.add_parser("set")
    cset.add_argument("--usb")
    cset.add_argument("--http")
    cset.add_argument("--token")
    cset.add_argument("--timeout", type=float)
    cset.add_argument("--pi-ip")
    cset.add_argument("--pi-mac")
    cset.add_argument("--iface")
    cset.add_argument("--tftp-ip", action="append", dest="tftp_ips", help="Required TFTP listener IP (repeatable)")
    cset.add_argument("--tftp-root")
    cset.add_argument("--tftp-kernel")
    cset.add_argument("--boot-wait")
    cset.add_argument("--tcp-port", type=int, action="append", dest="tcp_ports")

    add_parser(sub)

    p_pwr = sub.add_parser("power", help="Control Pi 5 J2 power button")
    p_pwr.add_argument("op", choices=["on", "off", "hard-off", "cycle", "press", "status"])
    p_pwr.add_argument("--ms", type=int, default=250)
    p_pwr.add_argument("--async", dest="async_op", action="store_true", help="Start nonblocking power job")
    p_pwr.add_argument("--job-id", type=int, help="Job ID for power status")

    p_uart = sub.add_parser("uart", help="Read, write, wait, or clear Pi 5 UART log")
    usub = p_uart.add_subparsers(dest="uop", required=True)
    utail = usub.add_parser("tail")
    utail.add_argument("--since", type=int, default=0)
    utail.add_argument("--follow", action="store_true")
    utail.add_argument("--timestamps", action="store_true", help="Prefix lines with elapsed seconds")
    usend = usub.add_parser("send")
    usend.add_argument("text")
    uwait = usub.add_parser("wait")
    uwait.add_argument("pattern")
    uwait.add_argument("--wait-timeout", type=float, default=30.0)
    urec = usub.add_parser("recover", help="Recover retained UART ring from an exact marker using adaptive smaller chunks")
    urec.add_argument("--since", type=int, required=True)
    urec.add_argument("--chunk-bytes", type=int, default=UART_READ_RECOVERY_CHUNK_BYTES)
    urec.add_argument("--min-bytes", type=int, default=UART_READ_MIN_BYTES)
    urec.add_argument("--out", help="Optional path to write recovered UART text")
    usub.add_parser("clear")

    p_bt = sub.add_parser("boot-test", aliases=["boot"], help="Preflight, stage, power-cycle, and capture boot evidence")
    p_bt.add_argument("--kernel", help="Kernel image to stage into configured tftp_root")
    p_bt.add_argument("--tftp-src", help="Optional kernel image to copy before cycling")
    p_bt.add_argument("--tftp-dst", help="Destination path in TFTP root")
    p_bt.add_argument("--wait", help="Substring milestone to wait for on Pi 5 UART")
    p_bt.add_argument("--log-out", help="Save captured serial output to file")
    p_bt.add_argument("--evidence-out", help="Save structured JSON evidence bundle to file")
    p_bt.add_argument("--timestamps", action="store_true", help="Stamp each UART line with elapsed seconds")
    p_bt.add_argument("--check-ping", action="store_true", help="Wait for ICMP ping after UART match")
    p_bt.add_argument(
        "--ping-timeout",
        type=float,
        default=25.0,
        help="Max seconds to poll ICMP ping when --check-ping is set (default 25.0)",
    )
    p_bt.add_argument("--force", action="store_true", help="Bypass netboot DHCP/TFTP preflight check")
    p_bt.add_argument("--stop-on-panic", action="store_true")
    p_bt.add_argument("--quiet", action="store_true")
    p_bt.add_argument("--poll-interval", type=float, default=0.25, help="Poll interval in seconds (default 0.25)")

    p_morse = sub.add_parser("morse", help="Blink Morse code on Pico LED")
    p_morse.add_argument("text")
    p_morse.add_argument("--unit-ms", type=int, default=110)

    p_watch = sub.add_parser("watch", help="Live one-line status: state, temp, clock, watts, last event")
    p_watch.add_argument("--interval", type=float, default=1.0)
    p_watch.add_argument("--count", type=int, default=0, help="Stop after N samples (0 = infinite)")
    p_watch.add_argument("--json", dest="as_json", action="store_true")

    p_tl = sub.add_parser("timeline", help="Show the last 5 Pi 5 start-up timelines")
    p_tl.add_argument("--json", dest="as_json", action="store_true")

    p_bb = sub.add_parser("blackbox", help="List, read, or clear Pico flash black box records")
    p_bb.add_argument("--json", dest="as_json", action="store_true")
    bbsub = p_bb.add_subparsers(dest="bb_op", required=True)
    bb_list = bbsub.add_parser("list")
    bb_list.add_argument("--json", dest="as_json", action="store_true")
    bb_read = bbsub.add_parser("read")
    bb_read.add_argument("--id", dest="rec_id", type=int, default=None)
    bb_read.add_argument("--out", help="Write serial log to file")
    bb_read.add_argument("--json", dest="as_json", action="store_true")
    bb_clear = bbsub.add_parser("clear")
    bb_clear.add_argument("--json", dest="as_json", action="store_true")

    p_rep = sub.add_parser("report", help="Pulse D wire (GP5) to request a Pi 5 state report")
    p_rep.add_argument("--pulse-ms", type=int, default=250)
    p_rep.add_argument("--wait-ms", type=int, default=1500)
    p_rep.add_argument("--json", dest="as_json", action="store_true")

    p_wifi = sub.add_parser("wifi", help="Configure Pico Wi-Fi, WoL MACs, and API token over USB")
    wsub = p_wifi.add_subparsers(dest="wifi_op", required=True)
    wset = wsub.add_parser("set", help="Prompt for SSID/password (getpass) and save on Pico over USB")
    wset.add_argument("--ssid", default=None)
    wset.add_argument("--mac", action="append", dest="wol_macs", help="Pi Ethernet/Wi-Fi MAC for WoL (repeatable)")
    wset.add_argument("--rotate-token", action="store_true")
    wset.add_argument("--json", dest="as_json", action="store_true")
    wst = wsub.add_parser("status")
    wst.add_argument("--json", dest="as_json", action="store_true")
    wwol = wsub.add_parser("wol-macs", help="Set Pi Ethernet/Wi-Fi MAC addresses for Wake-on-LAN")
    wwol.add_argument("macs", nargs="+")
    wwol.add_argument("--json", dest="as_json", action="store_true")

    p_upd = sub.add_parser("update", help="Safe A/B firmware update over USB (90 s confirm window)")
    p_upd.add_argument("--dir", dest="fw_dir", default=None, help="Firmware directory")
    p_upd.add_argument("--no-compile", action="store_true", help="Skip mpy-cross precompilation")
    p_upd.add_argument("--no-confirm", action="store_true", help="Do not auto-confirm after reboot")
    p_upd.add_argument("--wait-boot", type=float, default=15.0)
    p_upd.add_argument("--json", dest="as_json", action="store_true")

    p_rb = sub.add_parser("rollback", help="Roll back Pico firmware to the previous A/B slot over USB")
    p_rb.add_argument("--json", dest="as_json", action="store_true")

    p_ar = sub.add_parser("auto-restart", help="Inspect or switch automatic restart on freeze/panic")
    arsub = p_ar.add_subparsers(dest="ar_op", required=True)
    ar_st = arsub.add_parser("status")
    ar_st.add_argument("--json", dest="as_json", action="store_true")
    ar_on = arsub.add_parser("on")
    ar_on.add_argument("--wait-ms", type=int, default=None)
    ar_on.add_argument("--json", dest="as_json", action="store_true")
    ar_off = arsub.add_parser("off")
    ar_off.add_argument("--json", dest="as_json", action="store_true")

    return p


def _merge_config(args):
    cfg, cfg_path = load_config(args.config)
    usb = args.usb or os.environ.get("PI5_PICO_PORT") or cfg.get("usb")
    http = args.http or os.environ.get("PI5_BMC_HTTP") or cfg.get("http")
    token = args.token or os.environ.get("PI5_BMC_TOKEN") or cfg.get("token")
    timeout = args.timeout if args.timeout is not None else float(cfg.get("timeout", 15.0))
    if "pi_ip" not in cfg and os.environ.get("PI5_HOST"):
        cfg["pi_ip"] = os.environ["PI5_HOST"]
    return cfg, cfg_path, usb, http, token, timeout


def main():
    from diagnostics import run as run_diagnostics

    p = build_parser()
    args = p.parse_args()
    cfg, cfg_path, usb, http, token, timeout = _merge_config(args)

    if args.action == "config":
        if args.cfg_op == "show":
            print(json.dumps({"ok": True, "path": str(cfg_path) if cfg_path else None, "config": cfg}, indent=2))
            return
        updated = dict(cfg)
        for key in CONFIG_KEYS:
            val = getattr(args, key, None)
            if val is not None:
                updated[key] = val
        saved_path = save_config(updated, args.config)
        print(json.dumps({"ok": True, "path": str(saved_path), "config": updated}, indent=2))
        return

    if args.action == "diag" and args.diag_op == "decode":
        try:
            result = run_diagnostics(None, args)
        except (ValueError, OSError, KeyError, TypeError) as exc:
            result = {"ok": False, "error": str(exc)}
        print(json.dumps(result))
        sys.exit(0 if result.get("ok") else 1)

    if args.action in ("state", "doctor"):
        client = None
        if usb or http:
            try:
                client = BMCClient(usb_port=usb, http_url=http, token=token, timeout=timeout)
            except Exception as exc:
                res = cmd_state(None, cfg, include_tail=not args.no_tail, pico_error=str(exc))
                print(json.dumps(res, indent=2))
                sys.exit(1)
        try:
            res = cmd_state(client, cfg, include_tail=not args.no_tail)
            print(json.dumps(res, indent=2))
            sys.exit(0 if res["ok"] else 1)
        finally:
            if client is not None:
                client.close()

    client = BMCClient(usb_port=usb, http_url=http, token=token, timeout=timeout)
    try:
        if args.action == "status":
            res = client.rpc({"cmd": "status"})
            print(json.dumps(res, indent=2))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "ping":
            res = client.rpc({"cmd": "ping"})
            print(json.dumps(res, indent=2))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "diag":
            try:
                result = run_diagnostics(client, args)
            except (ValueError, OSError, KeyError, TypeError) as exc:
                result = {"ok": False, "error": str(exc)}
            print(json.dumps(result))
            sys.exit(0 if result.get("ok") else 1)
        elif args.action == "power":
            if args.op == "status":
                payload = {"cmd": "power_status"}
                if args.job_id is not None:
                    payload["job_id"] = args.job_id
                result = client.rpc(payload)
            elif args.async_op:
                action_name = args.op.replace("-", "_")
                payload = {"cmd": "power_start", "action": action_name}
                if args.op == "press":
                    payload["ms"] = args.ms
                result = client.rpc(payload)
            else:
                op_map = {
                    "on": {"cmd": "power_on"},
                    "off": {"cmd": "power_off"},
                    "hard-off": {"cmd": "power_hard_off"},
                    "cycle": {"cmd": "power_cycle"},
                    "press": {"cmd": "power_press", "ms": args.ms},
                }
                result = client.rpc(op_map[args.op])
            print(json.dumps(result, indent=2))
            sys.exit(0 if result.get("ok") else 1)
        elif args.action == "morse":
            print(json.dumps(client.rpc({"cmd": "morse", "text": args.text, "unit_ms": args.unit_ms}), indent=2))
        elif args.action == "watch":
            seen = 0
            try:
                while True:
                    st = client.rpc({"cmd": "status"})
                    if args.as_json:
                        print(json.dumps(st), flush=True)
                    else:
                        line = format_watch_line(st)
                        if args.count == 1:
                            print(line, flush=True)
                        else:
                            sys.stdout.write("\r" + line + "   ")
                            sys.stdout.flush()
                    seen += 1
                    if args.count > 0 and seen >= args.count:
                        if not args.as_json and args.count != 1:
                            sys.stdout.write("\n")
                        break
                    time.sleep(max(0.05, args.interval))
            except KeyboardInterrupt:
                if not args.as_json:
                    sys.stdout.write("\n")
        elif args.action == "timeline":
            res = client.rpc({"cmd": "timeline"})
            if args.as_json:
                print(json.dumps(res, indent=2))
            else:
                print(format_timeline_text(res.get("starts") or []))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "blackbox":
            if args.bb_op == "list":
                res = client.rpc({"cmd": "blackbox_list"})
                if args.as_json:
                    print(json.dumps(res, indent=2))
                else:
                    recs = res.get("records") or []
                    if not recs:
                        print("No black box records.")
                    for rec in recs:
                        print(
                            f"#{rec.get('id')} reason={rec.get('reason')} state={rec.get('pi_state')} "
                            f"serial={rec.get('serial_bytes')}B panic_txt={rec.get('panic_text_len')}B"
                        )
                sys.exit(0 if res.get("ok") else 1)
            elif args.bb_op == "read":
                res = cmd_blackbox_read(client, rec_id=args.rec_id)
                if res.get("ok") and args.out:
                    Path(args.out).write_text(res.get("serial_log", ""), encoding="utf-8")
                    if (res.get("record") or {}).get("panic_text"):
                        Path(args.out + ".panic").write_text(res["record"]["panic_text"], encoding="utf-8")
                if args.as_json:
                    out_obj = dict(res)
                    if args.out:
                        out_obj["out"] = args.out
                    print(json.dumps(out_obj, indent=2))
                else:
                    rec = res.get("record") or {}
                    print(f"Record #{rec.get('id')} ({rec.get('reason')}, {rec.get('pi_state')})")
                    if rec.get("panic_text"):
                        print("--- panic text ---")
                        print(rec["panic_text"])
                    if not args.out:
                        print("--- serial log ---")
                        print(res.get("serial_log", ""))
                    else:
                        print(f"Serial log written to {args.out}")
                sys.exit(0 if res.get("ok") else 1)
            elif args.bb_op == "clear":
                res = client.rpc({"cmd": "blackbox_clear"})
                if args.as_json:
                    print(json.dumps(res, indent=2))
                else:
                    print(f"Deleted {res.get('deleted', 0)} black box record(s).")
                sys.exit(0 if res.get("ok") else 1)
        elif args.action == "report":
            res = client.rpc({"cmd": "report", "pulse_ms": args.pulse_ms, "wait_ms": args.wait_ms})
            if args.as_json:
                print(json.dumps(res, indent=2))
            else:
                if res.get("ok"):
                    print(res.get("report_text") or f"D-wire pulsed {res.get('pulse_ms_requested')} ms (no link report)")
                else:
                    print(f"Report failed: {res.get('error')}", file=sys.stderr)
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "wifi":
            if args.wifi_op == "set":
                res = cmd_wifi_set(
                    client,
                    ssid=args.ssid,
                    wol_macs=args.wol_macs,
                    rotate_token=args.rotate_token,
                )
            elif args.wifi_op == "status":
                res = client.rpc({"cmd": "wifi_status"})
            else:
                res = client.rpc({"cmd": "wifi_wol_set", "wol_macs": args.macs})
            if args.as_json or args.wifi_op != "set":
                print(json.dumps(res, indent=2))
            else:
                print(json.dumps(res, indent=2))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "update":
            res = cmd_update_firmware(
                client,
                fw_dir=args.fw_dir,
                compile_mpy=not args.no_compile,
                confirm=not args.no_confirm,
                wait_boot_s=args.wait_boot,
            )
            print(json.dumps(res, indent=2))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "rollback":
            res = client.rpc({"cmd": "update_rollback"})
            print(json.dumps(res, indent=2))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action == "auto-restart":
            if args.ar_op == "status":
                res = client.rpc({"cmd": "auto_restart_status"})
            elif args.ar_op == "on":
                payload = {"cmd": "auto_restart_set", "enabled": True}
                if args.wait_ms is not None:
                    payload["wait_ms"] = args.wait_ms
                res = client.rpc(payload)
            else:
                res = client.rpc({"cmd": "auto_restart_set", "enabled": False})
            print(json.dumps(res, indent=2))
            sys.exit(0 if res.get("ok") else 1)
        elif args.action in ("boot-test", "boot"):
            if args.wait is None and cfg.get("boot_wait"):
                args.wait = cfg["boot_wait"]
            args.timeout = timeout
            args.preflight = bool(cfg.get("tftp_ips") or cfg.get("tftp_root"))
            res = cmd_boot_test(client, args, cfg=cfg)
            print("\n" + json.dumps(res, indent=2))
            sys.exit(res.get("exit_code", 0 if res.get("ok") else 1))
        elif args.action == "uart":
            if args.uop == "clear":
                print(json.dumps(client.rpc({"cmd": "uart_clear"}), indent=2))
            elif args.uop == "send":
                # unicode_escape reads Latin-1, so escape what it would garble and let it decode that too.
                text = args.text.encode("latin-1", "backslashreplace").decode("unicode_escape")
                print(json.dumps(client.rpc({"cmd": "uart_write", "data": text}), indent=2))
            elif args.uop == "wait":
                client.timeout = max(client.timeout, args.wait_timeout + 5)  # outlast the BMC's own wait
                st = client.rpc({"cmd": "status"})
                res = client.rpc({
                    "cmd": "uart_wait",
                    "pattern": args.pattern,
                    "since": st["uart_rx_total"],
                    "timeout_ms": int(args.wait_timeout * 1000),
                })
                print(json.dumps(res, indent=2))
                sys.exit(0 if res.get("matched") else 3)
            elif args.uop == "recover":
                rec = recover_uart_ring(
                    client,
                    args.since,
                    max_bytes=args.chunk_bytes,
                    min_bytes=args.min_bytes,
                )
                if args.out and rec.get("data"):
                    Path(args.out).write_text(rec["data"], encoding="utf-8")
                summary = {k: v for k, v in rec.items() if k != "data"}
                if not args.out:
                    summary["data"] = rec.get("data", "")
                else:
                    summary["out"] = args.out
                print(json.dumps(summary, indent=2))
                sys.exit(0 if rec.get("ok") else 1)
            elif args.uop == "tail":
                cursor = args.since
                t0 = time.monotonic()
                if cursor == 0:
                    st = client.rpc({"cmd": "status"})
                    cursor = max(0, st["uart_rx_total"] - 4096)
                tail_chunk_state = {"chunk_bytes": UART_READ_DEFAULT_MAX_BYTES, "clean_streak": 0, "memory_error_retries": 0}
                consecutive_errors = 0
                while True:
                    r = uart_read_resilient(
                        client,
                        cursor,
                        max_bytes=UART_READ_DEFAULT_MAX_BYTES,
                        min_bytes=UART_READ_MIN_BYTES,
                        chunk_state=tail_chunk_state,
                    )
                    if not r.get("ok"):
                        consecutive_errors += 1
                        if not args.follow and consecutive_errors >= 3:
                            print(json.dumps(r, indent=2), file=sys.stderr)
                            sys.exit(1)
                        time.sleep(0.1)
                        continue
                    consecutive_errors = 0
                    cursor = r.get("next", cursor)
                    if r.get("data"):
                        out = _stamp_lines(r["data"], time.monotonic() - t0) if args.timestamps else r["data"]
                        sys.stdout.write(out)
                        sys.stdout.flush()
                    if not args.follow:
                        break
                    if not uart_backlog(r):
                        time.sleep(0.15)
    finally:
        client.close()


if __name__ == "__main__":
    main()
