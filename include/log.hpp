/**
 * @file log.hpp
 * @brief Core 0 timestamped USB serial logging utility, log pause toggle, and 16-channel counter formatter.
 */
#pragma once

#include "config.hpp"
#include "hardware/timer.h"

#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdio>

namespace logger {

inline bool g_logs_enabled = true;

inline void set_logs_enabled(bool enabled) { g_logs_enabled = enabled; }
inline bool logs_enabled() { return g_logs_enabled; }

inline const char* format_counters(const std::array<uint16_t, NUM_CHANNELS>& counters,
                                   char* buf,
                                   size_t cap) {
    if (!buf || cap == 0) return "";
    buf[0] = '\0';
    size_t pos = 0;
    for (size_t ch = 0; ch < NUM_CHANNELS && pos < cap; ++ch) {
        const int n = std::snprintf(
            buf + pos, cap - pos,
            (ch + 1 < NUM_CHANNELS) ? "%u," : "%u",
            static_cast<unsigned>(counters[ch]));
        if (n < 0) break;
        pos += static_cast<size_t>(n);
    }
    return buf;
}

inline void (*g_pre_log_hook)(void*)  = nullptr;
inline void (*g_post_log_hook)(void*) = nullptr;
inline void* g_log_hook_ctx           = nullptr;

// Core 0 only: never call from Core 1, ISRs, or lwIP callbacks to avoid USB CDC mutex contention.
__attribute__((format(printf, 2, 3)))
inline void log_line(const char* tag, const char* fmt, ...) {
    if (!g_logs_enabled) return;
    if (g_pre_log_hook) g_pre_log_hook(g_log_hook_ctx);
    const unsigned long long tenths = static_cast<unsigned long long>(time_us_64() / 100000ULL);
    std::printf("[%6llu.%llu s][%s] ", tenths / 10ULL, tenths % 10ULL, tag);
    va_list args;
    va_start(args, fmt);
    std::vprintf(fmt, args);
    va_end(args);
    std::putchar('\n');
    std::fflush(stdout);
    if (g_post_log_hook) g_post_log_hook(g_log_hook_ctx);
}

} // namespace logger
