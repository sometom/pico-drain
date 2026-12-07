#pragma once
#include "pico_stub_common.hpp"
inline uint64_t time_us_64() { return host_sim::g_time_us; }
