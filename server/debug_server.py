#!/usr/bin/env python3
"""
Zero-dependency local debug ingestion server and Web UI for the
16-Channel Pico 2 W Lysimeter Drainage Logger.

Usage:
  python3 server/debug_server.py
  python3 server/debug_server.py --host 0.0.0.0 --port 8080 --token my-secret
"""

from __future__ import annotations

import argparse
import csv
import datetime
import io
import json
import os
import random
import socket
import sys
import threading
import time
import urllib.parse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from typing import Any

MAX_BODY_BYTES = 1024 * 1024  # 1 MiB
NUM_CHANNELS = 16
PLAUSIBLE_MIN_EPOCH = 1704067200  # 2024-01-01T00:00:00Z (server-side plausibility reference)

ERROR_FLAG_DEFS: list[dict[str, Any]] = [
    {
        "bit": 0,
        "mask": 1 << 0,
        "code": "ERR_DS3231_OSF",
        "label": "DS3231 OSF",
        "severity": "warn",
        "hint": "Replace CR2032 coin-cell battery",
    },
    {
        "bit": 1,
        "mask": 1 << 1,
        "code": "ERR_DS3231_I2C",
        "label": "DS3231 I2C",
        "severity": "err",
        "hint": "Check GP20/GP21 wiring or RTC module",
    },
    {
        "bit": 2,
        "mask": 1 << 2,
        "code": "ERR_SNTP_FAILED",
        "label": "SNTP Failed",
        "severity": "warn",
        "hint": "Check UDP 123 firewall or NTP access",
    },
    {
        "bit": 3,
        "mask": 1 << 3,
        "code": "ERR_RTC_DRIFT_LARGE",
        "label": "Drift > 30 s",
        "severity": "warn",
        "hint": "Check DS3231 battery or crystal",
    },
    {
        "bit": 4,
        "mask": 1 << 4,
        "code": "ERR_WDT_REBOOT",
        "label": "Watchdog Reboot",
        "severity": "err",
        "hint": "Check power stability or Wi-Fi hangs",
    },
    {
        "bit": 5,
        "mask": 1 << 5,
        "code": "ERR_CONFIG_CRC",
        "label": "Config CRC",
        "severity": "err",
        "hint": "Reconfigure Wi-Fi/API over USB serial",
    },
    {
        "bit": 6,
        "mask": 1 << 6,
        "code": "ERR_QUEUE_OVERFLOW",
        "label": "Queue Overflow",
        "severity": "err",
        "hint": "Check Core 0 stall or interval backlog",
    },
    {
        "bit": 7,
        "mask": 1 << 7,
        "code": "ERR_CHANNEL_SATURATED",
        "label": "Channel Saturated",
        "severity": "err",
        "hint": "Check gauge for rapid chatter (65535)",
    },
    {
        "bit": 8,
        "mask": 1 << 8,
        "code": "ERR_SWITCH_STUCK_LOW",
        "label": "Switch Stuck LOW",
        "severity": "err",
        "hint": "Inspect jammed bucket or wire short to GND",
    },
]


def decode_error_flags(mask: int) -> list[dict[str, Any]]:
    decoded = []
    for item in ERROR_FLAG_DEFS:
        if mask & int(item["mask"]):
            decoded.append(item)
    return decoded


def format_error_flags_text(mask: int) -> str:
    if mask == 0:
        return "None"
    parts = [d["label"] for d in decode_error_flags(mask)]
    known_mask = sum(int(d["mask"]) for d in ERROR_FLAG_DEFS)
    unknown = mask & ~known_mask
    if unknown:
        parts.append(f"Unknown(0x{unknown:X})")
    return ", ".join(parts)


def detect_lan_ipv4_addresses(bind_host: str) -> list[str]:
    """Best-effort detection of non-loopback host IPv4 addresses for Pico setup."""
    if bind_host and bind_host not in ("0.0.0.0", "::", "127.0.0.1", "localhost"):
        return [bind_host]

    found: list[str] = []

    def add_ip(ip: str) -> None:
        if not ip or ip.startswith("127.") or ip.startswith("169.254.") or ip == "0.0.0.0":
            return
        if ip not in found:
            found.append(ip)

    for target in (("8.8.8.8", 80), ("192.168.1.1", 80), ("10.255.255.255", 1)):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            sock.settimeout(0.2)
            sock.connect(target)
            add_ip(sock.getsockname()[0])
        except OSError:
            pass
        finally:
            sock.close()

    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            add_ip(info[4][0])
    except OSError:
        pass

    return found


def utc_iso(epoch_sec: int) -> str:
    try:
        dt = datetime.datetime.fromtimestamp(epoch_sec, tz=datetime.timezone.utc)
        return dt.strftime("%Y-%m-%d %H:%M:%S UTC")
    except (OverflowError, OSError, ValueError):
        return f"epoch:{epoch_sec}"


def classify_timestamp(record_epoch: int, received_at: int) -> tuple[str, int]:
    """Server-side timestamp plausibility check (never drops physical counts)."""
    drift_sec = received_at - record_epoch
    if record_epoch < PLAUSIBLE_MIN_EPOCH:
        return "epoch_invalid", drift_sec
    if record_epoch > received_at + 120:
        return "future_clock", drift_sec
    if drift_sec > 300:
        return "backlog_or_lag", drift_sec
    return "nominal", drift_sec


