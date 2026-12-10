# Technical Documentation, Architecture & Wiring Guide

## 1. Hardware Pinout & Wiring

### Complete Connection Table

| Function | Signal / Channel | Pico 2 W GPIO | Physical Header Pin | Notes |
| --- | --- | --- | --- | --- |
| Lysimeter 1 | Channel 0 | `GP2` | Pin 4 | Active-low reed switch to GND |
| Lysimeter 2 | Channel 1 | `GP3` | Pin 5 | Active-low reed switch to GND |
| DS3231 RTC | `SDA` (I2C0) | `GP4` | Pin 6 | Connect to DS3231 `SDA` |
| DS3231 RTC | `SCL` (I2C0) | `GP5` | Pin 7 | Connect to DS3231 `SCL` |
| Lysimeter 3 | Channel 2 | `GP6` | Pin 9 | Active-low reed switch to GND |
| Lysimeter 4 | Channel 3 | `GP7` | Pin 10 | Active-low reed switch to GND |
| Lysimeter 5 | Channel 4 | `GP8` | Pin 11 | Active-low reed switch to GND |
| Lysimeter 6 | Channel 5 | `GP9` | Pin 12 | Active-low reed switch to GND |
| Lysimeter 7 | Channel 6 | `GP10` | Pin 14 | Active-low reed switch to GND |
| Lysimeter 8 | Channel 7 | `GP11` | Pin 15 | Active-low reed switch to GND |
| Lysimeter 9 | Channel 8 | `GP12` | Pin 16 | Active-low reed switch to GND |
| Lysimeter 10 | Channel 9 | `GP13` | Pin 17 | Active-low reed switch to GND |
| Lysimeter 11 | Channel 10 | `GP14` | Pin 19 | Active-low reed switch to GND |
| Lysimeter 12 | Channel 11 | `GP15` | Pin 20 | Active-low reed switch to GND |
| Lysimeter 13 | Channel 12 | `GP16` | Pin 21 | Active-low reed switch to GND |
| Lysimeter 14 | Channel 13 | `GP17` | Pin 22 | Active-low reed switch to GND |
| Lysimeter 15 | Channel 14 | `GP18` | Pin 24 | Active-low reed switch to GND |
| Lysimeter 16 | Channel 15 | `GP19` | Pin 25 | Active-low reed switch to GND |
| DS3231 Power | `VCC` | `3V3(OUT)` | Pin 36 | Use 3.3 V (never 5 V) |
| Common Ground | `GND` | `GND` | Pins 3, 8, 13, 18, 23, 28, 38 | Shared ground for gauges & RTC |

*(Reserved internally by CYW43439 Wi-Fi on Pico 2 W: `GP23`, `GP24`, `GP25`, `GP29` — do not connect.)*

### Field Wiring & Coin-Cell Notes
- **Tipping-Bucket Gauges**: Connect each dry-contact reed switch between its `GPx` pin and any `GND` pin (internal pull-ups enabled; tip pulls line LOW). For cable runs `> 5 m`, use twisted pair (`GPx` + `GND`) with an external `4.7–10 kΩ` pull-up to `3V3(OUT)` and a `100 nF` capacitor from `GPx` to `GND` at the header.
- **DS3231 RTC (`VCC -> Pin 36`, `GND -> Pin 38`, `SDA -> Pin 6`, `SCL -> Pin 7`)**: On inexpensive `ZS-042` DS3231 boards using a non-rechargeable `CR2032` coin cell, desolder the onboard charging diode or `200 Ω` resistor next to `VCC` so `3.3 V` does not charge the cell.

---

## 2. Architecture & Design Rationale

1. **Dual-Core Partitioning**
   - *How*: Core 1 executes pulse sampling, `50 ms` debouncing, and `360 s` counter snapshots; Core 0 runs Wi-Fi, SNTP/HTTP uploads, Flash writes, DS3231 I2C, and the watchdog.
   - *Why*: DNS/TCP retries and Flash erases introduce multi-millisecond stalls; isolating Core 1 guarantees deterministic counting independent of cloud or Flash latency.

2. **PIO + Ping-Pong DMA Acquisition (Zero CPU Capture)**
   - *How*: A `PIO0` state machine executes `in pins, 32 [31]` at `1 kHz` (`1.0 ms` period) into its RX FIFO while two chained DMA channels (`DMA_CH_A ⇄ DMA_CH_B`) alternate filling dual `256 ms` SRAM buffers.
   - *Why*: Raw GPIO interrupts (`IO_IRQ_BANK0`) can be swamped by outdoor switch chatter and pause whenever `flash_safe_execute()` halts Core 1 during a `~40 ms` Flash sector erase. PIO + DMA live in hardware and SRAM, so `40 ms` CPU lockouts fit inside the `256 ms` ping-pong window with **zero lost pulses**, sampling all 16 channels in the exact same clock cycle.

