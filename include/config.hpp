/**
 * @file config.hpp
 * @brief Hardware GPIO channel mapping, timing/debounce thresholds, Flash SoA geometry, DS3231 pins, and Wi-Fi backoff constants.
 */
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace logger {

// 16-Channel Measurement & Timing
inline constexpr size_t   NUM_CHANNELS        = 16;
inline constexpr uint32_t DIFF_SECONDS        = 360; // 6-minute reporting interval
inline constexpr uint32_t DEBOUNCE_MS         = 80;  // 80 ms post-tip dead-time (supports <=12.5 tips/s, rejects rock-back)
inline constexpr uint32_t PIO_SAMPLE_HZ       = 1000; // 1 kHz hardware pin sampling (1 ms/sample)
inline constexpr uint8_t  GLITCH_FILTER_MS    = 5;    // 0..5 leaky-integrator Schmitt threshold (rejects 1..4 ms EMI)
inline constexpr uint16_t SWITCH_STUCK_LOW_MS = 10000; // Flag reed switch held continuously LOW >= 10 s
inline constexpr size_t   DMA_BUF_SAMPLES     = 32;   // 32 ms per ping-pong SRAM buffer (8x lower latency)

// Leaves GP0/GP1 (UART0), GP4/GP5, GP20/GP21 (I2C0 DS3231), GP23/24/25/29 (CYW43) free
inline constexpr std::array<uint8_t, NUM_CHANNELS> CHANNEL_GPIOS = {
    2, 3, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19
};

// Dual-Core RAM Queue & Watchdog
inline constexpr size_t   SNAPSHOT_QUEUE_CAPACITY = 16;
inline constexpr uint32_t WATCHDOG_TIMEOUT_MS     = 8000;
inline constexpr uint32_t CORE1_HEARTBEAT_MAX_MS  = 4000;

// Persistent Flash SoA Storage (Two separate arrays: uint64_t timestamps + uint16_t[16] counters)
// 500 KB reserved at top of 4 MB flash: 25 chunks x 512 records = 12,800 records (~53 days @ 360s)
inline constexpr uint32_t FLASH_CHUNK_COUNT          = 25;
inline constexpr uint32_t RECORDS_PER_CHUNK          = 512; // 4096 / 8 bytes
inline constexpr uint32_t STORAGE_CAPACITY           = FLASH_CHUNK_COUNT * RECORDS_PER_CHUNK;
inline constexpr uint32_t TS_STORAGE_SECTORS         = FLASH_CHUNK_COUNT;     // 25 sectors
inline constexpr uint32_t CNT_STORAGE_SECTORS        = FLASH_CHUNK_COUNT * 4; // 100 sectors
inline constexpr uint32_t TOTAL_STORAGE_SECTORS      = TS_STORAGE_SECTORS + CNT_STORAGE_SECTORS;
inline constexpr uint32_t TOTAL_STORAGE_BYTES        = TOTAL_STORAGE_SECTORS * 4096U;
inline constexpr uint32_t CONFIG_STORAGE_BYTES       = 4096U; // 1 sector directly below data ring

// RTC Configuration
// 1 = Coin-cell DS3231 on I2C0 (GP20 SDA / GP21 SCL) with RP2350 Always-On Timer fallback
#define USE_EXTERNAL_DS3231_RTC 1
inline constexpr uint8_t  DS3231_I2C_SDA_PIN         = 20;
inline constexpr uint8_t  DS3231_I2C_SCL_PIN         = 21;
inline constexpr uint8_t  DS3231_I2C_ADDR            = 0x68;

inline constexpr uint64_t RTC_SYNC_THRESHOLD_SEC     = 30ULL;         // Only write DS3231/AON when SNTP differs > 30s

// Wi-Fi Backoff
inline constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS    = 15000;
inline constexpr uint32_t WIFI_RETRY_BASE_MS         = 5000;
inline constexpr uint32_t WIFI_RETRY_MAX_MS          = 60000;

} // namespace logger
