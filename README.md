# 16-Channel Lysimeter Drainage Logger — System Specification

Design and build an unattended, field-ready **16-channel drainage-logging system** for agricultural lysimeter research on a **Raspberry Pi Pico 2 W** using the **C/C++ Pico SDK**, keeping external dependencies to a minimum.

## System Overview

The system independently monitors **16 tipping-bucket drainage gauges** connected to digital inputs. Gauge tips can occur close together or simultaneously across any combination of channels, so every channel must be captured reliably with **50 ms debounce**, electrical noise filtering, and **zero lost pulses**—even while persisting offline data, synchronizing clocks, or communicating over Wi-Fi.

## Core Functional Behavior

- **Continuous Non-Blocking Wi-Fi**: Connect asynchronously to Wi-Fi, automatically recover from link drops with backoff, and keep gauge pulse acquisition completely independent of network availability.
- **Configurable Reporting Interval (`360 s` default)**:
  - Accumulate debounced counts across all 16 channels during each interval (`360` seconds by default, configurable over USB between `10` and `86,400` seconds).
  - At the end of every interval, atomically snapshot and reset the counters:
    - **When online (`upload_data`)**: Obtain the authoritative Unix UTC epoch timestamp from internet time (SNTP) first—falling back to the local clock if SNTP is temporarily unreachable—upload the current interval record along with any queued offline records in batches, and erase each stored record locally only after the server confirms receipt (`HTTP 2xx`).
    - **When offline (`store_data`)**: Timestamp the interval from the local clock and persist the timestamp and 16 channel counts to non-volatile storage. Document the `store_data` logic in a multiline comment inside the function.
- **Server-Agnostic HTTPS Data Contract**:
  - Push interval measurements via HTTPS `POST` (JSON) with optional Bearer token authentication to any user-configured URL.
  - Payload format: `{ "device_id": "<id>", "error_flags": <bitmask>, "records": [{ "timestamp": <epoch_sec>, "counters": [<16 ints>] }] }`, reporting an actionable hardware and system alert bitmask (dead RTC battery, RTC/SNTP/drift faults, watchdog reset, config fault, queue overflow, channel saturation, or stuck reed switch) alongside the measurements.
  - Any HTTP `2xx` status confirms delivery (clearing one-shot alert flags); deduplication (`device_id` + `timestamp`), clock-health validation (including `1970`-era timestamps), and remote maintenance alerts are handled server-side.

## Storage, Timekeeping & Field Reliability

- **Compact Non-Volatile Offline Storage**: Store offline timestamps and 16-channel counts with minimal storage overhead to survive reboots and multi-week outages (several weeks of capacity at 6-minute intervals) without losing records.
- **3-Tier Timekeeping**:
  1. **Online primary**: Internet time (SNTP) stamps live records and updates local hardware clocks only when needed (lost battery flag or drift exceeding `30 s`).
  2. **Offline primary**: An external coin-cell real-time clock (DS3231) preserves wall-clock time across total power loss and battery swaps.
  3. **Local fallback**: The board's internal timer takes over automatically if the external clock is absent or lost power.
- **Field Configuration Without Recompiling**:
  - Pre-populate safe placeholder defaults in `api.h` so the firmware builds out of the box.
  - Provide a **non-blocking USB serial console** (`115200` baud) that never delays unattended outdoor boots waiting for a computer, allowing field operators to flash prebuilt release binaries and configure **Wi-Fi credentials, HTTPS Push URL, Bearer token, Device ID, and reporting interval** into an isolated persistent configuration area (so changing settings never erases stored measurements, secrets are masked on display, and guided help/diagnostics are built in).
- **Unattended Recovery**: Resume operation automatically after power loss, handle network failures gracefully, and supervise system health with a hardware watchdog so field hangs self-recover.

## Deliverables

- Clean, modular C++ source files organized by responsibility, plus host-runnable verification tests.
- Build and flash workflow (`Makefile` + CMake), including an automated GitHub Actions pipeline that runs tests and publishes a tagged GitHub Release with the ready-to-flash `.uf2` firmware (and checksum) on every push to `main` and version tag.
- Zero-dependency local Python debug server with a live Web UI (`0.0.0.0:8080/api`) for testing uploads, monitoring 16-channel counts, and inspecting clock/battery health on a local network.
- Supporting technical documentation (`technical.md` for wiring, architecture, API, and console commands; `alpine.md` for Alpine Linux builds).