3. **Glitch Filter & 50 ms Debounce**
   - *How*: Core 1 scans each `256 ms` buffer via bitwise checks: a tip requires `3` consecutive `ms` LOW (`GLITCH_FILTER_MS`), `>= 50 ms` since the previous accepted tip (`DEBOUNCE_MS`), and `3` consecutive `ms` HIGH before re-arming.
   - *Why*: Long outdoor cables pick up sub-millisecond EMI/ESD spikes; `3 ms` qualification rejects transients while the `50 ms` lockout prevents mechanical reed bounce from double-counting.

4. **RP2350 XIP Cache & Memory Placement**
   - *How*: PIO instructions run in PIO SRAM; DMA buffers and Core 1's sample processor (`__not_in_flash_func`) execute in SRAM. All Flash storage reads use RP2350's uncached alias (`XIP_NOCACHE_NOALLOC_BASE`, `0x14000000`) instead of cached `XIP_BASE` (`0x10000000`).
   - *Why*: Scanning 12,800 Flash records via `XIP_BASE` would evict hot `lwIP`/Wi-Fi code from the `16 KB` XIP cache and risk stale cache reads after writes. Placing only hot acquisition paths in SRAM preserves SRAM compared to a full `copy_to_ram` binary while staying immune to XIP Flash-erase pauses.

5. **Minimal Two-Array Flash Storage & Dedicated Config Sector**
   - *How*: Reserves `500 KB` (`125` sectors of `4 KB`) at the top of 4 MB Flash as two separate Structure-of-Arrays: `uint64_t timestamps[12800]` (`25` sectors) and `uint16_t counters[12800][16]` (`100` sectors), plus `1` isolated `4 KB` sector directly below it (`CRC32`-protected) for runtime `device_id`, `interval_seconds` (`360 s` default), Wi-Fi SSID/password, and push URL/token. `counters` are written before `timestamps`; uploaded records are marked `0ULL`; `tail_idx_` rotates forward across all 25 chunks.
   - *Why*: Eliminates filesystem/JSON overhead (`40 B/record` ≈ `53 days` offline at 6-minute intervals), prevents re-uploading cleared entries, equalizes sector wear, and allows configuring multiple field boards via USB without wiping stored readings or recompiling.

6. **3-Tier Timekeeping (SNTP Primary + DS3231 + AON Fallback)**
   - *How*: Online uploads sample DS3231 hardware state (`OSF` or I2C unreachable -> `ERR_DS3231_OSF` / `ERR_DS3231_I2C`) **before** querying internet SNTP (`pool.ntp.org`), then update DS3231 + internal AON only if `OSF` is set or drift exceeds `30 s` (`RTC_SYNC_THRESHOLD_SEC`, setting `ERR_RTC_DRIFT_LARGE`); if SNTP fails, `ERR_SNTP_FAILED` is latched and the local clock (`DS3231` if reachable and `!OSF`, else `AON`) is used unconditionally. Boot runs a 9-clock I2C0 SCL recovery pulse and seeds AON from DS3231 whenever I2C succeeds and `!OSF`; raw AON time is passed directly to mbedTLS.
   - *Why*: RP2350's internal timer loses wall-clock time on total power loss while DS3231 survives battery swaps; skipping redundant writes avoids needless I2C traffic every 6-minute upload, and latching `ERR_DS3231_OSF` before SNTP clears `OSF` ensures dead coin-cell alerts reach the server.

7. **Watchdog, General Alert Bitmap & Batched HTTPS Recovery**
   - *How*: An `8 s` hardware watchdog resets the Pico if Core 0 hangs or Core 1's heartbeat stalls (`> 4 s`), tracking reset counts in `watchdog_hw->scratch[1]` and setting `ERR_WDT_REBOOT`. Faults across boot, Core 1, and networking latch into `error_flags` (`uint32_t`) and clear after `HTTP 2xx`, while live faults (`ERR_DS3231_I2C`, active `ERR_SWITCH_STUCK_LOW`) re-assert automatically until repaired. Live and offline records post in batches (`API_BATCH_SIZE = 16`) over TLS 1.2 (`lwIP altcp_tls` + `mbedTLS`) and are erased from Flash only on `HTTP 2xx`.
   - *Why*: Field Wi-Fi/TLS lockups self-heal unattended, batching cuts TLS handshake overhead by 16x during outage recovery, and `error_flags` gives remote operators exact field-repair diagnostics.

---

## 3. Server API Contract (Single Server-Agnostic Endpoint)

All uploads are sent as an HTTP/1.1 `POST` over TLS 1.2 (HTTPS, or HTTP if `http://` is explicitly configured) to the configured **Push URL** with `Content-Type: application/json` and `Authorization: Bearer <API_AUTH_TOKEN>` (if a token is configured):

