#pragma once
#include "pico_stub_common.hpp"
inline void flash_range_erase(uint32_t flash_offs, size_t count) {
    std::memset(sim_flash_base() + flash_offs, 0xFF, count);
}
inline void flash_range_program(uint32_t flash_offs, const uint8_t* data, size_t count) {
    uint8_t* dst = sim_flash_base() + flash_offs;
    for (size_t i = 0; i < count; ++i) {
        dst[i] &= data[i]; // Emulate NOR flash 1->0 bit programming
    }
}
