/**
 * @file pin_finder_meta.hpp
 * @brief Pico 2 W user GPIO table, physical 40-pin header mapping, and RP2350 I2C pin-pair classification.
 */
#pragma once

#include "config.hpp"

#include <array>
#include <cstddef>
#include <cstdint>

namespace logger {

// All 26 user header GPIOs on Raspberry Pi Pico 2 W (skips internal CYW43 GP23, GP24, GP25, GP29).
inline constexpr std::array<uint8_t, 26> USER_HEADER_GPIOS = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
    13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 26, 27, 28
};

enum class I2cPairCompat : uint8_t {
    HardwareI2c0 = 0,
    HardwareI2c1,
    SwappedI2c0,
    SwappedI2c1,
    NonHardware
};

constexpr uint8_t physical_header_pin(uint8_t gpio) {
    switch (gpio) {
        case 0:  return 1;
        case 1:  return 2;
        case 2:  return 4;
        case 3:  return 5;
        case 4:  return 6;
        case 5:  return 7;
        case 6:  return 9;
        case 7:  return 10;
        case 8:  return 11;
        case 9:  return 12;
        case 10: return 14;
        case 11: return 15;
        case 12: return 16;
        case 13: return 17;
        case 14: return 19;
        case 15: return 20;
        case 16: return 21;
        case 17: return 22;
        case 18: return 24;
        case 19: return 25;
        case 20: return 26;
        case 21: return 27;
        case 22: return 29;
        case 26: return 31;
        case 27: return 32;
        case 28: return 34;
        default: return 0;
    }
}

constexpr bool is_i2c0_sda_gpio(uint8_t g) {
    return g <= 20 && (g % 4u) == 0u;
}

constexpr bool is_i2c0_scl_gpio(uint8_t g) {
    return g <= 21 && (g % 4u) == 1u;
}

constexpr bool is_i2c1_sda_gpio(uint8_t g) {
    return (g <= 18 && (g % 4u) == 2u) || g == 26u;
}

constexpr bool is_i2c1_scl_gpio(uint8_t g) {
    return (g <= 19 && (g % 4u) == 3u) || g == 27u;
}

constexpr I2cPairCompat classify_i2c_pair(uint8_t sda, uint8_t scl) {
    if (is_i2c0_sda_gpio(sda) && is_i2c0_scl_gpio(scl)) return I2cPairCompat::HardwareI2c0;
    if (is_i2c1_sda_gpio(sda) && is_i2c1_scl_gpio(scl)) return I2cPairCompat::HardwareI2c1;
    if (is_i2c0_scl_gpio(sda) && is_i2c0_sda_gpio(scl)) return I2cPairCompat::SwappedI2c0;
    if (is_i2c1_scl_gpio(sda) && is_i2c1_sda_gpio(scl)) return I2cPairCompat::SwappedI2c1;
    return I2cPairCompat::NonHardware;
}

inline const char* i2c_pair_compat_label(I2cPairCompat compat) {
    switch (compat) {
        case I2cPairCompat::HardwareI2c0: return "Hardware I2C0";
        case I2cPairCompat::HardwareI2c1: return "Hardware I2C1";
        case I2cPairCompat::SwappedI2c0:  return "Swapped I2C0 (SDA/SCL reversed!)";
        case I2cPairCompat::SwappedI2c1:  return "Swapped I2C1 (SDA/SCL reversed!)";
        case I2cPairCompat::NonHardware:  return "Non-hardware I2C pins (custom wiring)";
    }
    return "Unknown";
}

constexpr uint16_t i2c_pair_lysimeter_conflict_mask(uint8_t sda, uint8_t scl) {
    uint16_t mask = 0;
    for (size_t ch = 0; ch < NUM_CHANNELS; ++ch) {
        if (CHANNEL_GPIOS[ch] == sda || CHANNEL_GPIOS[ch] == scl) {
            mask |= static_cast<uint16_t>(1u << ch);
        }
    }
    return mask;
}

} // namespace logger
