#pragma once
#include <cstdint>

struct watchdog_hw_stub_t {
    uint32_t scratch[8]{};
};

inline watchdog_hw_stub_t g_watchdog_hw_stub{};
#define watchdog_hw (&g_watchdog_hw_stub)
