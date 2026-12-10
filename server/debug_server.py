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
import socket
import sqlite3
import sys
import threading
import time
import urllib.parse
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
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
        "hint": "Check GP4/GP5 wiring or RTC module",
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
    def __init__(self, db_path: str) -> None:
        self._lock = threading.Lock()
        self._conn = sqlite3.connect(db_path, check_same_thread=False)
        self._conn.row_factory = sqlite3.Row
        self._init_schema()

    def _init_schema(self) -> None:
        with self._lock, self._conn:
            self._conn.execute(
                """
                CREATE TABLE IF NOT EXISTS measurements (
                    id            INTEGER PRIMARY KEY AUTOINCREMENT,
                    received_at   INTEGER NOT NULL,
                    device_id     TEXT    NOT NULL,
                    error_flags   INTEGER NOT NULL DEFAULT 0,
                    timestamp     INTEGER NOT NULL,
                    clock_status  TEXT    NOT NULL,
                    drift_sec     INTEGER NOT NULL,
                    counters_json TEXT    NOT NULL,
                    total_pulses  INTEGER NOT NULL,
                    UNIQUE(device_id, timestamp)
                )
                """
            )
            cols = {
                row["name"]
                for row in self._conn.execute("PRAGMA table_info(measurements)").fetchall()
            }
            if "error_flags" not in cols:
                self._conn.execute(
                    """
                    CREATE TABLE measurements_migrated (
                        id            INTEGER PRIMARY KEY AUTOINCREMENT,
                        received_at   INTEGER NOT NULL,
                        device_id     TEXT    NOT NULL,
                        error_flags   INTEGER NOT NULL DEFAULT 0,
                        timestamp     INTEGER NOT NULL,
                        clock_status  TEXT    NOT NULL,
                        drift_sec     INTEGER NOT NULL,
                        counters_json TEXT    NOT NULL,
                        total_pulses  INTEGER NOT NULL,
                        UNIQUE(device_id, timestamp)
                    )
                    """
                )
                if "ds3231_status" in cols:
                    self._conn.execute(
                        """
                        INSERT INTO measurements_migrated (
                            id, received_at, device_id, error_flags, timestamp,
                            clock_status, drift_sec, counters_json, total_pulses
                        )
                        SELECT
                            id, received_at, device_id,
                            CASE
                                WHEN ds3231_status = 1 THEN 1
                                WHEN ds3231_status = 2 THEN 2
                                ELSE 0
                            END,
                            timestamp, clock_status, drift_sec, counters_json, total_pulses
                        FROM measurements
                        """
                    )
                self._conn.execute("DROP TABLE measurements")
                self._conn.execute("ALTER TABLE measurements_migrated RENAME TO measurements")
            self._conn.execute(
                "CREATE INDEX IF NOT EXISTS idx_measurements_device_ts ON measurements(device_id, received_at DESC)"
            )

    def close(self) -> None:
        with self._lock:
            self._conn.close()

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

        with self._lock, self._conn:
            for rec in records:
                ts = int(rec["timestamp"])
                counters = [int(c) for c in rec["counters"]]
                clock_status, drift_sec = classify_timestamp(ts, now_sec)
                if clock_status in ("epoch_invalid", "future_clock"):
                    clock_warnings += 1
                total_pulses = sum(counters)

                cur = self._conn.execute(
                    """
                    INSERT OR IGNORE INTO measurements (
                        received_at, device_id, error_flags, timestamp,
                        clock_status, drift_sec, counters_json, total_pulses
                    ) VALUES (?, ?, ?, ?, ?, ?, ?, ?)
                    """,
                    (
                        now_sec,
                        device_id,
                        error_flags,
                        ts,
                        clock_status,
                        drift_sec,
                        json.dumps(counters),
                        total_pulses,
                    ),
                )
                if cur.rowcount == 1:
                    inserted += 1
                else:
                    deduplicated += 1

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
            dev_rows = self._conn.execute(
                """
                SELECT
                    device_id,
                    COUNT(*) AS record_count,
                    SUM(total_pulses) AS total_pulses,
                    MAX(received_at) AS last_seen,
                    SUM(CASE WHEN clock_status = 'epoch_invalid' THEN 1 ELSE 0 END) AS invalid_epoch_count
                FROM measurements
                GROUP BY device_id
                ORDER BY last_seen DESC, device_id ASC
                """
            ).fetchall()

            devices = []
            for d in dev_rows:
                latest_row = self._conn.execute(
                    """
                    SELECT error_flags, timestamp, clock_status, drift_sec
                    FROM measurements
                    WHERE device_id = ?
                    ORDER BY id DESC
                    LIMIT 1
                    """,
                    (d["device_id"],),
                ).fetchone()
                flag_rows = self._conn.execute(
                    "SELECT DISTINCT error_flags FROM measurements WHERE device_id = ?",
                    (d["device_id"],),
                ).fetchall()
                seen_mask = 0
                for fr in flag_rows:
                    seen_mask |= int(fr["error_flags"])
                last_flags = int(latest_row["error_flags"]) if latest_row else 0
                devices.append(
                    {
                        "device_id": d["device_id"],
                        "record_count": d["record_count"],
                        "total_pulses": d["total_pulses"] or 0,
                        "last_seen": d["last_seen"],
                        "last_seen_utc": utc_iso(d["last_seen"]),
                        "last_error_flags": last_flags,
                        "last_error_text": format_error_flags_text(last_flags),
                        "last_error_decoded": decode_error_flags(last_flags),
                        "seen_error_mask": seen_mask,
                        "seen_error_text": format_error_flags_text(seen_mask),
                        "seen_error_decoded": decode_error_flags(seen_mask),
                        "last_timestamp": latest_row["timestamp"] if latest_row else 0,
                        "last_clock_status": latest_row["clock_status"] if latest_row else "nominal",
                        "last_drift_sec": latest_row["drift_sec"] if latest_row else 0,
                        "invalid_epoch_count": d["invalid_epoch_count"] or 0,
                    }
                )

            if device_filter:
                rec_rows = self._conn.execute(
                    """
                    SELECT id, received_at, device_id, error_flags, timestamp,
                           clock_status, drift_sec, counters_json, total_pulses
                    FROM measurements
                    WHERE device_id = ?
                    ORDER BY id DESC
                    LIMIT ?
                    """,
                    (device_filter, limit),
                ).fetchall()
                all_rows = self._conn.execute(
                    """
                    SELECT error_flags, clock_status, counters_json, total_pulses
                    FROM measurements
                    WHERE device_id = ?
                    """,
                    (device_filter,),
                ).fetchall()
            else:
                rec_rows = self._conn.execute(
                    """
                    SELECT id, received_at, device_id, error_flags, timestamp,
                           clock_status, drift_sec, counters_json, total_pulses
                    FROM measurements
                    ORDER BY id DESC
                    LIMIT ?
                    """,
                    (limit,),
                ).fetchall()
                all_rows = self._conn.execute(
                    """
                    SELECT error_flags, clock_status, counters_json, total_pulses
                    FROM measurements
                    """
                ).fetchall()

        channel_totals = [0] * NUM_CHANNELS
        total_pulses = 0
        invalid_epoch_count = 0
        alert_record_count = 0

        for row in all_rows:
            cnts = json.loads(row["counters_json"])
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
                    "counters": json.loads(r["counters_json"]),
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
            if device_filter:
                rows = self._conn.execute(
                    """
                    SELECT id, received_at, device_id, error_flags, timestamp,
                           clock_status, drift_sec, counters_json, total_pulses
                    FROM measurements
                    WHERE device_id = ?
                    ORDER BY id ASC
                    """,
                    (device_filter,),
                ).fetchall()
            else:
                rows = self._conn.execute(
                    """
                    SELECT id, received_at, device_id, error_flags, timestamp,
                           clock_status, drift_sec, counters_json, total_pulses
                    FROM measurements
                    ORDER BY id ASC
                    """
                ).fetchall()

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
            cnts = json.loads(r["counters_json"])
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
        with self._lock, self._conn:
            self._conn.execute("DELETE FROM measurements")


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