class DebugStore:
    def __init__(self) -> None:
        self._lock = threading.Lock()
        self._rows: list[dict[str, Any]] = []
        self._seen: set[tuple[str, int]] = set()
        self._next_id = 1

    def close(self) -> None:
        with self._lock:
            self._rows.clear()
            self._seen.clear()

    def ingest_batch(
        self,
        device_id: str,
        error_flags: int,
        records: list[dict[str, Any]],
        received_at: int | None = None,
    ) -> dict[str, Any]:
        now_sec = int(time.time()) if received_at is None else int(received_at)
        inserted = 0
        deduplicated = 0
        clock_warnings = 0

        with self._lock:
            for rec in records:
                ts = int(rec["timestamp"])
                counters = [int(c) for c in rec["counters"]]
                clock_status, drift_sec = classify_timestamp(ts, now_sec)
                if clock_status in ("epoch_invalid", "future_clock"):
                    clock_warnings += 1

                key = (device_id, ts)
                if key in self._seen:
                    deduplicated += 1
                    continue

                self._seen.add(key)
                self._rows.append(
                    {
                        "id": self._next_id,
                        "received_at": now_sec,
                        "device_id": device_id,
                        "error_flags": error_flags,
                        "timestamp": ts,
                        "clock_status": clock_status,
                        "drift_sec": drift_sec,
                        "counters": counters,
                        "total_pulses": sum(counters),
                    }
                )
                self._next_id += 1
                inserted += 1

        return {
            "ok": True,
            "device_id": device_id,
            "error_flags": error_flags,
            "error_flags_label": format_error_flags_text(error_flags),
            "inserted": inserted,
            "deduplicated": deduplicated,
            "clock_warnings": clock_warnings,
        }

    def query_dashboard(self, device_filter: str = "", limit: int = 200) -> dict[str, Any]:
        limit = max(1, min(int(limit), 1000))
        with self._lock:
            dev_agg: dict[str, dict[str, Any]] = {}
            for r in self._rows:
                did = r["device_id"]
                info = dev_agg.get(did)
                if info is None:
                    info = {
                        "device_id": did,
                        "record_count": 0,
                        "total_pulses": 0,
                        "last_seen": r["received_at"],
                        "invalid_epoch_count": 0,
                        "seen_mask": 0,
                        "latest": r,
                    }
                    dev_agg[did] = info
                info["record_count"] += 1
                info["total_pulses"] += int(r["total_pulses"])
                if r["received_at"] > info["last_seen"]:
                    info["last_seen"] = r["received_at"]
                if r["clock_status"] == "epoch_invalid":
                    info["invalid_epoch_count"] += 1
                info["seen_mask"] |= int(r["error_flags"])
                info["latest"] = r

            devices = []
            for info in sorted(dev_agg.values(), key=lambda x: (-x["last_seen"], x["device_id"])):
                latest = info["latest"]
                last_flags = int(latest["error_flags"])
                seen_mask = int(info["seen_mask"])
                devices.append(
                    {
                        "device_id": info["device_id"],
                        "record_count": info["record_count"],
                        "total_pulses": info["total_pulses"],
                        "last_seen": info["last_seen"],
                        "last_seen_utc": utc_iso(info["last_seen"]),
                        "last_error_flags": last_flags,
                        "last_error_text": format_error_flags_text(last_flags),
                        "last_error_decoded": decode_error_flags(last_flags),
                        "seen_error_mask": seen_mask,
                        "seen_error_text": format_error_flags_text(seen_mask),
                        "seen_error_decoded": decode_error_flags(seen_mask),
                        "last_timestamp": int(latest["timestamp"]),
                        "last_clock_status": latest["clock_status"],
                        "last_drift_sec": int(latest["drift_sec"]),
                        "invalid_epoch_count": info["invalid_epoch_count"],
                    }
                )

            all_rows = [r for r in self._rows if not device_filter or r["device_id"] == device_filter]
            rec_rows = list(reversed(all_rows[-limit:]))

        channel_totals = [0] * NUM_CHANNELS
        total_pulses = 0
        invalid_epoch_count = 0
        alert_record_count = 0

        for row in all_rows:
            cnts = row["counters"]
            for i in range(min(NUM_CHANNELS, len(cnts))):
                channel_totals[i] += int(cnts[i])
            total_pulses += int(row["total_pulses"])
            if row["clock_status"] == "epoch_invalid":
                invalid_epoch_count += 1
            if int(row["error_flags"]) != 0:
                alert_record_count += 1

        records = []
        for r in rec_rows:
            ts = int(r["timestamp"])
            flags = int(r["error_flags"])
            records.append(
                {
                    "id": r["id"],
                    "received_at": r["received_at"],
                    "received_utc": utc_iso(int(r["received_at"])),
                    "device_id": r["device_id"],
                    "error_flags": flags,
                    "error_flags_text": format_error_flags_text(flags),
                    "error_flags_decoded": decode_error_flags(flags),
                    "timestamp": ts,
                    "timestamp_utc": utc_iso(ts),
                    "clock_status": r["clock_status"],
                    "drift_sec": int(r["drift_sec"]),
                    "counters": list(r["counters"]),
                    "total_pulses": int(r["total_pulses"]),
                }
            )

        return {
            "devices": devices,
            "records": records,
            "channel_totals": channel_totals,
            "error_flag_defs": ERROR_FLAG_DEFS,
            "summary": {
                "total_records": len(all_rows),
                "total_pulses": total_pulses,
                "invalid_epoch_count": invalid_epoch_count,
                "alert_record_count": alert_record_count,
            },
        }

    def export_csv(self, device_filter: str = "") -> str:
        with self._lock:
            rows = [dict(r) for r in self._rows if not device_filter or r["device_id"] == device_filter]

        buf = io.StringIO()
        writer = csv.writer(buf)
        writer.writerow(
            [
                "id",
                "received_at",
                "received_utc",
                "device_id",
                "error_flags",
                "error_flags_decoded",
                "timestamp",
                "timestamp_utc",
                "clock_status",
                "drift_sec",
                "total_pulses",
                *[f"ch{i}" for i in range(NUM_CHANNELS)],
            ]
        )
        for r in rows:
            cnts = r["counters"]
            flags = int(r["error_flags"])
            padded = [cnts[i] if i < len(cnts) else 0 for i in range(NUM_CHANNELS)]
            writer.writerow(
                [
                    r["id"],
                    r["received_at"],
                    utc_iso(int(r["received_at"])),
                    r["device_id"],
                    flags,
                    format_error_flags_text(flags),
                    r["timestamp"],
                    utc_iso(int(r["timestamp"])),
                    r["clock_status"],
                    r["drift_sec"],
                    r["total_pulses"],
                    *padded,
                ]
            )
        return buf.getvalue()

    def clear_all(self) -> None:
        with self._lock:
            self._rows.clear()
            self._seen.clear()
            self._next_id = 1


def validate_ingest_payload(data: Any) -> tuple[str, int, list[dict[str, Any]]]:
    if not isinstance(data, dict):
        raise ValueError("JSON body must be an object")

    device_id = data.get("device_id")
    if not isinstance(device_id, str) or not device_id.strip() or len(device_id) > 64:
        raise ValueError("Invalid or missing 'device_id'")

    error_flags = data.get("error_flags", 0)
    if (
        isinstance(error_flags, bool)
        or not isinstance(error_flags, int)
        or error_flags < 0
        or error_flags > 0xFFFFFFFF
    ):
        raise ValueError("Invalid 'error_flags' (expected unsigned 32-bit integer)")

    records = data.get("records")
    if not isinstance(records, list) or len(records) == 0:
        raise ValueError("'records' must be a non-empty list")

    cleaned_records: list[dict[str, Any]] = []
    for idx, rec in enumerate(records):
        if not isinstance(rec, dict):
            raise ValueError(f"Record {idx} must be an object")
        ts = rec.get("timestamp")
        if isinstance(ts, bool) or not isinstance(ts, int) or ts < 0:
            raise ValueError(f"Record {idx} has invalid 'timestamp'")
        cnts = rec.get("counters")
        if not isinstance(cnts, list) or len(cnts) != NUM_CHANNELS:
            raise ValueError(f"Record {idx} 'counters' must contain {NUM_CHANNELS} integers")
        for c_idx, c in enumerate(cnts):
            if isinstance(c, bool) or not isinstance(c, int) or c < 0 or c > 65535:
                raise ValueError(f"Record {idx} counter[{c_idx}] out of uint16 range")
        cleaned_records.append({"timestamp": ts, "counters": cnts})

    return device_id.strip(), error_flags, cleaned_records


