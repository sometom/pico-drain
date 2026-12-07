# Technical Documentation, Architecture & Wiring Guide

## 1. Project Structure

- `include/api.h`: User-editable Wi-Fi credentials, NTP host, REST endpoints, and Bearer token (pre-populated with dummy defaults so the project builds immediately).
- `include/config.hpp`: Channel GPIO mapping, `DIFF_SECONDS = 360`, `DEBOUNCE_MS = 50`, Flash SoA layout, DS3231 pins, and RTC fault thresholds.
- `include/lwipopts.h`: Minimal lwIP configuration for Pico 2 W threadsafe background networking.
- `src/pulse_sampler.pio` & `src/pulse_counter.cpp`: `1 kHz` PIO pin sampler + ping-pong SRAM DMA feeding Core 1's `3 ms` glitch filter, `50 ms` debounce, and `360 s` snapshot queue.
- `src/storage.cpp`: Two-array Flash SoA (`uint64_t timestamps[12800]`, `uint16_t counters[12800][16]`) using `XIP_NOCACHE_NOALLOC_BASE` reads and rotating wear-leveling.
- `src/rtc_manager.cpp`: Coin-cell DS3231 (I2C0 GP4/GP5) with 9-clock bus recovery, RP2350 Always-On Timer fallback, and RAM drift fault flagging.
- `src/wifi_manager.cpp` & `src/api_client.cpp`: Non-blocking CYW43 Wi-Fi reconnect loop plus lwIP SNTP & single/batch HTTP/1.1 client.
- `src/logger_service.cpp` & `src/main.cpp`: Core 0 upload/store orchestrator with hardware watchdog supervision.
- `tests/`: Host-compilable verification suite (`make test`) using Pico SDK stubs.

---

## 2. Hardware Pinout & Wiring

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

### Physical Header Diagram (Top View, USB Port Up)

```text
                      ┌───────[ USB ]───────┐
        (UART0 TX) GP0│ 1  o           o 40 │VBUS (5V USB)
        (UART0 RX) GP1│ 2  o           o 39 │VSYS (Ext 1.8-5.5V Power)
                   GND│ 3  o           o 38 │GND
         [Ch 0]    GP2│ 4  o           o 37 │3V3_EN
         [Ch 1]    GP3│ 5  o           o 36 │3V3(OUT) ──▶ DS3231 VCC
    [DS3231 SDA]   GP4│ 6  o           o 35 │ADC_VREF
    [DS3231 SCL]   GP5│ 7  o           o 34 │GP28 (Free)
                   GND│ 8  o           o 33 │AGND
         [Ch 2]    GP6│ 9  o           o 32 │GP27 (Free)
         [Ch 3]    GP7│10  o           o 31 │GP26 (Free)
         [Ch 4]    GP8│11  o           o 30 │RUN
         [Ch 5]    GP9│12  o           o 29 │GP22 (Free)
                   GND│13  o           o 28 │GND
         [Ch 6]   GP10│14  o           o 27 │GP21 (Free)
         [Ch 7]   GP11│15  o           o 26 │GP20 (Free)
         [Ch 8]   GP12│16  o           o 25 │GP19    [Ch 15]
         [Ch 9]   GP13│17  o           o 24 │GP18    [Ch 14]
                   GND│18  o           o 23 │GND
         [Ch 10]  GP14│19  o           o 22 │GP17    [Ch 13]
         [Ch 11]  GP15│20  o           o 21 │GP16    [Ch 12]
                      └─────────────────────┘
```

### Field Wiring & Coin-Cell Notes
- **Tipping-Bucket Gauges**: Connect each dry-contact reed switch between its `GPx` pin and any `GND` pin (internal pull-ups enabled; tip pulls line LOW). For cable runs `> 5 m`, use twisted pair (`GPx` + `GND`) with an external `4.7–10 kΩ` pull-up to `3V3(OUT)` and a `100 nF` capacitor from `GPx` to `GND` at the header.
- **DS3231 RTC (`VCC -> Pin 36`, `GND -> Pin 38`, `SDA -> Pin 6`, `SCL -> Pin 7`)**: On inexpensive `ZS-042` DS3231 boards using a non-rechargeable `CR2032` coin cell, desolder the onboard charging diode or `200 Ω` resistor next to `VCC` so `3.3 V` does not charge the cell.

---

## 3. Architecture & Design Rationale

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

5. **Minimal Two-Array Flash Storage & Wear-Leveling**
   - *How*: Reserves `500 KB` (`125` sectors of `4 KB`) at the top of 4 MB Flash as two separate Structure-of-Arrays: `uint64_t timestamps[12800]` (`25` sectors) and `uint16_t counters[12800][16]` (`100` sectors). `counters` are written before `timestamps` for power-fail atomicity; uploaded records are marked `0ULL` (`1 → 0`, no erase); `tail_idx_` rotates forward across all 25 chunks rather than resetting to `0`.
   - *Why*: Eliminates filesystem/JSON overhead (`40 B/record` ≈ `53 days` offline at 6-minute intervals), prevents re-uploading cleared entries after mid-backlog drops, and equalizes `4 KB` sector wear without extra metadata sectors.

6. **DS3231 Coin-Cell RTC & Drift Detection**
   - *How*: Boot runs a 9-clock I2C0 SCL recovery pulse (unsticking SDA after brownouts) and checks the DS3231 Oscillator Stop Flag (`OSF`), falling back to RP2350's Always-On Timer if absent. Wi-Fi time updates both clocks and RAM; offline sampling compares RTC time against `last_ram_ts + elapsed_uptime` and queues `/api/v1/alerts/rtc-fault` if drift exceeds `120 s`.
   - *Why*: RP2350's internal timer loses wall-clock time on total power loss; the coin-cell DS3231 survives battery swaps, while RAM drift comparison catches dying coin cells or failing oscillators early.

7. **Watchdog & Batched Cloud Recovery**
   - *How*: An `8 s` hardware watchdog resets the Pico if Core 0 hangs or Core 1's heartbeat stalls (`> 4 s`), tracking reset counts in `watchdog_hw->scratch[1]`. Offline records drain in batches (`API_BATCH_SIZE = 16`) and are cleared only on HTTP `2xx`.
   - *Why*: Field Wi-Fi/lwIP lockups must self-heal unattended, and batching cuts TCP handshake overhead by 16x during multi-day outage recovery.

---

## 4. Build, Test & Flash Instructions

1. **Run host unit & integration tests** (no Pico hardware required):
   ```bash
   make test
   ```
2. **Edit `include/api.h`** with your field Wi-Fi SSID/password, server host/port, endpoints, and Bearer token.
3. **Build the Pico 2 W `.uf2`** (requires `pico-sdk` 2.1.1+, `picotool`, `cmake`, `ninja`, and `gcc-arm-none-eabi`; see `alpine.md` for Alpine Linux setup):
   ```bash
   export PICO_SDK_PATH=/path/to/pico-sdk
   make
   ```
4. **Flash**: Hold **BOOTSEL**, connect the Pico 2 W over USB, and copy `build/drainage_logger.uf2` to the `RP2350` mass-storage drive (or run `make flash`).
5. **CI & GitHub Releases (`.github/workflows/release.yml`)**:
   - Pushes to `main`/`master` and pull requests run `make test`, build `drainage_logger.uf2`, and upload it as a workflow artifact.
   - Pushing a `v*` tag (e.g., `git tag v1.0.0 && git push origin v1.0.0`) automatically publishes a GitHub Release with `drainage_logger.uf2` attached.

