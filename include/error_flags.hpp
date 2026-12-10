/**
 * @file error_flags.hpp
 * @brief Thread-safe 9-bit alert bitmap (error_flags) shared across boot, Core 1, RTC, and upload paths, plus serial formatting.
 */
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace logger {

enum ErrorFlag : uint32_t {
    ERR_NONE              = 0u,
    ERR_DS3231_OSF        = (1u << 0), //   1: DS3231 OSF=1 (dead coin cell)
    ERR_DS3231_I2C        = (1u << 1), //   2: DS3231 unreachable on I2C0
    ERR_SNTP_FAILED       = (1u << 2), //   4: Wi-Fi up, SNTP (UDP 123) failed
    ERR_RTC_DRIFT_LARGE   = (1u << 3), //   8: SNTP corrected local clock > 30 s
    ERR_WDT_REBOOT        = (1u << 4), //  16: Hardware watchdog reset recovered
    ERR_CONFIG_CRC        = (1u << 5), //  32: Saved Flash config failed CRC32 / corrupt
    ERR_QUEUE_OVERFLOW    = (1u << 6), //  64: Core 1 16-slot RAM snapshot queue overflowed
    ERR_CHANNEL_SATURATED = (1u << 7), // 128: Any channel hit 65535 count cap (rapid chatter)
    ERR_SWITCH_STUCK_LOW  = (1u << 8), // 256: Any channel held LOW >= 10 s (jammed/shorted)
};

inline std::atomic<uint32_t> g_latched_error_flags{0};

inline void error_flags_set(uint32_t mask) {
    g_latched_error_flags.fetch_or(mask, std::memory_order_acq_rel);
}

inline void error_flags_clear(uint32_t mask) {
    g_latched_error_flags.fetch_and(~mask, std::memory_order_acq_rel);
}

inline void error_flags_clear_all() {
    g_latched_error_flags.store(0u, std::memory_order_release);
}

inline uint32_t error_flags_get() {
    return g_latched_error_flags.load(std::memory_order_acquire);
}

inline const char* format_error_flags(uint32_t flags, char* buf, size_t cap) {
    if (!buf || cap == 0) return "";
    if (flags == ERR_NONE) {
        std::snprintf(buf, cap, "0x0000 (none)");
        return buf;
    }

    struct BitLabel {
        uint32_t bit;
        const char* name;
    };
    static constexpr BitLabel kLabels[] = {
        {ERR_DS3231_OSF,        "DS3231_OSF"},
        {ERR_DS3231_I2C,        "DS3231_I2C"},
        {ERR_SNTP_FAILED,       "SNTP_FAIL"},
        {ERR_RTC_DRIFT_LARGE,   "RTC_DRIFT"},
        {ERR_WDT_REBOOT,        "WDT_REBOOT"},
        {ERR_CONFIG_CRC,        "CFG_CRC"},
        {ERR_QUEUE_OVERFLOW,    "Q_OVERFLOW"},
        {ERR_CHANNEL_SATURATED, "CH_SAT"},
        {ERR_SWITCH_STUCK_LOW,  "STUCK_LOW"},
    };

    int pos = std::snprintf(buf, cap, "0x%04lX (", static_cast<unsigned long>(flags));
    bool first = true;
    for (const auto& entry : kLabels) {
        if ((flags & entry.bit) != 0 && pos >= 0 && static_cast<size_t>(pos) < cap) {
            pos += std::snprintf(buf + pos, cap - static_cast<size_t>(pos),
                                 "%s%s", first ? "" : ",", entry.name);
            first = false;
        }
    }
    if (pos >= 0 && static_cast<size_t>(pos) < cap) {
        std::snprintf(buf + pos, cap - static_cast<size_t>(pos), ")");
    } else {
        buf[cap - 1] = '\0';
    }
    return buf;
}

} // namespace logger