def make_handler(
    store: DebugStore,
    html_bytes: bytes,
    required_token: str,
    bind_host: str,
    bind_port: int,
) -> type[BaseHTTPRequestHandler]:
    class DebugHandler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

        def log_message(self, fmt: str, *args: Any) -> None:
            sys.stderr.write(f"[{utc_iso(int(time.time()))}] {self.address_string()} {fmt % args}\n")

        def _send_bytes(self, status: int, content_type: str, payload: bytes, extra_headers: dict[str, str] | None = None) -> None:
            self.send_response(status)
            self.send_header("Content-Type", content_type)
            self.send_header("Content-Length", str(len(payload)))
            self.send_header("Cache-Control", "no-store")
            if extra_headers:
                for k, v in extra_headers.items():
                    self.send_header(k, v)
            self.end_headers()
            self.wfile.write(payload)

        def _send_json(self, status: int, obj: Any) -> None:
            self._send_bytes(status, "application/json; charset=utf-8", json.dumps(obj).encode("utf-8"))

        def _read_json_body(self) -> Any:
            raw_len = self.headers.get("Content-Length")
            if not raw_len:
                raise ValueError("Missing Content-Length")
            try:
                length = int(raw_len)
            except ValueError as exc:
                raise ValueError("Invalid Content-Length") from exc
            if length <= 0 or length > MAX_BODY_BYTES:
                raise ValueError("Payload size out of range")
            raw = self.rfile.read(length)
            try:
                return json.loads(raw.decode("utf-8"))
            except (UnicodeDecodeError, json.JSONDecodeError) as exc:
                raise ValueError(f"Malformed JSON: {exc}") from exc

        def do_GET(self) -> None:
            parsed = urllib.parse.urlparse(self.path)
            qs = urllib.parse.parse_qs(parsed.query)
            device_filter = qs.get("device_id", [""])[0].strip()

            if parsed.path in ("/", "/index.html"):
                self._send_bytes(HTTPStatus.OK, "text/html; charset=utf-8", html_bytes)
                return

            if parsed.path == "/monitor/records":
                try:
                    limit = int(qs.get("limit", ["200"])[0])
                except ValueError:
                    limit = 200
                data = store.query_dashboard(device_filter=device_filter, limit=limit)
                lan_ips = detect_lan_ipv4_addresses(bind_host)
                ingest_urls = [f"http://{ip}:{bind_port}/api" for ip in lan_ips]
                data["server"] = {
                    "bind_host": bind_host,
                    "port": bind_port,
                    "token_required": bool(required_token),
                    "ingest_path": "/api",
                    "lan_ips": lan_ips,
                    "ingest_urls": ingest_urls,
                    "primary_ingest_url": ingest_urls[0] if ingest_urls else f"http://<LAN_IP>:{bind_port}/api",
                    "server_epoch": int(time.time()),
                }
                self._send_json(HTTPStatus.OK, data)
                return

            if parsed.path == "/monitor/export.csv":
                csv_text = store.export_csv(device_filter=device_filter)
                self._send_bytes(
                    HTTPStatus.OK,
                    "text/csv; charset=utf-8",
                    csv_text.encode("utf-8"),
                    extra_headers={"Content-Disposition": 'attachment; filename="lysimeter_debug_export.csv"'},
                )
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found"})

        def do_POST(self) -> None:
            parsed = urllib.parse.urlparse(self.path)

            if parsed.path == "/api":
                if required_token:
                    auth = self.headers.get("Authorization", "")
                    if auth != f"Bearer {required_token}":
                        self._send_json(HTTPStatus.UNAUTHORIZED, {"error": "Invalid or missing Bearer token"})
                        return
                try:
                    body = self._read_json_body()
                    device_id, error_flags, records = validate_ingest_payload(body)
                except ValueError as exc:
                    self._send_json(HTTPStatus.BAD_REQUEST, {"error": str(exc)})
                    return

                result = store.ingest_batch(device_id, error_flags, records)
                self._send_json(HTTPStatus.OK, result)
                return

            if parsed.path == "/monitor/simulate":
                try:
                    body = self._read_json_body() if int(self.headers.get("Content-Length", "0") or 0) > 0 else {}
                except ValueError:
                    body = {}
                scenario = str(body.get("scenario", "nominal")) if isinstance(body, dict) else "nominal"
                now_sec = int(time.time())
                base_counts = [((now_sec + i * 3) % 7) for i in range(NUM_CHANNELS)]
                base_counts[0] += 2
                base_counts[3] += 4

                if scenario in ("dead_battery_1970", "osf_battery_1970"):
                    res = store.ingest_batch(
                        device_id="sim-pico-dead-batt",
                        error_flags=(1 << 0) | (1 << 2),  # 5: ERR_DS3231_OSF | ERR_SNTP_FAILED
                        records=[{"timestamp": 360 + (now_sec % 1000), "counters": base_counts}],
                        received_at=now_sec,
                    )
                elif scenario == "watchdog_stuck_switch":
                    stuck_counts = list(base_counts)
                    stuck_counts[2] = 0
                    res = store.ingest_batch(
                        device_id="sim-pico-stuck-03",
                        error_flags=(1 << 4) | (1 << 8),  # 272: ERR_WDT_REBOOT | ERR_SWITCH_STUCK_LOW
                        records=[{"timestamp": now_sec - 2, "counters": stuck_counts}],
                        received_at=now_sec,
                    )
                elif scenario in ("i2c_unreachable", "ds3231_unreachable"):
                    res = store.ingest_batch(
                        device_id="sim-pico-no-i2c",
                        error_flags=(1 << 1),  # 2: ERR_DS3231_I2C
                        records=[{"timestamp": now_sec - 5, "counters": base_counts}],
                        received_at=now_sec,
                    )
                elif scenario == "backlog_recovery":
                    res = store.ingest_batch(
                        device_id="sim-pico-field-01",
                        error_flags=0,
                        records=[
                            {"timestamp": now_sec - 1080, "counters": base_counts},
                            {"timestamp": now_sec - 720, "counters": [c + 1 for c in base_counts]},
                            {"timestamp": now_sec - 360, "counters": base_counts},
                        ],
                        received_at=now_sec,
                    )
                elif scenario == "random_with_epoch":
                    rand_counts = [random.randint(0, 20) for _ in range(NUM_CHANNELS)]
                    rand_flags = random.choice([0, 0, random.randint(1, 511)])
                    rand_epoch = random.choice([
                        random.randint(60, 86400),
                        now_sec - random.randint(60, 14 * 86400),
                        random.randint(PLAUSIBLE_MIN_EPOCH, now_sec + 300),
                    ])
                    res = store.ingest_batch(
                        device_id="sim-pico-random",
                        error_flags=rand_flags,
                        records=[{"timestamp": rand_epoch, "counters": rand_counts}],
                        received_at=now_sec,
                    )
                elif scenario == "random_no_epoch":
                    rand_counts = [random.randint(0, 20) for _ in range(NUM_CHANNELS)]
                    rand_flags = random.choice([0, 0, random.randint(1, 511)])
                    res = store.ingest_batch(
                        device_id="sim-pico-random-live",
                        error_flags=rand_flags,
                        records=[{"timestamp": now_sec, "counters": rand_counts}],
                        received_at=now_sec,
                    )
                else:
                    res = store.ingest_batch(
                        device_id="sim-pico-field-01",
                        error_flags=0,
                        records=[{"timestamp": now_sec, "counters": base_counts}],
                        received_at=now_sec,
                    )
                self._send_json(HTTPStatus.OK, res)
                return

            if parsed.path == "/monitor/clear":
                store.clear_all()
                self._send_json(HTTPStatus.OK, {"ok": True})
                return

            self._send_json(HTTPStatus.NOT_FOUND, {"error": "Not found"})

    return DebugHandler