def main() -> None:
    parser = argparse.ArgumentParser(description="Local debug HTTP ingestion server & Web UI for Pico 2 W logger")
    parser.add_argument("--host", default="0.0.0.0", help="Bind host (default: 0.0.0.0)")
    parser.add_argument("--port", type=int, default=8080, help="Bind port (default: 8080)")
    parser.add_argument(
        "--db",
        default=str(Path(__file__).resolve().parent / "debug_data.sqlite"),
        help="SQLite file path (default: server/debug_data.sqlite)",
    )
    parser.add_argument(
        "--token",
        default=os.environ.get("DEBUG_API_TOKEN", ""),
        help="Optional Bearer token; leave empty to accept requests without auth",
    )
    args = parser.parse_args()

    html_path = Path(__file__).resolve().parent / "index.html"
    if not html_path.is_file():
        print(f"Error: Web UI file not found at {html_path}", file=sys.stderr)
        sys.exit(1)

    html_bytes = html_path.read_bytes()
    store = DebugStore(args.db)
    handler_cls = make_handler(store, html_bytes, args.token, args.host, args.port)
    server = ThreadingHTTPServer((args.host, args.port), handler_cls)

    lan_ips = detect_lan_ipv4_addresses(args.host)
    primary_url = f"http://{lan_ips[0]}:{args.port}/api" if lan_ips else f"http://<LAN_IP>:{args.port}/api"
    auth_mode = "Bearer token required" if args.token else "No token required (open local debug)"
    print(f"Lysimeter Debug Server listening on http://{args.host}:{args.port}")
    print(f"  Pico API   : {primary_url} ({auth_mode})")
    print(f"  Web UI     : http://localhost:{args.port}/")
    print(f"  SQLite DB  : {args.db}")
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\nShutting down...")
    finally:
        server.server_close()
        store.close()


if __name__ == "__main__":
    main()
