/**
 * @file rtc_manager.hpp
 * @brief External DS3231 (I2C0) and internal RP2350 Always-On Timer manager with bus recovery and conditional SNTP sync.
 */
#pragma once

#include <cstdint>

namespace logger {

enum class Ds3231Status : uint8_t {
    Ok          = 0,
    OsfSet      = 1,
    Unreachable = 2,
    Disabled    = 3
};

class RtcManager {
public:
    void init() const;

    // Updates AON / DS3231 when OSF is set, drift exceeds RTC_SYNC_THRESHOLD_SEC, or force=true.
    void sync_from_network(uint64_t network_epoch, bool force = false) const;

    // Manually sets DS3231 and internal AON timer (used by USB console).
    bool set_manual_epoch(uint64_t epoch) const;

    // Returns DS3231 epoch if reachable and !OSF, otherwise internal AON timer epoch.
    uint64_t sample_epoch() const { return read_hw_epoch(); }

    Ds3231Status ds3231_status() const;
    bool read_ds3231_raw(uint64_t& out_epoch, bool& out_osf) const;
    uint64_t read_aon_epoch() const;
    void sample_i2c_pin_levels(bool& out_sda_high, bool& out_scl_high) const;
    bool probe_ds3231_ack() const;

private:
    void recover_i2c_bus() const;
    uint64_t read_hw_epoch() const;
    void write_hw_epoch(uint64_t epoch) const;
};

} // namespace logger
