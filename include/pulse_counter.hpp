#pragma once

#include "config.hpp"
#include <array>
#include <cstdint>

namespace logger {

struct IntervalSnapshot {
    std::array<uint16_t, NUM_CHANNELS> counters{};
    uint64_t capture_uptime_us = 0;
};

void pulse_counter_init();
void pulse_counter_core1_entry();
void pulse_counter_process_samples(const uint32_t* samples, size_t count);
void pulse_counter_snapshot_and_reset(std::array<uint16_t, NUM_CHANNELS>& out_counters);
void pulse_counter_peek(std::array<uint16_t, NUM_CHANNELS>& out_counters);
bool pulse_counter_pop_snapshot(IntervalSnapshot& out_snapshot);
uint32_t pulse_counter_core1_heartbeat_ms();

} // namespace logger