```json
{
  "device_id": "lysimeter-pico2w-01",
  "error_flags": 17,
  "records": [
    {"timestamp": 1733501000, "counters": [0, 2, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]},
    {"timestamp": 1733501360, "counters": [0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]}
  ]
}
```
- **Alert Bitmap (`error_flags`)**: Unsigned 32-bit integer bitmask (`0` = healthy). Transient faults remain latched across failed uploads until an `HTTP 2xx` response confirms delivery; live ongoing conditions (`ERR_DS3231_I2C`, active `ERR_SWITCH_STUCK_LOW`) re-assert automatically on the next interval if still broken:

  | Bit | Value | Constant | Trigger Condition & Field Action |
  | --- | --- | --- | --- |
  | `0` | `1` | `ERR_DS3231_OSF` | DS3231 `OSF=1` sampled before SNTP clears it — replace CR2032 coin cell |
  | `1` | `2` | `ERR_DS3231_I2C` | DS3231 unreachable on I2C0 — inspect `GP4`/`GP5` wiring or RTC module |
  | `2` | `4` | `ERR_SNTP_FAILED` | Wi-Fi online, SNTP (UDP `123`) failed — check firewall / NTP reachability |
  | `3` | `8` | `ERR_RTC_DRIFT_LARGE` | SNTP corrected local clock by `> 30 s` — inspect RTC battery / crystal |
  | `4` | `16` | `ERR_WDT_REBOOT` | Unexpected hardware watchdog reset recovered — inspect power stability or hangs |
  | `5` | `32` | `ERR_CONFIG_CRC` | Saved Flash config failed CRC32 / validation and reverted to defaults — reconfigure over USB |
  | `6` | `64` | `ERR_QUEUE_OVERFLOW` | Core 1 16-slot RAM snapshot queue overflowed and merged intervals — inspect Core 0 stall |
  | `7` | `128` | `ERR_CHANNEL_SATURATED` | Rapid toggling (`HIGH <-> LOW`) hit the `65535` uint16 interval cap — check chatter/noise |
  | `8` | `256` | `ERR_SWITCH_STUCK_LOW` | Pin held continuously `LOW >= 10 s` (cannot re-arm; reads `0`) — inspect jammed bucket or GND short |

- **Live uploads** send `1` record in `"records"`; **backlog recovery** sends up to `API_BATCH_SIZE = 16` records per request.
- **Expected response**: Any HTTP `2xx` status (`200`/`201`/`202`/`204`). Non-`2xx` falls back to Flash storage. Deduplication on `(device_id, timestamp)` is handled server-side.
- **Network Time**: Synced via SNTP (UDP port `123` to `API_NTP_SERVER_HOST`, `pool.ntp.org`).
- **Server Responsibility for Timestamp Validity**:
  Validating whether a record's `timestamp` is plausible belongs to the **server**, not the microcontroller. The Pico always preserves physical drainage counts even when clocks are unseeded, because discarding intervals in firmware permanently loses field data.
  - *Example*: Suppose a remote Pico suffers a power brownout with a dead DS3231 coin cell (`OSF = 1`) and comes back up on a local LAN where public SNTP (UDP `123`) is temporarily blocked. The board cannot tell whether `1970-01-01 + 360 s` is usable, so it still records counts and uploads `{"timestamp": 360, ...}` alongside `"error_flags": 5` (`ERR_DS3231_OSF | ERR_SNTP_FAILED`). On the server, comparing `timestamp` against arrival UTC time (`< 2024-01-01` or large skew) immediately flags those rows as unsynced, preserves the drainage tip counts for manual/relative re-anchoring (knowing the `360 s` reporting interval), and raises coin-cell + SNTP alerts from `"error_flags": 5`—whereas dropping those records on the Pico would silently erase drainage measurements. *(Note: if the unseeded clock is still at `1970` and SNTP fails, `https://` TLS certificate-date validation fails closed and holds the batch in Flash until SNTP or manual `rtc set` restores real time; plain `http://` uploads `1970` immediately.)*

---

## 4. USB Serial Console & Local Debug Server

1. **USB Serial Console**:
   Connect over USB at `115200` baud (non-blocking on Core 0, so unattended boots never pause waiting for a host terminal). Type `help` (or `help <topic>`) to view all available commands, options, and usage examples.
2. **Local Python Debug Server**:
   Start the server (all flags are optional):
   ```bash
   python3 server/debug_server.py
   # Optional flags: --host <ip> --port <port> --db <sqlite_path> --token <bearer_token>
   python3 server/debug_server.py --host 0.0.0.0 --port 8080 --db server/debug_data.sqlite --token my-secret
   ```
   Open `http://localhost:8080/` in your browser, enter the detected LAN API URL shown in the Web UI into your Pico over USB serial, and monitor live 16-channel counts, decoded `error_flags` alerts, simulated test scenarios, and CSV exports.
