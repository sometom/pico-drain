#pragma once
#include "pico_stub_common.hpp"
#include <ctime>
inline bool aon_timer_is_running() { return true; }
inline void aon_timer_start(const struct timespec* ts) { host_sim::g_aon_epoch = static_cast<uint64_t>(ts->tv_sec); }
inline void aon_timer_set_time(const struct timespec* ts) { host_sim::g_aon_epoch = static_cast<uint64_t>(ts->tv_sec); }
inline void aon_timer_get_time(struct timespec* ts) {
    ts->tv_sec = static_cast<time_t>(host_sim::g_aon_epoch);
    ts->tv_nsec = 0;
}
