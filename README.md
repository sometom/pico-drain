# Project Prompt: 16-Channel Lysimeter Drainage Logger

Design and build an unattended, field-ready **16-channel drainage-logging system** for agricultural lysimeter research on a **Raspberry Pi Pico 2 W** using the **C/C++ Pico SDK**, keeping external dependencies to a minimum.

## System Overview

The system monitors 16 identical tipping-bucket drainage gauges independently. Pulses can arrive close together or simultaneously across any combination of channels, so every channel must be tracked reliably with `50 ms` debounce and zero pulse loss—even while writing to local storage, synchronizing time, or communicating with the cloud.

## Core Behavior

- **Continuous Wi-Fi Management**: Connect asynchronously to Wi-Fi, automatically recover from link drops, and keep data acquisition completely independent of network availability.
- **Sampling & Reporting Interval (`360 s`)**:
  - Maintain a 16-element counter array (`uint16_t` per channel) incremented asynchronously on valid debounced gauge tips.
  - Every `360` seconds, atomically copy and reset the counters:
    - **When online (`upload_data`)**: Obtain the current Linux epoch timestamp over Wi-Fi, upload the current interval record along with any previously buffered offline records, and remove each stored record from local storage only after its upload is confirmed.
    - **When offline (`store_data`)**: Obtain the current Linux epoch timestamp from the RTC and persist the timestamp and counters locally across reboots. Document the `store_data` logic in a multiline comment inside the function.
- **User-Configurable API Header**: Provide an `api.h` file (pre-populated with safe placeholder defaults so the project builds out of the box) where Wi-Fi credentials, time sources, and cloud endpoints can be entered.

## Storage, Timekeeping & Field Reliability

- **Compact Non-Volatile Storage**: Store offline timestamps (`uint64_t`) and channel counters (`uint16_t[16]`) in two separate arrays with minimal storage overhead, surviving power loss and multi-day network outages without losing records (occasional duplicates on mid-upload connection loss are acceptable).
- **RTC Health Monitoring**: Use an external coin-cell-backed DS3231 RTC (with internal fallback) and cache the last valid timestamp in RAM. When sampling the RTC offline, compare it against the cached RAM timestamp and flag an alert to send to the server if significant clock drift or failure is detected.
- **Unattended Recovery**: Automatically resume operation after power restoration, handle communication failures gracefully, and supervise system health so hangs self-recover in the field.

## Deliverables

- Modular, readable, and maintainable C++ source files organized cleanly by responsibility.
- A `Makefile` (with host-side verification tests and `.uf2` firmware build targets) and CMake configuration.
- A GitHub Actions workflow that builds and attaches the `.uf2` firmware binary to tagged releases.
- Concise supporting documentation covering project structure, wiring, technical design rationale, and build instructions (including Alpine Linux).