INDEX_HTML = r"""<!doctype html>
<html lang="en">
<head>
  <meta charset="utf-8" />
  <meta name="viewport" content="width=device-width, initial-scale=1" />
  <title>Lysimeter Telemetry Monitor</title>
  <style>
    :root {
      --canvas: #f8fafc;
      --surface: #ffffff;
      --surface-muted: #f1f5f9;
      --border: #e2e8f0;
      --text: #0f172a;
      --text-muted: #475569;
      --text-quiet: #64748b;
      --accent: #2563eb;
      --accent-alt: #0891b2;
      --ok: #059669;
      --warn: #d97706;
      --err: #e11d48;
      --sans: "IBM Plex Sans", -apple-system, BlinkMacSystemFont, "Segoe UI", sans-serif;
      --mono: "IBM Plex Mono", ui-monospace, SFMono-Regular, Menlo, Consolas, monospace;
    }

    * { box-sizing: border-box; }
    html, body {
      margin: 0;
      padding: 0;
      background: var(--canvas);
      color: var(--text);
      font-family: var(--sans);
      font-size: 14px;
      line-height: 1.5;
      -webkit-font-smoothing: antialiased;
    }

    .mono {
      font-family: var(--mono);
      font-variant-numeric: tabular-nums;
    }

    /* Top Bar (3-zone single-row contract) */
    .topbar {
      background: var(--surface);
      border-bottom: 1px solid var(--border);
      padding: 0 24px;
      height: 56px;
      display: flex;
      align-items: center;
    }
    .topbar-inner {
      width: 100%;
      max-width: 1440px;
      margin: 0 auto;
      display: flex;
      align-items: center;
      justify-content: space-between;
      gap: 32px;
    }
    .brand {
      font-size: 16px;
      font-weight: 700;
      letter-spacing: -0.01em;
      color: var(--text);
      white-space: nowrap;
      flex-shrink: 0;
    }
    .nav-actions {
      display: flex;
      align-items: center;
      gap: 24px;
      overflow-x: auto;
    }
    .text-action {
      background: none;
      border: none;
      border-bottom: 2px solid transparent;
      padding: 6px 2px;
      font: inherit;
      font-size: 13px;
      font-weight: 500;
      color: var(--text-muted);
      cursor: pointer;
      white-space: nowrap;
      flex-shrink: 0;
      transition: color 150ms cubic-bezier(0.16, 1, 0.3, 1), border-color 150ms;
    }
    .text-action:hover { color: var(--text); }
    .text-action.active {
      color: var(--accent);
      border-bottom-color: var(--accent);
    }
    .text-action:focus-visible,
    .btn-primary:focus-visible,
    .btn-secondary:focus-visible,
    select:focus-visible {
      outline: 2px solid var(--accent);
      outline-offset: 2px;
    }

    .primary-zone {
      display: flex;
      align-items: center;
      flex-shrink: 0;
    }
    .btn-primary {
      background: var(--accent);
      color: #ffffff;
      border: 1px solid var(--accent);
      border-radius: 6px;
      padding: 7px 14px;
      min-height: 36px;
      font: inherit;
      font-size: 13px;
      font-weight: 600;
      cursor: pointer;
      white-space: nowrap;
      flex-shrink: 0;
      transition: opacity 150ms cubic-bezier(0.16, 1, 0.3, 1);
    }
    .btn-primary:hover { opacity: 0.92; }
    .btn-secondary {
      background: var(--surface);
      color: var(--text);
      border: 1px solid var(--border);
      border-radius: 6px;
      padding: 7px 14px;
      min-height: 36px;
      font: inherit;
      font-size: 13px;
      font-weight: 500;
      cursor: pointer;
      white-space: nowrap;
      flex-shrink: 0;
      transition: background 150ms cubic-bezier(0.16, 1, 0.3, 1);
    }
    .btn-secondary:hover { background: var(--surface-muted); }
    .btn-compact {
      padding: 5px 10px;
      min-height: 30px;
      font-size: 12px;
    }

    /* Vertical Full-Width Workspace */
    .workspace {
      max-width: 1440px;
      margin: 0 auto;
      padding: 20px 24px 40px;
      display: flex;
      flex-direction: column;
      gap: 16px;
    }
    @media (max-width: 780px) {
      .topbar { padding: 0 16px; }
      .topbar-inner { gap: 16px; }
      .workspace { padding: 16px; }
    }

    .panel {
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 8px;
      padding: 18px;
    }
    .panel[hidden] { display: none; }
    .panel-head {
      display: flex;
      flex-wrap: wrap;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
      margin-bottom: 14px;
    }
    .panel-title {
      margin: 0;
      font-size: 14px;
      font-weight: 600;
      color: var(--text);
    }
    .panel-sub {
      margin: 2px 0 0;
      font-size: 12px;
      color: var(--text-quiet);
    }

    select.input {
      min-height: 38px;
      padding: 7px 10px;
      border: 1px solid var(--border);
      border-radius: 6px;
      background: var(--surface);
      color: var(--text);
      font: inherit;
      font-size: 13px;
    }

    /* Collapsible Setup & Fault Drawers */
    .setup-grid {
      display: grid;
      grid-template-columns: auto minmax(280px, 1fr) auto;
      gap: 16px;
      align-items: end;
    }
    .setup-grid.no-iface {
      grid-template-columns: minmax(280px, 1fr) auto;
    }
    @media (max-width: 860px) {
      .setup-grid, .setup-grid.no-iface {
        grid-template-columns: 1fr;
        align-items: stretch;
      }
    }
    .field-label {
      display: block;
      font-size: 12px;
      font-weight: 600;
      color: var(--text-muted);
      margin-bottom: 6px;
    }
    .cli-row {
      display: flex;
      align-items: center;
      gap: 8px;
    }
    .code-box {
      flex: 1;
      min-width: 0;
      background: var(--surface-muted);
      border: 1px solid var(--border);
      border-radius: 6px;
      padding: 8px 11px;
      font-size: 12.5px;
      overflow-x: auto;
      white-space: nowrap;
      color: var(--text);
    }
    .auth-meta {
      padding: 8px 0;
      font-size: 13px;
      white-space: nowrap;
    }

    /* Compact Filter & Live Clock Strip */
    .utility-bar {
      display: flex;
      flex-wrap: wrap;
      align-items: center;
      justify-content: space-between;
      gap: 14px;
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 8px;
      padding: 12px 18px;
    }
    .utility-left {
      display: flex;
      flex-wrap: wrap;
      align-items: center;
      gap: 10px;
    }
    .clock-readout {
      display: flex;
      align-items: center;
      gap: 10px;
      flex-wrap: wrap;
    }
    .clock-label {
      font-size: 12px;
      color: var(--text-muted);
    }
    .clock-val {
      font-size: 13px;
      font-weight: 600;
      color: var(--text);
    }

    .tone-ok { color: var(--ok); }
    .tone-warn { color: var(--warn); }
    .tone-err { color: var(--err); }
    .tone-muted { color: var(--text-quiet); }

    /* Single Test Scenario Control Strip */
    .sim-bar {
      display: flex;
      flex-wrap: wrap;
      align-items: center;
      justify-content: space-between;
      gap: 12px;
      background: var(--surface);
      border: 1px solid var(--border);
      border-radius: 8px;
      padding: 12px 18px;
    }
    .sim-controls {
      display: flex;
      flex-wrap: wrap;
      align-items: center;
      gap: 10px;
    }
    .feedback-line {
      font-size: 12px;
      color: var(--text-muted);
      min-height: 18px;
    }

    /* Charts Grid */
    .charts-grid {
      display: grid;
      grid-template-columns: 1fr 1fr;
      gap: 16px;
    }
    @media (max-width: 1040px) {
      .charts-grid { grid-template-columns: 1fr; }
    }
    .chart-wrap {
      width: 100%;
      overflow: hidden;
    }
    svg.telemetry-svg {
      width: 100%;
      height: 210px;
      display: block;
    }
    .chart-readout {
      margin-top: 8px;
      font-size: 12px;
      color: var(--text-muted);
      min-height: 18px;
    }

    /* Full-Width Ingestion Table */
    .table-scroll {
      overflow-x: auto;
      border-top: 1px solid var(--border);
    }
    table {
      width: 100%;
      border-collapse: collapse;
      font-size: 12.5px;
    }
    th {
      text-align: left;
      font-weight: 600;
      color: var(--text-muted);
      padding: 10px 12px;
      border-bottom: 1px solid var(--border);
      white-space: nowrap;
      background: var(--surface-muted);
    }
    td {
      padding: 9px 12px;
      border-bottom: 1px solid var(--border);
      vertical-align: top;
      white-space: nowrap;
    }
    tr:hover td { background: #f8fafc; }
    .empty-state {
      padding: 28px 16px;
      text-align: center;
      color: var(--text-muted);
    }
  </style>
</head>
<body>
  <header class="topbar">
    <div class="topbar-inner">
      <div class="brand">Lysimeter Telemetry Monitor</div>
      <nav class="nav-actions" aria-label="Drawers">
        <button id="btnToggleSetup" type="button" class="text-action" aria-expanded="false" aria-controls="setupDrawer">Pico Setup</button>
      </nav>
      <div class="primary-zone">
        <button id="btnAutoRefresh" type="button" class="btn-primary">Auto-Refresh: On</button>
      </div>
    </div>
  </header>

  <main class="workspace">
    <!-- Collapsible Drawer: Pico 2 W USB Serial Setup -->
    <section id="setupDrawer" class="panel" hidden>
      <div class="panel-head">
        <div>
          <h2 class="panel-title">Pico 2 W USB Serial Setup</h2>
          <p class="panel-sub">Run this command in the Pico USB serial console (115200 baud) so measurements push here over Wi-Fi.</p>
        </div>
        <button id="btnCloseSetup" type="button" class="btn-secondary btn-compact">Hide</button>
      </div>

      <div id="setupGrid" class="setup-grid no-iface">
        <div id="ifaceSelectWrap" hidden>
          <label class="field-label" for="ifaceSelect">Host LAN Interface</label>
          <select id="ifaceSelect" class="input"></select>
        </div>
        <div>
          <label class="field-label" for="cliSnippet">USB Serial Command</label>
          <div class="cli-row">
            <div id="cliSnippet" class="code-box mono">api set http://&lt;LAN_IP&gt;:8080/api</div>
            <button id="btnCopyCli" type="button" class="btn-secondary btn-compact">Copy CLI</button>
          </div>
        </div>
        <div>
          <span class="field-label">Ingest Auth</span>
          <div id="detAuthMode" class="auth-meta mono">Open (no token)</div>
        </div>
      </div>
    </section>

    <!-- Device Filter, API Setup Copy & Live Clock Strip -->
    <section class="utility-bar" aria-label="Device filter and server clock">
      <div class="utility-left">
        <label class="clock-label" for="deviceSelect">Device:</label>
        <select id="deviceSelect" class="input" aria-label="Filter by Device ID">
          <option value="">All Devices</option>
        </select>
        <button id="btnCopyApiQuick" type="button" class="btn-secondary btn-compact" title="api set http://&lt;LAN_IP&gt;:8080/api">Copy api set</button>
      </div>
      <div class="clock-readout">
        <span class="clock-label">Server UTC:</span>
        <span id="detClockCombined" class="clock-val mono">—</span>
        <button id="btnCopyEpoch" type="button" class="btn-secondary btn-compact">Copy Epoch</button>
      </div>
    </section>

    <!-- Single Test Ingestion Control -->
    <section class="sim-bar" aria-label="Debug payload simulator">
      <div>
        <strong>Test Ingestion Scenarios</strong>
        <div id="statusFeedback" class="feedback-line">Ready</div>
      </div>
      <div class="sim-controls">
        <select id="simScenario" class="input" aria-label="Simulation scenario">
          <option value="nominal">Nominal Synced Interval (Flags 0)</option>
          <option value="dead_battery_1970">Dead Battery + SNTP Fail + 1970 (Flags 5)</option>
          <option value="watchdog_stuck_switch">Watchdog + Switch Stuck LOW (Flags 272)</option>
          <option value="i2c_unreachable">DS3231 I2C Unreachable (Flags 2)</option>
          <option value="backlog_recovery">3-Record Offline Backlog Batch</option>
          <option value="random_with_epoch">Random Counters + Random Epoch</option>
          <option value="random_no_epoch">Random Counters (Current Epoch)</option>
        </select>
        <button id="btnRunScenario" type="button" class="btn-secondary">Send Test Batch</button>
      </div>
    </section>

    <!-- Charts Grid -->
    <section class="charts-grid">
      <div class="panel">
        <div class="panel-head">
          <div>
            <h2 class="panel-title">16-Channel Cumulative Pulses</h2>
            <p class="panel-sub">Hover any bar to inspect channel totals.</p>
          </div>
        </div>
        <div class="chart-wrap">
          <svg id="channelChart" class="telemetry-svg" viewBox="0 0 640 210" role="img" aria-label="16-channel cumulative pulses chart"></svg>
          <div id="channelReadout" class="chart-readout mono">Ch 0–15 totals ready</div>
        </div>
      </div>

      <div class="panel">
        <div class="panel-head">
          <div>
            <h2 class="panel-title">Recent Interval Pulse Totals</h2>
            <p class="panel-sub">Amber/rose markers indicate active error_flags or invalid timestamps.</p>
          </div>
        </div>
        <div class="chart-wrap">
          <svg id="trendChart" class="telemetry-svg" viewBox="0 0 640 210" role="img" aria-label="Recent interval pulse trend chart"></svg>
          <div id="trendReadout" class="chart-readout mono">Hover points for timestamp and flags</div>
        </div>
      </div>
    </section>

    <!-- Full-Width Ingested Intervals & Alert Diagnostics Table -->
    <section class="panel">
      <div class="panel-head">
        <div>
          <h2 class="panel-title">Ingested Intervals &amp; Alert Diagnostics</h2>
          <p class="panel-sub">Newest records first across full container width.</p>
        </div>
      </div>
      <div id="tableContainer" class="table-scroll"></div>
    </section>
  </main>

  <script>
    (function () {
      const SEVERE_MASK = (1 << 1) | (1 << 4) | (1 << 5) | (1 << 6) | (1 << 7) | (1 << 8);

      const state = {
        autoRefresh: true,
        selectedDevice: "",
        selectedUrl: "",
        lastData: null,
        timer: null,
        clockTimer: null,
        serverOffsetMs: 0,
        lastRenderedEpoch: -1,
        currentEpochSec: 0,
      };

      const el = {
        btnToggleSetup: document.getElementById("btnToggleSetup"),
        btnCloseSetup: document.getElementById("btnCloseSetup"),
        setupDrawer: document.getElementById("setupDrawer"),
        setupGrid: document.getElementById("setupGrid"),
        ifaceSelectWrap: document.getElementById("ifaceSelectWrap"),
        ifaceSelect: document.getElementById("ifaceSelect"),
        cliSnippet: document.getElementById("cliSnippet"),
        btnCopyCli: document.getElementById("btnCopyCli"),
        btnCopyApiQuick: document.getElementById("btnCopyApiQuick"),
        detAuthMode: document.getElementById("detAuthMode"),
        detClockCombined: document.getElementById("detClockCombined"),
        btnCopyEpoch: document.getElementById("btnCopyEpoch"),
        deviceSelect: document.getElementById("deviceSelect"),
        channelChart: document.getElementById("channelChart"),
        channelReadout: document.getElementById("channelReadout"),
        trendChart: document.getElementById("trendChart"),
        trendReadout: document.getElementById("trendReadout"),
        tableContainer: document.getElementById("tableContainer"),
        statusFeedback: document.getElementById("statusFeedback"),
        simScenario: document.getElementById("simScenario"),
        btnAutoRefresh: document.getElementById("btnAutoRefresh"),
        btnRunScenario: document.getElementById("btnRunScenario"),
      };

      function setDrawerOpen(drawer, toggleBtn, open) {
        drawer.hidden = !open;
        toggleBtn.classList.toggle("active", open);
        toggleBtn.setAttribute("aria-expanded", open ? "true" : "false");
      }

      function flagsMeta(mask, decodedText) {
        if (!mask) return { text: "● None (0)", cls: "tone-ok" };
        const hex = `0x${mask.toString(16).toUpperCase().padStart(4, "0")}`;
        const severe = (mask & SEVERE_MASK) !== 0;
        return {
          text: `${severe ? "✖" : "▲"} ${hex} · ${decodedText || mask}`,
          cls: severe ? "tone-err" : "tone-warn",
        };
      }

      function clockStatusMeta(status, driftSec) {
        if (status === "epoch_invalid") return { text: "▲ 1970 / Unsynced", cls: "tone-err" };
        if (status === "future_clock") return { text: "▲ Future Clock", cls: "tone-warn" };
        if (status === "backlog_or_lag") return { text: `● Backlog (${driftSec}s ago)`, cls: "tone-muted" };
        return { text: `● Nominal (${driftSec}s)`, cls: "tone-ok" };
      }

      function copyText(text, btn, defaultLabel, feedbackLabel) {
        if (!text) return;
        const done = () => {
          btn.textContent = "Copied";
          el.statusFeedback.textContent = `Copied ${feedbackLabel}: ${text}`;
          setTimeout(() => { btn.textContent = defaultLabel; }, 1500);
        };
        const fallbackCopy = () => {
          try {
            const ta = document.createElement("textarea");
            ta.value = text;
            ta.setAttribute("readonly", "");
            ta.style.position = "fixed";
            ta.style.opacity = "0";
            document.body.appendChild(ta);
            ta.select();
            const ok = document.execCommand("copy");
            document.body.removeChild(ta);
            if (ok) done();
          } catch (_) {}
        };
        if (navigator.clipboard && navigator.clipboard.writeText) {
          navigator.clipboard.writeText(text).then(done).catch(fallbackCopy);
        } else {
          fallbackCopy();
        }
      }

      function updateLiveClock() {
        const epochSec = Math.floor((Date.now() + state.serverOffsetMs) / 1000);
        if (epochSec === state.lastRenderedEpoch) return;
        state.lastRenderedEpoch = epochSec;
        state.currentEpochSec = epochSec;
        const utcStr = `${new Date(epochSec * 1000).toISOString().replace("T", " ").slice(0, 19)} UTC`;
        el.detClockCombined.textContent = `${utcStr} (${epochSec})`;
      }

      function updateEndpointDisplay(serverInfo) {
        if (!serverInfo) return;
        const port = serverInfo.port || 8080;
        const browserHost = window.location.hostname;
        const isLoopback = !browserHost || browserHost === "localhost" || browserHost === "127.0.0.1" || browserHost === "::1";
        const fallbackUrl = !isLoopback
          ? `http://${browserHost}:${port}/api`
          : (serverInfo.primary_ingest_url || `http://<LAN_IP>:${port}/api`);
        const urls = Array.isArray(serverInfo.ingest_urls) && serverInfo.ingest_urls.length > 0
          ? serverInfo.ingest_urls
          : [fallbackUrl];

        if (urls.length > 1) {
          el.ifaceSelectWrap.hidden = false;
          el.setupGrid.classList.remove("no-iface");
          const current = state.selectedUrl && urls.includes(state.selectedUrl) ? state.selectedUrl : urls[0];
          el.ifaceSelect.textContent = "";
          urls.forEach((u) => {
            const opt = document.createElement("option");
            opt.value = u;
            opt.textContent = u.replace(/^https?:\/\//, "").replace(/\/api$/, "");
            el.ifaceSelect.appendChild(opt);
          });
          el.ifaceSelect.value = current;
          state.selectedUrl = current;
        } else {
          el.ifaceSelectWrap.hidden = true;
          el.setupGrid.classList.add("no-iface");
          state.selectedUrl = urls[0];
        }

        const cmd = serverInfo.token_required
          ? `api set ${state.selectedUrl} <TOKEN>`
          : `api set ${state.selectedUrl}`;
        el.cliSnippet.textContent = cmd;
        el.btnCopyApiQuick.title = cmd;
        el.detAuthMode.textContent = serverInfo.token_required ? "Bearer token required" : "Open (no token)";

        if (typeof serverInfo.server_epoch === "number" && serverInfo.server_epoch > 0) {
          const deltaMs = serverInfo.server_epoch * 1000 - Date.now();
          state.serverOffsetMs = Math.abs(deltaMs) > 2000 ? deltaMs : 0;
          updateLiveClock();
        }
      }

      function svgEl(tag, attrs) {
        const node = document.createElementNS("http://www.w3.org/2000/svg", tag);
        for (const [k, v] of Object.entries(attrs || {})) {
          node.setAttribute(k, String(v));
        }
        return node;
      }

      function renderChannelChart(totals) {
        const svg = el.channelChart;
        svg.textContent = "";
        const W = 640, H = 210, padL = 42, padR = 16, padT = 16, padB = 30;
        const innerW = W - padL - padR;
        const innerH = H - padT - padB;
        const maxVal = Math.max(1, ...totals);

        for (let g = 0; g <= 4; g++) {
          const y = padT + (innerH * g) / 4;
          svg.appendChild(svgEl("line", {
            x1: padL, y1: y, x2: W - padR, y2: y,
            stroke: "#e2e8f0", "stroke-width": 1
          }));
          const val = Math.round(maxVal * (1 - g / 4));
          const lbl = svgEl("text", {
            x: padL - 6, y: y + 4, "text-anchor": "end",
            fill: "#64748b", "font-size": 10, "font-family": "var(--mono)"
          });
          lbl.textContent = String(val);
          svg.appendChild(lbl);
        }

        const slotW = innerW / 16;
        const barW = Math.max(10, slotW - 8);
        totals.forEach((val, ch) => {
          const h = (val / maxVal) * innerH;
          const x = padL + ch * slotW + (slotW - barW) / 2;
          const y = padT + innerH - h;
          const bar = svgEl("rect", {
            x, y, width: barW, height: Math.max(2, h),
            rx: 2,
            fill: val > 0 ? "#2563eb" : "#cbd5e1"
          });
          bar.addEventListener("mouseenter", () => {
            el.channelReadout.textContent = `Ch ${ch}: ${val} total pulse(s)`;
          });
          svg.appendChild(bar);

          const chTxt = svgEl("text", {
            x: x + barW / 2, y: H - 10, "text-anchor": "middle",
            fill: "#475569", "font-size": 10, "font-family": "var(--mono)"
          });
          chTxt.textContent = String(ch);
          svg.appendChild(chTxt);
        });
      }

      function renderTrendChart(records) {
        const svg = el.trendChart;
        svg.textContent = "";
        const W = 640, H = 210, padL = 42, padR = 16, padT = 16, padB = 30;
        const innerW = W - padL - padR;
        const innerH = H - padT - padB;
        const ordered = records.slice(0, 40).reverse();

        if (ordered.length === 0) {
          const txt = svgEl("text", {
            x: W / 2, y: H / 2, "text-anchor": "middle",
            fill: "#64748b", "font-size": 12
          });
          txt.textContent = "Waiting for incoming intervals...";
          svg.appendChild(txt);
          return;
        }

        const maxVal = Math.max(1, ...ordered.map((r) => r.total_pulses));
        for (let g = 0; g <= 4; g++) {
          const y = padT + (innerH * g) / 4;
          svg.appendChild(svgEl("line", {
            x1: padL, y1: y, x2: W - padR, y2: y,
            stroke: "#e2e8f0", "stroke-width": 1
          }));
          const lbl = svgEl("text", {
            x: padL - 6, y: y + 4, "text-anchor": "end",
            fill: "#64748b", "font-size": 10, "font-family": "var(--mono)"
          });
          lbl.textContent = String(Math.round(maxVal * (1 - g / 4)));
          svg.appendChild(lbl);
        }

        const pts = ordered.map((r, idx) => {
          const x = ordered.length === 1
            ? padL + innerW / 2
            : padL + (idx / (ordered.length - 1)) * innerW;
          const y = padT + innerH - (r.total_pulses / maxVal) * innerH;
          return { x, y, r };
        });

        if (pts.length > 1) {
          const d = pts.map((p, idx) => `${idx === 0 ? "M" : "L"}${p.x.toFixed(1)},${p.y.toFixed(1)}`).join(" ");
          svg.appendChild(svgEl("path", {
            d, fill: "none", stroke: "#0891b2", "stroke-width": 2
          }));
        }

        pts.forEach(({ x, y, r }) => {
          const hasClockWarn = r.clock_status === "epoch_invalid" || r.clock_status === "future_clock";
          const hasSevere = (r.error_flags & SEVERE_MASK) !== 0;
          const hasWarn = r.error_flags !== 0;
          const color = hasClockWarn || hasSevere
            ? "#e11d48"
            : hasWarn
              ? "#d97706"
              : "#0891b2";

          const dot = svgEl("circle", {
            cx: x, cy: y, r: 4, fill: color, stroke: "#ffffff", "stroke-width": 1.5
          });
          dot.addEventListener("mouseenter", () => {
            el.trendReadout.textContent = `${r.device_id} · epoch=${r.timestamp} (${r.timestamp_utc}) · ${r.total_pulses} pulses · flags=${r.error_flags} (${r.error_flags_text})`;
          });
          svg.appendChild(dot);
        });
      }

      function renderTable(records) {
        el.tableContainer.textContent = "";
        if (!records || records.length === 0) {
          const empty = document.createElement("div");
          empty.className = "empty-state";
          empty.textContent = "No intervals received yet. Open Pico Setup to configure your Pico 2 W or send a test batch.";
          el.tableContainer.appendChild(empty);
          return;
        }

        const table = document.createElement("table");
        const thead = document.createElement("thead");
        const headRow = document.createElement("tr");
        ["Received (UTC)", "Device ID", "Record Epoch", "Clock Check", "Error Flags", "Total", "Ch 0..15"].forEach((col) => {
          const th = document.createElement("th");
          th.textContent = col;
          headRow.appendChild(th);
        });
        thead.appendChild(headRow);
        table.appendChild(thead);

        const tbody = document.createElement("tbody");
        records.forEach((r) => {
          const tr = document.createElement("tr");

          const tdRecv = document.createElement("td");
          tdRecv.className = "mono";
          tdRecv.textContent = r.received_utc;
          tr.appendChild(tdRecv);

          const tdDev = document.createElement("td");
          tdDev.className = "mono";
          tdDev.textContent = r.device_id;
          tr.appendChild(tdDev);

          const tdTs = document.createElement("td");
          tdTs.className = "mono";
          tdTs.textContent = `${r.timestamp_utc} (${r.timestamp})`;
          tr.appendChild(tdTs);

          const cMeta = clockStatusMeta(r.clock_status, r.drift_sec);
          const tdClk = document.createElement("td");
          tdClk.className = `mono ${cMeta.cls}`;
          tdClk.textContent = cMeta.text;
          tr.appendChild(tdClk);

          const fMeta = flagsMeta(r.error_flags, r.error_flags_text);
          const tdFlags = document.createElement("td");
          tdFlags.className = `mono ${fMeta.cls}`;
          tdFlags.textContent = fMeta.text;
          tr.appendChild(tdFlags);

          const tdTot = document.createElement("td");
          tdTot.className = "mono";
          tdTot.textContent = String(r.total_pulses);
          tr.appendChild(tdTot);

          const tdCnt = document.createElement("td");
          tdCnt.className = "mono";
          tdCnt.textContent = r.counters.join(", ");
          tr.appendChild(tdCnt);

          tbody.appendChild(tr);
        });

        table.appendChild(tbody);
        el.tableContainer.appendChild(table);
      }

      function renderMeta(data) {
        const currentVal = state.selectedDevice;
        el.deviceSelect.textContent = "";
        const allOpt = document.createElement("option");
        allOpt.value = "";
        allOpt.textContent = `All Devices (${data.devices.length})`;
        el.deviceSelect.appendChild(allOpt);

        data.devices.forEach((d) => {
          const opt = document.createElement("option");
          opt.value = d.device_id;
          opt.textContent = `${d.device_id} (${d.record_count})`;
          el.deviceSelect.appendChild(opt);
        });
        el.deviceSelect.value = currentVal;
        updateEndpointDisplay(data.server);
      }

      async function fetchRecords() {
        try {
          const q = state.selectedDevice
            ? `?device_id=${encodeURIComponent(state.selectedDevice)}&limit=200`
            : "?limit=200";
          const res = await fetch(`/monitor/records${q}`, { cache: "no-store" });
          if (!res.ok) throw new Error(`HTTP ${res.status}`);
          const data = await res.json();
          state.lastData = data;

          renderMeta(data);
          renderChannelChart(data.channel_totals);
          renderTrendChart(data.records);
          renderTable(data.records);
        } catch (err) {
          el.statusFeedback.textContent = `Fetch error: ${err.message}`;
        }
      }

      async function triggerSimulation(scenario) {
        try {
          const res = await fetch("/monitor/simulate", {
            method: "POST",
            headers: { "Content-Type": "application/json" },
            body: JSON.stringify({ scenario }),
          });
          const out = await res.json();
          el.statusFeedback.textContent = `Simulated (${scenario}): inserted=${out.inserted}, error_flags=${out.error_flags} (${out.error_flags_label}), clock_warnings=${out.clock_warnings}`;
          await fetchRecords();
        } catch (err) {
          el.statusFeedback.textContent = `Simulation error: ${err.message}`;
        }
      }

      el.btnToggleSetup.addEventListener("click", () => {
        setDrawerOpen(el.setupDrawer, el.btnToggleSetup, el.setupDrawer.hidden);
      });
      el.btnCloseSetup.addEventListener("click", () => {
        setDrawerOpen(el.setupDrawer, el.btnToggleSetup, false);
      });

      el.ifaceSelect.addEventListener("change", () => {
        state.selectedUrl = el.ifaceSelect.value;
        const tokReq = state.lastData && state.lastData.server && state.lastData.server.token_required;
        const cmd = tokReq
          ? `api set ${state.selectedUrl} <TOKEN>`
          : `api set ${state.selectedUrl}`;
        el.cliSnippet.textContent = cmd;
        el.btnCopyApiQuick.title = cmd;
      });

      el.btnCopyCli.addEventListener("click", () => {
        copyText(el.cliSnippet.textContent, el.btnCopyCli, "Copy CLI", "CLI command");
      });

      el.btnCopyApiQuick.addEventListener("click", () => {
        copyText(el.cliSnippet.textContent, el.btnCopyApiQuick, "Copy api set", "CLI command");
      });

      el.btnCopyEpoch.addEventListener("click", () => {
        copyText(String(state.currentEpochSec), el.btnCopyEpoch, "Copy Epoch", "Epoch");
      });

      el.deviceSelect.addEventListener("change", () => {
        state.selectedDevice = el.deviceSelect.value;
        fetchRecords();
      });

      el.btnAutoRefresh.addEventListener("click", () => {
        state.autoRefresh = !state.autoRefresh;
        el.btnAutoRefresh.textContent = state.autoRefresh ? "Auto-Refresh: On" : "Auto-Refresh: Off";
        el.btnAutoRefresh.className = state.autoRefresh ? "btn-primary" : "btn-secondary";
      });

      el.btnRunScenario.addEventListener("click", () => triggerSimulation(el.simScenario.value));

      updateLiveClock();
      state.clockTimer = setInterval(updateLiveClock, 250);
      fetchRecords();
      state.timer = setInterval(() => {
        if (state.autoRefresh) fetchRecords();
      }, 3000);
    })();
  </script>
</body>
</html>
"""


