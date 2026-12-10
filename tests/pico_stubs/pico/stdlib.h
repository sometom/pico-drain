#pragma once
#include "pico_stub_common.hpp"
#include "hardware/gpio.h"
#ifndef PICO_ERROR_TIMEOUT
#define PICO_ERROR_TIMEOUT (-1)
#endif

namespace host_sim {
inline int (*g_getchar_hook)() = nullptr;
} // namespace host_sim

inline int getchar_timeout_us(uint32_t) {
    return host_sim::g_getchar_hook ? host_sim::g_getchar_hook() : PICO_ERROR_TIMEOUT;
}

using absolute_time_t = uint64_t;
inline absolute_time_t get_absolute_time() { return host_sim::g_time_us; }
inline uint32_t to_ms_since_boot(absolute_time_t t) { return static_cast<uint32_t>(t / 1000ULL); }
inline void sleep_ms(uint32_t ms) { host_sim::g_time_us += static_cast<uint64_t>(ms) * 1000ULL; }
inline void sleep_us(uint64_t us) { host_sim::g_time_us += us; }
