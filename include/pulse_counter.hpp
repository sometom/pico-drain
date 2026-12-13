/**
 * @file pulse_counter.hpp
 * @brief Core 1 1 kHz PIO+DMA 16-channel debounced pulse acquisition, snapshot ring queue, and stuck-switch diagnostics.
 */
#pragma once

#include "config.hpp"
#include <array>
#include <cstdint>

namespace logger {

struct IntervalSnapshot {
    std::array<uint16_t, NUM_CHANNELS> counters{};
    uint64_t capture_uptime_us = 0;
};

struct PulseHealthInfo {
    uint32_t total_glitch_rejects = 0;
    uint32_t total_bounce_rejects = 0;
    uint16_t max_pulse_ms         = 0;
    uint16_t stuck_mask           = 0;
    std::array<uint32_t, NUM_CHANNELS> glitch_rejects{};
    std::array<uint32_t, NUM_CHANNELS> bounce_rejects{};
    std::array<uint16_t, NUM_CHANNELS> ch_max_pulse_ms{};
    std::array<uint16_t, NUM_CHANNELS> ch_stuck_sec{};
};

void pulse_counter_init();
void pulse_counter_set_interval_seconds(uint32_t interval_sec);
uint32_t pulse_counter_get_interval_seconds();
void pulse_counter_core1_entry();
void pulse_counter_process_samples(const uint32_t* samples, size_t count);
void pulse_counter_snapshot_and_reset(std::array<uint16_t, NUM_CHANNELS>& out_counters);
void pulse_counter_peek(std::array<uint16_t, NUM_CHANNELS>& out_counters);
void pulse_counter_enqueue_snapshot(const IntervalSnapshot& snap);
bool pulse_counter_pop_snapshot(IntervalSnapshot& out_snapshot);
uint32_t pulse_counter_core1_heartbeat_ms();
bool pulse_counter_any_stuck_low();
uint32_t pulse_counter_next_snapshot_in_seconds();
size_t pulse_counter_queue_depth();
uint16_t pulse_counter_stuck_low_mask();
uint16_t pulse_counter_raw_low_mask();
void pulse_counter_get_health(PulseHealthInfo& out);

} // namespace logger