def main() -> None:
    parser = argparse.ArgumentParser(description="Single-file in-memory debug HTTP ingestion server & Web UI for Pico 2 W logger")
    parser.add_argument("--host", default="0.0.0.0", help="Bind host (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8080, help="Bind port (default: 8080)")
    parser.add_argument(
        "--token",
        default=os.environ.get("DEBUG_API_TOKEN", ""),
        help="Optional Bearer token; leave empty to accept requests without auth",
    )
    args = parser.parse_args()

    html_bytes = INDEX_HTML.encode("utf-8")
    store = DebugStore()
    handler_cls = make_handler(store, html_bytes, args.token, args.host, args.port)
    server = ThreadingHTTPServer((args.host, args.port), handler_cls)

    lan_ips = detect_lan_ipv4_addresses(args.host)
    primary_url = f"http://{lan_ips[0]}:{args.port}/api" if lan_ips else f"http://<LAN_IP>:{args.port}/api"
    auth_mode = "Bearer token required" if args.token else "No token required (open local debug)"
    print(f"Lysimeter Debug Server listening on http://{args.host}:{args.port}")
    print(f"  Pico API   : {primary_url} ({auth_mode})")
    print(f"  Web UI     : http://localhost:{args.port}/")
    print("  Storage    : In-memory RAM")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
    finally:
        server.server_close()
        store.close()


if __name__ == "__main__":
    main()
